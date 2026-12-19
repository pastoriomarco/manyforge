#pragma once

#include "activation_component_profile_internal.hpp"
#include <manyforge_deployment/component_type_codec.hpp>

#include <map>
#include <optional>
#include <string>

namespace manyforge::deployment::detail {

/// OD-477 (N2): the content digest the activation captured for each workpiece
/// mesh, by `mesh_resource_uri` (the scene-mesh closure).
using SceneMeshDigests = std::map<std::string, std::string, std::less<>>;

/// Actual closed-schema-qualified catalog artifact derived from one captured
/// model-free configuration. No model or live lifecycle authority is implied.
struct ActivationPreparedIoType final {
  std::string component_id;
  QualifiedComponentType type;
  std::string catalog_bytes;
  CanonicalValue normalized_configuration;
};

/// An absolute ROS name: `/`-separated tokens of `[A-Za-z_][A-Za-z0-9_]*`
/// (a sensor's or a camera's topic).
[[nodiscard]] bool absolute_ros_name(std::string_view name);

/// The id of a derived component type: `manyforge.<tag>.<digest of shape>`.
[[nodiscard]] std::string derived_component_type_id(std::string_view tag,
                                                    const CanonicalValue &shape);

/// One derived component type per tool generated from a `kind: tool`
/// parameter file (the profile's `generated_tool`, OD-352 slice 2): its
/// `tool` target and one gripper target per jaw pair. The id is the
/// profile's `derived_component_type_id`; there is no configuration.
[[nodiscard]] std::vector<ActivationPreparedIoType> prepare_activation_tool_types(
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities);

[[nodiscard]] std::vector<ActivationPreparedIoType> prepare_activation_io_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities);

/// One derived component type per robot controller owner (tag
/// `robot_controller`, no command targets) with its `robot_controllers` runtime row
/// `{controllable_component_id, lane, robot_controller_lane_row?, device_address_ref?,
/// arm_lane_row?, arm_model_family_id?, arm_description?, arm_joint_names?}`
/// (`robot_controller_lane_row`: the robot controller model's `lanes.<lane>` row as canonical
/// JSON, absent on a lane it has no row for; the `arm_*` fields: its
/// deactivated arm's lane row (canonical JSON), model family, description
/// (URDF) and joints, present exactly when the owner runs the robot controller's process itself).
[[nodiscard]] std::vector<ActivationPreparedIoType>
prepare_activation_robot_controller_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles);

/// One derived component type per sensor (tag `sensor`, no command targets)
/// with its `sensors` runtime row `{controllable_component_id, adapter_row,
/// settings}` (a sensor has no lane): `adapter_row` the model's one
/// `adapter_row` as canonical JSON, `settings` the effective settings
/// as canonical JSON. A point-cloud source's settings are `{topic,
/// source_frame_id, max_points, minimum_period_s}`, all required, plus
/// `switch_node`/`switch_parameter` derived from a camera driver that owns
/// the topic.
/// Typed failure: `sensor_configuration_invalid`.
[[nodiscard]] std::vector<ActivationPreparedIoType>
prepare_activation_sensor_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles);

/// One derived component type for the assistant (tag `assistant`, no
/// command targets), a lane-free adapter component like a sensor, with its
/// `sensors` runtime row: `settings` `{assistant_profile_id,
/// model_component_id, model_base_url, model_api_key_env}`, the last two
/// copied from the AI model component it names (so they are part of its
/// spec). Fails `assistant_model_component_unresolved` when that names no AI
/// model component.
[[nodiscard]] std::vector<ActivationPreparedIoType>
prepare_activation_assistant_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles);

/// One derived component type per simulator (tag `simulator`, no command
/// targets, OD-427) with its `sensors` runtime row: `adapter_row` its model's
/// `lanes.<lane>` row as canonical JSON (the adapter family, the simulator's
/// services and timing), `settings` `{}`.
[[nodiscard]] std::vector<ActivationPreparedIoType>
prepare_activation_simulator_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles);

/// One derived component type per perception component (tag `perception`,
/// OD-460) with its one command target `perception` offering
/// `perception.part_list` (OD-465 (1)) and its `sensors` runtime row: `adapter_row` its model's
/// `lanes.<lane>` row as canonical JSON, `settings` its runtime
/// configuration normalized by `manyforge.value_schema.runtime.perception.v1`
/// as canonical JSON (the host lays it over the row). Typed failure
/// `perception_configuration_invalid` (details `component_id`, `field`):
/// the closed schema refuses the configuration, `mock` is absent on the Mock
/// lane or present on another, `class_names` repeat a name, a Mock bin row
/// names a class outside `class_names`, a quaternion is zero,
/// `max_posed_per_observation` exceeds `max_instances`, `camera` names no
/// camera of the same lane (required on every lane, OD-477 N3), or
/// `warm_start` is absent with a reuse policy other than none (OD-477 N1)
/// (spec 430 §3.2). `mesh_digests` (OD-477 N2): each workpiece mesh row
/// gains `content_digest`, the captured bytes of its `mesh_resource_uri` (a
/// mesh not captured is refused); none only for a candidate that validates
/// Program references and is never activated.
[[nodiscard]] std::vector<ActivationPreparedIoType>
prepare_activation_perception_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities,
    const std::optional<SceneMeshDigests> &mesh_digests);

} // namespace manyforge::deployment::detail
