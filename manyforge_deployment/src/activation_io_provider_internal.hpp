#pragma once

#include "activation_component_profile_internal.hpp"
#include <manyforge_deployment/component_type_codec.hpp>

namespace manyforge::deployment::detail {

/// Actual closed-schema-qualified catalog artifact derived from one captured
/// model-free configuration. No model or live lifecycle authority is implied.
struct ActivationPreparedIoType final {
  std::string component_id;
  QualifiedComponentType type;
  std::string catalog_bytes;
  CanonicalValue normalized_configuration;
};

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
/// source_frame_id, max_points, minimum_period_s}`, all required.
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

} // namespace manyforge::deployment::detail
