#pragma once

#include <manyforge_core/types/geometry.hpp>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::occupancy_monitor {

/// Transforms at an exact stamp, never waiting: the transform `target <-
/// source` at `stamp_ns` (stamp > 0) as the pose of `source` in `target`,
/// or none when the buffer can't give it now (not yet received, older than
/// it keeps, or no path). Never the latest pose instead. One object per
/// camera binding: every lookup of one image goes to the same buffer.
class IStampedTransforms {
 public:
  virtual ~IStampedTransforms() = default;
  [[nodiscard]] virtual std::optional<core::Pose3DTO> Lookup(const std::string &target,
                                                             const std::string &source,
                                                             std::int64_t stamp_ns) const = 0;
  /// True when `target <- source` is connected but the newest transform of
  /// the chain is older than `stamp_ns`: the transforms of that moment are
  /// still to come (an image delivered before the joint states of its
  /// moment). False when it is resolvable, unconnected or too old.
  [[nodiscard]] virtual bool Awaiting(const std::string &target, const std::string &source,
                                      std::int64_t stamp_ns) const = 0;
};

/// Checks a mask against its bounds, its geometry and its coverage
/// contract (OccupancyMask): sizes first, each distinct mesh scanned once.
[[nodiscard]] roboplan_backend::OccupancyMaskRefusal CheckMask(
    const roboplan_backend::OccupancyMask &mask);

/// The refusal's stable name (logs and the `last_mask_refusal` detail).
[[nodiscard]] std::string_view MaskRefusalName(roboplan_backend::OccupancyMaskRefusal refusal);

/// The owner's reusable lookup cache: one pose per distinct frame per image.
using FramePoses = std::vector<std::pair<const std::string *, core::Pose3DTO>>;

/// Only world-fixed objects already expressed in the map frame. All other
/// bodies need the image's stamped transforms and wait for integration.
void FixedSceneBodies(const roboplan_backend::OccupancyMask &mask, const std::string &map_frame,
                      std::vector<occupancy_map::Body> &out);

/// Poses every mask body in the map frame at `stamp_ns` into `out` (cleared
/// first), in its own geometry: boxes, spheres, cylinders and meshes (the
/// mesh borrows the mask's vertices and triangles, and carries their owner
/// as its preparation identity). Scene objects are skipped unless
/// `scene_objects`. Included Scene bodies clear occupied cells touching their
/// unpadded shape independently of robot volume clearing. Each distinct
/// frame is looked up once (`poses`, reused).
/// False, with `out` cleared, when a frame has no transform at the stamp:
/// the caller drops the image rather than insert unmasked robot points.
bool AssembleMaskBodies(const roboplan_backend::OccupancyMask &mask, bool scene_objects,
                        const IStampedTransforms &transforms, const std::string &map_frame,
                        std::int64_t stamp_ns, FramePoses &poses,
                        std::vector<occupancy_map::Body> &out,
                        std::string *missing_frame = nullptr);

}  // namespace manyforge::occupancy_monitor
