#include "manyforge_occupancy_map/occupancy_map.hpp"
#include "node_ceiling.hpp"
#include "removal.hpp"
#include "self_filter.hpp"
#include "tree_copy.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace manyforge::occupancy_map {
namespace {
using XYZ = std::array<double, 3>;
XYZ Coordinates(const Point &p) { return {p.x_m, p.y_m, p.z_m}; }
bool Finite(const Point &p) {
  return std::isfinite(p.x_m) && std::isfinite(p.y_m) && std::isfinite(p.z_m);
}

// Keep OctoMap's float coordinates inside the configured half-open box.
struct Bounds {
  XYZ low, high;
  octomap::point3d first, last;
  explicit Bounds(const Config &c)
      : low(Coordinates(c.min_m)), high(Coordinates(c.max_m)) {
    for (int i = 0; i < 3; ++i) {
      first(i) = static_cast<float>(low[i]);
      last(i) = static_cast<float>(high[i]);
      if (first(i) < low[i])
        first(i) =
            std::nextafter(first(i), std::numeric_limits<float>::infinity());
      if (last(i) >= high[i])
        last(i) =
            std::nextafter(last(i), -std::numeric_limits<float>::infinity());
    }
  }

  bool Valid(const octomap::OcTreeStamped &tree) const {
    // computeRayKeys uses a fixed KeyRay buffer. Bound its worst-case
    // Manhattan traversal before accepting any cloud.
    unsigned steps = 0;
    for (int i = 0; i < 3; ++i) {
      const auto limit =
          std::ldexp(tree.getResolution(), tree.getTreeDepth() - 1);
      if (!(first(i) <= last(i) && first(i) >= -limit && last(i) < limit))
        return false;
      steps += tree.coordToKey(last(i)) - tree.coordToKey(first(i));
    }
    return steps + 2 < octomap::KeyRay{}.sizeMax();
  }

