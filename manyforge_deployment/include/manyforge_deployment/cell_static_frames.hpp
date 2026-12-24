#pragma once

#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <manyforge_core/types/placement_pose.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

namespace manyforge::deployment {

/// One static transform of the cell's TF (OD-471 F1): `child_frame` at
/// `pose_in_parent` in `parent_frame`, both published TF frame names.
struct CellStaticFrame final {
  std::string parent_frame;
  std::string child_frame;
  core::PlacementPoseDTO pose_in_parent;

  friend bool operator==(const CellStaticFrame &, const CellStaticFrame &) = default;
};

/// The compiled name of cell `cell_id`'s frame: the root of the composed
/// planning model and the cell frame of the cell's TF (spec 100 §6.8).
[[nodiscard]] std::string compiled_cell_frame_name(const core::CellId &cell_id);

/// The model source URDFs of the cell's models (the planning model's
/// `model_source_urdfs()`), read only when a root component runs no process
/// that publishes its frames.
using CellModelSourceUrdfs = std::function<std::span<const VerifiedRetainedModelSourceUrdf>()>;

/// The static transforms the execution host publishes on `/tf_static`
/// (OD-471 F1), in the cell graph's component order:
///
/// - for every root component (it has `root_pose_in_cell`): the cell frame →
///   `<prefix><root link>` at `root_pose_in_cell`;
/// - for a root component without a process of its own that publishes its
///   frames (no controller profile on `execution_host`: a fixed camera, a
///   root passive tool): its model's links fixed to its root, its offset
///   frames and the mounts on it (with a process-less child's fixed links),
///   all under its own prefix, as a mounted process-less child's are
///   published by its parent's description.
///
/// The prefix is the component's `published_frame_prefixes` row, the one
/// source of the TF prefixes the compiler resolved (published_link_frames
/// reads the same rows). A root pose is cell context: it is in no component
/// spec, so a change only changes this set. Throws core::ProblemError
/// (missing; a std::invalid_argument) when the model map lacks a root's
/// anchor, a source URDF is absent or a root has no published prefix row (a
/// bundle compiled before the field: fail closed).
[[nodiscard]] std::vector<CellStaticFrame>
cell_static_frames(const RetainedBundle &bundle, const core::RuntimeUnitId &execution_host,
                   const VerifiedRetainedModelMap &model_map,
                   const CellModelSourceUrdfs &sources);

/// Compiled link name -> the TF frame its publisher publishes it under
/// (OD-649), for every link of every component-owned model occurrence: the
/// component's `published_frame_prefixes` row (its own prefix, or the
/// publishing parent's for a mounted child without a process of its own,
/// resolved by the deployment compiler) and the source link name. The
/// compiled cell frame maps to itself. A pure join of compiled tables: an
/// owner without a row (a bundle compiled before the field) has no entries,
/// so the occupancy mask refuses its links (fail closed).
[[nodiscard]] std::map<std::string, std::string, std::less<>> published_link_frames(
    const VerifiedRetainedModelMap &model_map,
    std::span<const ros2_control_execution_runtime_contract::Configuration::RootFramePrefix>
        published_frame_prefixes);

} // namespace manyforge::deployment
