#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/retained_ros2_control_backend_factory.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <memory>
#include <functional>
#include <span>
#include <mutex>
#include <set>
#include <string_view>
#include <stdexcept>
#include <thread>
#include <utility>

#include <manyforge_roboplan/host_component_stream_health.hpp>
#include <manyforge_roboplan/retained_execution_state_sink.hpp>
#include <tf2_msgs/msg/tf_message.hpp>

namespace manyforge::roboplan_backend {
namespace {

/// A tool's link frames on `/tf_static` at the position ManyForge assumes for
/// it (no feedback): one latched set on the tool's own node, the whole set
/// replaced at every publication. Bound to each transport generation.
class AssumedToolFramePublisher final {
 public:
  explicit AssumedToolFramePublisher(RetainedAssumedToolFrames frames)
      : frames_(std::move(frames)) {}

  /// The current transport generation's publisher (tf2's static QoS),
  /// created on its owner before it starts.
  void Bind(ros2_control_execution::Ros2TransportResources &resources) {
    rclcpp::Publisher<tf2_msgs::msg::TFMessage>::SharedPtr created;
    rclcpp::Clock::SharedPtr clock;
    resources.invoke_creation([&] {
      created = resources.node()->create_publisher<tf2_msgs::msg::TFMessage>(
          "/tf_static", rclcpp::QoS(1).reliable().transient_local());
      clock = resources.node()->get_clock();
    });
    auto retained = resources.retain_entity(std::move(created));
    const std::lock_guard lock(mutex_);
    publisher_ = std::move(retained);
    clock_ = std::move(clock);
  }

  void Publish(const double position_si) noexcept {
    try {
      const auto frames = frames_(position_si);
      const std::lock_guard lock(mutex_);
      if (!publisher_ || frames.empty()) return;
      tf2_msgs::msg::TFMessage message;
      message.transforms.reserve(frames.size());
      const builtin_interfaces::msg::Time stamp = clock_->now();
      for (const auto &frame : frames) {
        auto &transform = message.transforms.emplace_back();
        transform.header.stamp = stamp;
        transform.header.frame_id = frame.parent_frame;
        transform.child_frame_id = frame.frame;
        const auto &pose = frame.pose_in_parent;
        transform.transform.translation.x = pose.position_m.x_m;
        transform.transform.translation.y = pose.position_m.y_m;
        transform.transform.translation.z = pose.position_m.z_m;
        transform.transform.rotation.x = pose.orientation.x;
        transform.transform.rotation.y = pose.orientation.y;
        transform.transform.rotation.z = pose.orientation.z;
        transform.transform.rotation.w = pose.orientation.w;
      }
      publisher_->publish(message);
    } catch (...) {
      // The frames on TF never change a command's result.
    }
  }

 private:
  const RetainedAssumedToolFrames frames_;
  std::mutex mutex_;
  rclcpp::Publisher<tf2_msgs::msg::TFMessage>::SharedPtr publisher_;
  rclcpp::Clock::SharedPtr clock_;
};

/// The gripper's `gripper_feedback` stream with the component's row
/// budget/severity/recovery (carried in the gripper config). A gripper
/// without output declares none.
/// - Isaac effort transport: declared here; the backend records the arrival
///   of every matched raw feedback sample.
/// - Mock (stock ParallelGripperCommand): its sample is the gripper joint in the
///   controller manager's measured JointState, so the declaration rides the
///   measured lane; the runtime handle declares it with that lane and records
///   the stamp of every message carrying the joint.
void declare_gripper_feedback_stream(RetainedRos2ControlBackendConfig &config,
                                     const core::RuntimeParticipantBinding &binding) {
  auto &gripper = *config.gripper;
  if (gripper.output_mode == core::GripperOutputMode::kNone) return;
  core::StreamDeclarationDTO defaults{
      "gripper_feedback",
      static_cast<core::Duration>(gripper.state_freshness_timeout_s * 1e9),
      gripper.feedback_stream_severity,
      core::StreamTimestampSourceDTO::kArrival};
  if (gripper.transport_kind == "ros_gripper_command") {
    if (config.arm.measured_joint_state_lane) {
      defaults.timestamp_source = core::StreamTimestampSourceDTO::kMessageStamp;
      config.arm.measured_joint_state_lane->gripper_feedback_stream = std::move(defaults);
    }
    return;
  }
  if (gripper.transport_kind != "isaac_joint_state_effort" || gripper.state_topic.empty())
    return;
  auto declared = host_component_stream_health()->Declare(
      binding.value().controllable_component_id, std::move(defaults));
  if (!declared.ok()) throw core::TypedError(declared.error());
  gripper.feedback_stream = std::move(declared.value());
}

class SingleUseRos2ControlBackendConfig final {
public:
  explicit SingleUseRos2ControlBackendConfig(
      RetainedRos2ControlBackendConfig config)
      : config_(std::move(config)) {}

