#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_deployment/canonical_value.hpp>

#include "activation_deployment_intent_internal.hpp"
#include "activation_generated_tool_internal.hpp"

namespace manyforge::deployment::detail {

enum class ActivationRuntimeKind {
  kRos2Control = 1,
  kIoProvider = 2,
  kPoseSource = 3,
  kAiModel = 4,
  /// A robot controller's owner component (no targets, no model).
  kRobotController = 5,
  /// A sensor component (`kind: sensor` model, e.g. a point-cloud source):
  /// no targets, no model asset; its runtime row is `sensors`.
  kSensor = 6,
  /// The AI assistant (`kind: assistant` model): like a sensor, a lane-free
  /// adapter component with its runtime row in `sensors`.
  kAssistant = 7,
  /// A simulator (`kind: simulator` model, e.g. Isaac Sim, OD-427): an
  /// owner-less adapter component that names the lane it simulates; its
  /// runtime row is in `sensors`, with its model's lane row as adapter row.
  kSimulator = 8,
  /// A model-free data exchange adapter with effective lane settings in sensors.
  kDataExchange = 9,
  /// A perception component (`kind: perception` model, OD-460): like a
  /// simulator, an owner-less adapter component with lanes and its runtime
  /// row in `sensors`; its settings are its normalized perception
  /// configuration and it has one command target, `perception` (OD-465 (1)).
  kPerception = 10
};

/// I/O devices, pose sources, AI models, robot controller owners, sensors, the
/// assistant, simulators and perception components select no model and no
/// physical type.
[[nodiscard]] constexpr bool
is_model_free_runtime_kind(ActivationRuntimeKind kind) noexcept {
  return kind == ActivationRuntimeKind::kIoProvider ||
         kind == ActivationRuntimeKind::kPoseSource ||
         kind == ActivationRuntimeKind::kAiModel ||
         kind == ActivationRuntimeKind::kRobotController ||
         kind == ActivationRuntimeKind::kSensor ||
         kind == ActivationRuntimeKind::kAssistant ||
         kind == ActivationRuntimeKind::kSimulator ||
         kind == ActivationRuntimeKind::kDataExchange ||
         kind == ActivationRuntimeKind::kPerception;
}

/// Exact repository-owned semantics selected by one authored component.
///
/// The authored intent owns instance configuration.  This value supplies only
/// the stable profile/family facts needed to compile that configuration; it is
/// not a saved Deployment, catalog selector, or compatibility fallback.
struct ActivationComponentProfile final {
  std::string component_id;
  std::string component_profile_id;
  // Model identity fields are empty and model_family is null for model-free
  // kinds (kIoProvider, kPoseSource, kAiModel, kRobotController, kSensor, kAssistant,
  // kSimulator, kPerception); they never select a model or physical
  // component type.
  std::string model_family_id;
  std::string model_asset_id;
  std::string accepted_package_uri_prefix;
  ActivationRuntimeKind runtime_kind;
  CanonicalValue model_family;
  /// The component model's descriptor (`component.yaml`: kind, roles,
  /// gripper, lanes, defaults); null for model-free kinds.
  CanonicalValue model_descriptor;
  /// The authored lane (a key of the model's `lanes`); none for model-free
  /// kinds and for a lane-free (pneumatic or passive) tool.
  std::optional<std::string> lane;
  /// The model's `lanes.<lane>` row, verbatim.
  /// A robot controller owner's is its robot controller model's row (absent on a lane it has
  /// none for: the host's passive owner).
  std::optional<CanonicalValue> lane_row;
  /// A member's owner and role (absent otherwise), and the
  /// owner's site address reference, which the arm member's controller
  /// profile takes on the real lane.
  std::optional<std::string> owner_component_id{};
  std::optional<std::string> member_role{};
  std::optional<CanonicalValue> owner_device_address_ref{};
  /// A robot controller owner whose arm member is deactivated on a
  /// lane where the robot controller has a process (its model has a lane row): the
  /// arm model's `lanes.<lane>` row and family, the arm's description (URDF)
  /// and its joints (`arm_joints`), which the owner's process runs with the
  /// hardware left inactive.
  struct DeactivatedArm final {
    CanonicalValue lane_row;
    std::string model_family_id;
    std::string description;
    std::vector<std::string> joint_names;
  };
  std::optional<DeactivatedArm> deactivated_arm{};
  /// A Tool generated from its parameters (`manyforge.tool`, OD-357): what
  /// it declares (every jaw pair is a gripper target) and the id of the
  /// component type derived from it. `model_family.semantics` is then the
  /// generated tool's own (`generated_tool_semantics`), not the family's.
  std::optional<GeneratedToolComponent> generated_tool{};
  std::optional<std::string> derived_component_type_id{};
  /// A camera (`kind: camera` model, spec 100 §6.9): its authored lane and
  /// that lane's model row, which select its adapter only. It runs no
  /// ros2_control lane, so `lane` and `lane_row` stay empty and it compiles
  /// as a lane-free tool plus its `sensors` row.
  struct CameraLane final {
    std::string lane;
    CanonicalValue lane_row;
  };
  std::optional<CameraLane> camera_lane{};
};

/// Resolve every authored component: `component_profile_id` names a
/// component model (the descriptor `id` of a `model_families` row's
/// `component_descriptor`, or of a `component_models` descriptor: a robot controller,
/// a model-form I/O device or a sensor) or one of the model-free profiles
/// (`io_device_v0`, `pose_source_v0`, `ai_model_v0`).
///
/// A sensor (`kind: sensor`, `runtime_kind: sensor`) is owner-less and names
/// its lane; it has no lane row (its model's one `adapter_row` serves every
/// lane).
///
/// A camera (`kind: camera`, `runtime_kind: ros2_control`, spec 100 §6.9) is
/// an owner-less model-bearing component that names its lane, a key of its
/// model's `lanes` (`component_lane_required`, `component_lane_unknown`); that
/// row is its `camera_lane`, never its `lane_row`.
///
/// A simulator (`kind: simulator`, `runtime_kind: simulator`, OD-427) is
/// owner-less and names its lane, a key of its model's `lanes`
/// (`component_lane_unknown`); that row is its `lane_row`. A Deployment has
/// at most one.
///
/// Robot controllers: an owner selects a `kind: robot_controller` model and
/// names the lane its members run on; each member's role is a slot of that
/// model, at most once per owner; every slot has a member, active or
/// deactivated (members are never removed; any may be deactivated). A
/// robot controller's member model is never placed without an owner. Typed failures: `deployment_member_role_unknown`,
/// `deployment_member_role_repeated`, `deployment_member_missing`,
/// `deployment_robot_controller_part_without_robot_controller`. The authored lane must be a key of the
/// model's `lanes`; only a pneumatic tool or a passive tool (no `gripper`
/// section, `lanes: {}`) may name none (lane-free).
///
/// Results preserve the canonical component order in `intent`.  Unknown
/// models, duplicate repository identities and missing families fail before
/// model preparation or runtime-graph construction; a missing, unknown or
/// unexpected lane fails typed (`component_lane_required`,
/// `component_lane_unknown`, `component_lane_unexpected`).
[[nodiscard]] std::vector<ActivationComponentProfile>
resolve_activation_component_profiles(
    const std::filesystem::path &capability_root,
    const ActivationDeploymentIntent &intent);

/// Rewrite each I/O member (a model-form `io_device` member)
/// into an ordinary I/O device row: `runtime_kind: io_provider` with one
/// `io_provider_devices` row (carrying `owner_component_id` and
/// `member_role`) and one `io_signals` row per model signal on target `io`.
/// Real lane: provider `component_adapter` with the model's `{bank}`; Mock
/// and Isaac: inputs `mock`, outputs `mock_output`.
void expand_activation_robot_controller_members(
    ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles);

/// Rewrite each generated tool's wiring rows (OD-357: per jaw pair its
/// `pneumatic_io` only) into its complete `gripper_target_configurations`
/// rows, the rest from its parameters (`generated_tool_gripper_rows`, with
/// its typed refusals).
void expand_generated_tool_wiring(
    ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles);

/// One repository-owned assistant profile row
/// (`maintained_assistant_profiles.v2.json`), with the shared `mode_profiles`
/// its `mode_profile_id` names.
struct ActivationAssistantProfile final {
  CanonicalValue profile;
  /// The selected mode profile (mode id -> mode), or an empty object.
  CanonicalValue modes;
};

/// The chat: the Deployment's one assistant component, the AI model
/// component it names and its profile (which has a chat mode).
struct ActivationAssistantChat final {
  std::string component_id;
  std::string model_component_id;
  ActivationAssistantProfile profile;
};

/// The assistant profiles a Deployment selects: the Deployment-level
/// `assistant_profile_id` (runtime prompt templates and model aliases) and
/// the assistant component's chat. Unknown profiles fail; typed refusals
/// `assistant_component_duplicate` (a second assistant component) and
/// `assistant_profile_has_no_chat_mode` (its profile has no chat mode).
struct ActivationAssistantProfiles final {
  std::optional<ActivationAssistantProfile> runtime;
  std::optional<ActivationAssistantChat> chat;
};
[[nodiscard]] ActivationAssistantProfiles resolve_activation_assistant_profiles(
    const std::filesystem::path &capability_root,
    const ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles);

} // namespace manyforge::deployment::detail