  // Slab intersection retains the in-cell part even for exterior cameras.
  bool Clip(const XYZ &origin, const XYZ &delta, double fraction,
            octomap::point3d &start, octomap::point3d &end, bool hit,
            bool &box_exit) const {
    double enter = 0, leave = fraction;
    for (int i = 0; i < 3; ++i) {
      if (delta[i] == 0) {
        if (origin[i] < low[i] || origin[i] >= high[i])
          return false;
        continue;
      }
      double a = (low[i] - origin[i]) / delta[i],
             b = (high[i] - origin[i]) / delta[i];
      if (a > b)
        std::swap(a, b);
      enter = std::max(enter, a);
      leave = std::min(leave, b);
    }
    box_exit = leave < fraction;
    if (enter > leave || (enter == leave && !hit))
      return false;
    for (int i = 0; i < 3; ++i) {
      auto at = [&](double t) {
        return std::clamp(static_cast<float>(std::fma(t, delta[i], origin[i])),
                          first(i), last(i));
      };
      start(i) = at(enter);
      end(i) = at(leave);
    }
    return true;
  }
};

enum class Evidence { kMiss, kHit, kBody };
using Key = octomap::OcTreeKey;
using Cloud = std::unordered_map<Key, Evidence, Key::KeyHash>;
// Clear existing evidence, never synthesize a free region in unknown space.
// Intersect pruned leaves with the body's box at base resolution: a partial
// overlap must not erase the other voxels represented by a coarse leaf.
Error ClearVolumes(const Config &config, const octomap::OcTreeStamped &tree,
                   std::span<const Body> bodies, const SelfFilter &filter,
                   Cloud &cells) {
  if (!tree.size())
    return Error::kNone;
  const Bounds bounds(config);
  for (std::size_t i = 0; i < bodies.size(); ++i) {
    if (bodies[i].robot_body && !config.clear_robot_volume)
      continue;
    const double half = bodies[i].robot_body ? 0.0 : config.resolution_m * 0.5;
    const auto &box = filter.Bounds()[i];
    const auto low = Coordinates(box[0]), high = Coordinates(box[1]);
    Key lo, hi;
    bool intersects = true;
    for (unsigned a = 0; a < 3; ++a) {
      // Clip using the actual key domain, including edge voxels whose
      // centres can be just outside a non-grid-aligned cell boundary.
      const auto first = tree.coordToKey(bounds.first(a)),
                 last = tree.coordToKey(bounds.last(a));
      const double left = std::max(low[a] - half, tree.keyToCoord(first));
      const double right = std::min(high[a] + half, tree.keyToCoord(last));
      if (left > right) {
        intersects = false;
        break;
      }
      lo[a] = tree.coordToKey(left);
      hi[a] = tree.coordToKey(right);
    }
    if (!intersects)
      continue;
    for (auto leaf = tree.begin_leafs_bbx(lo, hi); leaf != tree.end_leafs_bbx();
         ++leaf) {
      if (leaf->getLogOdds() <= tree.getClampingThresMinLog() ||
          (!bodies[i].robot_body && !tree.isNodeOccupied(*leaf)))
        continue;
      const auto base = leaf.getIndexKey();
      const auto width = 1U << (tree.getTreeDepth() - leaf.getDepth());
      std::array<unsigned, 3> from, to;
      for (unsigned a = 0; a < 3; ++a) {
        from[a] = std::max(lo[a], base[a]);
        to[a] = std::min<unsigned>(hi[a], base[a] + width - 1);
      }
      for (unsigned x = from[0]; x <= to[0]; ++x)
        for (unsigned y = from[1]; y <= to[1]; ++y)
          for (unsigned z = from[2]; z <= to[2]; ++z) {
            const Key key(x, y, z);
            const Point centre{tree.keyToCoord(key[0]), tree.keyToCoord(key[1]),
                               tree.keyToCoord(key[2])};
            if (bodies[i].robot_body ? !filter.ContainsBody(i, centre)
                                     : !filter.TouchesVoxel(i, centre, half))
              continue;
            cells.insert_or_assign(key, Evidence::kBody);
            if (cells.size() > config.max_nodes)
              return Error::kCapacityExceeded;
          }
    }
  }
  return Error::kNone;
}

Error Trace(const Config &config, const SensorConfig &sensor,
            const SelfFilter &filter, const octomap::OcTreeStamped &tree,
            const Point &origin, std::span<const Point> points,
            octomap::KeyRay &ray, Cloud &cells) {
  Bounds bounds(config);
  const auto from = Coordinates(origin);
  octomap::KeySet endpoints;
  auto record = [&](const Key &key, Evidence value) {
    auto [it, inserted] = cells.try_emplace(key, value);
    if (!inserted)
      it->second = std::max(it->second, value);
    return cells.size() <= config.max_nodes;
  };
  while (!points.empty()) {
    const auto &point = points.front();
    points = points.subspan(std::min(sensor.stride, points.size()));
    if (!Finite(point))
      continue; // Missing depth.
    const auto to = Coordinates(point);
    XYZ delta;
    bool inside = true;
    for (int i = 0; i < 3; ++i) {
      delta[i] = to[i] - from[i];
      inside = inside && to[i] >= bounds.low[i] && to[i] < bounds.high[i];
    }
    const double length = std::hypot(delta[0], delta[1], delta[2]);
    if (!std::isfinite(length))
      return Error::kInvalidInput;
    const bool in_range = length <= sensor.max_range_m;
    const bool hit = inside && in_range;
    octomap::point3d start, end;
    bool box_exit;
    if (!bounds.Clip(from, delta, in_range ? 1.0 : sensor.max_range_m / length,
                     start, end, hit, box_exit))
      continue;
    const auto endpoint = tree.coordToKey(end);
    // Deduplicate traversal only. A later body sample in this voxel must
    // still override any prior hit, including a range-clipped endpoint.
    if (endpoints.insert(endpoint).second) {
      if (endpoints.size() > config.max_nodes)
        return Error::kCapacityExceeded;
      // Discretize an interior endpoint to its voxel centre. Keep the
      // clipped point where centring could extend a ray beyond its limits.
      if (hit) {
        const auto centre = tree.keyToCoord(endpoint);
        bool interior = true;
        double squared = 0;
        for (int i = 0; i < 3; ++i) {
          interior = interior && centre(i) >= bounds.low[i] &&
                     centre(i) < bounds.high[i];
          const double offset = centre(i) - from[i];
          squared += offset * offset;
        }
        if (interior && squared <= sensor.max_range_m * sensor.max_range_m)
          end = centre;
      }
      if (!tree.computeRayKeys(start, end, ray))
        return Error::kInvalidInput;
      for (const auto &key : ray)
        if (!record(key, Evidence::kMiss))
          return Error::kCapacityExceeded;
    }
    // computeRayKeys excludes its terminal voxel. Include the last cell
    // before a box exit, but never mark a synthetic endpoint occupied.
    if (hit || box_exit || (!inside && in_range)) {
      auto value =
          hit ? (filter.Contains(point) ? Evidence::kBody : Evidence::kHit)
              : Evidence::kMiss;
      if (!record(endpoint, value))
        return Error::kCapacityExceeded;
    }
  }
  return Error::kNone;
}

// Preflight lazy updates without touching the working tree. A missing
// branch adds one node per new prefix. Splitting a pruned leaf adds all
// eight children per split. Prefixes use three bits per level plus a
// leading 1 (OctoMap depth 16). Shared paths are charged just once.
std::size_t Required(const octomap::OcTreeStamped &tree, const Cloud &cells,
                     std::size_t limit, NodeSet *protect = nullptr) {
  if (cells.empty())
    return 0;
  std::size_t total = std::max<std::size_t>(1, tree.size());
  const auto depth = tree.getTreeDepth();
  std::unordered_set<std::uint64_t> charged;
  auto outstanding = cells.size();
  for (const auto &[key, value] : cells) {
    if (!protect && total <= limit &&
        outstanding-- <= (limit - total) / (8 * depth))
      return 0;
    const auto *node = tree.getRoot();
    std::uint64_t prefix = 1;
    bool split = false;
    for (unsigned level = depth; level > 0; --level) {
      if (protect && node)
        protect->insert(node);
      auto index = octomap::computeChildIdx(key, level - 1);
      auto child = (prefix << 3) | index;
      if (node && tree.nodeChildExists(node, index)) {
        node = tree.getNodeChild(node, index);
      } else {
        if (node && !tree.nodeHasChildren(node)) {
          // updateNode skips a clamped leaf without expanding it.
          if (value == Evidence::kMiss &&
              node->getLogOdds() <= tree.getClampingThresMinLog())
            break;
          split = true;
        }
        node = nullptr;
        if (charged.insert(split ? prefix : child).second) {
          const unsigned cost = split ? 8 : 1;
          total += cost;
          if (!protect && total > limit)
            return total - limit;
        }
      }
      prefix = child;
    }
    if (protect && node)
      protect->insert(node);
    if (total > limit && total - limit > tree.size())
      return total - limit;
  }
  return total > limit ? total - limit : 0;
}
} // namespace
namespace detail {
namespace {
// A slot's pin word: pins, the releases still notifying, the owner's claim
// and the Map's closure.
constexpr std::uint32_t kPinMask = (1U << 20U) - 1U;
constexpr std::uint32_t kNotifyUnit = 1U << 20U;
constexpr std::uint32_t kNotifyMask = 0x1FFU << 20U;
constexpr std::uint32_t kClaimed = 1U << 29U;
constexpr std::uint32_t kClosed = 1U << 31U;
} // namespace

struct PinSlot {
  std::atomic<std::uint32_t> pins{0};
  std::atomic<std::uint64_t> generation{0};
  Snapshot owned{};  // The owner's (or, after closure, the last holder's).
  Snapshot view{};   // What pins show: non-owning aliases of `owned`.
  void Set(Snapshot snapshot) {
    owned = std::move(snapshot);
    // Aliases with no control block: copies touch no count.
    view = Snapshot{
        std::shared_ptr<const octomap::OcTree>(std::shared_ptr<void>(),
                                               owned.tree.get()),
        owned.frame, owned.revision, owned.stamp_ns,
        std::shared_ptr<const coal::OcTree>(std::shared_ptr<void>(),
                                            owned.collision.get())};
  }
  void Free() {
    view = Snapshot{};
    owned = Snapshot{};
  }
};

struct PinBlock {
  PinBlock(std::size_t count, std::function<void()> release)
      : on_release(std::move(release)), slots(new PinSlot[count]),
        alive(count + 1) {}
  const std::function<void()> on_release;
  const std::unique_ptr<PinSlot[]> slots;
  // From the Map's closure: the Map plus every slot still pinned or
  // notifying; whoever takes it to zero deletes the block.
  std::atomic<std::size_t> alive;
  void Forget() {
    if (alive.fetch_sub(1, std::memory_order_acq_rel) == 1)
      delete this;
  }
};

void AddPin(PinBlock *block, std::uint32_t slot) noexcept {
  block->slots[slot].pins.fetch_add(1, std::memory_order_relaxed);
}

// Ordering (SX-3540 (1)): the last pin's decrement here, the owner's claim
// of the slot (Map::Available: a seq_cst load, then CAS attempts) and the
// owner wake's `capacity_wait_` (seq_cst store before the claim; seq_cst
// load inside on_release) are all seq_cst, so they lie in one total order
// S. If the releaser reads capacity_wait_ as false, its decrement precedes
// that read, which precedes the owner's store of true, which precedes the
// owner's claim load in S: the claim reads a count without this pin.
// Otherwise the releaser sees true and bumps the owner's wake word, which
// the owner armed before it asked for a slot: its sleep returns at once.
//
// The claim must then succeed whenever the pin count it read is zero: the
// word also carries the notifier count, which a release still inside
// on_release subtracts after the owner's load (SX DX-4830 (1)). A failed
// CAS therefore never gives up on its own: Available retries with the word
// the CAS returned for as long as that word shows no pin. It leaves the
// slot only on a word with a pin, which is a later reader's pin (taken
// after the owner's load in S): that pin's own last release follows the
// owner's capacity_wait_ store in S, reads true and wakes the owner. No
// release is lost, and none wakes an owner that waits for nothing.
void DropPin(PinBlock *block, std::uint32_t index,
             [[maybe_unused]] std::uint64_t generation) noexcept {
  auto &slot = block->slots[index];
  auto value = slot.pins.load(std::memory_order_relaxed);
  std::uint32_t next;
  do {
    next = value - 1U;
    // The last pin of a live slot notifies; it stays counted as notifying
    // until its callback has returned, so the block outlives the call.
    if ((value & kPinMask) == 1U && (value & kClosed) == 0U)
      next += kNotifyUnit;
  } while (!slot.pins.compare_exchange_weak(value, next,
                                            std::memory_order_seq_cst,
                                            std::memory_order_relaxed));
  if ((value & kPinMask) != 1U)
    return;
  if ((value & kClosed) == 0U) {
    if (block->on_release)
      block->on_release();
    value = slot.pins.fetch_sub(kNotifyUnit, std::memory_order_acq_rel);
    // The Map closed meanwhile: the last one out frees the slot.
    if ((value & kClosed) == 0U || (value & kPinMask) != 0U ||
        (value & kNotifyMask) != kNotifyUnit)
      return;
  } else if ((value & kNotifyMask) != 0U) {
    return; // A release still notifying frees it.
  }
  // After teardown only: this thread frees the revision.
  slot.Free();
  block->Forget();
}
} // namespace detail