  [[nodiscard]] RetainedRos2ControlBackendConfig take() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.has_value()) {
      throw std::logic_error(
          "retained ros2_control backend factory was already consumed");
    }
    auto selected = std::move(*config_);
    config_.reset();
    return selected;
  }

private:
  std::mutex mutex_;
  std::optional<RetainedRos2ControlBackendConfig> config_;
};

[[nodiscard]] std::vector<std::string>
compiled_resources(const core::RuntimeParticipantBinding &binding) {
  std::vector<std::string> result;
  result.reserve(binding.value().resources.size());
  for (const auto &resource : binding.value().resources) {
    if (!resource.source_joint_name.has_value() ||
        resource.compiled_resource_name.empty()) {
      throw core::ProblemError("motion_binding.resources", core::ProblemKind::not_allowed);
    }
    result.push_back(resource.compiled_resource_name);
  }
  return result;
}

[[nodiscard]] std::vector<std::string>
source_resources(const core::RuntimeParticipantBinding &binding) {
  std::vector<std::string> result;
  result.reserve(binding.value().resources.size());
  for (const auto &resource : binding.value().resources) {
    if (!resource.source_joint_name.has_value() ||
        resource.source_joint_name->empty()) {
      throw core::ProblemError("motion_binding.resources", core::ProblemKind::not_allowed);
    }
    result.push_back(*resource.source_joint_name);
  }
  return result;
}

[[nodiscard]] std::string
sole_compiled_group(const core::RuntimeParticipantBinding &binding,
                    const char *path) {
  if (binding.value().model_groups.size() != 1U ||
      binding.value().model_groups.front().compiled_group_name.empty()) {
    throw core::ProblemError(std::string(path) + ".model_groups", core::ProblemKind::cardinality);
  }
  return binding.value().model_groups.front().compiled_group_name;
}

/// The lane inputs that have no decided value yet refuse composition with
/// their exact names (no default is chosen here).
void require_decided_lane_inputs(const core::ExecutionPortParticipantConfig &config) {
  if (!config.stop.replacement_start_allowance_s.has_value())
    throw core::ProblemError("stop.replacement_start_allowance_s", core::ProblemKind::missing);
  if (!(config.late_cycle_margin_s > 0.0))
    throw core::ProblemError("late_cycle_margin_s", core::ProblemKind::missing);
}

/// The arm participant's waits (W10, OD-507 P5): until the controller reports
/// something after the generation the participant read, `deadline` or a
/// cancellation; no period. A Stop stage's end raises the same wake.
/// `deadline` is on the host clock; the wake waits on the steady clock for the
/// same remaining time (`kNoWaitDeadline`: no time limit).
[[nodiscard]] core::StopStageWaiter make_controller_report_waiter(
    std::shared_ptr<core::IClock> clock, std::shared_ptr<core::GenerationWake> changes) {
  core::StopStageWaiter waiter;
  waiter.generation = [changes] { return changes->Generation(); };
  waiter.wait_after = [clock = std::move(clock), changes](const core::WakeGeneration seen,
                                                          const core::TimePoint deadline,
                                                          const std::stop_token &cancellation) {
    if (cancellation.stop_requested()) return;
    if (deadline == core::kNoWaitDeadline) {
      static_cast<void>(changes->WaitAfter(seen, cancellation));
      return;
    }
    const auto remaining = std::max<core::Duration>(deadline - clock->now(), 0);
    static_cast<void>(changes->WaitAfter(
        seen, std::chrono::steady_clock::now() + std::chrono::nanoseconds(remaining),
        cancellation));
  };
  waiter.notify = [changes] { changes->Notify(); };
  return waiter;
}

} // namespace

