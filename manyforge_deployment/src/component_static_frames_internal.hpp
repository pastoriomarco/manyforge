#pragma once

#include <map>
#include <span>
#include <string>
#include <vector>

#include <manyforge_deployment/cell_composition.hpp>
#include <manyforge_deployment/cell_static_frames.hpp>
#include <manyforge_deployment/component_spec.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

namespace manyforge::deployment::detail {

/// What a component's launched description is compiled from: its facts
/// (`component_description_facts`), the composed cell's symbols and fixed
/// connections, and the source URDF of every model in the cell.
struct ComponentDescriptionInput final {
  const core::ControllableComponentId &component;
  const ComponentDescriptionFacts &facts;
  std::span<const OccurrenceSymbolRewrite> symbols;
  std::span<const CompositionFixedConnection> fixed_connections;
  std::span<const VerifiedRetainedModelSourceUrdf> sources;
};

/// Static frames ManyForge composes but a component's model URDF lacks, as
/// fixed joints whose child is a new massless link. They go into the
/// component's robot_state_publisher description, so its own launch
/// publishes them on /tf_static from activation on (Prepare and Execute play
/// no part). Names are source link names; the launch adds the component's
/// frame prefix, as for every other link of the description.
///
/// - The component's offset frames: its asset's offset frame roles and its
///   Deployment custom TCPs.
/// - For each component mounted on it, or on a mounted child that runs no
///   process (a passive tool such as the D435 bracket, OD-478 Q5): the
///   mount, the child's root link on the parent interface link at the
///   attachment pose.
/// - For a mounted component that runs no process of its own (a passive or
///   no-output pneumatic tool, a camera): the links fixed to its root and its offset frames on
///   those links. They are published under the parent's frame prefix.
[[nodiscard]] std::vector<UrdfJointIr>
component_static_frames(const ComponentDescriptionInput &input);

/// The links fixed (transitively, by fixed joints only) below `root_link` in
/// `urdf`, as renamed copies of those joints (`~fixed/<child link>`), so the
/// copies cannot collide with the joint names of the description they join.
[[nodiscard]] std::vector<UrdfJointIr>
fixed_links_below(const UrdfDocumentIr &urdf, const std::string &root_link);

/// `urdf_bytes` (the component's own model URDF) with the component's static
/// frames appended: the robot_state_publisher description of its launch.
[[nodiscard]] std::string component_description(const std::string &urdf_bytes,
                                                const ComponentDescriptionInput &input);

/// The prefix a root component's frames are published under
/// (`cell_static_frames`): its `published_frame_prefixes` row, which the
/// deployment compiler wrote (published_frame_prefix: a root publishes under
/// its own prefix), the same row the occupancy mask's frames read. Throws
/// core::ProblemError (missing, `published_frame_prefixes[<component>]`)
/// without a row: only a hand-made bundle (one sealed before the field is
/// refused at its runtime unit's qualification).
[[nodiscard]] const std::string &
root_frame_prefix(const ros2_control_execution_runtime_contract::Configuration &configuration,
                  const core::ControllableComponentId &component);

/// One root component of the cell (it has `root_pose_in_cell`), as
/// `cell_static_frames` reads it.
struct RootComponentInput final {
  const core::ControllableComponentId &component;
  const std::string &frame_prefix;
  const core::PlacementPoseDTO &root_pose_in_cell;
  /// Its own launch publishes its frames (robot_state_publisher of its
  /// controller profile's description).
  bool publishes_own_frames;
  /// Its description facts; read only when it does not publish its frames.
  const ComponentDescriptionFacts *facts;
};

/// The cell's static transforms of one root component (`cell_static_frames`):
/// `cell_frame` → `<prefix><root link>` at its root pose; when it publishes
/// no frames of its own, also its links fixed to its root and its
/// `component_static_frames` (offset frames, mounts, a process-less child's
/// fixed links), each a `<prefix><parent>` → `<prefix><child>` transform.
[[nodiscard]] std::vector<CellStaticFrame>
root_component_static_frames(const std::string &cell_frame, const RootComponentInput &root,
                             std::span<const OccurrenceSymbolRewrite> symbols,
                             std::span<const CompositionFixedConnection> fixed_connections,
                             std::span<const VerifiedRetainedModelSourceUrdf> sources);

/// `published_link_frames` over the model map's parts: every `kLink` symbol
/// of an occurrence whose owner has a published prefix row → that prefix and
/// its source name; `cell_frame` → itself.
[[nodiscard]] std::map<std::string, std::string, std::less<>> published_link_frames(
    const std::string &cell_frame, std::span<const CompositionModelOccurrence> occurrences,
    std::span<const OccurrenceSymbolRewrite> symbols,
    std::span<const ros2_control_execution_runtime_contract::Configuration::RootFramePrefix>
        published_frame_prefixes);

} // namespace manyforge::deployment::detail
