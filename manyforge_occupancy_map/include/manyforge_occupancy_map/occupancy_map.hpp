#pragma once

#include <manyforge_core/types/geometry.hpp>
#include <manyforge_occupancy_map/snapshot_pin.hpp>
#include <octomap/OcTree.h>
#include <octomap/OcTreeStamped.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace coal {
class OcTree;
}

namespace manyforge::occupancy_map {

using Point = core::Vector3DTO;
struct Box {
  Point size_m;
};
struct Sphere {
  double radius_m;
};
struct Cylinder {
  double radius_m, height_m;
};
// Scene meshes mask their triangle surfaces plus padding and closed interiors,
// never the enclosing convex hull. Robot and attached meshes retain hulls.
struct Mesh {
  std::span<const Point> vertices;
  std::span<const std::array<std::uint32_t, 3>> triangles;
  // Optional shared owner of immutable geometry. The same identity denotes
  // the same spans and content across poses.
  std::shared_ptr<const void> identity{};
};
using Shape = std::variant<Box, Sphere, Cylinder, Mesh>;
struct Body {
  Shape shape;
  core::Pose3DTO pose;
  bool robot_body = true; // Robot, tool or attachment. False for Scene objects.
};

// A map revision. Owning when made by MakeSnapshot or Deserialize. Through
// a Map's pin (SnapshotPin) `tree` and `collision` are non-owning aliases
// (no control block): valid while the pin (or a TreePin/CollisionPin of the
// same revision) is held; copying them is free and extends nothing. Never
// keep a copy past the pin. The same holds for what Coal exposes: the Coal
// octree's getTree() returns its own owning pointer to the slot's tree, and
// a copied Coal wrapper owns it too; neither may be kept across the pin's
// release (it would keep the revision alive outside the slot budget and
// free it on the holder's thread).
struct Snapshot {
  std::shared_ptr<const octomap::OcTree> tree;
  std::string frame;
  std::uint64_t revision;
  std::int64_t stamp_ns;
  std::shared_ptr<const coal::OcTree> collision; // Null iff no occupied leaf.
};
enum class Error {
  kNone,
  kInvalidConfiguration,
  kInvalidInput,
  kCapacityExceeded,
  kInvalidSnapshot
};
using Bytes = std::vector<std::uint8_t>;
// Source must have refreshed inner occupancy (root = maximum leaf odds).
Snapshot MakeSnapshot(std::shared_ptr<const octomap::OcTree> tree,
                      std::string frame, std::uint64_t revision,
                      std::int64_t stamp_ns);
std::variant<Bytes, Error> Serialize(const Snapshot &);
// The most bytes Serialize returns for a revision in a frame of
// `frame_bytes` bytes with at most `nodes` nodes: the 33-byte header, the
// frame, and OctoMap's binary data (two bytes per node at most: one child
// bitmask per inner node, the root's included; leaves write nothing).
[[nodiscard]] std::size_t SerializedBound(std::size_t frame_bytes,
                                          std::size_t nodes) noexcept;
std::variant<Snapshot, Error> Deserialize(std::span<const std::uint8_t> bytes,
                                          std::size_t max_nodes);

enum class CapacityPolicy { kEvictOldest, kRefuse };
struct Config {
  std::string frame;
  double resolution_m;
  Point min_m, max_m;    // Half-open cell bounds.
  std::size_t max_nodes; // Includes internal nodes.
  std::size_t
      max_snapshots; // Current, draft and any retained revisions. At least two.
  // Set from deployment. First frame after Create or Clear is immediate.
  std::int64_t publish_period_ns = 1;
  std::int64_t expire_after_ns =
      0; // Zero keeps unseen occupied leaves indefinitely.
  CapacityPolicy capacity_policy = CapacityPolicy::kEvictOldest;
  double prob_hit = 0.7, prob_miss = 0.4;
  double clamp_min = 0.1192, clamp_max = 0.971, occupancy_threshold = 0.5;
  bool clear_robot_volume = true;
  // Called when the last pin of a revision is dropped, on the dropping
  // thread (a reader's, possibly real-time): must not block, lock or
  // allocate. Not called once the Map is gone. May be empty.
  std::function<void()> on_release{};
};
// The most revisions a Map keeps (`max_snapshots`): a slot index takes
// 16 bits, one value is the permanent empty revision's.
inline constexpr std::size_t kMaxSnapshots = 0xFFFE;

// What a Config bounds, for the map's consumers. `nodes`: the most nodes a
// revision holds, `max_nodes` or the whole box's node count when that is
// smaller. `voxels`: the resolution-sized voxels of the box, the product
// over the axes of its inclusive key widths (a box straddling a voxel
// boundary counts both voxels, even when it is narrower than one).
// `serialized_bytes`: SerializedBound of the frame and `nodes`.
struct Capacity {
  std::size_t nodes;
  std::size_t voxels;
  std::size_t serialized_bytes;
};
// Absent when Create would refuse the Config's frame, resolution or bounds.
[[nodiscard]] std::optional<Capacity> CapacityOf(const Config &config);

struct SensorConfig {
  double max_range_m;
  double padding_m = 0;
  double scale = 1;
  // Every Nth input point, starting at index zero.
  std::size_t stride = 1;
};

using SnapshotPin = Pinned<Snapshot>;
using TreePin = Pinned<octomap::OcTree>;
using CollisionPin = Pinned<coal::OcTree>; // Empty when no leaf is occupied.
// A pin of the snapshot's tree (or collision geometry) alone.
TreePin PinTree(const SnapshotPin &snapshot) noexcept;
CollisionPin PinCollision(const SnapshotPin &snapshot) noexcept;

// One non-RT owner sequences all Insert and Clear calls. Readers hold the
// returned pin while using the snapshot. The Map outlives its updaters and
// every call of Read and Empty; pins may outlive it.
//
// Slots: `max_snapshots` revisions, each with one atomic pin count (the
// snapshot, its tree and its collision geometry count in the slot itself),
// plus one permanent empty revision (Empty). The owner reuses a slot only
// after it claimed it at a pin count of zero; a reader that raced a reuse
// sees the claim or a new generation and reads again.
class Map final {
public:
  static std::variant<std::unique_ptr<Map>, Error> Create(Config config);
  ~Map();
  Map(const Map &) = delete;
  Map &operator=(const Map &) = delete;
  // The current revision. Lock-free: one atomic load, one increment and one
  // generation check; it reads again only when the owner reused that slot
  // for a newer revision in between (a whole publication inside the read).
  SnapshotPin Read() const noexcept;
  // The permanent empty revision 0 of this map (frame, no voxel).
  SnapshotPin Empty() const noexcept;
  // Owner thread only (the thread that calls Insert, Clear and
  // PublishDue): the current revision and whether it has an occupied leaf,
  // read without a pin. No pin is dropped, so the owner never triggers
  // on_release (its own wake) by looking at its map.
  std::uint64_t CurrentRevision() const noexcept;
  bool CurrentOccupied() const noexcept;
  // Reads that found their slot reused and read again.
  std::uint64_t ReadRetries() const noexcept {
    return read_retries_.load(std::memory_order_relaxed);
  }
  // Owner flushes pending input in the same time domain as image stamps.
  Error PublishDue(std::int64_t now_ns);
  std::uint64_t ExpiredNodes() const noexcept {
    return expired_.load(std::memory_order_relaxed);
  }
  std::uint64_t EvictedNodes() const noexcept {
    return evicted_.load(std::memory_order_relaxed);
  }
  Error Clear(std::int64_t stamp_ns);
  // Owner only. Publish changed touching cells immediately, retaining
  // the image timestamp. No value means every spare snapshot is pinned.
  std::optional<Error> ClearScene(std::span<const Body> bodies);

private:
  friend class Updater;
  explicit Map(Config config);
  // Claims a reusable slot (pin count zero, not current, not the empty
  // one); none while every slot is pinned or current.
  std::optional<std::uint32_t> Available();
  void Publish(std::uint32_t slot, std::shared_ptr<const octomap::OcTree> tree,
               std::int64_t stamp_ns);
  Config config_;
  octomap::OcTreeStamped working_;
  bool entire_box_fits_ = false;
  void Compact();
  std::vector<std::int64_t> stamps_{0};
  unsigned Stamp(std::int64_t stamp_ns);
  std::atomic<std::uint64_t> expired_{0}, evicted_{0};
  octomap::KeyRay ray_;
  std::int64_t pending_stamp_ = 0, last_publication_ = 0;
  bool pending_ = false, published_cloud_ = false;
  bool Due(std::int64_t now_ns) const;
  void Commit(std::uint32_t slot, std::int64_t now_ns);
  detail::PinBlock *block_ = nullptr;
  std::uint32_t current_slot_ = 0;
  std::uint64_t generation_ = 0, next_revision_ = 0;
  // The current revision: generation << 16 | slot.
  std::atomic<std::uint64_t> current_{0};
  mutable std::atomic<std::uint64_t> read_retries_{0};
};

class SelfFilter;
class Updater final {
public:
  Updater(Map &map, SensorConfig sensor);
  ~Updater();
  Updater(Updater &&) noexcept;
  Error Insert(const Point &origin, std::span<const Point> points,
               std::span<const Body> bodies, std::int64_t stamp_ns);

private:
  Map &map_;
  SensorConfig sensor_;
  std::unique_ptr<SelfFilter> filter_, unpadded_;
};

} // namespace manyforge::occupancy_map