RetainedObservedStateChannelConfig retained_ros2_control_motion_state_config(
    const RetainedRos2ControlBackendConfig &config) {
  if (config.participant.stop.trip_authority == core::StateAuthorityClass::kMeasured) {
    // A measured authority's addressed arm state is the bound
    // lane's measured JointState, with the lane's freshness budget. There is
    // no commanded or seeded fallback: an absent, incomplete (NaN) or stale
    // sample leaves the state unavailable.
    const auto &lane = config.arm.measured_joint_state_lane;
    if (!lane.has_value() || lane->absolute_topic.empty() ||
        lane->absolute_topic.front() != '/' || lane->freshness_budget_ns <= 0 ||
        lane->measured_source_profile_id.empty() ||
        config.observed_state_authority_profile_id !=
            lane->measured_source_profile_id) {
      throw core::ProblemError("arm.measured_joint_state_lane", core::ProblemKind::invalid_value);
    }
    return RetainedObservedStateChannelConfig{
        core::ObservedStateSourceKind::kJointState,
        lane->absolute_topic,
        lane->freshness_budget_ns,
        1U,
        {core::ObservedRobotStateSourceConfig{
            core::ObservedRobotStateSourceKind::kJointState, lane->absolute_topic,
            core::ObservedRobotStateAuthorityProfile::kMeasured,
            lane->freshness_budget_ns, lane->measured_source_profile_id}}};
  }
  if (config.participant.stop.trip_authority != core::StateAuthorityClass::kCommanded ||
      config.observed_state_authority_profile_id.empty()) {
    throw core::ProblemError("participant.stop.trip_authority", core::ProblemKind::unsupported);
  }
  // Non-expiring commanded source: the controller's own reference.
  const std::string source_id = "commanded_state";
  return RetainedObservedStateChannelConfig{
      core::ObservedStateSourceKind::kCommandedState,
      source_id,
      0,
      1U,
      {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState, source_id,
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0,
          config.observed_state_authority_profile_id}}};
}

RetainedObservedStateChannelConfig retained_ros2_control_gripper_state_config(
    const core::RuntimeParticipantBinding &binding) {
  if (!binding.value().control_path.has_value() ||
      binding.value().control_path->state_authority_class !=
          core::StateAuthorityClass::kCommanded) {
    throw core::ProblemError("control_path.state_authority_class", core::ProblemKind::unsupported);
  }
  const std::string source_id =
      binding.value().command_target_id.value() + ".commanded_state";
  return RetainedObservedStateChannelConfig{
      core::ObservedStateSourceKind::kCommandedState,
      source_id,
      0,
      1U,
      {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState, source_id,
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0,
          "ros2_control_gripper_commanded_sim_v1"}}};
}

