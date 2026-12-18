#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_core/types/part_grasp_model.hpp>
#include <manyforge_core/types/strong_id.hpp>

namespace manyforge::deployment {

class RetainedBundle;
struct ApplyComponentDeltaDTO;

/// The id prefix of a perception component's type: the deployment compiler
/// derives it as `manyforge.<tag>.<shape digest>` with tag `perception`
/// (OD-460; spec 430 §3.2).
inline constexpr std::string_view kPerceptionComponentTypePrefix =
    "manyforge.perception.";

/// The one command target every perception component declares, given by the
/// kind (OD-465 (1); spec 100 §6.8). The perception nodes name their
/// component through it (`target_reference`).
inline constexpr std::string_view kPerceptionCommandTargetId = "perception";

/// The one capability of that target: the component's part list, served by
/// the host's perception element. The perception nodes require it, so the
/// ordinary capability join refuses a node whose target is not a perception
/// component's.
inline constexpr std::string_view kPerceptionCapabilityId = "perception.part_list";

/// The provider of `kPerceptionCapabilityId` (no endpoint: the host's
/// perception element serves it).
inline constexpr std::string_view kPerceptionProviderManifestId =
    "manyforge.provider.perception";

/// What the scene owner needs of one perception component: its observed
/// set's bound and the workpiece shape of every observed object.
struct PerceptionSceneConfiguration final {
  core::ControllableComponentId controllable_component_id;
  /// `max_instances` (1 to 128, spec 430 §3.2).
  std::uint32_t max_instances{};
  /// `workpiece_model.meshes[i].mesh_resource_uri` by mesh index (OD-469
  /// P2-5), verbatim: the same text as its `resource_uri` row of the prepared
  /// activation's `scene_meshes`.
  std::vector<std::string> workpiece_mesh_resource_uris;

  friend bool operator==(const PerceptionSceneConfiguration &,
                         const PerceptionSceneConfiguration &) = default;
};

/// Every perception component of `bundle`, sorted by component id, read from
/// its compiled `sensors` row (the normalized configuration is the row's
/// `settings`). Empty when the bundle has none.
[[nodiscard]] std::vector<PerceptionSceneConfiguration>
PerceptionSceneConfigurations(const RetainedBundle &bundle);

/// Retained perception components whose observed sets must be removed by an
/// Apply, sorted by id. Uses the Manager's already-qualified replacement
/// decisions (OD-478 Q7). A changed camera calibration placement also
/// invalidates an observation (OD-610 (7)).
[[nodiscard]] std::vector<core::ControllableComponentId>
perception_observed_set_invalidations(const RetainedBundle &predecessor,
                                      const RetainedBundle &candidate,
                                      const ApplyComponentDeltaDTO &delta);

/// The grasp model of every workpiece mesh of `bundle` that has a
/// `grasp_set`, sorted by component id then mesh index: its grasps (TCP pose
/// in the part frame, approach direction) and its symmetry (discrete
/// rotations, continuous axes as unit vectors), for pick planning (OD-469
/// P2-5, P2-6; spec 430 §3.2). Empty when none has one.
[[nodiscard]] std::vector<core::PerceptionGraspModelDTO>
PerceptionGraspModels(const RetainedBundle &bundle);

} // namespace manyforge::deployment