TreePin PinTree(const SnapshotPin &snapshot) noexcept {
  return snapshot ? snapshot.Part(snapshot->tree.get()) : TreePin{};
}

CollisionPin PinCollision(const SnapshotPin &snapshot) noexcept {
  return snapshot ? snapshot.Part(snapshot->collision.get()) : CollisionPin{};
}

Map::Map(Config config)
    : config_(std::move(config)), working_(config_.resolution_m) {
  working_.setProbHit(config_.prob_hit);
  working_.setProbMiss(config_.prob_miss);
  working_.setClampingThresMin(config_.clamp_min);
  working_.setClampingThresMax(config_.clamp_max);
  working_.setOccupancyThres(config_.occupancy_threshold);
  // The budget's slots plus the permanent empty one (last, generation 0).
  block_ = new detail::PinBlock(config_.max_snapshots + 1, config_.on_release);
  block_->slots[config_.max_snapshots].Set(
      MakeSnapshot(PlainCopy(working_), config_.frame, 0, 0));
  Publish(*Available(), PlainCopy(working_), 0);
}

Map::~Map() {
  for (std::size_t index = 0; index <= config_.max_snapshots; ++index) {
    auto &slot = block_->slots[index];
    const auto prior =
        slot.pins.fetch_or(detail::kClosed, std::memory_order_acq_rel);
    // Unpinned: freed here; pinned: the last holder frees it.
    if ((prior & (detail::kPinMask | detail::kNotifyMask)) == 0U) {
      slot.Free();
      block_->alive.fetch_sub(1, std::memory_order_acq_rel);
    }
  }
  block_->Forget();
}