RetainedRuntimeBackendFactory make_retained_ros2_control_backend_factory(
    RetainedRos2ControlBackendConfig config,
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> runtime_handle) {
  auto single_use =
      std::make_shared<SingleUseRos2ControlBackendConfig>(std::move(config));
  if (!runtime_handle) {
    runtime_handle = RetainedRos2ControlRuntimeHandle::Create();
  }
  return
      [single_use = std::move(single_use),
       runtime_handle = std::move(runtime_handle)](
          const core::RuntimeParticipantBinding &motion_binding,
          const std::shared_ptr<RetainedObservedStateChannel> &motion_channel,
          std::shared_ptr<core::IClock> clock,
          core::IScheduler &scheduler) -> RetainedRuntimeBackendSet {
        auto selected = single_use->take();
        require_decided_lane_inputs(selected.participant);
        if (!clock) {
          throw core::ProblemError("clock", core::ProblemKind::missing);
        }
        if (selected.arm.measured_joint_state_lane.has_value()) {
          if (!selected.measured_receiver_clock) {
            throw core::ProblemError("measured_receiver_clock", core::ProblemKind::missing);
          }
          if (selected.measured_receiver_clock.get() != clock.get()) {
            throw core::ProblemError("measured_receiver_clock", core::ProblemKind::mismatch);
          }
        }
        if (!motion_channel ||
            !motion_binding.value().control_path.has_value() ||
            motion_binding.value().control_path->state_authority_class !=
                selected.participant.stop.trip_authority) {
          throw core::ProblemError("state_authority", core::ProblemKind::mismatch);
        }
        // The controller's joints are the binding's source joints, in the
        // binding's coordinate order; Core keeps the compiled names.
        const auto compiled = compiled_resources(motion_binding);
        if (source_resources(motion_binding) !=
            selected.arm.adapter.lane_facts.joint_names) {
          throw core::ProblemError("arm.controller_joints", core::ProblemKind::mismatch);
        }
        selected.arm.compiled_joint_names = compiled;
        const auto motion_group =
            sole_compiled_group(motion_binding, "motion_binding");

        std::vector<RetainedExecutionStateSinkBinding> sink_bindings{
            {motion_group, motion_channel, false}};
        auto sink = std::make_shared<RetainedExecutionStateSink>(
            clock, std::move(sink_bindings));
        auto transport_factory =
            [sink, motion_group, receiver_clock = clock,
             node_name = selected.node_name, node_namespace = selected.node_namespace,
             threads = selected.executor_thread_count,
             provider = selected.ros_context_provider] {
              return ros2_control_execution::Ros2TransportResources::create(
                  node_name, node_namespace, threads, sink, motion_group,
                  *receiver_clock, provider);
            };
        auto resources = transport_factory();
        if (!(selected.arm.adapter.lane_facts.state_rate_hz > 0.0))
          throw core::ProblemError("arm.adapter.lane_facts.state_rate_hz", core::ProblemKind::missing);
        // W10: every epoch's adapter wakes this arm's participant waits.
        selected.arm.adapter.change_signal = std::make_shared<core::GenerationWake>();
        const auto change_signal = selected.arm.adapter.change_signal;
        auto participant_config = selected.participant;
        if (const auto trace = selected.arm.adapter.motion_trace) {
          const auto action = selected.arm.adapter.action_name;
          participant_config.observe_goal_context = [trace, action](const auto& key,
              const auto& participant, const auto epoch) {
            trace->Preregister(action, epoch, key, participant);
          };
        }
        // Active TCP: before each new goal (its own
        // action) the robot's Active TCP becomes the move's TCP entry: nothing
        // when it already is, else the confirmed TCP step and the commit
        // (Mock and Isaac: the commit alone). A preempt never gets here.
        {
          const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner =
              runtime_handle->weak_from_this();
          participant_config.apply_tool_context =
              [owner](const core::PreparedOperationParticipantDTO& prepared,
                      const std::stop_token stop) {
                const auto handle = owner.lock();
                if (!handle)
                  return core::Result<void>::Err(core::MakeError(
                      core::ErrorCode::kExecutionRejected, core::ErrorReason::ros2_control_handle_retired,
                      link::ErrorDetailsKernelRefusalT{}));
                const auto entry = core::prepared_motion_tcp_entry(prepared);
                if (!entry)
                  return core::Result<void>::Err(core::MakeError(
                      core::ErrorCode::kExecutionRejected,
                      core::ErrorReason::runtime_motion_endpoint_unresolved,
                      link::ErrorDetailsKernelRefusalT{}));
                // OD-619: the Start's one wait for a running re-arm action
                // (a stopped motion's); its Stop ends only the wait. Then the
                // rebind that action may have left.
                if (!handle->AwaitRearmAction(stop, std::nullopt))
                  return core::Result<void>::Err(core::MakeError(
                      core::ErrorCode::kExecutionRejected,
                      core::ErrorReason::execution_port_stop_in_flight,
                      link::ErrorDetailsKernelRefusalT{}));
                if (auto rebound = handle->RebindPendingRearm(); !rebound.ok()) return rebound;
                const auto payload = handle->ApplyLatestCommittedToolPayload();
                if (!payload.ok()) return payload;
                return handle->ApplyMotionToolContext(*entry, prepared.program_binding_id, stop);
              };
        }
        // The same pre-motion hook one step earlier: before an admitted
        // motion is planned, a re-arm by the tool-context hook is followed
        // by its rebind (nothing on Mock, Isaac).
        const std::weak_ptr<RetainedRos2ControlRuntimeHandle> rearm_owner =
            runtime_handle->weak_from_this();
        const core::ExecutionPortParticipantStateAuthority state_authority{
            &motion_channel->publication().numeric_publication(),
            [rearm_owner] {
              const auto handle = rearm_owner.lock();
              if (!handle)
                return core::Result<void>::Err(core::MakeError(
                      core::ErrorCode::kExecutionRejected, core::ErrorReason::ros2_control_handle_retired,
                      link::ErrorDetailsKernelRefusalT{}));
              return handle->RebindPendingRearm();
            }};
        const auto bound = runtime_handle->Bind(
            std::move(resources), *clock, scheduler, std::move(selected.arm),
            [&](std::shared_ptr<core::IExecutionPort> port) {
              return std::make_shared<core::ExecutionPortParticipant>(
                  motion_binding, std::move(port), *clock, scheduler,
                  make_controller_report_waiter(clock, change_signal),
                  state_authority, std::move(participant_config));
            },
            nullptr, motion_binding, std::nullopt,
            clock);
        if (!bound.ok()) {
          throw core::TypedError(bound.error());
        }
        runtime_handle->InstallTransportFactory(std::move(transport_factory));

        const std::weak_ptr<RetainedObservedStateChannel> weak_channel =
            motion_channel;
        if (selected.participant.stop.trip_authority ==
            core::StateAuthorityClass::kMeasured) {
          // The measured lane's JointState is the addressed arm
          // state. Samples are reordered by the controller's (source) joint
          // names; a missing, duplicated or non-finite joint publishes an
          // incomplete sample, which replaces the prior one (never a fill).
          runtime_handle->InstallMeasuredStateObserver(
              [weak_channel, sink, motion_group, compiled,
               source = source_resources(motion_binding), clock,
               positions = std::vector<double>(compiled.size()),
               velocities = std::vector<double>(compiled.size())](
                  const sensor_msgs::msg::JointState &message) mutable {
                const auto channel = weak_channel.lock();
                if (!channel) return;
                bool complete = message.name.size() == message.position.size();
                const bool with_velocities =
                    message.velocity.size() == message.name.size();
                for (std::size_t index = 0; complete && index < source.size();
                     ++index) {
                  const auto found = std::find(message.name.begin(),
                                               message.name.end(), source[index]);
                  complete = found != message.name.end() &&
                             std::find(std::next(found), message.name.end(),
                                       source[index]) == message.name.end();
                  if (!complete) break;
                  const auto at =
                      static_cast<std::size_t>(found - message.name.begin());
                  positions[index] = message.position[at];
                  complete = std::isfinite(positions[index]);
                  if (with_velocities) velocities[index] = message.velocity[at];
                }
                const auto source_time =
                    static_cast<std::int64_t>(message.header.stamp.sec) *
                        1'000'000'000LL +
                    message.header.stamp.nanosec;
                const auto published = channel->publish_adapter_state(
                    core::ObservedRobotStateSourceKind::kJointState, compiled,
                    complete ? std::span<const double>(positions)
                             : std::span<const double>{},
                    complete && with_velocities
                        ? std::span<const double>(velocities)
                        : std::span<const double>{},
                    source_time, clock->now());
                if (published.published && published.complete) {
                  (void)sink->apply_group_joint_positions(
                      motion_group, positions,
                      core::ExecutionStateUpdateMode::kBestEffort);
                }
              });
        } else {
          // Item 20: the commanded state is the controller's own reference,
          // published for every new sample (velocities at the applied factor).
          runtime_handle->InstallSampleObserver(
              [weak_channel, sink, motion_group, compiled,
               clock](const core::ExecutionControllerSampleDTO &sample) {
                const auto channel = weak_channel.lock();
                if (!channel ||
                    sample.reference_positions_rad.size() != compiled.size()) {
                  return;
                }
                std::vector<double> velocities;
                if (sample.reference_velocities_rad_s.size() == compiled.size()) {
                  velocities = sample.reference_velocities_rad_s;
                  const double factor = sample.applied_factor.value_or(1.0);
                  for (auto &velocity : velocities) velocity *= factor;
                }
                (void)channel->publish_adapter_state(
                    core::ObservedRobotStateSourceKind::kCommandedState, compiled,
                    sample.reference_positions_rad, velocities,
                    sample.local_receipt_stamp_ns, clock->now());
                (void)sink->apply_group_joint_positions(
                    motion_group, sample.reference_positions_rad,
                    core::ExecutionStateUpdateMode::kBestEffort);
              });
        }
        if (!selected.defer_ros_start) {
          runtime_handle->StartBackend();
        }

        const auto participant = runtime_handle->participant();
        RetainedRuntimeBackendSet result;
        // The handle owns every child and their borrowed resources. Retaining
        // the port retains that same lifetime without an ownership cycle.
        auto owned_participant =
            std::shared_ptr<core::ExecutionPortParticipant>(runtime_handle,
                                                            participant.get());
        result.execution = owned_participant;
        // Active TCP: the robot's Set TCP, an immediate
        // Kernel step; it holds the robot with the checkbox on.
        {
          const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner =
              runtime_handle->weak_from_this();
          result.set_tcp = core::SetTcpStep{
              runtime_handle->ActiveTcpHoldsRobot(),
              [owner](const core::TcpEntryReferenceDTO& entry, const bool robot_control) {
                const auto handle = owner.lock();
                if (!handle)
                  return core::Result<void>::Err(core::MakeError(
                      core::ErrorCode::kExecutionRejected, core::ErrorReason::ros2_control_handle_retired,
                      link::ErrorDetailsKernelRefusalT{}));
                return handle->SetActiveTcp(
                    entry, robot_control ? core::ActiveTcpChangeSource::kRobotControl
                                         : core::ActiveTcpChangeSource::kProgram);
              }};
        }
        result.rebind_motion_route =
            [runtime_handle](
                core::RuntimeParticipantBinding binding,
                std::vector<core::RuntimeParticipantBinding> aliases) {
              return runtime_handle->RebindMotionRoute(std::move(binding),
                                                       std::move(aliases));
            };
        return result;
      };
}

