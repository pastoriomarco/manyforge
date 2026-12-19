#include "manyforge_occupancy_map/occupancy_map.hpp"

#include <coal/octree.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <sstream>
#include <utility>

namespace manyforge::occupancy_map {
namespace {

constexpr std::array<std::uint8_t, 4> kMagic{'M', 'F', 'O', '1'};
constexpr std::size_t kHeaderSize = 33;
constexpr std::uint8_t kFreeRoot = 1;
static_assert(sizeof(double) == sizeof(std::uint64_t) &&
              std::numeric_limits<double>::is_iec559);

template <typename UInt> void AppendLittleEndian(Bytes &bytes, UInt value) {
  for (std::size_t i = 0; i < sizeof(UInt); ++i) {
    bytes.push_back(static_cast<std::uint8_t>(value));
    value >>= 8;
  }
}

// The caller has already checked the complete fixed header.
template <typename UInt>
UInt ReadLittleEndian(std::span<const std::uint8_t> &bytes) {
  UInt value = 0;
  for (std::size_t i = 0; i < sizeof(UInt); ++i) {
    value |= static_cast<UInt>(bytes[i]) << (8 * i);
  }
  bytes = bytes.subspan(sizeof(UInt));
  return value;
}

class BinaryValidator {
public:
  BinaryValidator(std::span<const std::uint8_t> data, std::size_t max_nodes,
                  unsigned int max_depth)
      : data_(data), max_nodes_(max_nodes), max_depth_(max_depth) {}

  Error Validate(bool free_root) {
    if (data_.empty()) {
      return free_root ? Error::kInvalidSnapshot : Error::kNone;
    }
    if (free_root && (data_.size() != 2 || data_[0] != 0 || data_[1] != 0)) {
      return Error::kInvalidSnapshot;
    }
    const auto error = ReadNode(0);
    if (error == Error::kNone && !data_.empty()) {
      return Error::kInvalidSnapshot;
    }
    return error;
  }

  std::size_t count() const { return count_; }

private:
  Error ReadNode(unsigned int depth) {
    if (depth >= max_depth_ || data_.size() < 2) {
      return Error::kInvalidSnapshot;
    }
    const auto children = static_cast<unsigned int>(data_[0]) |
                          (static_cast<unsigned int>(data_[1]) << 8);
    data_ = data_.subspan(2);
    // Zero child codes are valid for a lone root. A branch marked as
    // having children must have at least one populated child.
    if (depth != 0 && children == 0) {
      return Error::kInvalidSnapshot;
    }
    if (!CountNode()) {
      return Error::kCapacityExceeded;
    }
    for (unsigned int shift = 0; shift < 16; shift += 2) {
      const auto child = (children >> shift) & 3U;
      if (child == 0) {
        continue;
      }
      if (child == 3) {
        const auto error = ReadNode(depth + 1);
        if (error != Error::kNone) {
          return error;
        }
      } else if (!CountNode()) {
        return Error::kCapacityExceeded;
      }
    }
    return Error::kNone;
  }

  bool CountNode() {
    if (count_ == max_nodes_) {
      return false;
    }
    ++count_;
    return true;
  }