std::variant<std::unique_ptr<Map>, Error> Map::Create(Config config) {
  if (!(config.prob_hit > 0.5 && config.prob_hit < 1 && config.prob_miss > 0 &&
        config.prob_miss < 0.5 && config.clamp_min > 0 &&
        config.clamp_min < 0.5 && config.occupancy_threshold >= 0.5 &&
        config.occupancy_threshold < config.clamp_max && config.clamp_max < 1))
    return Error::kInvalidConfiguration;
  if (config.frame.empty() || !(config.resolution_m > 0) ||
      !std::isfinite(config.resolution_m) || !Finite(config.min_m) ||
      !Finite(config.max_m) || !config.max_nodes || config.max_snapshots < 2 ||
      config.max_snapshots > kMaxSnapshots ||
      config.max_nodes >= std::numeric_limits<unsigned>::max() ||
      config.expire_after_ns < 0 || config.publish_period_ns <= 0)
    return Error::kInvalidConfiguration;
  auto map = std::unique_ptr<Map>(new Map(std::move(config)));
  const Bounds bounds(map->config_);
  if (!bounds.Valid(map->working_))
    return Error::kInvalidConfiguration;
  auto ceiling = NodeCeiling(map->working_, bounds.first, bounds.last);
  if (!ceiling)
    return Error::kInvalidConfiguration;
  map->entire_box_fits_ = map->config_.max_nodes >= *ceiling;
  return map;
}
std::optional<Capacity> CapacityOf(const Config &config) {
  if (config.frame.empty() || !(config.resolution_m > 0) ||
      !std::isfinite(config.resolution_m) || !Finite(config.min_m) ||
      !Finite(config.max_m))
    return std::nullopt;
  const octomap::OcTreeStamped tree(config.resolution_m);
  const Bounds bounds(config);
  if (!bounds.Valid(tree))
    return std::nullopt;
  const auto ceiling = NodeCeiling(tree, bounds.first, bounds.last);
  if (!ceiling)
    return std::nullopt;
  // The ceiling's depth-zero term, which it summed without overflow.
  std::size_t voxels = 1;
  for (unsigned int axis = 0; axis < 3U; ++axis)
    voxels *= std::size_t{tree.coordToKey(bounds.last(axis))} -
              tree.coordToKey(bounds.first(axis)) + 1U;
  const auto nodes = std::min(config.max_nodes, *ceiling);
  return Capacity{nodes, voxels, SerializedBound(config.frame.size(), nodes)};
}