std::vector<std::shared_ptr<core::IGripperCommandBackend>>
make_retained_ros2_control_gripper_backends(
    std::vector<RetainedRos2ControlGripperTarget> targets,
    std::shared_ptr<core::IClock> clock, core::IScheduler& scheduler,
    const std::shared_ptr<RetainedRos2ControlRuntimeHandle>& handle) {
  if (targets.empty() || !handle || !clock)
    throw core::ProblemError("gripper_only.targets", core::ProblemKind::missing);
  // Each target: its exact commanded binding and channel, its configuration.
  std::vector<RetainedExecutionStateSinkBinding> sinks;
  sinks.reserve(targets.size());
  std::vector<RetainedRos2ControlArmController> controllers;
  controllers.reserve(targets.size());
  std::set<std::string_view> controller_names;
  std::set<std::string_view> controller_joints;
  struct FramePublisher final {
    std::shared_ptr<AssumedToolFramePublisher> publisher;
    std::string group;
    std::string joint;
  };
  std::vector<FramePublisher> frame_publishers;
  for (auto &target : targets) {
    auto &config = target.config;
    const auto &binding = target.binding;
    const auto &channel = target.state_channel;
    const bool no_output = config.gripper && config.gripper->output_mode == core::GripperOutputMode::kNone &&
        config.gripper->actuation_kind == core::GripperActuationKind::kPneumatic;
    // A commanded owner either drives its own controller manager (Mock) or an
    // Isaac transport with no controller-manager primitive (merge 6 tool).
    if (!channel || !config.gripper ||
        (!no_output && !config.arm.measured_joint_state_lane) ||
        (no_output && config.arm.gripper_controller) || !binding.value().control_path ||
        binding.value().control_path->state_authority_class != core::StateAuthorityClass::kCommanded ||
        channel->binding().value() != binding.value() || binding.value().resources.size() != 1U)
      throw core::ProblemError("gripper_only.target", core::ProblemKind::incomplete);
    const auto group = sole_compiled_group(binding, "gripper_only.binding");
    if (config.gripper->group_id != group ||
        config.gripper->joint_name != binding.value().resources.front().compiled_resource_name)
      throw core::ProblemError("gripper_only.target.gripper", core::ProblemKind::mismatch);
    if (const auto& controller = config.arm.gripper_controller) {
      const auto& source = binding.value().resources.front().source_joint_name;
      if (!source || !controller_joints.emplace(*source).second ||
          !controller_names.emplace(controller->controller_name).second)
        throw core::ProblemError("gripper_only.target.controller", core::ProblemKind::mismatch);
    }
    controllers.push_back(config.arm.gripper_controller.value_or(RetainedRos2ControlArmController{}));
    // The same sink publishes no-feedback pneumatic commanded positions;
    // feedback paths retain their display-only callback. A tool whose moving
    // links nobody publishes gets them on TF at each applied position.
    std::function<void(const std::vector<double> &)> on_applied;
    if (target.assumed_frames) {
      auto publisher = std::make_shared<AssumedToolFramePublisher>(target.assumed_frames);
      frame_publishers.push_back(
          {publisher, group, binding.value().resources.front().compiled_resource_name});
      on_applied = [publisher](const std::vector<double> &positions) {
        publisher->Publish(positions.front());
      };
    }
    sinks.push_back({group, channel, true, std::move(on_applied)});
    if (config.gripper->actuation_kind == core::GripperActuationKind::kPneumatic) {
      // Gripper callbacks run on the handle's executor: internal lease.
      const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner =
          handle->weak_from_this();
      config.gripper->publish_display_position =
          [owner, id = binding.value().command_target_id.value()](const double position) {
        const auto current = owner.lock();
        return current ? current->PublishGripperDisplayPosition(id, position)
            : core::Result<void>::Err(core::MakeError("gripper_display_owner_unavailable"));
      };
    }
  }
  // One sink, ROS node and backend for every target: the component's.
  auto &component = targets.front().config;
  auto sink = std::make_shared<RetainedExecutionStateSink>(clock, std::move(sinks));
  auto transport_factory =
      [sink, group = component.gripper->group_id, receiver_clock = clock,
       node_name = component.node_name, node_namespace = component.node_namespace,
       threads = component.executor_thread_count, provider = component.ros_context_provider,
       frame_publishers] {
        auto resources = ros2_control_execution::Ros2TransportResources::create(
            node_name, node_namespace, threads, sink, group, *receiver_clock, provider);
        // Each generation publishes the assumed frames at once (the initial
        // position before any command, or the last commanded one).
        for (const auto &frames : frame_publishers) {
          frames.publisher->Bind(*resources);
          if (const auto position = sink->group_joint_position(frames.group, frames.joint))
            frames.publisher->Publish(*position);
        }
        return resources;
      };
  auto resources = transport_factory();
  auto gripper = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
      resources, sink, *clock, scheduler, true);
  std::vector<core::RuntimeParticipantBinding> bindings;
  bindings.reserve(targets.size());
  std::optional<RetainedMeasuredJointStateLane> measured_lane;
  for (auto &target : targets) {
    auto &config = target.config;
    const auto &binding = target.binding;
    declare_gripper_feedback_stream(config, binding);
    config.gripper->has_opening_source =
        config.gripper->actuation_kind == core::GripperActuationKind::kPositionCommanded &&
        config.arm.measured_joint_state_lane.has_value() && binding.value().resources.size() == 1U &&
        binding.value().resources.front().source_joint_name.has_value();
    if (config.gripper->output_mode != core::GripperOutputMode::kNone &&
        config.arm.measured_joint_state_lane &&
        (!measured_lane || (!measured_lane->gripper_feedback_stream &&
                            config.arm.measured_joint_state_lane->gripper_feedback_stream)))
      measured_lane = config.arm.measured_joint_state_lane;
    // OD-422 (1): the subject of this target's gripper status facts and the
    // binding part of their command scope (as the status read reports it),
    // taken by the target configured next.
    const auto &path = *binding.value().control_path;
    gripper->set_status_identity(ros2_control_execution::Ros2GripperCommandBackend::GripperStatusIdentity{
        binding.value().controllable_component_id.value(), path.control_binding_id.value(),
        path.control_binding_revision.value(), path.provider_runtime_epoch.value(),
        path.active_control_configuration_id.value(),
        static_cast<std::uint64_t>(path.active_control_configuration_generation.value())});
    gripper->configure_gripper_action(binding.value().command_target_id.value(), *config.gripper,
                                      config.gripper_lifecycle_timeout_ns);
    bindings.push_back(binding);
  }
  if (controller_names.empty()) controllers.clear();
  auto* const backend = gripper.get();
  const auto bound = handle->BindGripperOnly(
      std::move(resources), *clock, std::move(gripper), bindings,
      std::move(controllers),
      component.measured_receiver_clock
          ? std::move(component.measured_receiver_clock)
          : clock,
      std::move(measured_lane));
  if (!bound.ok()) throw core::TypedError(bound.error());
  handle->InstallTransportFactory(std::move(transport_factory));
  for (const auto &target : targets)
    if (target.config.gripper->actuation_kind == core::GripperActuationKind::kPneumatic) {
      const auto display = handle->BindGripperDisplayChannel(target.state_channel);
      if (!display.ok()) throw core::TypedError(display.error());
    }
  if (!component.defer_ros_start) handle->StartBackend();
  // Aliasing ownership keeps the actual transport, scheduler borrowing and
  // controller observations alive until the component owner drains. Every
  // target addresses the same backend by its own gripper id.
  return std::vector<std::shared_ptr<core::IGripperCommandBackend>>(
      targets.size(), std::shared_ptr<core::IGripperCommandBackend>(handle, backend));
}

} // namespace manyforge::roboplan_backend
