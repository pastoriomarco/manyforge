#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <coal/BV/AABB.h>
#include <coal/collision.h>
#include <coal/collision_data.h>
#include <coal/distance.h>
#include <coal/octree.h>
#include <coal/shape/geometric_shapes.h>

namespace manyforge::collision::detail {

/// Occupied leaves one depth query may gather around one geometry (OD-649).
/// A count, never a time: a slower machine cannot reach it. 4096 leaves cover
/// a fully occupied 0.32 m cube at 2 cm resolution.
inline constexpr std::size_t kOccupancyMapLeafCap = 4096;

enum class OccupancyMapDepthStatus : std::uint8_t {
  kOk,
  /// No occupied leaf lies within the reach: the geometry is farther from the
  /// map than the reach, by an unmeasured amount.
  kNoLeafWithinReach,
  /// More than kOccupancyMapLeafCap occupied leaves lie within the reach.
  kLeafCapReached,
  kNotFinite,
};

struct OccupancyMapDepth {
  OccupancyMapDepthStatus status = OccupancyMapDepthStatus::kNoLeafWithinReach;
  /// Signed: the minimum over the occupied leaves within the reach.
  double distance_m = 0.0;
  /// Unit, model frame, from the geometry toward the map at the minimum
  /// (zero when Coal gives none).
  coal::Vec3s normal_geometry_to_map = coal::Vec3s::Zero();
};

/// The engine context's narrow-phase state for its scene's occupancy-map
/// pairs (OD-649): per own geometry, a persistent Coal collision functor
/// whose map operand is retargeted to the tree each query reads, and a
/// persistent leaf-distance functor; their solvers, requests and results
/// are allocated when a scene with a map is bound, and the leaf storage
/// (kOccupancyMapLeafCap boxes, about 200 KiB) when the first such scene is
/// bound, off the tick; a context without a map allocates none of it.
/// Coal's one-call `collide`/`distance` build a fresh solver, whose EPA
/// storage is allocated on every call; these keep theirs. Allocation-free
/// in the steady state: binding a scene (a scene change) allocates; queries
/// then do not, for primitives and triangle meshes. A convex hull of more
/// than 32 vertices does allocate in Coal (the experimental hull mode).
///
/// Depth is Coal's ordinary geometry-against-box signed distance, the same
/// as for every other object, per leaf; the deepest leaf wins. A triangle
/// mesh's depth is NOT independent of its triangle order: Coal's
/// mesh-against-box traversal may stop at a face that is not the deepest
/// within one voxel, so one voxel crossing two faces at unequal depths can
/// report the shallower face and its normal, and which one depends on the
/// mesh's bounding-volume tree, so on the order of its triangles. The same
/// geometry can thus fall on either side of a depth limit. No deepest-face
/// guarantee is made for meshes
/// (`OccupancyMapQuery.WithinOneVoxelAMeshMayReportTheShallowerFace`
/// characterizes the pinned Coal 3.0.3). Primitives give the box's exact
/// depth.
///
/// Surface semantics, as MoveIt/FCL octree-vs-mesh: a triangle mesh is its
/// surface. An occupied voxel strictly inside a closed link or carried
/// mesh, touching none of its triangles, is not reported: neither by the
/// collision test (box against triangle) nor by the depth query (box against
/// the mesh's triangles, positive). Primitives and convex hulls are solid.
/// An obstacle reaches a link's interior only by crossing its surface, which
/// the sampled and swept checks see, and the map core clears the robot's
/// volume when it inserts a cloud (core r3 clear_robot_volume).
///
/// One context, one thread: not thread-safe, like the engine context.
class OccupancyMapQueries final {
 public:
  OccupancyMapQueries();
  ~OccupancyMapQueries();
  OccupancyMapQueries(const OccupancyMapQueries&) = delete;
  OccupancyMapQueries& operator=(const OccupancyMapQueries&) = delete;

  /// Binds one pair per entry of `shapes` (each with its local AABB
  /// computed); none when the scene has no map. Allocates; called where the
  /// scene is bound. Throws when Coal supports no octree or box query for a
  /// shape.
  void bind(std::span<const std::shared_ptr<const coal::CollisionGeometry>> shapes);
  void clear() noexcept;
  [[nodiscard]] std::size_t size() const noexcept;

  /// The pair's clearance margin (Coal security margin).
  void set_security_margin(std::size_t index, double margin_m) noexcept;
  [[nodiscard]] double security_margin(std::size_t index) const noexcept;

  /// Clears every pair's result (a query without a map: nothing collides).
  void clear_results() noexcept;
  /// Coal's octree test of pair `index` against `map`, one contact at most,
  /// no penetration solve. Its result stays until the next collide or clear.
  bool collide(std::size_t index, const coal::Transform3s& shape_pose,
               const coal::OcTree& map, const coal::Transform3s& map_pose);
  [[nodiscard]] bool in_collision(std::size_t index) const noexcept;

  /// The signed distance of pair `index` to the occupied leaves of
  /// `map` within `reach_m` of its geometry's bound: every occupied leaf box
  /// whose actual extent (pruned nodes at their own size) meets the
  /// geometry's map-frame AABB grown by `reach_m` is gathered; then Coal's
  /// signed distance of the geometry to each leaf box (the engine's own
  /// geometry-against-box depth) is reduced to the minimum. An overlapping
  /// leaf is never skipped for an earlier negative minimum; a leaf is
  /// skipped only when a positive minimum is already below its AABB
  /// distance. A mesh's depth within one voxel is Coal's (see the class). Inner nodes are entered while occupied: the map core keeps
  /// each inner node at its children's maximum (core r3 invariant).
  OccupancyMapDepth depth(std::size_t index, const coal::Transform3s& shape_pose,
                          const coal::OcTree& map, const coal::Transform3s& map_pose,
                          double reach_m);

 private:
  class Collide;
  class LeafDistance;
  struct Pair;
  struct Node {
    const coal::OcTree::OcTreeNode* node = nullptr;
    coal::AABB bound;
  };

  std::vector<Pair> pairs_;
  std::unique_ptr<coal::Box> leaf_;
  std::unique_ptr<LeafDistance> leaf_distance_;
  coal::DistanceRequest distance_request_;
  coal::DistanceResult distance_result_;
  std::vector<coal::AABB> leaves_;
  /// Depth-first: at most seven siblings wait per level of a 16-level tree.
  std::array<Node, 8U * 17U> stack_;
};

}  // namespace manyforge::collision::detail
