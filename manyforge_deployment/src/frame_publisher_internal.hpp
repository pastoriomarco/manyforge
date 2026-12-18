#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

namespace manyforge::deployment::detail {

struct ActivationDeploymentIntent;
struct ActivationComponentProfile;

/// The component whose launch publishes `id`'s frames, under that
/// component's frame prefix (OD-471 F1, OD-475): `id` itself when it runs a
/// process that publishes its frames; else the nearest such ancestor through
/// the component attachments (a mounted camera, passive or pneumatic tool is
/// in its parent's description, `component_static_frames`, through any chain
/// of such children, OD-478 Q5); else the root of its chain (a root that runs
/// no process: the execution host publishes its frames under its own prefix,
/// `cell_static_frames`). The one rule for where a component's frames are
/// published: the compiler (frame collisions, a camera's optical frame) and
/// the component specs (which mounts a launch publishes) all decide through it.
///
/// `parent_of(id)` gives the attachment parent (std::nullopt for a root);
/// `publishes_own_frames(id)` whether `id` runs such a process. Graph
/// validation makes the attachments a forest, so the walk ends.
template <class ParentOf, class PublishesOwnFrames>
[[nodiscard]] std::string frame_publisher(std::string id, const ParentOf &parent_of,
                                          const PublishesOwnFrames &publishes_own_frames) {
  while (!publishes_own_frames(id)) {
    std::optional<std::string> parent = parent_of(id);
    if (!parent) break;
    id = std::move(*parent);
  }
  return id;
}

/// Apply SelectToolLaunch's output decision to an authored or compiled
/// gripper target row.
[[nodiscard]] inline bool gripper_target_publishes_frames(const CanonicalValue &row) {
  const auto *output = row.find_object_member("output_mode");
  const auto *pneumatic = row.find_object_member("pneumatic_io");
  return ros2_control_execution_runtime_contract::gripper_target_has_process(
      output != nullptr && output->as_string() == "none",
      pneumatic != nullptr && !pneumatic->is_null());
}

/// The execution host's publisher decision for one component from the
/// compiled graph. A controller profile alone does not mean a tool launches.
[[nodiscard]] bool component_publishes_own_frames(const CanonicalValue &graph,
                                                 std::string_view component_id);

/// Frame ownership during compilation, before the execution-host rows exist.
/// Uses the same motion and gripper output facts as the compiled graph.
/// `profiles` is parallel to `intent.components`.
[[nodiscard]] std::string published_frame_prefix(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles, const std::string &component_id);

} // namespace manyforge::deployment::detail