SnapshotPin Map::Read() const noexcept {
  for (;;) {
    const auto word = current_.load(std::memory_order_seq_cst);
    const auto index = static_cast<std::uint32_t>(word & 0xFFFFU);
    const auto generation = word >> 16U;
    auto &slot = block_->slots[index];
    const auto prior = slot.pins.fetch_add(1, std::memory_order_seq_cst);
    // Unclaimed and still that publication: its content is complete (the
    // owner's unclaim released it) and stays while this pin is held.
    if ((prior & detail::kClaimed) == 0U &&
        slot.generation.load(std::memory_order_acquire) == generation)
      return SnapshotPin(block_, index, generation, &slot.view);
    // The owner reused the slot after this read sampled it: read again.
    detail::DropPin(block_, index, generation);
    read_retries_.fetch_add(1, std::memory_order_relaxed);
  }
}

std::uint64_t Map::CurrentRevision() const noexcept {
  return block_->slots[current_slot_].owned.revision;
}

bool Map::CurrentOccupied() const noexcept {
  return block_->slots[current_slot_].owned.collision != nullptr;
}

SnapshotPin Map::Empty() const noexcept {
  const auto index = static_cast<std::uint32_t>(config_.max_snapshots);
  detail::AddPin(block_, index);
  return SnapshotPin(block_, index, 0, &block_->slots[index].view);
}

