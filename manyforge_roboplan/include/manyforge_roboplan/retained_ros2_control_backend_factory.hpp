#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/execution_port_participant.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_ros2_control_execution/ros2_gripper_command_backend.hpp>

namespace manyforge::roboplan_backend {

/// Exact ROS execution configuration decoded from one retained runtime
/// product: the shared transport, the arm's JTC lane (adapter, controller and
/// the Core participant's lane inputs) and the gripper transport. The
/// physical participant binding itself is supplied by the verified runtime
/// composition and cannot be replaced here.
struct RetainedRos2ControlBackendConfig final {
  std::string node_name;
  /// Absolute ROS namespace of this runtime instance.
  std::string node_namespace;
  std::size_t executor_thread_count{0U};
  /// The arm's lane: adapter configuration and controller facts in the
  /// controller's own joint names (the binding's source joint names). The
  /// factory supplies the compiled names from the binding.
  RetainedRos2ControlArmTransport arm;
  /// Lane and deployment inputs of the Core participant. Required values
  /// that no lane decision supplies yet stay absent and refuse composition.
  core::ExecutionPortParticipantConfig participant;
  /// State-authority profile id of the arm's addressed commanded state.
  std::string observed_state_authority_profile_id;
  std::optional<ros2_control_execution::Ros2GripperActionConfig> gripper;
  core::Duration gripper_lifecycle_timeout_ns{};
  /// Managed first installation starts the executor only after fenced
  /// ownership.
  bool defer_ros_start{false};
  /// Actual owner of the same clock passed to the factory callback. Required
  /// for a measured lane; retained by the existing backend handle through
  /// transport teardown. Never substitute a borrowed shared-pointer alias.
  std::shared_ptr<core::IClock> measured_receiver_clock;
  /// Constructor-only acquisition of the native host's compatible ROS context.
  /// Absent only for focused test callers, which retain private context
  /// ownership.
  ros2_control_execution::Ros2TransportResources::ContextProvider ros_context_provider{};
};

/// The sole addressed arm-state authority of a controller-backed runtime:
/// one non-expiring commanded source written from the controller's own
/// reference (item 20, commanded simulation).
[[nodiscard]] RetainedObservedStateChannelConfig
retained_ros2_control_motion_state_config(
    const RetainedRos2ControlBackendConfig &config);

/// Derive the scalar/group commanded state source written by the configured
/// ROS gripper transport through RetainedExecutionStateSink.
[[nodiscard]] RetainedObservedStateChannelConfig
retained_ros2_control_gripper_state_config(
    const core::RuntimeParticipantBinding &binding);

/// Construct a single-use retained runtime backend factory: the shared ROS
/// transport, the arm's JTC adapter for the initial binding epoch and the Core
/// participant over it, all owned by `runtime_handle`
/// and joined to the retained Kernel and state publication.
[[nodiscard]] RetainedRuntimeBackendFactory
make_retained_ros2_control_backend_factory(
    RetainedRos2ControlBackendConfig config,
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> runtime_handle = {});

/// One link frame of a tool on TF: its parent's and its own published frame
/// names and its pose in the parent.
struct RetainedToolLinkFrame final {
  std::string parent_frame;
  std::string frame;
  core::Pose3DTO pose_in_parent;
};

/// The link frames a tool's gripper coordinate moves, with the coordinate at
/// a position (SI).
using RetainedAssumedToolFrames =
    std::function<std::vector<RetainedToolLinkFrame>(double position_si)>;

/// One gripper target of a gripper-only component: its own configuration
/// (its action, output mode and identity), binding and state channel.
struct RetainedRos2ControlGripperTarget final {
  RetainedRos2ControlBackendConfig config;
  core::RuntimeParticipantBinding binding;
  std::shared_ptr<RetainedObservedStateChannel> state_channel;
  /// A tool without feedback whose moving links nobody else publishes (a
  /// pneumatic gripper without output): those links, published on
  /// `/tf_static` by the tool's own node at the position its state channel
  /// holds, the one ManyForge assumes (its initial position, then each
  /// commanded one). Empty for a tool whose frames have a publisher.
  RetainedAssumedToolFrames assumed_frames{};
};

/// Same owned ROS transport for a component with only its scalar grippers
/// (OD-467 b): one ROS node and one gripper backend for every gripper
/// target of the component (a generated tool has one per jaw pair), each
/// target its own channel and controller binding in that backend. The ROS
/// node and measured JointState lane are shared by the component.
/// Returns each target's backend, in `targets` order.
[[nodiscard]] std::vector<std::shared_ptr<core::IGripperCommandBackend>>
make_retained_ros2_control_gripper_backends(
    std::vector<RetainedRos2ControlGripperTarget> targets,
    std::shared_ptr<core::IClock> clock, core::IScheduler& scheduler,
    const std::shared_ptr<RetainedRos2ControlRuntimeHandle>& runtime_handle);

} // namespace manyforge::roboplan_backend
