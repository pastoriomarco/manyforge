// The Mock lane adapter family `mock`: one library,
// registered in the ament resource index `manyforge_component_adapters`. A
// Mock component runs the ros2_control lane on stock mock hardware; its
// settings and their reasons: manyforge_ros2_control_execution/lane/.

#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/ros2_control_component_adapter.hpp>
#include <manyforge_roboplan/mock_lane.hpp>
#include <manyforge_roboplan/ros2_control_lane_family.hpp>

namespace {

using namespace manyforge::roboplan_backend;

/// The lane adapter is the component's adapter; Mock has no vendor steps. As with an
/// xArm robot controller's driver, Prepare and Recover restart an exited launch.
/// Recover also restarts a launch whose controller load ended.
ComponentAdapters make_mock_adapter(const ComponentAdapterContext &context) {
  if (!context.lane_adapter || !context.ros2_control || !context.restart_driver)
    return {context.lane_adapter, {}, std::nullopt, std::nullopt};
  return {std::make_shared<Ros2ControlDriverRestartAdapter>(
              context.lane_adapter, context.ros2_control, context.restart_driver),
          {}, std::nullopt, std::nullopt};
}

RetainedRos2ControlBackendConfig mock_arm_backend_config(const Ros2ControlArmLaneInput &input) {
  return make_retained_mock_ros2_control_backend_config(
      input.configuration, input.row, input.artifacts, input.motion_binding,
      input.max_deceleration_on_cancel_by_source_joint, input.stream_overrides);
}

/// One manager and joint state broadcaster, one stock controller per target.
ControllerLaunchCommand mock_tool(const Ros2ControlToolLaneInput &input) {
  const auto &value = input.targets.front().gripper_binding.value();
  LaunchInstance instance;
  instance.artifacts_root = input.artifacts_root;
  instance.controllable_component_id = value.controllable_component_id.value();
  instance.model_urdf = input.profile.description;
  for (const auto &target : input.targets)
    instance.grippers.push_back({target.gripper_binding.value().resources.front().source_joint_name,
                                 target.initial_position});
  instance.frame_prefix = input.profile.frame_prefix;
  const auto artifacts =
      write_launch_artifacts(input.row, mock_launch_contribution(input.row, false), instance);
  for (std::size_t index = 0; index < input.targets.size(); ++index) {
    const auto &target = input.targets[index];
    configure_retained_mock_gripper_action(target.config, target.gripper_binding, input.row, artifacts,
                                           input.runtime_namespace,
                                           input.runtime_namespace + "/controller_manager", index);
    configure_retained_gripper_output_mode(target.config, input.configuration, target.gripper_binding);
    target.config.arm.measured_joint_state_lane = retained_measured_joint_state_lane(
        input.configuration, value.controllable_component_id,
        input.runtime_namespace + "/joint_states");
  }
  return ros2_control_launch_command(artifacts);
}

constexpr Ros2ControlLaneHooks kLane{true, false, &mock_arm_backend_config, &mock_tool};

constexpr ComponentAdapterFamily kFamily{kMockLaneAdapter, &make_mock_adapter,
                                         &mock_launch_contribution, &kLane, nullptr};

}  // namespace

extern "C" const manyforge::roboplan_backend::ComponentAdapterFamily *
manyforge_component_adapter_family() {
  return &kFamily;
}