std::optional<std::uint32_t> Map::Available() {
  for (std::uint32_t index = 0; index != config_.max_snapshots; ++index) {
    if (index == current_slot_ && generation_ != 0)
      continue;
    auto &slot = block_->slots[index];
    auto value = slot.pins.load(std::memory_order_seq_cst);
    // Releases still notifying do not hold the slot: a CAS that failed on
    // a notifier's change retries with the returned word while it shows no
    // pin (see DropPin's ordering note).
    while ((value & detail::kPinMask) == 0U) {
      if (slot.pins.compare_exchange_strong(value, value | detail::kClaimed,
                                            std::memory_order_seq_cst,
                                            std::memory_order_seq_cst)) {
        slot.Free(); // On the owner, never on a reader's release.
        return index;
      }
    }
  }
  return std::nullopt;
}

void Map::Publish(std::uint32_t index,
                  std::shared_ptr<const octomap::OcTree> tree,
                  std::int64_t stamp_ns) {
  auto &slot = block_->slots[index];
  slot.generation.store(++generation_, std::memory_order_relaxed);
  slot.Set(MakeSnapshot(std::move(tree), config_.frame, next_revision_++,
                        stamp_ns));
  // Releases the content to every later pin of this generation.
  slot.pins.fetch_and(~detail::kClaimed, std::memory_order_release);
  current_.store(generation_ << 16U | index, std::memory_order_seq_cst);
  current_slot_ = index;
}

bool Map::Due(std::int64_t now_ns) const {
  return !published_cloud_ ||
         (now_ns >= last_publication_ &&
          static_cast<std::uint64_t>(now_ns) -
                  static_cast<std::uint64_t>(last_publication_) >=
              static_cast<std::uint64_t>(config_.publish_period_ns));
}

// OcTreeStamped's unsigned wall seconds cannot hold image nanoseconds.
// Zero denotes free space. Repack live leaf indices when the table fills.
// Internal timestamps are OctoMap implementation details, never consulted.
unsigned Map::Stamp(std::int64_t stamp_ns) {
  if (stamps_.size() > 1 && stamps_.back() == stamp_ns)
    return stamps_.size() - 1;
  if (stamps_.size() > config_.max_nodes) {
    std::vector<unsigned> index(stamps_.size());
    std::vector<std::int64_t> live{0};
    for (auto leaf = working_.begin_leafs(); leaf != working_.end_leafs();
         ++leaf) {
      auto old = leaf->getTimestamp();
      if (!old)
        continue;
      if (!index[old]) {
        index[old] = live.size();
        live.push_back(stamps_[old]);
      }
      leaf->setTimestamp(index[old]);
    }
    stamps_.swap(live);
  }
  stamps_.push_back(stamp_ns);
  return stamps_.size() - 1;
}

