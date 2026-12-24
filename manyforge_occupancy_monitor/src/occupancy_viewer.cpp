#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_occupancy_monitor/occupancy_viewer.hpp>

#include <octomap/OcTree.h>

#include <chrono>
#include <cstring>
#include <utility>

namespace manyforge::occupancy_monitor {
namespace {

void PutFloat(std::uint8_t *at, const double value) {
  const auto narrowed = static_cast<float>(value);
  std::memcpy(at, &narrowed, sizeof narrowed);
}

}  // namespace

bool EncodeOccupiedLeaves(const occupancy_map::Snapshot &snapshot, std::vector<std::uint8_t> &out,
                          std::size_t &leaves, std::size_t &voxels, const std::size_t max_voxels) {
  out.clear();
  leaves = 0;
  voxels = 0;
  if (!snapshot.tree) return true;
  const auto &tree = *snapshot.tree;
  const auto depth = tree.getTreeDepth();
  // Count first: a pruned leaf at depth d covers 8^(depth - d) voxels.
  for (auto leaf = tree.begin_leafs(); leaf != tree.end_leafs(); ++leaf) {
    if (!tree.isNodeOccupied(*leaf)) continue;
    const auto levels = depth - leaf.getDepth();
    if (levels >= 7U) {  // 8^7 > 2 million: over any bound
      voxels = max_voxels + 1;
      leaves = 0;
      return false;
    }
    ++leaves;
    voxels += std::size_t{1} << (3U * levels);
    if (voxels > max_voxels) {
      leaves = 0;
      return false;
    }
  }
  out.resize(leaves * kViewerLeafBytes);
  auto *at = out.data();
  for (auto leaf = tree.begin_leafs(); leaf != tree.end_leafs(); ++leaf) {
    if (!tree.isNodeOccupied(*leaf)) continue;
    const auto centre = leaf.getCoordinate();
    PutFloat(at, centre.x());
    PutFloat(at + 4, centre.y());
    PutFloat(at + 8, centre.z());
    PutFloat(at + 12, leaf.getSize());
    at += kViewerLeafBytes;
  }
  return true;
}

OccupancyViewer::OccupancyViewer(Reader read, EpochReader epoch,
                                 std::shared_ptr<IViewerTopic> topic, const std::size_t max_voxels)
    : read_(std::move(read)), epoch_(std::move(epoch)), topic_(std::move(topic)),
      max_voxels_(max_voxels) {}

OccupancyViewer::~OccupancyViewer() { Stop(); }

void OccupancyViewer::Start() {
  if (thread_.joinable()) return;
  thread_ = std::jthread([this](const std::stop_token stop) {
    while (!stop.stop_requested()) {
      Step();
      std::unique_lock lock(mutex_);
      sleep_.wait_for(lock, stop, std::chrono::nanoseconds(kPeriodNs), [] { return false; });
    }
  });
}

void OccupancyViewer::Install() noexcept {
  std::uint8_t candidate = kCandidate;
  phase_.compare_exchange_strong(candidate, kInstalled, std::memory_order_seq_cst);
}

void OccupancyViewer::Retire() noexcept { phase_.store(kRetired, std::memory_order_seq_cst); }

void OccupancyViewer::Stop() {
  if (!thread_.joinable()) return;
  thread_.request_stop();  // wakes the sleep (stop_token)
  thread_.join();
}

ViewerStatus OccupancyViewer::Status() const {
  const std::lock_guard lock(mutex_);
  return status_;
}

void OccupancyViewer::Invalidate() noexcept {
  encoded_ = false;
  records_.clear();
  encoded_leaves_ = 0;
}

void OccupancyViewer::Step() {
  // Retired (or not yet installed): nothing is kept for a later subscriber.
  if (phase_.load(std::memory_order_seq_cst) != kInstalled) {
    if (encoded_) Invalidate();
    return;
  }
  const bool subscribed = topic_->Subscribed();
  {
    const std::lock_guard lock(mutex_);
    status_.subscribed = subscribed;
  }
  if (!subscribed) {
    // A new subscriber (a new demand) gets the current map, never a kept one.
    Invalidate();
    return;
  }
  const auto epoch = epoch_();
  // A Clear or Load since the cached message: dropped before anything is
  // read, so the periodic republish never repeats a map from before it.
  if (encoded_ && (epoch.incarnation != encoded_incarnation_ || epoch.clear != encoded_clear_))
    Invalidate();
  std::size_t voxels = 0;
  {
    auto view = read_();
    const auto &snapshot = *view.snapshot;
    if (!encoded_ || view.incarnation != encoded_incarnation_ ||
        snapshot.revision != encoded_revision_) {
      Invalidate();
      if (!EncodeOccupiedLeaves(snapshot, records_, encoded_leaves_, voxels, max_voxels_)) {
        Invalidate();  // oversize: nothing kept, nothing sent
        const std::lock_guard lock(mutex_);
        ++status_.oversize;
        status_.oversize_voxels = voxels;
        return;
      }
      encoded_ = true;
      encoded_incarnation_ = view.incarnation;
      encoded_clear_ = epoch.clear;
      encoded_revision_ = snapshot.revision;
      encoded_stamp_ = snapshot.stamp_ns;
    }
  }  // the pin is released before the publish
  // The same incarnation and Clear, and still installed, just before the
  // publish; otherwise the message is dropped.
  const auto now = epoch_();
  if (now.incarnation != encoded_incarnation_ || now.clear != encoded_clear_ ||
      phase_.load(std::memory_order_seq_cst) != kInstalled) {
    Invalidate();
    return;
  }
  topic_->Publish(records_, encoded_leaves_, encoded_stamp_);
  const std::lock_guard lock(mutex_);
  ++status_.publications;
  status_.last_leaves = encoded_leaves_;
}

}  // namespace manyforge::occupancy_monitor
