#pragma once

#include <functional>
#include <span>
#include <string>
#include <vector>

#include <manyforge_core/types/placement_pose.hpp>
#include <manyforge_core/types/strong_id.hpp>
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
/// The prefix is the component's controller profile `frame_prefix`, else its
/// sensor row's `frame_prefix` (a camera), else its `root_frame_prefixes` row's
/// (a root lane-free tool, OD-479 V2), else none. A root pose is cell
/// context: it is in no component spec, so a change only changes this set.
/// Throws std::invalid_argument when the model map lacks a root's anchor or
/// a source URDF is absent.
[[nodiscard]] std::vector<CellStaticFrame>
cell_static_frames(const RetainedBundle &bundle, const core::RuntimeUnitId &execution_host,
                   const VerifiedRetainedModelMap &model_map,
                   const CellModelSourceUrdfs &sources);

} // namespace manyforge::deployment
