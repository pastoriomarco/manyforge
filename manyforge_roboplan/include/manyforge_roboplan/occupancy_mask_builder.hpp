#pragma once

#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/retained_collision_world_projector.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace coal {
class CollisionGeometry;
}

namespace manyforge::roboplan_backend {

/// Compiled frame name -> the TF frame name its publisher publishes (the
/// publishing component's frame prefix + the source link name). The compiled
/// cell frame needs no row: the host publishes it under its compiled name
/// (cell_static_frames).
using PublishedFrames = std::map<std::string, std::string, std::less<>>;

/// The occupancy map's mask (OD-649) of each published collision world of
/// one projection: every robot and tool geometry, every carried attachment
/// and, while the map masks them, the known scene objects, each in its real
/// collision geometry, UNPADDED (the map's updater applies its padding and
/// scale itself) and in the TF frame the map looks it up in.
///
/// One mask body per world geometry: id `<body_id>/geometry/<index>`, the
/// index of the geometry in its body's list (a link with two collision
/// shapes has two ids). Each body is in its world body's frame
/// (`CollisionWorldBody::frame_id`, a compiled frame) at the body's pose
/// composed with the geometry's local pose: a robot geometry in its link's
/// frame with its local placement, a carried attachment in its parent link's
/// frame (it moves with the gripper), a detached scene object in the cell
/// frame. The occupancy map's own body is never in it.
///
/// Coverage: `required_ids` come from the world's body list alone (every
/// geometry of every component-model body and carried scene resource, and
/// of every detached scene resource and runtime object while scene objects
/// are masked); a geometry whose shape cannot be given (an unprepared scene
/// mesh, a compound) has no body, so the map refuses the mask as incomplete
/// and integrates nothing (fail closed).
///
/// Not thread-safe: one caller at a time (the cell's designated world
/// builder, never the collision path).
class OccupancyMaskBuilder final {
 public:
  /// Once per projection (per Load), never on the collision path: converts
  /// every robot and tool geometry of the projector's shared model once (a
  /// box, sphere or cylinder as a primitive, a capsule as its enclosing
  /// cylinder, a triangle mesh or convex as one shared OccupancyMaskMesh per
  /// geometry). Throws core::ProblemError when a compiled frame of a
  /// component body has no published name (`occupancy_mask.frames[<name>]`,
  /// missing) or a robot geometry cannot be converted
  /// (`occupancy_mask.geometry[<id>]`, unsupported).
  OccupancyMaskBuilder(const RetainedCollisionWorldProjector &projector, PublishedFrames frames,
                       bool mask_scene_objects);
  ~OccupancyMaskBuilder();
  OccupancyMaskBuilder(const OccupancyMaskBuilder &) = delete;
  OccupancyMaskBuilder &operator=(const OccupancyMaskBuilder &) = delete;

  /// The whole mask of one published world (one per new world):
  /// `world_revision` is the world's collision revision id. Allocates only
  /// the returned mask (and, once per distinct scene mesh, its conversion,
  /// then reused).
  [[nodiscard]] std::shared_ptr<const OccupancyMask> Build(const core::CollisionWorldSnapshot &world,
                                                           std::int64_t valid_from_ns);

 private:
  /// A converted robot geometry, by mask id.
  struct RobotGeometry final {
    std::string frame;
    OccupancyMaskShape shape;
  };

  [[nodiscard]] const std::string *Published(const std::string &compiled) const noexcept;
  [[nodiscard]] bool SceneShape(const core::CollisionGeometryDescriptor &geometry,
                                OccupancyMaskShape &shape);

  collision::ManyForgeCollisionEngine::SharedModelPtr shared_model_;
  std::string cell_frame_;
  PublishedFrames frames_;
  bool mask_scene_objects_{};
  std::map<std::string, RobotGeometry, std::less<>> robot_;
  /// Scene meshes converted so far, by the prepared coal geometry (kept
  /// alive here so its address stays its identity).
  std::map<const coal::CollisionGeometry *,
           std::pair<std::shared_ptr<const coal::CollisionGeometry>,
                     std::shared_ptr<const OccupancyMaskMesh>>>
      scene_meshes_;
};

}  // namespace manyforge::roboplan_backend