void Map::Compact() {
  working_.updateInnerOccupancy();
  working_.prune();
}

void Map::Commit(std::uint32_t slot, std::int64_t now_ns) {
  Publish(slot, PlainCopy(working_), pending_stamp_);
  last_publication_ = now_ns;
  pending_ = false;
  published_cloud_ = true;
}

Error Map::PublishDue(std::int64_t now_ns) {
  if (!Due(now_ns))
    return Error::kNone;
  if (pending_ && entire_box_fits_)
    Compact();
  Removal expired;
  if (config_.expire_after_ns && working_.size())
    expired = SelectRemoval(working_, stamps_, {}, now_ns,
                            config_.expire_after_ns, 0);
  if (!pending_ && !expired.expired)
    return Error::kNone;
  const auto slot = Available();
  if (!slot)
    return Error::kCapacityExceeded;
  if (expired.expired) {
    RemoveMarked(working_, expired.removed);
    expired_.fetch_add(expired.expired, std::memory_order_relaxed);
    pending_stamp_ = now_ns;
  }
  Commit(*slot, now_ns);
  return Error::kNone;
}
Error Map::Clear(std::int64_t stamp_ns) {
  const auto slot = Available();
  if (!slot)
    return Error::kCapacityExceeded;
  working_.clear();
  stamps_.resize(1);
  pending_ = false;
  published_cloud_ = false;
  Publish(*slot, PlainCopy(working_), stamp_ns);
  return Error::kNone;
}

std::optional<Error> Map::ClearScene(std::span<const Body> bodies) {
  if (bodies.empty() || !working_.size())
    return Error::kNone;
  if (std::any_of(bodies.begin(), bodies.end(),
                  [](const Body &body) { return body.robot_body; }))
    return Error::kInvalidInput;
  SelfFilter filter;
  if (!filter.Prepare(bodies, 0.0, 1.0))
    return Error::kInvalidInput;
  Cloud cells;
  const auto error = ClearVolumes(config_, working_, bodies, filter, cells);
  // Pending rays may already have cleared the working tree while a
  // reader still sees an older occupied revision.
  if (error != Error::kNone || (cells.empty() && !pending_))
    return error;
  // Splitting a pruned leaf may need nodes. Never evict unrelated hits
  // to make room, or change the working tree without a publication slot.
  if (!entire_box_fits_ && Required(working_, cells, config_.max_nodes))
    return Error::kCapacityExceeded;
  const auto slot = Available();
  if (!slot)
    return std::nullopt;
  for (const auto &cell : cells) {
    auto *leaf = working_.setNodeValue(cell.first, working_.getClampingThresMinLog(), true);
    leaf->setTimestamp(0);
  }
  Compact();
  // Include any pending image, without advancing the image/expiry clock.
  Publish(*slot, PlainCopy(working_), pending_stamp_);
  pending_ = false;
  return Error::kNone;
}

