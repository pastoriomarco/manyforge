#pragma once

// A part's grasp set and true symmetries, as pick planning uses them (spec 430
// §3.2 `workpiece_model.grasp_set` and `.symmetry`, OD-469 P2-6). Read once at
// configuration from each workpiece mesh of a perception component; a pick
// of an object in that component's observed set uses its mesh's row.

#include <manyforge_core/types/geometry.hpp>
#include <manyforge_core/types/strong_id.hpp>

#include <array>
#include <cstdint>
#include <vector>

namespace manyforge::core {

/// One grasp: the TCP pose in the part frame and the direction the TCP
/// travels onto the part, in that TCP frame. The tool kind and finger width
/// stay in the Deployment: the candidate geometry is the same for every
/// gripper kind (OD-469 P2-7).
struct PickGraspDTO final {
  Pose3DTO tcp_pose_in_part;
  std::array<double, 3U> approach_direction{0.0, 0.0, 1.0};

  friend bool operator==(const PickGraspDTO &, const PickGraspDTO &) = default;
};

/// Each grasp is expanded over every discrete rotation (the identity listed
/// explicitly) and, per continuous axis, over rolls `rotation_step_deg` apart.
struct PartGraspModelDTO final {
  std::vector<PickGraspDTO> grasps;
  std::vector<QuaternionDTO> discrete_rotations;
  std::vector<std::array<double, 3U>> continuous_axes;

  friend bool operator==(const PartGraspModelDTO &, const PartGraspModelDTO &) = default;
};

/// The grasp model of one workpiece mesh (index into the perception
/// component's `workpiece_model.meshes`, OD-469 P2-5) that has a grasp set.
struct PerceptionGraspModelDTO final {
  ControllableComponentId perception_component_id;
  std::uint32_t mesh_index{0U};
  PartGraspModelDTO model;

  friend bool operator==(const PerceptionGraspModelDTO &,
                         const PerceptionGraspModelDTO &) = default;
};

} // namespace manyforge::core