  std::span<const std::uint8_t> data_;
  std::size_t max_nodes_;
  unsigned int max_depth_;
  std::size_t count_ = 0;
};

bool ValidResolution(double resolution) {
  return std::isfinite(resolution) && resolution > 0;
}

} // namespace

Snapshot MakeSnapshot(std::shared_ptr<const octomap::OcTree> tree,
                      std::string frame, std::uint64_t revision,
                      std::int64_t stamp_ns) {
  std::shared_ptr<coal::OcTree> collision;
  // Publication refreshes inner occupancy before taking the immutable copy.
  // The root then holds the maximum leaf occupancy.
  if (tree && tree->getRoot() && tree->isNodeOccupied(tree->getRoot())) {
    collision = std::make_shared<coal::OcTree>(tree);
    collision->computeLocalAABB();
  }
  return Snapshot{std::move(tree), std::move(frame), revision, stamp_ns,
                  std::move(collision)};
}

std::variant<Bytes, Error> Serialize(const Snapshot &snapshot) {
  if (!snapshot.tree || snapshot.frame.empty() ||
      snapshot.frame.size() > std::numeric_limits<std::uint32_t>::max() ||
      !ValidResolution(snapshot.tree->getResolution())) {
    return Error::kInvalidSnapshot;
  }
  std::ostringstream stream(std::ios::binary);
  if (!snapshot.tree->writeBinaryData(stream)) {
    return Error::kInvalidSnapshot;
  }
  const auto data = std::move(stream).str();
  const bool free_root =
      snapshot.tree->size() == 1 &&
      !snapshot.tree->isNodeOccupied(snapshot.tree->getRoot());

  // MFO1 | u32 frame bytes | binary64 resolution | u64 revision |
  // i64 stamp in ns | u8 flags | frame bytes | OctoMap binary data.
  // OctoMap's binary format cannot distinguish a free root leaf on its own.
  // The payload carries occupancy classes, independent of the tree's sensor
  // model and occupancy threshold.
  Bytes bytes(kMagic.begin(), kMagic.end());
  AppendLittleEndian(bytes, static_cast<std::uint32_t>(snapshot.frame.size()));
  AppendLittleEndian(
      bytes, std::bit_cast<std::uint64_t>(snapshot.tree->getResolution()));
  AppendLittleEndian(bytes, snapshot.revision);
  AppendLittleEndian(bytes, std::bit_cast<std::uint64_t>(snapshot.stamp_ns));
  bytes.push_back(free_root ? kFreeRoot : 0U);
  bytes.insert(bytes.end(), snapshot.frame.begin(), snapshot.frame.end());
  bytes.insert(bytes.end(), data.begin(), data.end());
  return bytes;
}

std::size_t SerializedBound(const std::size_t frame_bytes,
                            const std::size_t nodes) noexcept {
  return kHeaderSize + frame_bytes + 2 * nodes;
}

std::variant<Snapshot, Error> Deserialize(std::span<const std::uint8_t> bytes,
                                          std::size_t max_nodes) {
  if (bytes.size() < kHeaderSize ||
      !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
    return Error::kInvalidSnapshot;
  }
  bytes = bytes.subspan(kMagic.size());
  const auto frame_size = ReadLittleEndian<std::uint32_t>(bytes);
  const auto resolution =
      std::bit_cast<double>(ReadLittleEndian<std::uint64_t>(bytes));
  const auto revision = ReadLittleEndian<std::uint64_t>(bytes);
  const auto stamp_ns =
      std::bit_cast<std::int64_t>(ReadLittleEndian<std::uint64_t>(bytes));
  const auto flags = bytes.front();
  bytes = bytes.subspan(1);
  if (!ValidResolution(resolution) || frame_size == 0 ||
      frame_size > bytes.size() || (flags & ~kFreeRoot) != 0) {
    return Error::kInvalidSnapshot;
  }

  const auto frame = bytes.first(frame_size);
  const auto data = bytes.subspan(frame_size);
  auto tree = std::make_shared<octomap::OcTree>(resolution);
  BinaryValidator validator(data, max_nodes, tree->getTreeDepth());
  const bool free_root = (flags & kFreeRoot) != 0;
  const auto error = validator.Validate(free_root);
  if (error != Error::kNone) {
    return error;
  }
  // readBinaryData creates a root even when there are no bytes to read.
  if (!data.empty()) {
    std::istringstream stream(
        std::string(reinterpret_cast<const char *>(data.data()), data.size()),
        std::ios::binary);
    if (!tree->readBinaryData(stream) || tree->size() != validator.count()) {
      return Error::kInvalidSnapshot;
    }
    if (free_root) {
      tree->getRoot()->setLogOdds(tree->getClampingThresMinLog());
    } else if (tree->nodeHasChildren(tree->getRoot())) {
      // readBinaryData restores the maximum child occupancy on every
      // internal descendant but leaves the root at its occupied default.
      tree->getRoot()->updateOccupancyChildren();
    }
  }
  return MakeSnapshot(
      std::move(tree),
      std::string(reinterpret_cast<const char *>(frame.data()), frame.size()),
      revision, stamp_ns);
}

} // namespace manyforge::occupancy_map