Updater::Updater(Map &map, SensorConfig sensor)
    : map_(map), sensor_(sensor), filter_(std::make_unique<SelfFilter>()) {
  if (sensor.padding_m != 0 || sensor.scale != 1)
    unpadded_ = std::make_unique<SelfFilter>();
}
Updater::~Updater() = default;
Updater::Updater(Updater &&) noexcept = default;
Error Updater::Insert(const Point &origin, std::span<const Point> points,
                      std::span<const Body> bodies, std::int64_t stamp_ns) {
  if (!Finite(origin) || !(sensor_.max_range_m > 0) ||
      !std::isfinite(sensor_.max_range_m) || !sensor_.stride)
    return Error::kInvalidInput;
  auto &filter = *filter_;
  if (!filter.Prepare(bodies, sensor_.padding_m, sensor_.scale))
    return Error::kInvalidInput;
  auto &tree = map_.working_;
  Cloud cells;
  auto result = Trace(map_.config_, sensor_, filter, tree, origin, points,
                      map_.ray_, cells);
  if (result != Error::kNone)
    return result;
  const auto &config = map_.config_;
  if (!bodies.empty() &&
      (config.clear_robot_volume ||
       std::any_of(bodies.begin(), bodies.end(),
                   [](const Body &body) { return !body.robot_body; }))) {
    if (unpadded_ && !unpadded_->Prepare(bodies, 0.0, 1.0))
      return Error::kInvalidInput;
    result = ClearVolumes(config, tree, bodies, unpadded_ ? *unpadded_ : filter,
                          cells);
    if (result != Error::kNone)
      return result;
  }
  const bool due = map_.Due(stamp_ns);
  Removal removal;
  if (!map_.entire_box_fits_ && Required(tree, cells, config.max_nodes)) {
    if (!due || (config.capacity_policy == CapacityPolicy::kRefuse &&
                 !config.expire_after_ns))
      return Error::kCapacityExceeded;
    NodeSet protect;
    const auto needed = Required(tree, cells, config.max_nodes, &protect);
    if (needed > tree.size())
      return Error::kCapacityExceeded;
    removal = SelectRemoval(
        tree, map_.stamps_, protect, stamp_ns, config.expire_after_ns,
        config.capacity_policy == CapacityPolicy::kEvictOldest ? needed : 0);
    if (removal.freed < needed)
      return Error::kCapacityExceeded;
  }
  const auto slot = due ? map_.Available() : std::nullopt;
  if (due && !slot)
    return Error::kCapacityExceeded;
  if (!removal.removed.empty()) {
    RemoveMarked(tree, removal.removed);
    map_.expired_.fetch_add(removal.expired, std::memory_order_relaxed);
    map_.evicted_.fetch_add(removal.evicted, std::memory_order_relaxed);
  }
  const unsigned stamp = map_.Stamp(stamp_ns);
  for (const auto &[key, value] : cells) {
    auto *previous = tree.search(key);
    const auto prior = previous ? previous->getTimestamp() : 0U;
    const float odds = previous ? previous->getLogOdds() : 0;
    if (value == Evidence::kMiss && odds <= tree.getClampingThresMinLog())
      continue;
    // Explicit set also refreshes a saturated hit in a pruned leaf without
    // stamping its seven unobserved siblings.
    auto *leaf = tree.setNodeValue(key,
                                   value == Evidence::kBody
                                       ? tree.getClampingThresMinLog()
                                       : odds + (value == Evidence::kHit
                                                     ? tree.getProbHitLog()
                                                     : tree.getProbMissLog()),
                                   true);
    if (!tree.isNodeOccupied(leaf))
      leaf->setTimestamp(0);
    else if (value == Evidence::kHit &&
             (!prior || stamp_ns >= map_.stamps_[prior]))
      leaf->setTimestamp(stamp);
    else
      leaf->setTimestamp(prior);
  }
  if (!map_.entire_box_fits_ || slot)
    map_.Compact();
  map_.pending_stamp_ = stamp_ns;
  map_.pending_ = true;
  if (slot) {
    if (config.expire_after_ns) {
      auto expired = SelectRemoval(tree, map_.stamps_, {}, stamp_ns,
                                   config.expire_after_ns, 0);
      RemoveMarked(tree, expired.removed);
      map_.expired_.fetch_add(expired.expired, std::memory_order_relaxed);
    }
    map_.Commit(*slot, stamp_ns);
  }
  return Error::kNone;
}
} // namespace manyforge::occupancy_map
