// ROS runtime handle and Isaac guard binding against in-process stand-ins of
// the controller manager, the trajectory controller and the Isaac-side guard
// (activation, binding epochs, the command-age guard).
#include <rclcpp/graph_listener.hpp>
#include "fake_host_error_history.hpp"
#include "ros2_control_fake_controller.hpp"
#include "committed_tool_payload_follower.hpp"
#include "../src/program_reset_position_observation.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>

#include <gtest/gtest.h>

#include <pal_statistics_msgs/msg/statistics.hpp>
#include <sensor_msgs/msg/joint_state.hpp>

#include <manyforge_core/execution_port_participant.hpp>
#include <manyforge_core/observed_robot_state_publication.hpp>
#include <manyforge_core/component_coordinator.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <manyforge_roboplan/host_component_stream_health.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/retained_ros2_control_lane_config.hpp>
#include <manyforge_roboplan/retained_kinematic_state_projector.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_roboplan/retained_gripper_runtime.hpp>
#include <manyforge_roboplan/ros2_control_component_adapter.hpp>
#include <manyforge_ros2_control_execution/graph_event_observer.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <manyforge_roboplan/retained_ros2_control_statistics_monitor.hpp>
#include <roboplan/core/scene.hpp>
#include <xarm_msgs/msg/robot_msg.hpp>
#include <xarm_msgs/srv/call.hpp>
#include <xarm_msgs/srv/get_int16.hpp>
#include <xarm_msgs/srv/get_int16_list.hpp>
#include <xarm_msgs/srv/set_float32_list.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <random>
#include <sstream>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace manyforge::ros2_control_execution {
class Ros2TransportOwnerTestPeer {
 public:
  static void set_wait_bound(Ros2TransportResources &resources,
                             std::chrono::nanoseconds bound) {
    resources.owner_wait_bound_ = bound;
  }
};
} // namespace manyforge::ros2_control_execution

namespace manyforge::roboplan_backend {

/// Test-only access to the handle's locks and endpoint facts. Transport facts
/// remain supplied by the actual ROS peers.
class RetainedRos2ControlRuntimeHandleTestAccess final {
public:
  static auto GripperBackend(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.gripper_.get();
  }
  /// OD-69: the serialized step in flight, read as data.
  [[nodiscard]] static bool ArmStepInFlight(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.lifecycle_step_ ==
           RetainedRos2ControlRuntimeHandle::SerializedStepKind::kArm;
  }
  [[nodiscard]] static bool GripperStepInFlight(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.lifecycle_step_ ==
           RetainedRos2ControlRuntimeHandle::SerializedStepKind::kGripper;
  }
  static void ObserveActivity(RetainedRos2ControlRuntimeHandle &handle,
                              const RetainedRos2ControlArmActivity &activity) {
    handle.ObserveActivity(activity);
  }
  static void RefreshEndpointFacts(RetainedRos2ControlRuntimeHandle &handle) {
    handle.RefreshEndpointFacts();
  }
  /// One run of the launch load's stepper, as a graph wake posts it.
  static void StepControllerLoad(RetainedRos2ControlRuntimeHandle &handle) {
    handle.StepControllerLoad();
  }
  /// OD-620: the generation of the wake every observed-state wait reads.
  [[nodiscard]] static core::WakeGeneration ObservationGeneration(
      const RetainedRos2ControlRuntimeHandle &handle) {
    return handle.controller_call_signal_->wake.Generation();
  }
  static auto EpochResources(const RetainedRos2ControlRuntimeHandle &handle) {
    return handle.TestEpochResources();
  }
  /// The machine owner (`resources_`) that owns the measured subscription.
  static auto MachineOwner(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.resources_;
  }
  /// The selected ROS endpoints (CM activity, controller state) each have
  /// exactly one publisher. Until then every lifecycle step is refused before
  /// effect (`component_instance_graph_unsettled`), so a test's first step
  /// waits for this, not only for a CM observation.
  [[nodiscard]] static bool EndpointsSettled(RetainedRos2ControlRuntimeHandle &handle) {
    handle.RefreshEndpointFacts();
    return !handle.ReadEndpointDiagnostic().has_value();
  }
  /// The endpoint diagnostic as last refreshed (no refresh here).
  [[nodiscard]] static std::optional<core::ErrorDTO> EndpointDiagnostic(
      const RetainedRos2ControlRuntimeHandle &handle) {
    return handle.ReadEndpointDiagnostic();
  }
  [[nodiscard]] static bool GripperActive(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.gripper_activity_.observed && handle.gripper_activity_.controller_active;
  }
  /// Holds the handle's state lock: a poll that reads handle state blocks
  /// inside it while holding its handle lease.
  [[nodiscard]] static std::unique_lock<std::mutex>
  LockState(const RetainedRos2ControlRuntimeHandle &handle) {
    return std::unique_lock<std::mutex>(handle.mutex_);
  }
};

namespace {

namespace fake = manyforge::ros2_control_execution::fake_controller;
using namespace std::chrono_literals;

/// As Client::wait_for_service, through the context's GraphWatcher: rclcpp's
/// GraphListener must never start in a context ManyForge observes (it would
/// take graph changes from the watcher).
template <class Service>
[[nodiscard]] bool WaitForService(const rclcpp::Node::SharedPtr &node, const std::string &name,
                                  const std::chrono::nanoseconds bound) {
  namespace exec = manyforge::ros2_control_execution;
  const auto client = node->create_client<Service>(name);
  return exec::GraphWatcher::for_context(node->get_node_base_interface()->get_context())
      ->wait_until([&] { return client->service_is_ready(); },
                   [&] {
                     return exec::ListedButUnready(*node, false, client->get_service_name());
                   },
                   std::chrono::steady_clock::now() +
                       std::chrono::duration_cast<std::chrono::steady_clock::duration>(bound));
}

/// A lifecycle command time no test step reaches.
[[nodiscard]] MockResetPositionStepDeadline Soon() {
  return std::chrono::steady_clock::now() + std::chrono::seconds(30);
}

[[nodiscard]] std::string SwitchFailureText(
    const RetainedRos2ControlSwitchResult &result) {
  std::ostringstream text;
  if (result.error) {
    text << core::ErrorJson(*result.error);
  }
  return text.str();
}

class NullSink final : public core::IExecutionStateSink {
public:
  core::ExecutionStateSinkResult apply_group_joint_positions(
      const std::string &, const std::vector<double> &, core::ExecutionStateUpdateMode) override {
    return {};
  }
  std::optional<double> group_joint_position(const std::string &,
                                             const std::string &) const override {
    return 0.0;
  }
  core::ExecutionStateSinkResult apply_group_joint_position(const std::string &,
                                                            const std::string &, double,
                                                            core::ExecutionStateUpdateMode) override {
    return {};
  }
};

[[nodiscard]] core::RuntimeParticipantBinding ArmBinding() {
  core::RuntimeParticipantBindingDTO value{
      core::ProgramRevision("program-revision"),
      core::ProgramBindingId("program-binding"),
      core::RetainedBundleId("bundle"),
      core::GraphRevision("graph"),
      core::ControllableComponentId("robot_1"),
      core::ComponentTypeId("robot.type"),
      core::ComponentTypeRevision("robot-type-revision"),
      core::CommandTargetId("arm.target"),
      core::CapabilityId("execution.trajectory.execute"),
      core::CapabilityDefinitionRevision("capability-revision"),
      std::nullopt,
      {core::ProgramModelRoleBindingDTO{core::ModelRoleId("body"),
                                        core::ModelInstanceId("robot.model"),
                                        core::ModelRevision("model-revision")}},
      {core::RuntimeModelGroupBindingDTO{core::ModelGroupRoleId("arm_group"),
                                         core::ModelInstanceId("robot.model"), "arm",
                                         {"joint_1"}}},
      {core::ProgramFrameBindingDTO{{core::ControllableComponentId("robot_1"), core::FrameRoleId("tcp")},
                                        core::ModelInstanceId("robot.model"),
                                        core::ModelRevision("model-revision"), "tcp"}},
      {core::RuntimeResourceBindingDTO{core::ResourceRoleId("joint_1"),
                                       core::ResourceId("robot.joint.1"), "source_joint_1",
                                       "joint_1", core::CoordinateKind::kAngular}},
      {},
      core::RuntimeControlPathDTO{
          core::ControlDomainId("domain.arm"), core::ControlDomainRevision("domain-revision"),
          core::ControlBindingId("binding.arm"), core::ControlBindingRevision("binding-revision"),
          core::ControlInterfaceContractId("interface.trajectory"),
          core::ControlInterfaceRevision("interface-revision"),
          core::ControllerTopologyId("topology.ros2_control"),
          core::TopologyRevision("topology-revision"), core::ControlRouteId("route.ros2_control"),
          core::ActivationSetId("activation.ros2_control"),
          core::ActiveControlConfigurationId("active.ros2_control"),
          core::ActiveControlConfigurationGeneration(1U),
          core::ProviderInstanceId("provider.ros2_control"),
          core::ProviderManifestId("provider-manifest.ros2_control"),
          core::ProviderManifestRevision("provider-manifest-revision"),
          core::RuntimeUnitId("runtime.ros2_control"), core::RuntimeEpoch("runtime-epoch.1"),
          core::StateAuthorityId("state.commanded"), core::StateAuthorityClass::kCommanded,
          core::StopEvidencePolicyId("stop.ros2_control"),
          core::StopEvidencePolicyRevision("stop-revision"),
          core::ContainmentGranularity::kResource, std::nullopt},
      std::nullopt,
      {},
      {core::RuntimeUnitEpochBindingDTO{core::RuntimeUnitId("runtime.ros2_control"),
                                        core::RuntimeEpoch("runtime-epoch.1")}}};
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) throw core::TypedError(sealed.error());
  return std::move(sealed.value());
}

/// One handle over the fake controller manager and trajectory controller.
/// OD-620: the world's host scheduler (non-owning) as the launch's lane.
[[nodiscard]] std::shared_ptr<core::IScheduler> LaunchLane(core::IScheduler &scheduler) {
  return std::shared_ptr<core::IScheduler>(std::shared_ptr<core::IScheduler>{}, &scheduler);
}

struct ArmWorld final {
  explicit ArmWorld(
      const std::string &action_controller = "arm_controller",
      std::size_t *participant_constructions = nullptr,
      core::RuntimeParticipantBinding initial_binding = ArmBinding(),
      std::shared_ptr<core::IClock> receiver_clock = {},
      bool mock_reset_position = false,
      std::function<std::optional<std::string>()> process_fault = {},
      ros2_control_execution::Ros2TransportResources::ContextProvider context_provider = {},
      std::size_t executor_threads = 3U,
      core::Duration measured_freshness_ns = 100,
      bool command_echo = false,
      core::Duration lifecycle_command_timeout_ns = 1'000'000'000)
      : owning_clock(receiver_clock ? std::move(receiver_clock)
                                    : std::make_shared<WallClock>()),
        clock(*owning_clock), binding(std::move(initial_binding)),
        prefix("/manyforge_handle_test_" + fake::unique_suffix()),
        jtc(prefix + "/arm_controller", {"source_joint_1"}),
        manager(prefix + "/controller_manager", "arm_controller", "TestSystem",
                &jtc, mock_reset_position ? "reset_writer" : "") {
    RetainedRos2ControlArmTransport arm;
    arm.adapter.action_name = prefix + "/" + action_controller +
                              "/follow_joint_trajectory";
    arm.adapter.state_topic = prefix + "/arm_controller/controller_state";
    arm.adapter.scale_topic = prefix + "/arm_controller/speed_scaling_input";
    arm.adapter.lifecycle_command_timeout_ns = lifecycle_command_timeout_ns;
    arm.adapter.lane_facts.joint_names = {"source_joint_1"};
    arm.adapter.lane_facts.supports_scale = true;
    arm.adapter.lane_facts.state_rate_hz = 100.0;
    arm.adapter.lane_facts.feedback_rate_hz = 100.0;
    arm.adapter.lane_facts.controller_update_rate_hz = 100.0;
    arm.controller = {prefix + "/controller_manager", "arm_controller", "TestSystem"};
    arm.compiled_joint_names = {"joint_1"};
    if (mock_reset_position)
      arm.mock_reset_position =
          MockResetPositionTarget{"test-runtime-identity",
                                  "reset_writer",
                                  prefix + "/reset_writer/commands",
                                  {"source_joint_1"},
                                  {0.125},
                                  "test-target-digest",
                                  command_echo ? std::optional(prefix + "/joint_commands")
                                               : std::nullopt};
    arm.measured_joint_state_lane = RetainedMeasuredJointStateLane{
        prefix + "/joint_states", measured_freshness_ns,
        core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
        std::string(kMeasuredJointStateProfileId),
        core::StreamSeverityDTO::kFault, std::nullopt};
    const auto bound = handle->Bind(
        ros2_control_execution::Ros2TransportResources::create(
            "manyforge_handle_test_" + fake::unique_suffix(), "/", executor_threads,
            std::make_shared<NullSink>(), "arm", clock, std::move(context_provider)),
        clock, scheduler, std::move(arm),
        [this, participant_constructions](
            std::shared_ptr<core::IExecutionPort> port) {
          if (participant_constructions)
            ++*participant_constructions;
          core::ExecutionPortParticipantConfig config;
          config.stop.trip_authority = core::StateAuthorityClass::kCommanded;
          config.stop.stop_traj_delta_s = 0.1;
          config.stop.sample_period_s = 0.01;
          config.stop.replacement_start_allowance_s = 0.02;
          config.stop.hard_stop_completion_timeout_ns = 1'000'000'000;
          config.late_cycle_margin_s = 0.5;
          return std::make_shared<core::ExecutionPortParticipant>(
              binding, std::move(port), clock, scheduler,
              core::StopStageWaiter{[] { return core::WakeGeneration{}; },
        [](core::WakeGeneration, core::TimePoint, const std::stop_token &) {
                std::this_thread::sleep_for(1ms);
              }, {}},
              core::ExecutionPortParticipantStateAuthority{
                  &publication, [] { return core::Result<void>::Ok(); }},
              std::move(config));
        },
        nullptr, binding, std::nullopt, owning_clock);
    if (!bound.ok()) throw core::TypedError(bound.error());
    if (mock_reset_position) {
      auto fault_source = process_fault ? std::move(process_fault)
          : std::function<std::optional<std::string>()>(
                [] { return std::optional<std::string>{}; });
      handle->InstallControllerProcessFaultSource(
          fault_source, [fault_source] {
            return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
                fault_source() ? std::optional(Ros2ControlProcessExit{}) : std::nullopt);
          });
    }
  }

  /// The component state the ros2_control adapter reports now.
  [[nodiscard]] core::ComponentState Observe() const {
    return ros2_control_component_state(handle->ReadObservation(clock.now()), clock.now());
  }

  [[nodiscard]] bool WaitForLifecycle(core::ComponentLifecycle lifecycle) const {
    return fake::WaitUntil([&] { return Observe().lifecycle == lifecycle; });
  }

  std::shared_ptr<core::IClock> owning_clock;
  core::IClock &clock;
  SimpleScheduler scheduler;
  core::RuntimeParticipantBinding binding;
  core::ObservedRobotStatePublication publication{
      {"joint_1"},
      {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState, "commanded_state",
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}}};
  std::string prefix;
  fake::FakeJtc jtc;
  fake::FakeControllerManager manager;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle =
      RetainedRos2ControlRuntimeHandle::Create();
};

TEST(RetainedRos2ControlRuntimeHandleTest, OwnerStallIsPublishedWhileOwnerTaskStillRuns) {
  ArmWorld world;
  world.handle->StartBackend();
  const auto owners = world.handle->PublishedTransportOwners();
  ASSERT_TRUE(owners);
  ASSERT_TRUE(owners->machine);
  auto owner = owners->machine;
  auto adapter = std::make_shared<Ros2ControlComponentAdapter>(world.handle, 1s);
  core::ComponentCoordinator coordinator(world.clock, [](auto) {});
  static_cast<void>(coordinator.SetComponents({{"arm", adapter}}));
  coordinator.Refresh();
  const auto previous = coordinator.States();
  ASSERT_EQ(previous.size(), 1U);
  const auto expected_capabilities = previous.front().capabilities;
  ros2_control_execution::Ros2TransportOwnerTestPeer::set_wait_bound(*owner, 50ms);
  std::promise<void> entered;
  std::promise<void> release;
  auto release_signal = release.get_future().share();
  auto slow = std::async(std::launch::async, [&] {
    owner->invoke([&] { entered.set_value(); release_signal.wait(); });
  });
  entered.get_future().wait();
  const bool latched = fake::WaitUntil([&] { return static_cast<bool>(owner->owner_stall()); });
  if (!latched) {
    release.set_value();
    slow.wait();
    FAIL() << "owner stall was not raised";
    return;
  }
  const auto stalled = owner->owner_stall();
  // Refresh must not wait for the still-running owner task.
  auto refresh = std::async(std::launch::async, [&] {
    coordinator.Refresh();
    return coordinator.States();
  });
  const bool returned_while_running = refresh.wait_for(250ms) == std::future_status::ready &&
                                     slow.wait_for(0ms) != std::future_status::ready;
  release.set_value();
  slow.wait();
  const auto states = refresh.get();
  EXPECT_TRUE(returned_while_running);
  ASSERT_EQ(states.size(), 1U);
  ASSERT_TRUE(states.front().fault);
  EXPECT_EQ(states.front().fault->code, core::FaultCode::kOwnerStalled);
  EXPECT_EQ(states.front().capabilities, expected_capabilities);
  // The stall's owner and task are on its fault line (stderr), not fault text.
  EXPECT_FALSE(states.front().fault->external_text.has_value());
  // OD-245: no recovery is offered while it lasts.
  EXPECT_EQ(states.front().fault->operator_action, core::FaultOperatorAction::kNone);
  EXPECT_FALSE(states.front().fault->clearable);
  // The owner's task finished: the stall has ended and the fault is gone.
  EXPECT_FALSE(owner->owner_stall());
  coordinator.Refresh();
  const auto after = coordinator.States();
  ASSERT_EQ(after.size(), 1U);
  EXPECT_FALSE(after.front().fault &&
               after.front().fault->code == core::FaultCode::kOwnerStalled);
}

using Outcome = RetainedRos2ControlSwitchOutcome;

// This peer publishes the same CM activity and strict switch service as the
// existing arm fixture, with a separately configured gripper controller.
class GripperControllerManager final : public fake::PeerNode {
public:
  using Switch = controller_manager_msgs::srv::SwitchController;
  using Gripper = control_msgs::action::ParallelGripperCommand;
  explicit GripperControllerManager(const std::string &prefix,
                                    fake::FakeJtc &jtc, bool expose_action)
      : PeerNode("manyforge_gripper_cm"), jtc_(jtc) {
    activity_ =
        node()
            ->create_publisher<
                controller_manager_msgs::msg::ControllerManagerActivity>(
                prefix + "/controller_manager/activity",
                rclcpp::QoS(1).reliable().transient_local());
    switch_ = node()->create_service<Switch>(
        prefix + "/controller_manager/switch_controller",
        [this](const std::shared_ptr<Switch::Request> request,
               std::shared_ptr<Switch::Response> response) {
          const auto names_gripper = [](const auto &names) {
            return std::find(names.begin(), names.end(), "gripper_controller") != names.end();
          };
          if (names_gripper(request->activate_controllers) ||
              names_gripper(request->deactivate_controllers)) {
            // An unanswered gripper switch, outside the activity lock.
            std::unique_lock reply(reply_mutex_);
            gripper_reply_waiting_ = gripper_replies_paused_;
            reply_changed_.wait(reply, [&] { return !gripper_replies_paused_; });
            gripper_reply_waiting_ = false;
          }
          std::lock_guard lock(mutex_);
          requests_.push_back(*request);
          const auto &names = request->activate_controllers.empty()
                                  ? request->deactivate_controllers
                                  : request->activate_controllers;
          const bool active = !request->activate_controllers.empty();
          const bool valid = inner_loaded_
              ? !names.empty() && std::all_of(names.begin(), names.end(), [&](const auto &name) {
                  return (name == "gripper_controller" && gripper_loaded_ && gripper_active_ != active) ||
                         (name == "inner_controller" && inner_active_ != active);
                })
              : names.size() == 1U &&
                    (names.front() == "arm_controller" || names.front() == "gripper_controller");
          if (refuse_ || request->strictness != Switch::Request::STRICT || !valid) {
            response->ok = false;
            if (refuse_)
              response->message = refusal_message_;
            return;
          }
          for (const auto &name : names) {
            if (name == "arm_controller") {
              arm_active_ = active;
              jtc_.SetActive(active);
            } else if (name == "inner_controller") {
              inner_active_ = active;
            } else {
              gripper_active_ = active;
            }
          }
          PublishLocked();
          response->ok = true;
        });
    // Deliberately reachable even when CM reports the controller inactive:
    // action discovery must not become physical lifecycle authority.
    if (expose_action) {
      action_ = rclcpp_action::create_server<Gripper>(
          node(), prefix + "/gripper_controller/gripper_cmd",
          [](const rclcpp_action::GoalUUID &,
             std::shared_ptr<const Gripper::Goal>) {
            return rclcpp_action::GoalResponse::REJECT;
          },
          [](const std::shared_ptr<rclcpp_action::ServerGoalHandle<Gripper>>) {
            return rclcpp_action::CancelResponse::ACCEPT;
          },
          [](const std::shared_ptr<rclcpp_action::ServerGoalHandle<Gripper>>) {
          });
    }
    Start();
    std::lock_guard lock(mutex_);
    PublishLocked();
  }
  ~GripperControllerManager() override {
    SetGripperRepliesPaused(false);
    Stop();
  }
  /// Holds every gripper switch request unanswered until released.
  void SetGripperRepliesPaused(bool paused) {
    {
      std::lock_guard lock(reply_mutex_);
      gripper_replies_paused_ = paused;
    }
    reply_changed_.notify_all();
  }
  [[nodiscard]] bool gripper_reply_waiting() const { return gripper_reply_waiting_.load(); }
  void SetGripper(bool loaded, bool active) {
    std::lock_guard lock(mutex_);
    gripper_loaded_ = loaded;
    gripper_active_ = active;
    PublishLocked();
  }
  void SetInner(bool active) {
    std::lock_guard lock(mutex_);
    inner_loaded_ = true;
    inner_active_ = active;
    PublishLocked();
  }
  void Refuse(bool value, std::string message = {}) {
    std::lock_guard lock(mutex_);
    refuse_ = value;
    refusal_message_ = std::move(message);
  }
  std::vector<Switch::Request> Requests() const {
    std::lock_guard lock(mutex_);
    return requests_;
  }

private:
  void PublishLocked() {
    controller_manager_msgs::msg::ControllerManagerActivity message;
    message.header.stamp = node()->now();
    const auto row = [](const std::string &name, bool active) {
      controller_manager_msgs::msg::NamedLifecycleState result;
      result.name = name;
      result.state.id =
          active ? lifecycle_msgs::msg::State::PRIMARY_STATE_ACTIVE
                 : lifecycle_msgs::msg::State::PRIMARY_STATE_INACTIVE;
      return result;
    };
    message.controllers.push_back(row("arm_controller", arm_active_));
    if (gripper_loaded_)
      message.controllers.push_back(row("gripper_controller", gripper_active_));
    if (inner_loaded_)
      message.controllers.push_back(row("inner_controller", inner_active_));
    message.hardware_components.push_back(row("TestSystem", true));
    activity_->publish(message);
  }
  fake::FakeJtc &jtc_;
  mutable std::mutex mutex_;
  bool arm_active_{false}, gripper_active_{false}, gripper_loaded_{true},
      refuse_{false};
  bool inner_loaded_{false}, inner_active_{false};
  std::string refusal_message_;
  std::vector<Switch::Request> requests_;
  std::mutex reply_mutex_;
  std::condition_variable reply_changed_;
  bool gripper_replies_paused_{false};
  std::atomic<bool> gripper_reply_waiting_{false};
  rclcpp::Publisher<controller_manager_msgs::msg::ControllerManagerActivity>::
      SharedPtr activity_;
  rclcpp::Service<Switch>::SharedPtr switch_;
  rclcpp_action::Server<Gripper>::SharedPtr action_;
};

core::RuntimeParticipantBinding GripperBinding() {
  auto value = ArmBinding().value();
  value.command_target_id = core::CommandTargetId("gripper.target");
  value.capability_id = core::CapabilityId("tool.gripper.command");
  value.model_groups = {{core::ModelGroupRoleId("gripper_group"),
                         core::ModelInstanceId("robot.model"),
                         "gripper",
                         {"gripper_joint"}}};
  value.resources = {
      {core::ResourceRoleId("fingers"), core::ResourceId("robot.gripper.1"),
       "source_gripper_joint", "gripper_joint", core::CoordinateKind::kLinear}};
  value.control_path->control_domain_id =
      core::ControlDomainId("domain.gripper");
  value.control_path->control_binding_id =
      core::ControlBindingId("binding.gripper");
  value.control_path->control_interface_contract_id =
      core::ControlInterfaceContractId("interface.gripper");
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok())
    throw core::TypedError(sealed.error());
  return std::move(sealed.value());
}

struct GripperWorld final {
  explicit GripperWorld(bool expose_action = true,
                        std::shared_ptr<core::IClock> receiver_clock = {},
                        bool controller_manager_gripper = true,
                        std::optional<core::StreamDeclarationDTO>
                            gripper_feedback_stream = std::nullopt,
                        bool isaac_effort_transport = false)
      : owning_clock(receiver_clock ? std::move(receiver_clock)
                                    : std::make_shared<WallClock>()),
        clock(*owning_clock),
        prefix("/manyforge_gripper_handle_test_" + fake::unique_suffix()),
        jtc(prefix + "/arm_controller", {"source_joint_1"}),
        manager(prefix, jtc, expose_action) {
    auto sink = std::make_shared<NullSink>();
    auto resources =
        ros2_control_execution::Ros2TransportResources::create(
            "manyforge_gripper_handle_" + fake::unique_suffix(), "/", 3U, sink,
            "arm", clock);
    auto gripper =
        std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
            resources, sink, clock, scheduler, true);
    gripper_backend = gripper.get();
    ros2_control_execution::Ros2GripperActionConfig config;
    config.state_freshness_timeout_s = 1.0;
    config.action_name = prefix + "/gripper_controller/gripper_cmd";
    config.group_id = "gripper";
    config.joint_name = "gripper_joint";
    if (isaac_effort_transport) {
      // The Isaac Lite gripper's direct effort transport: no action server.
      config.transport_kind = "isaac_joint_state_effort";
      config.action_name.clear();
      config.command_topic = prefix + "/isaac_joint_commands";
      config.command_joint_names = {"source_gripper_joint"};
      config.completion_policy = "dwell_elapsed";
      config.open_position = 0.7;
      config.closed_position = 0.0;
      config.open_effort = 5.0;
      config.close_effort = -5.0;
    }
    gripper->configure_gripper_action("gripper.target", config, 1'000'000'000);
    RetainedRos2ControlArmTransport arm;
    arm.adapter.action_name =
        prefix + "/arm_controller/follow_joint_trajectory";
    arm.adapter.state_topic = prefix + "/arm_controller/controller_state";
    arm.adapter.scale_topic = prefix + "/arm_controller/speed_scaling_input";
    arm.adapter.lifecycle_command_timeout_ns = 1'000'000'000;
    arm.adapter.lane_facts.joint_names = {"source_joint_1"};
    arm.adapter.lane_facts.supports_scale = true;
    arm.adapter.lane_facts.state_rate_hz = 100.0;
    arm.adapter.lane_facts.feedback_rate_hz = 100.0;
    arm.adapter.lane_facts.controller_update_rate_hz = 100.0;
    arm.compiled_joint_names = {"joint_1"};
    arm.measured_joint_state_lane = RetainedMeasuredJointStateLane{
        prefix + "/joint_states", 100,
        core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
        std::string(kMeasuredJointStateProfileId),
        core::StreamSeverityDTO::kFault, std::move(gripper_feedback_stream)};
    arm.controller = {prefix + "/controller_manager", "arm_controller",
                      "TestSystem"};
    if (controller_manager_gripper) {
      arm.gripper_controller = RetainedRos2ControlArmController{
          prefix + "/controller_manager", "gripper_controller", "TestSystem"};
    }
    static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
    const auto bound = handle->Bind(
        std::move(resources), clock, scheduler, std::move(arm),
        [this](std::shared_ptr<core::IExecutionPort> port) {
          core::ExecutionPortParticipantConfig config;
          config.stop.trip_authority = core::StateAuthorityClass::kCommanded;
          config.stop.stop_traj_delta_s = 0.1;
          config.stop.sample_period_s = 0.01;
          config.stop.replacement_start_allowance_s = 0.02;
          config.stop.hard_stop_completion_timeout_ns = 1'000'000'000;
          config.late_cycle_margin_s = 0.5;
          return std::make_shared<core::ExecutionPortParticipant>(
              motion, std::move(port), clock, scheduler,
              core::StopStageWaiter{[] { return core::WakeGeneration{}; },
        [](core::WakeGeneration, core::TimePoint, const std::stop_token &) {
                std::this_thread::sleep_for(1ms);
              }, {}},
              core::ExecutionPortParticipantStateAuthority{
                  &publication, [] { return core::Result<void>::Ok(); }},
              std::move(config));
        },
        std::move(gripper), motion, tool, owning_clock);
    if (!bound.ok())
      throw core::TypedError(bound.error());
  }
  std::shared_ptr<core::IClock> owning_clock;
  core::IClock &clock;
  SimpleScheduler scheduler;
  core::RuntimeParticipantBinding motion{ArmBinding()}, tool{GripperBinding()};
  core::ObservedRobotStatePublication publication{
      {"joint_1"},
      {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState,
          "commanded_state",
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}}};
  std::string prefix;
  fake::FakeJtc jtc;
  GripperControllerManager manager;
  ros2_control_execution::Ros2GripperCommandBackend *gripper_backend{};
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle =
      RetainedRos2ControlRuntimeHandle::Create();
};

// An Enable or Disable the gripper controller already
// satisfies succeeds at once; the controller manager would refuse the switch.
TEST(RetainedRos2ControlRuntimeHandleTest, AnAlreadySatisfiedGripperSwitchSendsNothing) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  GripperWorld world;
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::EndpointsSettled(*world.handle); }));
  // Until the switch service is discovered the request is not sent at all.
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->SwitchGripperController(true, {}, Soon()).outcome ==
           Outcome::kSucceeded;
  }));
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::GripperActive(*world.handle); }));
  const auto sent = world.manager.Requests().size();
  EXPECT_EQ(world.handle->SwitchGripperController(true, {}, Soon()).outcome,
            Outcome::kSucceeded);
  EXPECT_EQ(world.manager.Requests().size(), sent);
  // Prepare on the gripper this host enabled is refused, typed, nothing sent.
  const auto prepare_enabled = world.handle->PrepareGripperController({}, Soon());
  EXPECT_EQ(prepare_enabled.outcome, Outcome::kNotSent);
  ASSERT_TRUE(prepare_enabled.error.has_value());
  EXPECT_EQ(prepare_enabled.error->code, "component_enabled");
  EXPECT_EQ(world.manager.Requests().size(), sent);
  EXPECT_TRUE(Access::GripperActive(*world.handle));
  ASSERT_EQ(world.handle->SwitchGripperController(false, {}, Soon()).outcome,
            Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return !Access::GripperActive(*world.handle); }));
  EXPECT_EQ(world.handle->SwitchGripperController(false, {}, Soon()).outcome,
            Outcome::kSucceeded);
  EXPECT_EQ(world.manager.Requests().size(), sent + 1U);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     DisableCompletesWhileEpochRunsUnrelatedFiniteTask) {
  ArmWorld world;
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(
        *world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            Outcome::kSucceeded);
  const auto epoch =
      RetainedRos2ControlRuntimeHandleTestAccess::EpochResources(*world.handle);
  ASSERT_NE(epoch, nullptr);
  std::atomic<bool> task_running{false};
  std::jthread caller([&] {
    epoch->invoke([&] {
      task_running.store(true);
      std::this_thread::sleep_for(2s);
      task_running.store(false);
    });
  });
  ASSERT_TRUE(fake::WaitUntil([&] { return task_running.load(); }));
  const auto result = world.handle->DeactivateArmController({}, Soon());
  const bool finished_during_task = task_running.load();
  caller.join();
  ASSERT_EQ(result.outcome, Outcome::kSucceeded) << SwitchFailureText(result);
  EXPECT_TRUE(finished_during_task);
}

// OD-456: the reset writer's subscription count changing (a second
// subscriber joins the writer's topic), nothing else changing, marks the
// published Reset-position capability (F19) at its source: the publisher's
// matched event.
TEST(RetainedRos2ControlRuntimeHandleTest, TheResetWritersSubscriptionChangeMarksTheResetCapability) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  std::vector<core::ExecutionFactMarks::Mark> marks;
  static_cast<void>(core::execution_fact_marks().Take(marks));
  // A second subscriber on the writer's topic (the fake manager's process).
  const auto peer = world.manager.node()->create_subscription<std_msgs::msg::Float64MultiArray>(
      world.prefix + "/reset_writer/commands", rclcpp::QoS(1).reliable(),
      [](std_msgs::msg::Float64MultiArray::ConstSharedPtr) {});
  bool marked = false;
  ASSERT_TRUE(fake::WaitUntil([&] {
    static_cast<void>(core::execution_fact_marks().Take(marks));
    for (const auto &mark : marks)
      marked = marked || (mark.kinds & core::kFactMarkResetCapability) != 0U;
    return marked;
  }));
  EXPECT_TRUE(fake::WaitUntil([&] { return !world.handle->mock_reset_writer_inactive(); }));
}

// The controller process ended during a move and Recover started a new one: the
// ended process answers no cancel, so the next Enable neither sends another nor
// spends its time on the answer.
TEST(RetainedRos2ControlRuntimeHandleTest, EnableAfterAReplacedControllerProcessAwaitsNoCancel) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().controller_active; }));
  world.handle->InstallLateCancelJournalHook(
      world.handle.get(), [](std::uint64_t) { return core::Result<void>::Ok(); });
  core::TrajectoryDTO move;
  move.joint_names = {"joint_1"};
  move.waypoints = {{0.0, {0.0}, {0.0}, {0.0}}, {60.0, {0.4}, {0.0}, {0.0}}};
  const core::ControllerGoalId goal{core::OperationNumber(1U), 1U, 1U};
  const auto port = world.handle->current_port();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return port->Submit(goal, move, std::make_shared<core::ExecutionDispatchToken>(1U))
               .dispatch == core::ExecutionPortDispatch::kDispatched;
  }));
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto read = port->ReadGoal(goal);
    return read && read->accepted_stamp_ns.has_value();
  }));
  // As at a process's end: neither the goal's result nor a cancel's answer comes.
  world.jtc.HoldCancelAnswers(true);
  world.jtc.HoldResultOnDeactivate(true);
  world.manager.SetControllerActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.jtc.cancel_requests() == 1U; }));
  ASSERT_FALSE(world.handle->arm_activity().controller_active);
  world.handle->ReplaceControllerProcessFaultSource(
      [] { return std::optional<std::string>{}; },
      [] { return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(std::nullopt); });
  const auto enabled = world.handle->ActivateArmController({}, Soon());
  EXPECT_EQ(enabled.outcome, Outcome::kSucceeded) << (enabled.error ? enabled.error->code : "");
  EXPECT_NE(world.handle->current_port(), port);
  EXPECT_EQ(world.jtc.cancel_requests(), 1U);
  EXPECT_FALSE(world.handle->ReadObservation(world.clock.now()).guard_fault.has_value());
  world.jtc.HoldCancelAnswers(false);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     MockResetPublishesOnceAndRotatesBeforeSuccessorActivation) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return world.handle->arm_activity().controller_active; }));
  const auto predecessor = world.handle->current_port();
  std::vector<MockResetPositionPhase> phases;
  const auto reset = world.handle->ResetMockPosition(
      {}, [&](const auto &transition, const auto &) {
        phases.push_back(transition.phase);
        EXPECT_EQ(transition.predecessor_epoch,
                  core::ExecutionBindingEpoch(1U));
        if (transition.phase == MockResetPositionPhase::kSwitchingToWriter &&
            transition.switch_acknowledged) {
          EXPECT_TRUE(fake::WaitUntil(
              [&] { return world.handle->mock_reset_writer_active(); }));
        }
        if (transition.phase == MockResetPositionPhase::kSettingState &&
            transition.target_published) {
          EXPECT_TRUE(world.manager.writer_active());
          EXPECT_FALSE(predecessor->ReadReadiness().controller_bound);
          EXPECT_FALSE(transition.successor_epoch);
          EXPECT_TRUE(fake::WaitUntil(
              [&] { return world.manager.reset_commands().size() == 1U; }));
          EXPECT_EQ(world.manager.switch_requests(), 2U);
          // Publishing is only buffering; the owner must acknowledge actual
          // consumption before this callback permits writer deactivation.
          core::TrajectoryDTO hold;
          hold.joint_names = {"joint_1"};
          const core::ControllerGoalId key{
              core::ControllerGoalId{core::OperationNumber(901U), 1U, 1U}};
          EXPECT_EQ(predecessor->Submit(key, hold).refusal,
                    core::ExecutionPortRefusal::kNotReady);
          EXPECT_EQ(predecessor
                        ->Replace(key,
                                  (core::ControllerGoalId{core::OperationNumber(901U), 1U, 2U}),
                                  hold, core::ExecutionReplacementPurpose::kStop)
                        .refusal,
                    core::ExecutionPortRefusal::kNotReady);
          // Containment cancellation bypasses the pending-motion gate.
          const auto cancelled = predecessor->Cancel(key);
          if (cancelled.error) {
            EXPECT_FALSE(core::HasReason(*cancelled.error,
                                         core::ErrorReason::mock_reset_position_pending));
          }
        }
        if (transition.phase == MockResetPositionPhase::kSwitchingToJtc) {
          EXPECT_EQ(transition.successor_epoch,
                    core::ExecutionBindingEpoch(2U));
          if (!transition.switch_acknowledged) {
            EXPECT_EQ(world.handle->current_port(),
                      predecessor); // Authorization precedes rotation.
          } else {
            EXPECT_NE(world.handle->current_port(), predecessor);
            EXPECT_TRUE(fake::WaitUntil(
                [&] { return world.handle->mock_reset_successor_ready(); }));
          }
        }
        return core::Result<void>::Ok();
      });
  ASSERT_EQ(reset.outcome, Outcome::kSucceeded) << SwitchFailureText(reset);
  EXPECT_EQ(phases, (std::vector<MockResetPositionPhase>{
                        MockResetPositionPhase::kSwitchingToWriter,
                        MockResetPositionPhase::kSwitchingToWriter,
                        MockResetPositionPhase::kSettingState,
                        MockResetPositionPhase::kSettingState,
                        MockResetPositionPhase::kSwitchingToJtc,
                        MockResetPositionPhase::kSwitchingToJtc}));
  EXPECT_EQ(world.manager.reset_commands(),
            (std::vector<std::vector<double>>{{0.125}}));
  EXPECT_EQ(world.manager.switch_requests(), 3U);
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), 3U);
  EXPECT_EQ(switches[1].first, (std::vector<std::string>{"reset_writer"}));
  EXPECT_EQ(switches[1].second, (std::vector<std::string>{"arm_controller"}));
  EXPECT_EQ(switches[2].first, (std::vector<std::string>{"arm_controller"}));
  EXPECT_EQ(switches[2].second, (std::vector<std::string>{"reset_writer"}));
  EXPECT_TRUE(world.handle->current_port()->ReadReadiness().controller_bound);
  // A retained predecessor port stays readable after its epoch owner joins.
  EXPECT_FALSE(predecessor->ReadReadiness().controller_bound);
  EXPECT_FALSE(predecessor->ReadSample().has_value());
}

/// An enabled arm whose writer (with an echo topic, Isaac) is loaded inactive.
void EnableResetArm(ArmWorld &world) {
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().controller_active; }));
}

// On Isaac the same writer sequence runs; the write is acknowledged by
// the topic-based hardware sending the target on its joint commands topic
// (this test plays the hardware). A message without the target's joints is
// another robot's; the echo is read by joint name.
TEST(RetainedRos2ControlRuntimeHandleTest,
     IsaacResetAcknowledgesTheWriteOnTheHardwaresCommandEcho) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true, {}, {}, 3U, 100, true);
  EnableResetArm(world);
  const auto hardware = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_commands", rclcpp::QoS(1).reliable());
  const auto send = [&](std::vector<std::string> names, std::vector<double> positions) {
    sensor_msgs::msg::JointState message;
    message.name = std::move(names);
    message.position = std::move(positions);
    hardware->publish(message);
  };
  // The JTC's hold command, as the hardware sends it every cycle.
  ASSERT_TRUE(fake::WaitUntil([&] {
    send({"source_joint_1"}, {0.5});
    return world.handle->reset_command_echo().has_value();
  }));
  EXPECT_EQ(world.handle->reset_command_echo()->positions, (std::vector<double>{0.5}));

  std::vector<std::pair<MockResetPositionPhase, bool>> steps;
  std::uint64_t baseline = 0U;
  const auto reset = world.handle->ResetMockPosition(
      {}, [&](const auto &transition, const auto &) -> core::Result<void> {
        steps.emplace_back(transition.phase, transition.switch_acknowledged);
        if (transition.phase == MockResetPositionPhase::kSettingState) {
          if (!transition.target_published) {
            baseline = world.handle->reset_command_echo()->sequence;
            return core::Result<void>::Ok();
          }
          EXPECT_TRUE(world.manager.writer_active());
          EXPECT_TRUE(fake::WaitUntil(
              [&] { return world.manager.reset_commands().size() == 1U; }));
          const auto published_at = world.clock.now();
          const std::vector<double> target{0.125};
          const auto acknowledged = [&] {
            const auto echo = world.handle->reset_command_echo();
            return echo && host_detail::ExactResetCommandEcho(*echo, target, baseline,
                                                              published_at);
          };
          send({"other_joint"}, {0.125});
          EXPECT_FALSE(acknowledged());
          EXPECT_TRUE(fake::WaitUntil([&] {
            send({"other_joint", "source_joint_1"}, {9.0, world.manager.reset_commands().front().front()});
            return acknowledged();
          }));
        }
        if (transition.switch_acknowledged) {
          EXPECT_TRUE(fake::WaitUntil([&] {
            return transition.phase == MockResetPositionPhase::kSwitchingToWriter
                       ? world.handle->mock_reset_writer_active()
                       : world.handle->mock_reset_successor_ready();
          }));
        }
        return core::Result<void>::Ok();
      });
  ASSERT_EQ(reset.outcome, Outcome::kSucceeded) << SwitchFailureText(reset);
  using Phase = MockResetPositionPhase;
  EXPECT_EQ(steps, (std::vector<std::pair<Phase, bool>>{{Phase::kSwitchingToWriter, false},
                                                       {Phase::kSwitchingToWriter, true},
                                                       {Phase::kSettingState, false},
                                                       {Phase::kSettingState, false},
                                                       {Phase::kSwitchingToJtc, false},
                                                       {Phase::kSwitchingToJtc, true}}));
  // One publication of the Deployment's initial joints to the writer.
  EXPECT_EQ(world.manager.reset_commands(), (std::vector<std::vector<double>>{{0.125}}));
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), 3U);
  EXPECT_EQ(switches[1].first, (std::vector<std::string>{"reset_writer"}));
  EXPECT_EQ(switches[1].second, (std::vector<std::string>{"arm_controller"}));
  EXPECT_EQ(switches[2].first, (std::vector<std::string>{"arm_controller"}));
  EXPECT_EQ(switches[2].second, (std::vector<std::string>{"reset_writer"}));
  EXPECT_EQ(world.handle->reset_command_echo()->positions, (std::vector<double>{0.125}));
}

// The adapter declares `reset_position` with its writer; a switch the
// controller manager refuses ends the action failed as the component's
// refusal, the writer contained and no target sent.
TEST(Ros2ControlComponentAdapterTest, AResetWhoseSwitchIsRefusedFailsWithTheRefusal) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true, {}, {}, 3U, 100, true);
  EnableResetArm(world);
  Ros2ControlComponentAdapter adapter(
      world.handle, std::chrono::seconds(30),
      [](const auto &, const auto &) { return core::Result<void>::Ok(); });
  EXPECT_EQ(adapter.capabilities(),
            (std::vector<core::Capability>{core::Capability::kResetPosition}));
  world.manager.SetWriterActivationRefused(true);
  const auto failed = adapter.Run(core::ComponentAction::kResetPosition, {});
  EXPECT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(failed.error.has_value());
  // The handle's refusal (reason `ros2_control_activation_refused`) is the
  // component's refusal. The fake manager refuses without a message, so no
  // outside text rides along (the refusal itself is ManyForge's, typed).
  EXPECT_EQ(failed.error->code, "component_action_refused");
  EXPECT_EQ(failed.error->reason, core::ErrorReason::ros2_control_activation_refused);
  EXPECT_FALSE(failed.error->external_text.has_value());
  EXPECT_TRUE(world.manager.reset_commands().empty());
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), 3U);
  EXPECT_EQ(switches[1].first, (std::vector<std::string>{"reset_writer"}));
  EXPECT_TRUE(switches[2].first.empty());  // containment: the writer off
  EXPECT_EQ(switches[2].second, (std::vector<std::string>{"reset_writer"}));
  EXPECT_FALSE(world.manager.writer_active());
}

// A lifecycle switch's answer is awaited for the lifecycle
// action's remaining command time; one the controller manager accepts
// but never answers ends as an unknown effect, never a success.
struct UnansweredSwitchWorld final {
  UnansweredSwitchWorld() {
    world.handle->StartBackend();
    if (!fake::WaitUntil([&] {
          const auto activity = world.handle->arm_activity();
          return activity.observed && activity.controller_loaded &&
                 activity.hardware_active &&
                 RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(
                     *world.handle);
        }) ||
        !WaitForService<controller_manager_msgs::srv::SwitchController>(
            world.handle->node(), world.prefix + "/controller_manager/switch_controller", 10s))
      throw std::logic_error("no controller manager");
    world.manager.SetSwitchRepliesPaused(true);
  }
  ~UnansweredSwitchWorld() { world.manager.SetSwitchRepliesPaused(false); }

  [[nodiscard]] std::future<RetainedRos2ControlSwitchResult>
  Activate(const core::Duration remaining) {
    return std::async(std::launch::async, [this, remaining] {
      return world.handle->ActivateArmController(
          std::stop_token{}, std::chrono::steady_clock::now() + std::chrono::nanoseconds(remaining));
    });
  }

  ArmWorld world;
};

TEST(RetainedRos2ControlRuntimeHandleTest,
     LifecycleSwitchWithoutAnswerEndsUncertainAtTheTransactionBudget) {
  UnansweredSwitchWorld unanswered;
  const auto started = std::chrono::steady_clock::now();
  auto pending = unanswered.Activate(2'000'000'000); // 2 s remaining
  EXPECT_TRUE(fake::WaitUntil([&] { return unanswered.world.manager.reply_waiting(); }));
  const bool ended = pending.wait_for(10s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  unanswered.world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(ended);
  const auto outcome = pending.get();
  EXPECT_GE(elapsed, 1900ms);
  EXPECT_LT(elapsed, 8s);
  EXPECT_EQ(outcome.outcome, Outcome::kUncertain);
  ASSERT_TRUE(outcome.error.has_value());
  EXPECT_TRUE(core::HasReason(*outcome.error, core::ErrorReason::ros2_control_switch_timeout));
  // One request, never reported as a success (nothing is retried).
  EXPECT_EQ(unanswered.world.manager.switch_requests(), 1U);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     MockResetLostSwitchReplyNeverUsesActivityAsSuccess) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return world.handle->arm_activity().controller_active; }));
  world.manager.SetSwitchRepliesPaused(true);
  std::stop_source cancellation;
  std::atomic<bool> saw_positive_ack{false};
  auto operation = std::async(std::launch::async, [&] {
    return world.handle->ResetMockPosition(
        cancellation.get_token(),
        [&](const auto &transition, const auto &) {
          if (transition.switch_acknowledged)
            saw_positive_ack = true;
          return core::Result<void>::Ok();
        });
  });
  const bool dispatched =
      fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  EXPECT_TRUE(dispatched);
  EXPECT_TRUE(fake::WaitUntil(
      [&] { return world.handle->mock_reset_writer_active(); }));
  cancellation.request_stop();
  const bool answered = operation.wait_for(2s) == std::future_status::ready;
  EXPECT_TRUE(answered);
  // Release the fake before any fatal assertion, including failure teardown.
  world.manager.SetSwitchRepliesPaused(false);
  const auto reset = operation.get();
  EXPECT_EQ(reset.outcome, Outcome::kUncertain);
  EXPECT_FALSE(saw_positive_ack.load());
  EXPECT_TRUE(world.manager.reset_commands().empty());
  EXPECT_FALSE(world.handle->current_port()->ReadReadiness().controller_bound);
  ASSERT_TRUE(reset.error);
  // Robot position unknown is the uncertain outcome; the way out is the next
  // position reset (still pending), not a restart.
  EXPECT_TRUE(world.handle->mock_reset_position_pending());
}

TEST(
    RetainedRos2ControlRuntimeHandleTest,
    MockResetLostReplyHasTheStockOneSecondFaultBoundWithoutCallerCancellation) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return world.handle->arm_activity().controller_active; }));
  world.manager.SetSwitchRepliesPaused(true);
  std::atomic<bool> saw_positive_ack{false};
  auto operation = std::async(std::launch::async, [&] {
    return world.handle->ResetMockPosition(
        {}, [&](const auto &transition, const auto &) {
          if (transition.switch_acknowledged)
            saw_positive_ack = true;
          return core::Result<void>::Ok();
        });
  });
  const bool dispatched =
      fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  EXPECT_TRUE(dispatched);
  const bool bounded = operation.wait_for(3s) == std::future_status::ready;
  world.manager.SetSwitchRepliesPaused(
      false); // Unblock fake teardown even if the assertion fails.
  EXPECT_TRUE(bounded);
  const auto reset = operation.get();
  EXPECT_EQ(reset.outcome, Outcome::kUncertain);
  ASSERT_TRUE(reset.error);
  EXPECT_TRUE(core::HasReason(*reset.error, core::ErrorReason::ros2_control_switch_timeout));
  EXPECT_FALSE(saw_positive_ack.load());
  EXPECT_TRUE(world.manager.reset_commands().empty());
  EXPECT_FALSE(world.handle->current_port()->ReadReadiness().controller_bound);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     MockResetRefusesUnsupportedOrUnauthorizedBeforeEffects) {
  ArmWorld unsupported;
  EXPECT_EQ(unsupported.handle
                ->ResetMockPosition({},
                                    [](const auto &, const auto &) {
                                      return core::Result<void>::Ok();
                                    })
                .outcome,
            Outcome::kNotSent);
  EXPECT_EQ(unsupported.manager.switch_requests(), 0U);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->mock_reset_writer_inactive() &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return world.handle->arm_activity().controller_active; }));
  const auto reset =
      world.handle->ResetMockPosition({}, [](const auto &, const auto &) {
        return core::Result<void>::Err(core::MakeError(
            "execution_rejected", core::ErrorReason::resource_scope_busy));
      });
  EXPECT_EQ(reset.outcome, Outcome::kNotSent);
  EXPECT_TRUE(world.handle->current_port()->ReadReadiness().controller_bound);
  EXPECT_EQ(world.manager.switch_requests(), 1U);
  EXPECT_TRUE(world.manager.reset_commands().empty());
}

/// A step of a position reset: its phase and, for kSettingState,
/// `target_published`, else `switch_acknowledged`.
struct ResetStep final {
  MockResetPositionPhase phase;
  bool second;
};

/// The host's part of a position reset here: each acknowledged switch waits
/// for its observation, as the host's does; the step `fail_at` fails.
[[nodiscard]] MockResetPositionPhaseCallback ResetSteps(
    ArmWorld &world, std::optional<ResetStep> fail_at = std::nullopt,
    std::function<void(const MockResetPositionTransition &)> on_step = {}) {
  return [&world, fail_at, on_step](const MockResetPositionTransition &transition,
                                    const MockResetPositionStepDeadline &) -> core::Result<void> {
    if (transition.phase == MockResetPositionPhase::kContaining)
      return core::Result<void>::Ok();
    if (on_step) on_step(transition);
    const bool second = transition.phase == MockResetPositionPhase::kSettingState
                            ? transition.target_published
                            : transition.switch_acknowledged;
    if (fail_at && fail_at->phase == transition.phase && fail_at->second == second)
      return core::Result<void>::Err(core::MakeError(core::ErrorCode::kExecutionRejected, link::ErrorDetailsKernelRefusalT{}));
    if (transition.switch_acknowledged &&
        !fake::WaitUntil([&] {
          return transition.phase == MockResetPositionPhase::kSwitchingToWriter
                     ? world.handle->mock_reset_writer_active()
                     : world.handle->mock_reset_successor_ready();
        }, 900ms))
      return core::Result<void>::Err(core::MakeError(core::ErrorCode::kExecutionRejected, link::ErrorDetailsKernelRefusalT{}));
    return core::Result<void>::Ok();
  };
}

/// The arm's port refuses motion because a position reset is pending (an
/// empty trajectory is never dispatched either way).
[[nodiscard]] bool MotionRefusedForPendingReset(ArmWorld &world) {
  core::TrajectoryDTO empty;
  empty.joint_names = {"joint_1"};
  const auto submitted = world.handle->current_port()->Submit(
      core::ControllerGoalId{core::OperationNumber(902U), 1U, 1U}, empty);
  if (!submitted.error) return false;
  return core::HasReason(*submitted.error, core::ErrorReason::mock_reset_position_pending);
}

/// The state one clean position reset leaves: trajectory controller active
/// and bound, writer inactive, no reset pending, motion admitted.
void ExpectCleanResetEnd(ArmWorld &world) {
  EXPECT_FALSE(world.handle->mock_reset_position_pending());
  EXPECT_FALSE(world.manager.writer_active());
  EXPECT_TRUE(fake::WaitUntil([&] {
    return world.handle->arm_activity().controller_active &&
           world.handle->mock_reset_writer_inactive();
  }));
  EXPECT_TRUE(world.handle->current_port()->ReadReadiness().controller_bound);
  EXPECT_FALSE(MotionRefusedForPendingReset(world));
  ASSERT_FALSE(world.manager.reset_commands().empty());
  EXPECT_EQ(world.manager.reset_commands().back(), (std::vector<double>{0.125}));
}

using Names = std::vector<std::string>;
using Switch = std::pair<Names, Names>;

struct InterruptedReset final {
  const char *name;
  ResetStep at;
  /// Whether the interrupted run left the reset pending.
  bool pending;
  /// Whether the interrupted run published the target.
  bool published;
  /// The rerun's first switch: only what the interrupted run left otherwise.
  Switch rerun_switch;
};

class InterruptedResetTest
    : public ::testing::TestWithParam<std::tuple<InterruptedReset, bool>> {};

// A reset interrupted at any step leaves it pending; the next reset runs all
// its steps from the controller state left and ends as one clean reset does.
TEST_P(InterruptedResetTest, TheNextResetRunsAllStepsAndEndsClean) {
  const auto &[point, isaac] = GetParam();
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true, {}, {}, 3U, 100, isaac);
  EnableResetArm(world);
  const auto interrupted = world.handle->ResetMockPosition({}, ResetSteps(world, point.at));
  ASSERT_NE(interrupted.outcome, Outcome::kSucceeded);
  EXPECT_EQ(world.handle->mock_reset_position_pending(), point.pending);
  EXPECT_EQ(MotionRefusedForPendingReset(world), point.pending);
  EXPECT_FALSE(world.manager.writer_active());
  const auto sent = world.manager.switch_history().size();
  const std::size_t published = point.published ? 1U : 0U;

  const auto rerun = world.handle->ResetMockPosition({}, ResetSteps(world));
  ASSERT_EQ(rerun.outcome, Outcome::kSucceeded) << SwitchFailureText(rerun);
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), sent + 2U);
  EXPECT_EQ(switches[sent], point.rerun_switch);
  EXPECT_EQ(switches[sent + 1U], (Switch{{"arm_controller"}, {"reset_writer"}}));
  EXPECT_TRUE(fake::WaitUntil(
      [&] { return world.manager.reset_commands().size() == published + 1U; }));
  ExpectCleanResetEnd(world);
}

INSTANTIATE_TEST_SUITE_P(
    EveryStep, InterruptedResetTest,
    ::testing::Combine(
        ::testing::Values(
            // Before the first switch: nothing changed, nothing pending.
            InterruptedReset{"BeforeWriterSwitch", {MockResetPositionPhase::kSwitchingToWriter, false},
                             false, false, {{"reset_writer"}, {"arm_controller"}}},
            // Writer on, trajectory controller off; containment switches the writer off.
            InterruptedReset{"AfterWriterSwitch", {MockResetPositionPhase::kSwitchingToWriter, true},
                             true, false, {{"reset_writer"}, {}}},
            InterruptedReset{"BeforePublish", {MockResetPositionPhase::kSettingState, false},
                             true, false, {{"reset_writer"}, {}}},
            InterruptedReset{"AfterPublishBeforeSample", {MockResetPositionPhase::kSettingState, true},
                             true, true, {{"reset_writer"}, {}}},
            InterruptedReset{"BeforeSwitchBack", {MockResetPositionPhase::kSwitchingToJtc, false},
                             true, true, {{"reset_writer"}, {}}},
            // Switched back: trajectory controller on, writer off, unbound.
            InterruptedReset{"AfterSwitchBack", {MockResetPositionPhase::kSwitchingToJtc, true},
                             true, true, {{"reset_writer"}, {"arm_controller"}}}),
        ::testing::Bool()),
    [](const auto &info) {
      return std::string(std::get<0>(info.param).name) +
             (std::get<1>(info.param) ? "Isaac" : "Mock");
    });

// A writer the interrupted run left active (its containment never took
// effect) is not switched again: the rerun starts at its observation.
TEST(RetainedRos2ControlRuntimeHandleTest, ResetRerunKeepsAWriterLeftActive) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  EnableResetArm(world);
  ASSERT_NE(world.handle
                ->ResetMockPosition({}, ResetSteps(world, ResetStep{
                                                     MockResetPositionPhase::kSettingState, false}))
                .outcome,
            Outcome::kSucceeded);
  world.manager.SetControllerActivity(false, true);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->mock_reset_writer_active(); }));
  const auto sent = world.manager.switch_history().size();
  const auto rerun = world.handle->ResetMockPosition({}, ResetSteps(world));
  ASSERT_EQ(rerun.outcome, Outcome::kSucceeded) << SwitchFailureText(rerun);
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), sent + 1U);
  EXPECT_EQ(switches[sent], (Switch{{"arm_controller"}, {"reset_writer"}}));
  ExpectCleanResetEnd(world);
}

// A Stop during the rerun interrupts it again, at once, and leaves the same
// retriable state; the next reset completes.
TEST(RetainedRos2ControlRuntimeHandleTest, StopDuringResetRerunLeavesItRetriable) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  EnableResetArm(world);
  ASSERT_NE(world.handle
                ->ResetMockPosition({}, ResetSteps(world, ResetStep{
                                                     MockResetPositionPhase::kSwitchingToJtc, true}))
                .outcome,
            Outcome::kSucceeded);
  // Stopped before the publication.
  std::stop_source stop;
  const auto stopped = world.handle->ResetMockPosition(
      stop.get_token(), ResetSteps(world, std::nullopt, [&](const auto &transition) {
        if (transition.phase == MockResetPositionPhase::kSettingState) stop.request_stop();
      }));
  ASSERT_NE(stopped.outcome, Outcome::kSucceeded);
  ASSERT_TRUE(stopped.error);
  EXPECT_TRUE(core::HasReason(*stopped.error, core::ErrorReason::mock_reset_position_cancelled));
  EXPECT_TRUE(world.handle->mock_reset_position_pending());
  EXPECT_TRUE(MotionRefusedForPendingReset(world));
  // The Stop also ends the containment's wait; its switch still lands.
  ASSERT_TRUE(fake::WaitUntil([&] {
    return !world.manager.writer_active() && !world.handle->mock_reset_writer_active();
  }));
  // Stopped while the controller manager holds the rerun's switch answer.
  world.manager.SetSwitchRepliesPaused(true);
  std::stop_source held;
  auto pending = std::async(std::launch::async, [&] {
    return world.handle->ResetMockPosition(held.get_token(), ResetSteps(world));
  });
  const bool dispatched = fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  held.request_stop();
  const bool ended = pending.wait_for(2s) == std::future_status::ready;
  world.manager.SetSwitchRepliesPaused(false);
  EXPECT_TRUE(dispatched);
  EXPECT_TRUE(ended);
  EXPECT_EQ(pending.get().outcome, Outcome::kUncertain);
  EXPECT_TRUE(world.handle->mock_reset_position_pending());
  ASSERT_TRUE(fake::WaitUntil([&] {
    return !world.manager.writer_active() && !world.handle->mock_reset_writer_active();
  }));
  const auto last = world.handle->ResetMockPosition({}, ResetSteps(world));
  ASSERT_EQ(last.outcome, Outcome::kSucceeded) << SwitchFailureText(last);
  ExpectCleanResetEnd(world);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     SharedUnitPeerReplacementAndAddPreserveTheSurvivorsOriginalOwner) {
  ArmWorld survivor;
  auto peer_value = ArmBinding().value();
  peer_value.controllable_component_id = core::ControllableComponentId("robot_2");
  peer_value.resources.front().resource_id = core::ResourceId("peer.joint.1");
  peer_value.control_path->control_domain_id = core::ControlDomainId("domain.peer");
  peer_value.control_path->control_binding_id = core::ControlBindingId("binding.peer");
  peer_value.control_path->provider_instance_id = core::ProviderInstanceId("provider.peer");
  peer_value.control_path->state_authority_id = core::StateAuthorityId("state.peer");
  auto peer_binding = core::verify_runtime_participant_binding(peer_value);
  ASSERT_TRUE(peer_binding.ok());
  auto peer = std::make_unique<ArmWorld>("arm_controller", nullptr, peer_binding.value());
  const auto port = survivor.handle->current_port();
  const auto participant = survivor.handle->participant();
  const auto readiness = port->ReadReadiness();

  // Replace the peer occurrence inside the same shared runtime unit. This
  // must not rewrite the survivor's component/provider epoch or live port.
  auto retired_peer = std::move(peer);
  const auto replaced_peer_port = retired_peer->handle->current_port();
  peer = std::make_unique<ArmWorld>("arm_controller", nullptr, peer_binding.value());
  EXPECT_NE(peer->handle->current_port(), replaced_peer_port);
  EXPECT_NE(peer->handle, retired_peer->handle);
  auto candidate_value = survivor.binding.value();
  candidate_value.retained_bundle_id = core::RetainedBundleId("replace.bundle");
  candidate_value.graph_revision = core::GraphRevision("replace.graph");
  candidate_value.control_path->active_control_configuration_generation =
      core::ActiveControlConfigurationGeneration(3U);
  auto candidate = core::verify_runtime_participant_binding(candidate_value);
  ASSERT_TRUE(candidate.ok());
  // This is an ordinary route publication, not a product-only reseal. The
  // existing strict predicate correctly distinguishes generation 1 -> 3.
  EXPECT_EQ(retained_product_reseal_physical_owner_difference(
                survivor.binding, candidate.value()),
            "control_path.active_control_configuration_generation");
  EXPECT_FALSE(retained_bindings_preserve_physical_owner_after_product_reseal(
      survivor.binding, candidate.value()));
  auto rebound = survivor.handle->RebindMotionRoute(candidate.value(), {});
  ASSERT_TRUE(rebound.ok()) << core::ErrorJson(rebound.error());
  EXPECT_TRUE(survivor.handle->OwnsBinding(candidate.value()));
  EXPECT_TRUE(survivor.handle->OwnsBackend(participant.get(), candidate.value(), std::nullopt));
  EXPECT_EQ(survivor.handle->current_port(), port);
  EXPECT_EQ(port->ReadReadiness(), readiness);
  EXPECT_TRUE(peer->handle->OwnsBinding(peer_binding.value()));

  // Remove/Add the peer again. The real candidate route generation is
  // retained, while the survivor still names its original occurrence.
  peer.reset();
  peer = std::make_unique<ArmWorld>("arm_controller", nullptr, peer_binding.value());
  const auto replaced_binding = candidate.value();
  candidate_value.retained_bundle_id = core::RetainedBundleId("add.bundle");
  candidate_value.graph_revision = core::GraphRevision("add.graph");
  candidate_value.control_path->active_control_configuration_generation =
      core::ActiveControlConfigurationGeneration(4U);
  candidate = core::verify_runtime_participant_binding(candidate_value);
  ASSERT_TRUE(candidate.ok());
  rebound = survivor.handle->RebindMotionRoute(candidate.value(), {});
  ASSERT_TRUE(rebound.ok()) << core::ErrorJson(rebound.error());
  EXPECT_TRUE(survivor.handle->OwnsBinding(candidate.value()));
  EXPECT_FALSE(survivor.handle->OwnsBinding(replaced_binding));
  EXPECT_EQ(survivor.handle->current_port(), port);
  EXPECT_EQ(survivor.handle->participant(), participant);
  EXPECT_EQ(port->ReadReadiness(), readiness);
  EXPECT_EQ(survivor.manager.switch_requests(), 0U);
  EXPECT_EQ(peer->manager.switch_requests(), 0U);

  // Route-generation permission never crosses the survivor's owner epoch,
  // active configuration identity, physical component, or selected route.
  const std::vector<std::pair<std::string, std::function<void(core::RuntimeParticipantBindingDTO &)>>>
      foreign_facts{
          {"control_path.provider_runtime_epoch", [](auto &value) {
             value.control_path->provider_runtime_epoch = core::RuntimeEpoch("foreign.epoch");
             value.runtime_unit_epochs.front().runtime_epoch = core::RuntimeEpoch("foreign.epoch");
           }},
          {"control_path.active_control_configuration_id", [](auto &value) {
             value.control_path->active_control_configuration_id =
                 core::ActiveControlConfigurationId("foreign.configuration");
           }},
          {"controllable_component_id", [](auto &value) {
             value.controllable_component_id = core::ControllableComponentId("robot_2");
           }},
          {"control_path.control_route_id", [](auto &value) {
             value.control_path->control_route_id = core::ControlRouteId("foreign.route");
           }}};
  for (const auto &[field, mutate] : foreign_facts) {
    SCOPED_TRACE(field);
    auto foreign_value = candidate.value().value();
    mutate(foreign_value);
    auto foreign = core::verify_runtime_participant_binding(std::move(foreign_value));
    ASSERT_TRUE(foreign.ok());
    const auto refused = survivor.handle->RebindMotionRoute(foreign.value(), {});
    ASSERT_FALSE(refused.ok());
    // The differing binding field is the typed problem's path.
    const auto *problem =
        core::DetailsOf<link::ErrorDetailsValidationProblemT>(refused.error());
    ASSERT_NE(problem, nullptr);
    ASSERT_TRUE(problem->problem);
    EXPECT_EQ(problem->problem->path, field);
    EXPECT_TRUE(survivor.handle->OwnsBinding(candidate.value()));
    EXPECT_EQ(survivor.handle->current_port(), port);
  }
  // The publication owner's existing rollback also retains the exact old
  // generation; no adapter activation/epoch rotation occurs here.
  EXPECT_TRUE(survivor.handle->RebindMotionRoute(survivor.binding, {}).ok());
  EXPECT_TRUE(survivor.handle->OwnsBinding(survivor.binding));
  EXPECT_EQ(survivor.handle->current_port(), port);
}

// --- Controller statistics monitor (observed statistics only)

[[nodiscard]] pal_statistics_msgs::msg::Statistics
Statistics(const std::vector<std::pair<std::string, double>> &values) {
  pal_statistics_msgs::msg::Statistics message;
  for (const auto &[name, value] : values) {
    pal_statistics_msgs::msg::Statistic statistic;
    statistic.name = name;
    statistic.value = value;
    message.statistics.push_back(statistic);
  }
  return message;
}

TEST(RetainedControllerStatisticsMonitorTest, ReportsSinceActivationWorstPeriodAndItsLatenessOncePerActivation) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1'000'000'000);
  std::vector<double> late;
  RetainedControllerStatisticsMonitor monitor(
      {"/cm", "arm_controller", 100.0}, clock,
      [&](const double worst_period_s, const double margin_s) {
        EXPECT_DOUBLE_EQ(margin_s, 0.02);
        late.push_back(worst_period_s);
      });
  auto snapshot = monitor.Read();
  EXPECT_FALSE(snapshot.observed);
  EXPECT_DOUBLE_EQ(snapshot.warning_margin_period_s, 0.02);  // two 10 ms periods
  EXPECT_FALSE(snapshot.receipt_age_ns.has_value());

  // Within the margin: 95 Hz worst since activation (10.5 ms).
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 95.0},
                              {"arm_controller.stats/periodicity/sample_count", 1200.0},
                              {"other_controller.stats/periodicity/min", 1.0}}),
                  clock->now());
  clock->advance(5'000'000);
  snapshot = monitor.Read();
  EXPECT_TRUE(snapshot.observed);
  EXPECT_DOUBLE_EQ(*snapshot.since_activation_min_hz, 95.0);
  EXPECT_DOUBLE_EQ(*snapshot.since_activation_worst_period_s, 1.0 / 95.0);
  EXPECT_DOUBLE_EQ(*snapshot.since_activation_sample_count, 1200.0);
  EXPECT_EQ(*snapshot.receipt_age_ns, 5'000'000);
  EXPECT_EQ(snapshot.observed_statistics_updates, 1U);
  EXPECT_EQ(snapshot.observed_updates_beyond_margin, 0U);
  EXPECT_TRUE(late.empty());

  // Beyond the margin (40 Hz: 25 ms > 20 ms). The statistic is the worst
  // period since activation, so it stays there: reported once, not at its
  // repetitions nor at a worse one of the same activation.
  for (int update = 0; update < 5; ++update) {
    monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 40.0}}), clock->now());
    clock->advance(100'000'000);
  }
  ASSERT_EQ(late.size(), 1U);
  EXPECT_DOUBLE_EQ(late.front(), 1.0 / 40.0);
  clock->advance(1'000'000'000);
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 40.0}}), clock->now());
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 30.0}}), clock->now());
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 30.0}}), clock->now());
  EXPECT_EQ(late.size(), 1U);
  snapshot = monitor.Read();
  EXPECT_EQ(snapshot.observed_statistics_updates, 9U);
  EXPECT_EQ(snapshot.observed_updates_beyond_margin, 8U);
  EXPECT_DOUBLE_EQ(*snapshot.since_activation_worst_period_s, 1.0 / 30.0);

  // After a reactivation the controller manager resets the collector: no
  // cycle yet (NaN) clears the worst period instead of keeping an old one,
  // and a slow cycle of the new activation is reported again.
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min",
                               std::numeric_limits<double>::quiet_NaN()}}),
                  clock->now());
  EXPECT_FALSE(monitor.Read().since_activation_worst_period_s.has_value());
  monitor.Observe(Statistics({{"arm_controller.stats/periodicity/min", 40.0}}), clock->now());
  EXPECT_EQ(late.size(), 2U);
  EXPECT_THROW(RetainedControllerStatisticsMonitor({"/cm", "arm_controller", 0.0}, clock, {}),
               std::invalid_argument);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     ControllerStatisticsAreObservedFromTheControllerManagerWithoutTimingAuthority) {
  testing_support::ScopedHostErrorHistory history;
  ArmWorld world;
  EXPECT_FALSE(world.handle->controller_statistics().has_value());
  world.handle->StartBackend();
  // A stand-in for the controller manager's statistics publisher.
  const auto publisher = world.manager.node()->create_publisher<pal_statistics_msgs::msg::Statistics>(
      world.prefix + "/controller_manager/statistics/full", rclcpp::QoS(10));
  ASSERT_TRUE(fake::WaitUntil([&] {
    publisher->publish(Statistics({{"arm_controller.stats/periodicity/min", 40.0},
                                   {"arm_controller.stats/periodicity/sample_count", 300.0}}));
    const auto observed = world.handle->controller_statistics();
    return observed.has_value() && observed->observed_statistics_updates >= 3U;
  }));
  const auto observed = world.handle->controller_statistics();
  ASSERT_TRUE(observed.has_value());
  EXPECT_EQ(observed->controller_name, "arm_controller");
  EXPECT_DOUBLE_EQ(*observed->since_activation_min_hz, 40.0);
  EXPECT_DOUBLE_EQ(*observed->since_activation_worst_period_s, 0.025);
  EXPECT_DOUBLE_EQ(*observed->since_activation_sample_count, 300.0);
  EXPECT_GE(observed->observed_updates_beyond_margin, 3U);
  ASSERT_TRUE(observed->receipt_age_ns.has_value());
  EXPECT_LT(*observed->receipt_age_ns, 2'000'000'000);
  // The late cycle is one History record of its activation, not one per update.
  ASSERT_EQ(history->count(HostErrorReport::Kind::kOccurred, "controller_cycle_late"), 1U);
  const auto reports = history->reports();
  const auto *late = core::DetailsOf<link::ErrorDetailsHostEventT>(reports.front().error);
  ASSERT_NE(late, nullptr);
  EXPECT_FALSE(late->component_id.empty());
  EXPECT_DOUBLE_EQ(late->worst_period_s.value_or(0.0), 0.025);
  // Monitor only: the port's controller-period facts stay absent.
  const auto timing = world.handle->current_port()->ReadTiming();
  EXPECT_FALSE(timing.period_mean_s.has_value());
  EXPECT_FALSE(timing.period_min_s.has_value());
  EXPECT_FALSE(timing.period_max_s.has_value());
  EXPECT_FALSE(timing.period_stddev_s.has_value());
}

// Use the production constructor over the fixture's sealed physical binding
// and its explicit test lane budget, rather than invent a second provider.
[[nodiscard]] core::MeasuredStateSourceDescriptor
MeasuredSourceDescriptor(const core::RuntimeParticipantBinding &binding,
                         const std::string &prefix, core::Duration budget_ns = 100) {
  const auto &path = *binding.value().control_path;
  core::ActiveControlConfigurationDTO configuration{
      path.active_control_configuration_id,
      path.control_domain_id,
      path.control_domain_revision,
      {{path.control_binding_id, path.control_binding_revision,
        path.control_route_id}},
      path.activation_set_id,
      path.controller_topology_id,
      path.topology_revision,
      path.provider_runtime_unit_id,
      path.provider_runtime_epoch,
      1U,
      {},
      path.active_control_configuration_generation,
      core::ActiveControlConfigurationStateDTO::kReconciled};
  const auto descriptor = make_retained_ros2_control_measured_state_descriptor(
      binding, configuration,
      RetainedMeasuredJointStateLane{
          prefix + "/joint_states", budget_ns,
          core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
          std::string(kMeasuredJointStateProfileId),
          core::StreamSeverityDTO::kFault, std::nullopt});
  if (!descriptor.ok())
    throw core::TypedError(descriptor.error());
  return descriptor.value();
}

[[nodiscard]] core::MeasuredStateSourceDescriptor
MeasuredSourceDescriptor(const ArmWorld &world) {
  return MeasuredSourceDescriptor(world.binding, world.prefix);
}

[[nodiscard]] core::RuntimeParticipantBinding
MeasuredRouteSuccessor(const core::RuntimeParticipantBinding &binding) {
  auto value = binding.value();
  auto &path = *value.control_path;
  path.active_control_configuration_id =
      core::ActiveControlConfigurationId("active.successor");
  path.control_route_id = core::ControlRouteId("route.successor");
  path.control_binding_revision =
      core::ControlBindingRevision("binding-successor-revision");
  path.activation_set_id = core::ActivationSetId("activation.successor");
  path.active_control_configuration_generation =
      core::ActiveControlConfigurationGeneration(2U);
  auto candidate = core::verify_runtime_participant_binding(std::move(value));
  if (!candidate.ok())
    throw core::TypedError(candidate.error());
  return std::move(candidate.value());
}

// Audit 3.2: after the owner starts, the measured subscription is created by
// the owner (`invoke_creation`), and the handle's facts lock is not held
// while the creation waits for it.
TEST(RetainedRos2ControlRuntimeHandle,
     MeasuredSubscriptionIsCreatedOnTheRunningOwnerWithoutTheHandleLock) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  GripperWorld world(true, clock);
  const auto motion = MeasuredSourceDescriptor(world.motion, world.prefix);
  const auto tool = MeasuredSourceDescriptor(world.tool, world.prefix);
  world.handle->StartBackend();
  const auto owner = RetainedRos2ControlRuntimeHandleTestAccess::MachineOwner(*world.handle);
  ASSERT_TRUE(owner && owner->started());
  // Occupy the owner so a creation dispatched to it must wait.
  std::promise<void> entered;
  std::promise<void> release;
  const auto released = release.get_future().share();
  std::thread occupant([&] {
    owner->invoke([&] {
      entered.set_value();
      released.wait();
    });
  });
  entered.get_future().wait();
  auto staged = std::async(std::launch::async, [&] {
    return world.handle->StageMeasuredStateSources({motion, tool}, clock, world.motion,
                                                   world.tool);
  });
  EXPECT_EQ(staged.wait_for(200ms), std::future_status::timeout)
      << "the subscription was created off the owner";
  // The facts lock is free while the creation waits on the owner.
  EXPECT_EQ(world.handle->node(), owner->node());
  release.set_value();
  occupant.join();
  const auto result = staged.get();
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value());
  const auto arm_reader = result.value()->readers()[0];
  result.value()->EnablePublication();
  auto publisher =
      world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
          world.prefix + "/joint_states", rclcpp::QoS(1));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return publisher->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.name = {"source_gripper_joint", "source_joint_1"};
  message.position = {0.025, 0.25};
  publisher->publish(message);
  const auto &arm_query = motion.publication.query_context;
  EXPECT_TRUE(fake::WaitUntil(
      [&] { return arm_reader->current_state(arm_query, 1000).ok(); }));
}

// A measured subscription ROS will not create leaves the component running
// without its measured state: no refusal, one History record with the cause.
TEST(RetainedRos2ControlRuntimeHandle, AMeasuredSubscriptionThatCannotBeMadeIsReportedWithItsCause) {
  testing_support::ScopedHostErrorHistory history;
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  GripperWorld world(true, clock);
  const auto motion = MeasuredSourceDescriptor(world.motion, world.prefix);
  const auto tool = MeasuredSourceDescriptor(world.tool, world.prefix);
  world.handle->StartBackend();
  RetainedRos2ControlRuntimeHandleTestAccess::MachineOwner(*world.handle)->quiesce();
  const auto staged = world.handle->StageMeasuredStateSources({motion, tool}, clock, world.motion,
                                                              world.tool);
  ASSERT_TRUE(staged.ok()) << core::ErrorJson(staged.error());
  EXPECT_FALSE(staged.value());
  ASSERT_EQ(history->count(HostErrorReport::Kind::kOccurred,
                           "configured_robot_measured_state_unavailable"),
            1U);
  const auto reports = history->reports();
  const auto &report = *std::find_if(reports.begin(), reports.end(), [](const auto &one) {
    return one.error.code == "configured_robot_measured_state_unavailable";
  });
  const auto component = world.motion.value().controllable_component_id.value();
  const auto *details = core::DetailsOf<link::ErrorDetailsComponentReferenceT>(report.error);
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->component_id, component);
  EXPECT_EQ(details->missing, world.prefix + "/joint_states");
  EXPECT_TRUE(report.source.has_value());
  // One key per component: History keeps a repeat in the same episode.
  EXPECT_EQ(report.key, "measured_source:" + component);
}

TEST(RetainedRos2ControlRuntimeHandle,
     MeasuredSourceCoversActualArmAndToolCoordinates) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  GripperWorld world(true, clock);
  const auto motion = MeasuredSourceDescriptor(world.motion, world.prefix);
  const auto tool = MeasuredSourceDescriptor(world.tool, world.prefix);
  const auto staged = world.handle->StageMeasuredStateSources(
      {motion, tool}, clock, world.motion, world.tool);
  ASSERT_TRUE(staged.ok()) << core::ErrorJson(staged.error());
  ASSERT_EQ(staged.value()->readers().size(), 2U);
  const auto arm_reader = staged.value()->readers()[0];
  const auto tool_reader = staged.value()->readers()[1];
  staged.value()->EnablePublication();
  auto publisher =
      world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
          world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return publisher->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.name = {"source_gripper_joint", "source_joint_1"};
  message.position = {0.025, 0.25};
  publisher->publish(message);
  const auto &arm_query = motion.publication.query_context;
  const auto &tool_query = tool.publication.query_context;
  ASSERT_TRUE(fake::WaitUntil([&] {
    return arm_reader->current_state(arm_query, 1000).ok() &&
           tool_reader->current_state(tool_query, 1000).ok();
  }));
  EXPECT_DOUBLE_EQ(
      std::get<core::AngularPositionDTO>(
          arm_reader->current_state(arm_query, 1000).value().positions[0])
          .value_rad,
      0.25);
  EXPECT_DOUBLE_EQ(
      std::get<core::LinearPositionDTO>(
          tool_reader->current_state(tool_query, 1000).value().positions[0])
          .value_m,
      0.025);
  EXPECT_FALSE(arm_reader->current_state(tool_query, 1000).ok());
  EXPECT_FALSE(tool_reader->current_state(arm_query, 1000).ok());
  const auto candidate_motion = MeasuredRouteSuccessor(world.motion);
  const auto candidate_tool = MeasuredRouteSuccessor(world.tool);
  const auto next_motion =
      MeasuredSourceDescriptor(candidate_motion, world.prefix);
  const auto next_tool = MeasuredSourceDescriptor(candidate_tool, world.prefix);
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({next_motion, next_tool}, clock,
                                               candidate_motion, std::nullopt)
                   .ok());
  auto foreign_tool_value = candidate_tool.value();
  foreign_tool_value.control_path->provider_instance_id =
      core::ProviderInstanceId("foreign.tool.provider");
  const auto foreign_tool =
      core::verify_runtime_participant_binding(std::move(foreign_tool_value));
  ASSERT_TRUE(foreign_tool.ok());
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({next_motion, next_tool}, clock,
                                               candidate_motion,
                                               foreign_tool.value())
                   .ok());
  const auto successor = world.handle->StageMeasuredStateSources(
      {next_motion, next_tool}, clock, candidate_motion, candidate_tool);
  ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  const auto next_arm_reader = successor.value()->readers()[0];
  const auto next_tool_reader = successor.value()->readers()[1];
  EXPECT_TRUE(world.handle->OwnsBinding(world.motion));
  EXPECT_TRUE(world.handle->OwnsBinding(world.tool));
  EXPECT_FALSE(world.handle->OwnsBinding(candidate_motion));
  EXPECT_FALSE(world.handle->OwnsBinding(candidate_tool));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return publisher->get_subscription_count() == 2U; }));
  clock->set(1050);
  message.name = {"source_joint_1"};
  message.position = {0.5};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto envelope = tool_reader->publication(
        tool_query.control_binding_id, tool_query.control_binding_revision);
    return envelope.ok() && envelope.value().received_timestamp_ns == 1050;
  }));
  EXPECT_TRUE(arm_reader->current_state(arm_query, 1050).ok());
  EXPECT_FALSE(tool_reader->current_state(tool_query, 1050).ok());
  const auto &next_arm_query = next_motion.publication.query_context;
  const auto &next_tool_query = next_tool.publication.query_context;
  EXPECT_FALSE(next_arm_reader->current_state(next_arm_query, 1050).ok());
  EXPECT_FALSE(next_tool_reader->current_state(next_tool_query, 1050).ok());
  successor.value()->EnablePublication();
  EXPECT_FALSE(next_arm_reader->current_state(next_arm_query, 1050).ok());
  EXPECT_FALSE(next_tool_reader->current_state(next_tool_query, 1050).ok());
  clock->set(1075);
  message.name = {"source_gripper_joint", "source_joint_1"};
  message.position = {0.04, 0.75};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] {
    return next_arm_reader->current_state(next_arm_query, 1075).ok() &&
           next_tool_reader->current_state(next_tool_query, 1075).ok();
  }));
  EXPECT_FALSE(next_arm_reader->current_state(arm_query, 1075).ok());
  EXPECT_FALSE(next_tool_reader->current_state(tool_query, 1075).ok());
  EXPECT_TRUE(world.handle->OwnsBinding(world.motion));
  EXPECT_TRUE(world.handle->OwnsBinding(world.tool));
  EXPECT_TRUE(world.manager.Requests().empty());
}

TEST(RetainedRos2ControlRuntimeHandle,
     MockGripperFeedbackStreamRidesTheMeasuredLane) {
  // A Mock gripper's `gripper_feedback` stream is declared with the
  // measured lane (its row defaults) and recorded by every JointState that
  // carries the gripper joint.
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  GripperWorld world(true, clock, true,
                     core::StreamDeclarationDTO{
                         "gripper_feedback", 1'500'000'000,
                         core::StreamSeverityDTO::kWarning,
                         core::StreamTimestampSourceDTO::kMessageStamp});
  const auto motion = MeasuredSourceDescriptor(world.motion, world.prefix);
  const auto tool = MeasuredSourceDescriptor(world.tool, world.prefix);
  const auto staged = world.handle->StageMeasuredStateSources(
      {motion, tool}, clock, world.motion, world.tool);
  ASSERT_TRUE(staged.ok()) << core::ErrorJson(staged.error());
  const auto arm_reader = staged.value()->readers()[0];
  const auto tool_reader = staged.value()->readers()[1];
  staged.value()->EnablePublication();
  const auto gripper_stream = [&]() -> std::optional<core::StreamHealthDTO> {
    for (const auto &stream : host_component_stream_health()->Read(
             world.tool.value().controllable_component_id))
      if (stream.stream_id == "gripper_feedback") return stream;
    return std::nullopt;
  };
  const auto declared = gripper_stream();
  ASSERT_TRUE(declared.has_value());
  EXPECT_EQ(declared->budget_ns, 1'500'000'000);
  EXPECT_EQ(declared->severity, core::StreamSeverityDTO::kWarning);
  EXPECT_EQ(declared->timestamp_source,
            core::StreamTimestampSourceDTO::kMessageStamp);
  EXPECT_FALSE(declared->age_ns.has_value());
  auto publisher =
      world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
          world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return publisher->get_subscription_count() == 1U; }));
  const auto &arm_query = motion.publication.query_context;
  const auto &tool_query = tool.publication.query_context;
  // A sample without the gripper joint is no gripper feedback.
  sensor_msgs::msg::JointState message;
  message.header.stamp.sec = 1;
  message.name = {"source_joint_1"};
  message.position = {0.25};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return arm_reader->current_state(arm_query, 1000).ok(); }));
  EXPECT_FALSE(gripper_stream()->age_ns.has_value());
  message.header.stamp.sec = 2;
  message.name = {"source_gripper_joint", "source_joint_1"};
  message.position = {0.025, 0.25};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return tool_reader->current_state(tool_query, 1000).ok(); }));
  EXPECT_TRUE(gripper_stream()->age_ns.has_value());
}

TEST(RetainedRos2ControlRuntimeHandle,
     GripperOnlyToolStagesItsOwnLaneAndDeclaresBothStreams) {
  // A gripper-only tool with a lane, a Mock pneumatic tool
  // included, stages its own descriptor. The lane declares and feeds the
  // tool's `measured_joints` and `gripper_feedback` streams, as the combined
  // robot's lane did.
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  core::ManualScheduler scheduler;
  const auto tool = GripperBinding();
  const auto prefix = "/manyforge_tool_streams_" + fake::unique_suffix();
  fake::FakeControllerManager manager(prefix + "/controller_manager",
                                       "gripper_controller", "TestSystem", nullptr);
  auto sink = std::make_shared<NullSink>();
  auto resources = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_tool_streams_" + fake::unique_suffix(), "/", 3U,
      sink, "gripper", *clock);
  auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
      resources, sink, *clock, scheduler, true);
  ros2_control_execution::Ros2GripperActionConfig config;
  config.state_freshness_timeout_s = 1.0;
  config.action_name = prefix + "/gripper_controller/gripper_cmd";
  config.group_id = "gripper";
  config.joint_name = "gripper_joint";
  backend->configure_gripper_action(tool.value().command_target_id.value(), config, 1'000'000'000);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
  ASSERT_TRUE(handle->BindGripperOnly(std::move(resources), *clock,
      std::move(backend), {tool},
      {{prefix + "/controller_manager", "gripper_controller", "TestSystem"}},
      clock, RetainedMeasuredJointStateLane{
          prefix + "/joint_states", 250'000'000,
          core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
          std::string(kMeasuredJointStateProfileId),
          core::StreamSeverityDTO::kFault, core::StreamDeclarationDTO{
              "gripper_feedback", 1'000'000'000, core::StreamSeverityDTO::kFault,
              core::StreamTimestampSourceDTO::kMessageStamp}}).ok());
  // The descriptor carries the bound lane's own 250 ms budget (the stage
  // refuses a source whose freshness differs from the bound lane).
  const auto descriptor = MeasuredSourceDescriptor(tool, prefix, 250'000'000);
  const auto staged = handle->StageMeasuredStateSources(
      {descriptor}, clock, std::nullopt, tool);
  ASSERT_TRUE(staged.ok()) << core::ErrorJson(staged.error());
  ASSERT_NE(staged.value(), nullptr);
  staged.value()->EnablePublication();
  const auto stream = [&](std::string_view id) -> std::optional<core::StreamHealthDTO> {
    for (const auto &row : host_component_stream_health()->Read(
             tool.value().controllable_component_id))
      if (row.stream_id == id) return row;
    return std::nullopt;
  };
  ASSERT_TRUE(stream("measured_joints").has_value());
  ASSERT_TRUE(stream("gripper_feedback").has_value());
  EXPECT_EQ(stream("measured_joints")->budget_ns, 250'000'000);
  EXPECT_FALSE(stream("gripper_feedback")->age_ns.has_value());
  const auto opening = [&] { return staged.value()->ReadOpening(0); };
  EXPECT_FALSE(opening().position);
  auto samples = manager.node()->create_publisher<sensor_msgs::msg::JointState>(
      prefix + "/joint_states", rclcpp::QoS(1));
  handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return samples->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.header.stamp.sec = 2;
  message.name = {"source_gripper_joint"};
  message.position = {0.02};
  const auto reader = staged.value()->readers().front();
  const auto &query = descriptor.publication.query_context;
  ASSERT_TRUE(fake::WaitUntil([&] {
    samples->publish(message);
    return reader->current_state(query, clock->now()).ok();
  }));
  EXPECT_TRUE(stream("measured_joints")->age_ns.has_value());
  EXPECT_TRUE(stream("gripper_feedback")->age_ns.has_value());
  EXPECT_EQ(opening().position, 0.02);
  EXPECT_EQ(opening().until_expiry, std::chrono::nanoseconds(250'000'001));
  message.name.clear();
  message.position.clear();
  ASSERT_TRUE(fake::WaitUntil([&] {
    samples->publish(message);
    return !opening().position;
  }));
  message.name = {"source_gripper_joint"};
  message.position = {0.015};
  ASSERT_TRUE(fake::WaitUntil([&] {
    samples->publish(message);
    return opening().position == 0.015;
  }));
}

TEST(RetainedRos2ControlRuntimeHandle,
     AReplacementInstanceStartsFromAFreshStreamWhileItsPredecessorIsStale) {
  // A component instance declares its streams when it binds. A
  // replacement of the same component id (Real -> Mock Load) never inherits
  // its predecessor's stale `measured_joints`, even while the predecessor
  // still exists, and the predecessor's later release keeps the new slot.
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  core::ManualScheduler scheduler;
  const auto tool = GripperBinding();
  const auto &component = tool.value().controllable_component_id;
  const auto measured = [&]() -> std::optional<core::StreamHealthDTO> {
    for (const auto &row : host_component_stream_health()->Read(component))
      if (row.stream_id == "measured_joints") return row;
    return std::nullopt;
  };
  struct Instance final {
    std::string prefix;
    std::unique_ptr<fake::FakeControllerManager> manager;
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
  };
  const auto bind = [&] {
    Instance made;
    made.prefix = "/manyforge_tool_replacement_" + fake::unique_suffix();
    made.manager = std::make_unique<fake::FakeControllerManager>(
        made.prefix + "/controller_manager", "gripper_controller", "TestSystem", nullptr);
    auto sink = std::make_shared<NullSink>();
    auto resources = ros2_control_execution::Ros2TransportResources::create(
        "manyforge_tool_replacement_" + fake::unique_suffix(), "/", 3U, sink, "gripper",
        *clock);
    auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
        resources, sink, *clock, scheduler, true);
    ros2_control_execution::Ros2GripperActionConfig config;
    config.state_freshness_timeout_s = 1.0;
    config.action_name = made.prefix + "/gripper_controller/gripper_cmd";
    config.group_id = "gripper";
    config.joint_name = "gripper_joint";
    backend->configure_gripper_action(tool.value().command_target_id.value(), config, 1'000'000'000);
    made.handle = RetainedRos2ControlRuntimeHandle::Create();
    static_cast<void>(made.handle->SetOwnerShutdownTimeout(1'000'000'000));
    const auto bound = made.handle->BindGripperOnly(
        std::move(resources), *clock, std::move(backend), {tool},
        {{made.prefix + "/controller_manager", "gripper_controller", "TestSystem"}}, clock,
        RetainedMeasuredJointStateLane{
            made.prefix + "/joint_states", 100'000'000,
            core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
            std::string(kMeasuredJointStateProfileId), core::StreamSeverityDTO::kFault,
            std::nullopt});
    if (!bound.ok()) throw core::TypedError(bound.error());
    return made;
  };

  auto predecessor = bind();
  // Declared at bind, before any staging: absent, no sample.
  ASSERT_TRUE(measured().has_value());
  EXPECT_EQ(measured()->state, core::StreamLivenessStateDTO::kAbsent);
  const auto descriptor = MeasuredSourceDescriptor(tool, predecessor.prefix, 100'000'000);
  std::shared_ptr<PreparedMeasuredStateSources> sources;
  {
    const auto staged = predecessor.handle->StageMeasuredStateSources(
        {descriptor}, clock, std::nullopt, tool);
    ASSERT_TRUE(staged.ok()) << core::ErrorJson(staged.error());
    sources = staged.value();
  }
  sources->EnablePublication();
  auto samples = predecessor.manager->node()->create_publisher<sensor_msgs::msg::JointState>(
      predecessor.prefix + "/joint_states", rclcpp::QoS(1));
  predecessor.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return samples->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.name = {"source_gripper_joint"};
  message.position = {0.02};
  ASSERT_TRUE(fake::WaitUntil([&] {
    ++message.header.stamp.sec;
    samples->publish(message);
    const auto row = measured();
    return row && row->state == core::StreamLivenessStateDTO::kLive;
  }));
  // The samples stop (an e-stop): the predecessor's stream goes stale.
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto row = measured();
    return row && row->state == core::StreamLivenessStateDTO::kStale;
  }));

  // The replacement binds while the predecessor still exists.
  auto replacement = bind();
  const auto fresh = measured();
  ASSERT_TRUE(fresh.has_value());
  EXPECT_EQ(fresh->state, core::StreamLivenessStateDTO::kAbsent);
  EXPECT_FALSE(fresh->age_ns.has_value());
  EXPECT_FALSE(fresh->error.has_value());

  // The predecessor's release (with its staged sources) keeps the new slot.
  sources.reset();
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> retired = predecessor.handle;
  predecessor.handle.reset();
  EXPECT_TRUE(retired.expired());
  const auto kept = measured();
  ASSERT_TRUE(kept.has_value());
  EXPECT_EQ(kept->state, core::StreamLivenessStateDTO::kAbsent);
  EXPECT_FALSE(kept->age_ns.has_value());
}

// A robot controller owner's own launch (arm deactivated) is
// settling within its bound until its load ended or its process exited;
// its handle loads it (OD-620), the owner's Prepare awaits that load and
// then the driver's first report.
TEST(RetainedRos2ControlRuntimeHandle, ClosedEmptyHandleRefusesLaterBind) {
  auto clock = std::make_shared<core::FakeClock>();
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_EQ(handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(1)).outcome,
            RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kSettled);
  auto resources = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_closed_owner_" + fake::unique_suffix(), "/", 1U);
  EXPECT_FALSE(handle->BindProcessOnly(resources, *clock,
                                       {"/controller_manager", "", "TestSystem"}, clock).ok());
}

TEST(RetainedRos2ControlRuntimeHandle, AProcessOnlyOwnersLaunchIsSettlingWithinItsBoundUntilItsLoadEnds) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  const auto prefix = "/manyforge_owner_settle_" + fake::unique_suffix();
  core::ManualScheduler lane;  // outlives the handle
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_TRUE(handle
                  ->BindProcessOnly(ros2_control_execution::Ros2TransportResources::create(
                                        "manyforge_owner_settle_" + fake::unique_suffix(), "/", 1U),
                                    *clock, {prefix + "/controller_manager", "", "TestSystem"},
                                    clock)
                  .ok());
  const auto exited = std::make_shared<std::optional<std::string>>();
  handle->InstallControllerProcessFaultSource(
      [exited] { return *exited; },
      [exited] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            *exited ? std::optional(Ros2ControlProcessExit{}) : std::nullopt);
      });
  EXPECT_FALSE(handle->ControllerLaunchSettling());  // no launch installed
  const auto load = std::make_shared<ControllerLoadState>();
  // A manual lane that is never advanced: the load does not run here.
  handle->InstallControllerLaunch(load, {{std::string(kJointStateBroadcasterControllerName), true}},
                                  std::chrono::steady_clock::now(), std::chrono::seconds(30),
                                  LaunchLane(lane));
  handle->StartBackend();
  EXPECT_TRUE(handle->ControllerLaunchSettling());
  *exited = "the launch exited";
  EXPECT_FALSE(handle->ControllerLaunchSettling());
  exited->reset();
  EXPECT_TRUE(handle->ControllerLaunchSettling());
  // Loaded: still starting within its bound (the driver may not have reported).
  load->Finish(true);
  EXPECT_TRUE(handle->ControllerLaunchSettling());
  // A driver restart re-points it to the restarted launch's own load.
  const auto restarted = std::make_shared<ControllerLoadState>();
  handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                  prefix + "/controller_manager_g2");
  EXPECT_TRUE(handle->ControllerLaunchSettling());
  restarted->Finish(false);  // ended: never loaded again
  EXPECT_FALSE(handle->ControllerLaunchSettling());
}

// The adapter's question before a driver restart: the installed launch
// exited by itself (its health source), never while it runs.
TEST(RetainedRos2ControlRuntimeHandle, ControllerLaunchExitedReadsTheInstalledExit) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  const auto prefix = "/manyforge_owner_exited_" + fake::unique_suffix();
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_TRUE(handle
                  ->BindProcessOnly(ros2_control_execution::Ros2TransportResources::create(
                                        "manyforge_owner_exited_" + fake::unique_suffix(), "/", 1U),
                                    *clock, {prefix + "/controller_manager", "", "TestSystem"},
                                    clock)
                  .ok());
  EXPECT_FALSE(handle->ControllerLaunchExited());  // no launch installed
  const auto exited = std::make_shared<std::optional<std::string>>();
  handle->InstallControllerProcessFaultSource(
      [exited] { return *exited; },
      [exited] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            *exited ? std::optional(Ros2ControlProcessExit{}) : std::nullopt);
      });
  EXPECT_FALSE(handle->ControllerLaunchExited());
  *exited = "controller_launch_exited: pid=7";
  EXPECT_TRUE(handle->ControllerLaunchExited());
  // The restart re-points it to the restarted launch, which runs.
  handle->ReplaceControllerProcessFaultSource(
      [] { return std::optional<std::string>{}; },
      [] { return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(std::nullopt); });
  EXPECT_FALSE(handle->ControllerLaunchExited());
}

/// A lane adapter that records the actions it runs and reports success
/// (or a scripted failure of Prepare).
class RecordingLaneAdapter final : public core::IComponentAdapter {
public:
  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override {
    core::ComponentState state;
    state.observed_at_ns = now_ns;
    return state;
  }
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action, std::stop_token) override {
    actions.push_back(action);
    core::ActionResult result;
    result.action = action;
    result.outcome = action == core::ComponentAction::kPrepare && prepare_fails
                         ? core::ActionOutcome::kFailed
                         : core::ActionOutcome::kSucceeded;
    if (result.outcome == core::ActionOutcome::kFailed)
      result.error = core::ActionError{"execution_rejected",
                                       core::ErrorReason::ros2_control_controller_not_loaded,
                                       std::nullopt, std::nullopt, std::nullopt};
    return result;
  }
  [[nodiscard]] std::vector<core::Capability> capabilities() const override {
    return {core::Capability::kResetPosition};
  }
  std::vector<core::ComponentAction> actions;
  bool prepare_fails = false;
};

struct DriverRestartWorld final {
  DriverRestartWorld()
      : lane(std::make_shared<RecordingLaneAdapter>()),
        adapter(lane, handle,
                [this](std::stop_token) {
                  ++restarts;
                  if (refusal) return core::Result<void>::Err(*refusal);
                  exited = false;
                  return core::Result<void>::Ok();
                }) {
    handle->InstallControllerProcessFaultSource(
        [] { return std::optional<std::string>{}; },
        [this] {
          return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
              exited ? std::optional(Ros2ControlProcessExit{}) : std::nullopt);
        });
  }
  std::shared_ptr<RecordingLaneAdapter> lane;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle =
      RetainedRos2ControlRuntimeHandle::Create();
  bool exited = false;
  int restarts = 0;
  std::optional<core::ErrorDTO> refusal;
  Ros2ControlDriverRestartAdapter adapter;
};

using LaneActions = std::vector<core::ComponentAction>;

// Decided (OD-211 a), as an xArm robot controller's driver: Prepare with an exited
// launch restarts it, then runs Prepare on the new launch.
TEST(Ros2ControlDriverRestartAdapterTest, PrepareRestartsAnExitedLaunchThenPrepares) {
  DriverRestartWorld world;
  world.exited = true;
  const auto prepared = world.adapter.Run(core::ComponentAction::kPrepare, {});
  EXPECT_EQ(prepared.outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(prepared.action, core::ComponentAction::kPrepare);
  EXPECT_EQ(world.restarts, 1);
  EXPECT_EQ(world.lane->actions, (LaneActions{core::ComponentAction::kPrepare}));
}

// Recover restarts it, waits for the new launch as Prepare does, then runs
// Recover's own step; nothing is enabled.
TEST(Ros2ControlDriverRestartAdapterTest, RecoverRestartsThenPreparesThenRecovers) {
  DriverRestartWorld world;
  world.exited = true;
  const auto recovered = world.adapter.Run(core::ComponentAction::kRecover, {});
  EXPECT_EQ(recovered.outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(recovered.action, core::ComponentAction::kRecover);
  EXPECT_EQ(world.restarts, 1);
  EXPECT_EQ(world.lane->actions, (LaneActions{core::ComponentAction::kPrepare,
                                              core::ComponentAction::kRecover}));
}

TEST(Ros2ControlDriverRestartAdapterTest, HealthyLaunchIsKeptAndEnableAndDisableNeverRestart) {
  DriverRestartWorld world;
  static_cast<void>(world.adapter.Run(core::ComponentAction::kPrepare, {}));
  static_cast<void>(world.adapter.Run(core::ComponentAction::kRecover, {}));
  world.exited = true;
  static_cast<void>(world.adapter.Run(core::ComponentAction::kEnable, {}));
  static_cast<void>(world.adapter.Run(core::ComponentAction::kDisable, {}));
  EXPECT_EQ(world.restarts, 0);
  EXPECT_EQ(world.lane->actions,
            (LaneActions{core::ComponentAction::kPrepare, core::ComponentAction::kRecover,
                         core::ComponentAction::kEnable, core::ComponentAction::kDisable}));
  EXPECT_EQ(world.adapter.capabilities(),
            (std::vector<core::Capability>{core::Capability::kResetPosition}));
}

// A failed restart is the action's failure with its typed code, nothing runs
// on the lane, and the next attempt can succeed.
TEST(Ros2ControlDriverRestartAdapterTest, AFailedRestartFailsTheActionAndCanBeTriedAgain) {
  DriverRestartWorld world;
  world.exited = true;
  world.refusal = core::MakeError("component_driver_restart_failed");
  const auto failed = world.adapter.Run(core::ComponentAction::kRecover, {});
  EXPECT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(failed.action, core::ComponentAction::kRecover);
  ASSERT_TRUE(failed.error.has_value());
  EXPECT_EQ(failed.error->code, "component_driver_restart_failed");
  EXPECT_TRUE(world.lane->actions.empty());
  EXPECT_TRUE(world.exited);

  world.refusal.reset();
  EXPECT_EQ(world.adapter.Run(core::ComponentAction::kRecover, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(world.restarts, 2);
}

// Recover whose new launch doesn't prepare ends with Prepare's failure and
// doesn't run Recover's step.
TEST(Ros2ControlDriverRestartAdapterTest, RecoverStopsAtAFailedPrepareOnTheNewLaunch) {
  DriverRestartWorld world;
  world.exited = true;
  world.lane->prepare_fails = true;
  const auto failed = world.adapter.Run(core::ComponentAction::kRecover, {});
  EXPECT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(failed.action, core::ComponentAction::kRecover);
  ASSERT_TRUE(failed.error.has_value());
  EXPECT_EQ(failed.error->code, "execution_rejected");
  EXPECT_EQ(failed.error->reason, core::ErrorReason::ros2_control_controller_not_loaded);
  EXPECT_EQ(world.lane->actions, (LaneActions{core::ComponentAction::kPrepare}));
}

TEST(RetainedRos2ControlRuntimeHandle, AProcessOnlyBindingObservesTheProcessWithoutAnArm) {
  // A robot controller's process with its arm deactivated. The owner's
  // lifecycle comes from the process: the controller manager present (not
  // offline), its exit a fault; there is no controller to load.
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  const auto prefix = "/manyforge_process_only_" + fake::unique_suffix();
  const auto resources = [&] {
    return ros2_control_execution::Ros2TransportResources::create(
        "manyforge_process_only_" + fake::unique_suffix(), "/", 1U);
  };
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  // It names no controller.
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  EXPECT_FALSE(handle->BindProcessOnly(resources(), *clock,
                                       {prefix + "/controller_manager", "arm", "TestSystem"},
                                       clock).ok());
  ASSERT_TRUE(handle->BindProcessOnly(resources(), *clock,
                                      {prefix + "/controller_manager", "", "TestSystem"}, clock)
                  .ok());
  EXPECT_FALSE(handle->BindProcessOnly(resources(), *clock,
                                       {prefix + "/controller_manager", "", "TestSystem"},
                                       clock).ok());
  const auto observe = [&] {
    return ros2_control_component_state(handle->ReadObservation(clock->now()), clock->now());
  };
  const auto exited = std::make_shared<std::optional<std::string>>();
  const Ros2ControlProcessExit exit{4242, true, "description.sha", "controllers.sha"};
  handle->InstallControllerProcessFaultSource(
      [exited] { return *exited; },
      [exited, exit] {
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            *exited ? std::optional(exit) : std::nullopt);
      },
      [] {
        core::ExternalText tail;
        tail.text = "driver: connection refused";
        return tail;
      });
  handle->StartBackend();
  EXPECT_EQ(observe().lifecycle, core::ComponentLifecycle::kOffline);
  fake::FakeControllerManager manager(prefix + "/controller_manager", "arm_controller",
                                       "TestSystem", nullptr);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return handle->ReadObservation(clock->now()).controller_manager_present; }));
  const auto running = handle->ReadObservation(clock->now());
  EXPECT_FALSE(running.controller_loaded);
  EXPECT_FALSE(running.process_fault.has_value());
  EXPECT_NE(observe().lifecycle, core::ComponentLifecycle::kOffline);
  *exited = "the launch exited";
  // S4 (C19): the exit's pid, core dump and digests are the fault's typed details.
  const auto exited_observation = handle->ReadObservation(clock->now());
  ASSERT_TRUE(exited_observation.process_fault.has_value());
  EXPECT_EQ(exited_observation.process_fault->process_exit, std::optional(exit));
  const auto faulted = observe();
  EXPECT_EQ(faulted.lifecycle, core::ComponentLifecycle::kFault);
  // The exited launch's last output lines are the fault's outside text.
  ASSERT_TRUE(faulted.fault->external_text.has_value());
  EXPECT_EQ(faulted.fault->external_text->text, "driver: connection refused");
}

TEST(RetainedRos2ControlRuntimeHandle, MachineExecutorFaultNamesItsOwner) {
  auto clock = std::make_shared<core::FakeClock>();
  auto resources = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_fault_owner_" + fake::unique_suffix(), "/", 1U);
  auto *owner = resources.get();
  owner->set_owner_notification([] { throw std::runtime_error("injected fault"); });
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_TRUE(handle->BindProcessOnly(std::move(resources), *clock,
                                      {"/controller_manager", "", "TestSystem"}, clock).ok());
  handle->StartBackend();
  ASSERT_TRUE(owner->notify_owner());
  ASSERT_TRUE(fake::WaitUntil([&] { return owner->executor_fault().has_value(); }));
  const auto observation = handle->ReadObservation(clock->now());
  ASSERT_TRUE(observation.transport_fault.has_value());
  EXPECT_FALSE(observation.process_fault.has_value());
  // The executor's exception text is the fault's outside text; the owner's
  // name is on the executor fault line (stderr).
  ASSERT_TRUE(observation.transport_fault->external_text.has_value());
  EXPECT_NE(observation.transport_fault->external_text->text.find("injected fault"),
            std::string::npos);
  const auto state = ros2_control_component_state(observation, clock->now());
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(state.fault != nullptr);
  EXPECT_EQ(state.fault->code, core::FaultCode::kRosTransportFailed);
}

namespace {
// The whole Recover is one lifecycle command with one budget: the staged owner
// recovery (stage the machine owner, quiesce the faulted epoch owner, quiesce
// the healthy machine owner, rebuild, endpoints) all draws on it. A 1 s budget
// leaves only tens of milliseconds for the last stages under load, so the
// rebuild tests author a realistic multi-stage budget of 5 s.
constexpr core::Duration kRebuildRecoveryBudgetNs = 5'000'000'000;

void exercise_fault_owner_rebuild(bool fail_epoch, bool use_epoch,
                                  core::Duration recovery_budget_ns = 1'000'000'000) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, false, {}, {}, 3U, 100, false,
                 recovery_budget_ns);
  auto sink = std::make_shared<NullSink>();
  auto clock = world.owning_clock;
  world.handle->InstallTransportFactory([sink, clock] {
    return ros2_control_execution::Ros2TransportResources::create(
        "manyforge_rebuilt_machine_" + fake::unique_suffix(), "/", 1U, sink, "arm", *clock);
  });
  world.handle->InstallOwnerRecoveryHooks([] {}, [](std::uint64_t, std::uint64_t) { return true; });
  auto previous = world.handle->TransportOwnerSnapshot();
  ASSERT_TRUE(previous.machine);
  ASSERT_TRUE(previous.epoch);
  auto failed = fail_epoch ? previous.epoch : previous.machine;
  std::atomic<bool> inject{false};
  auto timer = failed->node()->create_wall_timer(1ms, [&inject] {
    if (inject.load()) throw std::runtime_error("injected recovery owner fault");
  });
  struct JoinBeforeFlagDestruction final {
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
    ~JoinBeforeFlagDestruction() {
      if (!owner->quiesce_until(std::chrono::steady_clock::now() +
                                std::chrono::seconds(30)))
        std::fprintf(stderr, "fixture owner did not quiesce after failure\n");
    }
  } join{failed};
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  if (use_epoch) {
    ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
    previous = world.handle->TransportOwnerSnapshot();
    ASSERT_EQ(previous.epoch, failed);
  }
  inject.store(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return failed->executor_fault().has_value(); }));
  ASSERT_TRUE(world.handle->ReadObservation(world.clock.now()).transport_fault.has_value());
  RetainedRos2ControlRuntimeHandle::TransportOwners replacement;
  const auto recovered = world.handle->RecoverFaultedOwner(previous, {}, replacement);
  ASSERT_EQ(recovered.outcome, core::ActionOutcome::kSucceeded)
      << (recovered.error ? recovered.error->code : "");
  ASSERT_TRUE(replacement.machine);
  ASSERT_TRUE(replacement.epoch);
  EXPECT_NE(replacement.machine, previous.machine);
  EXPECT_NE(replacement.epoch, previous.epoch);
  EXPECT_TRUE(previous.machine->joined());
  EXPECT_TRUE(previous.epoch->joined());
  ASSERT_TRUE(fake::WaitUntil([&] {
    return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->ReadObservation(world.clock.now()).observed; }));
  EXPECT_FALSE(world.handle->ReadObservation(world.clock.now()).transport_fault.has_value());
  ASSERT_EQ(world.handle->RecoverArmController({}, Soon()).outcome, Outcome::kSucceeded);
  EXPECT_EQ(world.handle->PrepareArmController({}, Soon()).outcome, Outcome::kSucceeded);
  EXPECT_EQ(world.Observe().lifecycle, core::ComponentLifecycle::kPrepared);
}
} // namespace

TEST(RetainedRos2ControlRuntimeHandle, MachineFaultRebuildsBothOwners) {
  exercise_fault_owner_rebuild(false, false);
}

TEST(RetainedRos2ControlRuntimeHandle, UnusedEpochFaultRebuildsBothOwners) {
  exercise_fault_owner_rebuild(true, false, kRebuildRecoveryBudgetNs);
}

TEST(RetainedRos2ControlRuntimeHandle, UsedEpochFaultRebuildsBothOwners) {
  exercise_fault_owner_rebuild(true, true, kRebuildRecoveryBudgetNs);
}

TEST(RetainedRos2ControlRuntimeHandle, GripperOwnerFaultRebuildPreservesBackend) {
  auto clock = std::make_shared<core::FakeClock>();
  auto sink = std::make_shared<NullSink>();
  core::ManualScheduler scheduler;
  const auto tool = GripperBinding();
  auto owner = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_gripper_fault_" + fake::unique_suffix(), "/", 1U, sink, "gripper", *clock);
  auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
      owner, sink, *clock, scheduler, true);
  auto *const original_backend = backend.get();
  ros2_control_execution::Ros2GripperActionConfig config;
  config.state_freshness_timeout_s = 1.0;
  config.actuation_kind = core::GripperActuationKind::kPneumatic;
  config.output_mode = core::GripperOutputMode::kNone;
  config.transport_kind.clear();
  config.action_name.clear();
  config.completion_policy = "no_output";
  config.group_id = "gripper";
  config.joint_name = "finger_joint";
  backend->configure_gripper_action(tool.value().command_target_id.value(), config, 1'000'000'000);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
  ASSERT_TRUE(handle->BindGripperOnly(owner, *clock, std::move(backend), {tool}, {}, clock).ok());
  handle->InstallTransportFactory([sink, clock] {
    return ros2_control_execution::Ros2TransportResources::create(
        "manyforge_gripper_rebuilt_" + fake::unique_suffix(), "/", 1U, sink, "gripper", *clock);
  });
  std::atomic<bool> inject{false};
  auto timer = owner->node()->create_wall_timer(1ms, [&inject] {
    if (inject.load()) throw std::runtime_error("injected gripper owner fault");
  });
  struct JoinBeforeFlagDestruction final {
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
    ~JoinBeforeFlagDestruction() {
      if (!owner->quiesce_until(std::chrono::steady_clock::now() +
                                std::chrono::seconds(30)))
        std::fprintf(stderr, "fixture owner did not quiesce after failure\n");
    }
  } join{owner};
  handle->StartBackend();
  inject.store(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return owner->executor_fault().has_value(); }));
  ASSERT_TRUE(handle->ReadObservation(clock->now()).transport_fault.has_value());
  RetainedRos2ControlRuntimeHandle::TransportOwners replacement;
  const auto result = handle->RecoverFaultedOwner({owner, {}}, {}, replacement);
  ASSERT_EQ(result.outcome, core::ActionOutcome::kSucceeded)
      << (result.error ? result.error->code : "");
  EXPECT_TRUE(owner->joined());
  EXPECT_NE(replacement.machine, owner);
  EXPECT_EQ(RetainedRos2ControlRuntimeHandleTestAccess::GripperBackend(*handle), original_backend);
  EXPECT_FALSE(handle->ReadObservation(clock->now()).transport_fault.has_value());
  EXPECT_EQ(handle->PrepareGripperController({}, Soon()).outcome, Outcome::kSucceeded);
}

// OD-467 (b): a tool whose two jaw pairs are commanded through gripper
// action servers (a bridge tool, no controller manager): one handle, one
// backend, each pair its own action. The peer accepts and holds every goal
// and accepts its cancel.
class HeldJawPairActions final : public fake::PeerNode {
public:
  using Action = control_msgs::action::ParallelGripperCommand;
  using Goal = rclcpp_action::ServerGoalHandle<Action>;
  /// `hold_acceptance`: each goal's acceptance waits for
  /// release_acceptance() (this node's executor only).
  explicit HeldJawPairActions(const std::vector<std::string> &names, const bool hold_acceptance = false)
      : PeerNode("manyforge_held_jaw_pairs"), acceptance_(release_.get_future().share()) {
    if (!hold_acceptance) release_.set_value();
    for (const auto &name : names)
      servers_.push_back(rclcpp_action::create_server<Action>(
          node(), name,
          [this](const rclcpp_action::GoalUUID &, std::shared_ptr<const Action::Goal>) {
            ++goal_requests_;
            acceptance_.wait();
            return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
          },
          [this, name](const std::shared_ptr<Goal>) {
            std::lock_guard lock(mutex_);
            ++cancels_[name];
            return rclcpp_action::CancelResponse::ACCEPT;
          },
          [this, name](const std::shared_ptr<Goal> goal) {
            std::lock_guard lock(mutex_);
            goals_[name] = goal;
          }));
    Start();
  }
  ~HeldJawPairActions() override {
    release_acceptance();
    Stop();
  }
  void release_acceptance() {
    if (!released_.exchange(true) && acceptance_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      release_.set_value();
  }
  [[nodiscard]] std::size_t goal_requests() const { return goal_requests_.load(); }
  [[nodiscard]] bool held(const std::string &name) {
    std::lock_guard lock(mutex_);
    return goals_.contains(name);
  }
  [[nodiscard]] std::size_t cancels(const std::string &name) {
    std::lock_guard lock(mutex_);
    return cancels_[name];
  }
  /// Ends the held goal as cancelled once its cancel was accepted.
  [[nodiscard]] bool finish_cancelled(const std::string &name) {
    std::shared_ptr<Goal> goal;
    {
      std::lock_guard lock(mutex_);
      goal = goals_.at(name);
    }
    if (!fake::WaitUntil([&] { return goal->is_canceling(); })) return false;
    goal->canceled(std::make_shared<Action::Result>());
    return true;
  }
  /// Ends the held goal with its result.
  void finish_succeeded(const std::string &name) {
    std::shared_ptr<Goal> goal;
    {
      std::lock_guard lock(mutex_);
      goal = goals_.at(name);
    }
    auto result = std::make_shared<Action::Result>();
    result->state.position = {0.0};
    goal->succeed(result);
  }

private:
  std::promise<void> release_;
  std::shared_future<void> acceptance_;
  std::atomic<bool> released_{false};
  std::atomic<std::size_t> goal_requests_{0U};
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<Goal>> goals_;
  std::map<std::string, std::size_t> cancels_;
  std::vector<rclcpp_action::Server<Action>::SharedPtr> servers_;
};

[[nodiscard]] core::RuntimeParticipantBinding JawPairBinding(const std::string &pair) {
  auto value = GripperBinding().value();
  value.command_target_id = core::CommandTargetId(pair);
  value.model_groups.front().compiled_group_name = "gripper_" + pair;
  value.model_groups.front().expanded_compiled_joint_names = {pair + "_joint"};
  value.resources.front().resource_id = core::ResourceId("robot.gripper." + pair);
  value.resources.front().source_joint_name = "source_" + pair + "_joint";
  value.resources.front().compiled_resource_name = pair + "_joint";
  value.control_path->control_binding_id = core::ControlBindingId("binding." + pair);
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) throw core::TypedError(sealed.error());
  return std::move(sealed.value());
}

// One component, one manager, a local no-output channel followed by two
// independently addressed stock gripper controllers.
struct JawPairControllerTool final {
  const std::string prefix = "/manyforge_tool_cm_" + fake::unique_suffix();
  std::shared_ptr<core::FakeClock> clock = std::make_shared<core::FakeClock>();
  std::shared_ptr<NullSink> sink = std::make_shared<NullSink>();
  core::ManualScheduler scheduler;
  fake::FakeJtc jtc{prefix + "/arm_controller", {"source_joint_1"}};
  GripperControllerManager manager{prefix, jtc, false};
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle =
      RetainedRos2ControlRuntimeHandle::Create();
  std::vector<std::shared_ptr<PreparedMeasuredStateSources>> sources;
  const std::vector<std::string> both{"gripper_controller", "inner_controller"};

  JawPairControllerTool() {
    clock->set(1000);
    auto factory = [clock = clock, sink = sink] {
      return ros2_control_execution::Ros2TransportResources::create(
          "manyforge_jaw_cm_" + fake::unique_suffix(), "/", 3U, sink, "gripper", *clock);
    };
    owner = factory();
    auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
        owner, sink, *clock, scheduler, true);
    std::vector<core::RuntimeParticipantBinding> bindings;
    std::vector<RetainedRos2ControlArmController> controllers;
    for (const std::string pair : {"local", "outer", "inner"}) {
      bindings.push_back(JawPairBinding(pair));
      ros2_control_execution::Ros2GripperActionConfig config;
      config.state_freshness_timeout_s = 1.0;
      config.group_id = "gripper_" + pair;
      config.joint_name = pair + "_joint";
      if (pair == "local") {
        config.actuation_kind = core::GripperActuationKind::kPneumatic;
        config.output_mode = core::GripperOutputMode::kNone;
        config.transport_kind.clear();
        config.action_name.clear();
        config.completion_policy = "no_output";
        controllers.emplace_back();
      } else {
        const auto &name = both[pair == "outer" ? 0 : 1];
        config.action_name = prefix + "/" + name + "/gripper_cmd";
        controllers.push_back({prefix + "/controller_manager", name, "TestSystem"});
      }
      backend->configure_gripper_action(pair, config, 1'000'000'000);
    }
    static_cast<void>(handle->SetOwnerShutdownTimeout(kRebuildRecoveryBudgetNs));
    const auto bound = handle->BindGripperOnly(
        owner, *clock, std::move(backend), bindings, std::move(controllers), clock,
        RetainedMeasuredJointStateLane{
            prefix + "/joint_states", 250'000'000,
            core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
            std::string(kMeasuredJointStateProfileId), core::StreamSeverityDTO::kFault,
            core::StreamDeclarationDTO{"gripper_feedback", 1'000'000'000,
                core::StreamSeverityDTO::kFault, core::StreamTimestampSourceDTO::kMessageStamp}});
    if (!bound.ok()) throw core::TypedError(bound.error());
    handle->InstallTransportFactory(factory);
    for (const auto &binding : bindings) {
      std::shared_ptr<const RetainedPreparedRobotMeasuredSources> installed;
      if (binding.value().command_target_id.value() != "local") {
        const auto staged = handle->StageMeasuredStateSources(
            {MeasuredSourceDescriptor(binding, prefix, 250'000'000)}, clock, std::nullopt, binding);
        if (!staged.ok()) throw core::TypedError(staged.error());
        sources.push_back(staged.value());
        staged.value()->EnablePublication();
        installed = std::make_shared<const RetainedPreparedRobotMeasuredSources>(
            RetainedPreparedRobotMeasuredSources{
                {binding.value().controllable_component_id, {}}, [] {}, staged.value()});
      }
      handle->InstallMeasuredSourceRecoveryHooks(
          [installed] { return installed; },
          [installed](const auto &expected) { return installed == expected; });
    }
    handle->InstallMeasuredSourceCommitHook(
        [](const auto &expected, void (*commit)(void *) noexcept, void *context) {
          if (expected) return false;
          commit(context);
          return true;
        });
  }

  core::ComponentLifecycle Lifecycle() const {
    return ros2_control_component_state(handle->ReadObservation(clock->now()), clock->now()).lifecycle;
  }
};

TEST(RetainedRos2ControlRuntimeHandle, OneStrictSwitchForEveryRequiredJawController) {
  using Lifecycle = core::ComponentLifecycle;
  JawPairControllerTool tool;
  tool.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.Lifecycle() == Lifecycle::kNotPrepared; }));
  EXPECT_EQ(tool.handle->PrepareGripperController({}, std::chrono::steady_clock::now()).outcome,
            Outcome::kNotSent);
  tool.manager.SetInner(false);
  ASSERT_EQ(tool.handle->PrepareGripperController({}, Soon()).outcome, Outcome::kSucceeded);
  tool.manager.Refuse(true);
  EXPECT_EQ(tool.handle->SwitchGripperController(true, {}, Soon()).outcome, Outcome::kFailed);
  EXPECT_EQ(tool.Lifecycle(), Lifecycle::kPrepared);
  tool.manager.Refuse(false);
  ASSERT_EQ(tool.handle->SwitchGripperController(true, {}, Soon()).outcome, Outcome::kSucceeded);
  EXPECT_EQ(tool.Lifecycle(), Lifecycle::kEnabled);
  EXPECT_EQ(tool.handle->SwitchGripperController(true, {}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_EQ(tool.handle->SwitchGripperController(false, {}, Soon()).outcome, Outcome::kSucceeded);
  EXPECT_EQ(tool.Lifecycle(), Lifecycle::kPrepared);
  tool.manager.SetInner(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.Lifecycle() == Lifecycle::kNotPrepared; }));
  EXPECT_EQ(tool.handle->PrepareGripperController({}, Soon()).outcome, Outcome::kNotSent);
  Ros2ControlComponentAdapter adapter(tool.handle, 30s);
  const auto partial = adapter.State(tool.clock->now());
  ASSERT_TRUE(partial.reason);
  EXPECT_EQ(partial.reason->code, "ros2_control_partial_activation");
  EXPECT_EQ(adapter.Run(core::ComponentAction::kRecover, {}).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(adapter.State(tool.clock->now()).reason);
  tool.manager.SetGripper(true, true);
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.Lifecycle() == Lifecycle::kNotPrepared; }));
  EXPECT_EQ(adapter.Run(core::ComponentAction::kDisable, {}).outcome, core::ActionOutcome::kSucceeded);
  const auto requests = tool.manager.Requests();
  ASSERT_EQ(requests.size(), 5U);
  EXPECT_EQ(requests[0].activate_controllers, tool.both);
  EXPECT_EQ(requests[1].activate_controllers, tool.both);
  EXPECT_EQ(requests[2].deactivate_controllers, tool.both);
  EXPECT_EQ(requests[3].deactivate_controllers, std::vector<std::string>{"inner_controller"});
  EXPECT_EQ(requests[4].deactivate_controllers, std::vector<std::string>{"gripper_controller"});
  EXPECT_EQ(tool.Lifecycle(), Lifecycle::kPrepared);
}

TEST(RetainedRos2ControlRuntimeHandle, JawFeedbackAndRebuiltOwnerCoverBothControllers) {
  JawPairControllerTool tool;
  tool.manager.SetInner(false);
  auto publisher = tool.manager.node()->create_publisher<sensor_msgs::msg::JointState>(
      tool.prefix + "/joint_states", rclcpp::QoS(1));
  auto inject = std::make_shared<std::atomic<bool>>(false);
  auto timer = tool.owner->node()->create_wall_timer(1ms, [inject] {
    if (inject->load()) throw std::runtime_error("injected jaw owner fault");
  });
  tool.handle->StartBackend();
  ASSERT_EQ(tool.handle->PrepareGripperController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() >= 2U; }));
  const auto fresh = [&](std::string_view id) {
    for (const auto &row : host_component_stream_health()->Read(
             JawPairBinding("outer").value().controllable_component_id))
      if (row.stream_id == id) return row.age_ns.has_value();
    return false;
  };
  sensor_msgs::msg::JointState sample;
  sample.header.stamp.sec = 1;
  sample.name = {"source_outer_joint"};
  sample.position = {0.01};
  ASSERT_TRUE(fake::WaitUntil([&] {
    publisher->publish(sample);
    return fresh("measured_joints");
  }));
  EXPECT_FALSE(fresh("gripper_feedback"));
  sample.name.push_back("source_inner_joint");
  sample.position.push_back(0.02);
  ASSERT_TRUE(fake::WaitUntil([&] {
    publisher->publish(sample);
    return fresh("gripper_feedback");
  }));
  inject->store(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.owner->executor_fault().has_value(); }));
  RetainedRos2ControlRuntimeHandle::TransportOwners replacement;
  const auto recovered = tool.handle->RecoverFaultedOwner({tool.owner, {}}, {}, replacement);
  ASSERT_EQ(recovered.outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(tool.sources.size(), 2U);
  for (const auto &source : tool.sources) {
    ASSERT_TRUE(tool.handle->OwnsPreparedMeasuredSource(source));
    const auto boundary = MakeOwnerRebuildBoundaryReader(source)(0U);
    ASSERT_TRUE(boundary);
    EXPECT_EQ(boundary->owner, replacement.machine);
  }
  ASSERT_EQ(tool.handle->PrepareGripperController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_EQ(tool.handle->SwitchGripperController(true, {}, Soon()).outcome, Outcome::kSucceeded);
  const auto requests = tool.manager.Requests();
  ASSERT_EQ(requests.size(), 1U);
  EXPECT_EQ(requests.front().activate_controllers, tool.both);
}

struct JawPairBridgeTool final {
  /// `hold_outer_acceptance`: the outer pair's server (its own node) holds
  /// each goal's acceptance until `outer_held->release_acceptance()`.
  /// `pairs`: the tool's jaw pairs, each a target. `no_server`: a pair
  /// whose action server never appears (its transport never becomes ready).
  /// `unconfigured`: a bound pair the backend has no bridge for.
  explicit JawPairBridgeTool(const bool hold_outer_acceptance = false,
                             std::vector<std::string> tool_pairs = {"outer", "inner"},
                             const std::string &no_server = {},
                             const std::string &unconfigured = {})
      : prefix("/manyforge_jaw_pairs_" + fake::unique_suffix()),
        pairs(std::move(tool_pairs)),
        actions([&] {
          std::vector<std::string> names;
          for (const auto &pair : pairs)
            if (pair != no_server && pair != unconfigured &&
                !(hold_outer_acceptance && pair == "outer"))
              names.push_back(prefix + "/" + pair + "/gripper_cmd");
          return names;
        }()),
        outer_held(hold_outer_acceptance
                       ? std::make_unique<HeldJawPairActions>(
                             std::vector<std::string>{prefix + "/outer/gripper_cmd"}, true)
                       : nullptr) {
    clock->set(1000);
    auto sink = std::make_shared<NullSink>();
    auto resources = ros2_control_execution::Ros2TransportResources::create(
        "manyforge_jaw_pairs_" + fake::unique_suffix(), "/", 3U, sink, "gripper_" + pairs.front(), *clock);
    auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
        resources, sink, *clock, scheduler, true);
    std::vector<core::RuntimeParticipantBinding> bindings;
    for (const auto &pair : pairs) {
      bindings.push_back(JawPairBinding(pair));
      if (pair == unconfigured) continue;
      ros2_control_execution::Ros2GripperActionConfig config;
      config.state_freshness_timeout_s = 1.0;
      config.action_name = prefix + "/" + pair + "/gripper_cmd";
      config.actuation_kind = core::GripperActuationKind::kPositionCommanded;
      config.completion_policy = "driver_result";
      config.group_id = "gripper_" + pair;
      config.joint_name = pair + "_joint";
      config.wait_for_action_server_timeout_s = 1.0;
      backend->configure_gripper_action(pair, config, 1'000'000'000);
    }
    gripper = backend.get();
    static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
    // No controller manager: the tool's lifecycle is its action bridge's.
    const auto bound = handle->BindGripperOnly(std::move(resources), *clock, std::move(backend),
                                               std::move(bindings), {}, clock);
    if (!bound.ok()) throw core::TypedError(bound.error());
    handle->StartBackend();
    excluded = {no_server, unconfigured};
  }
  /// Every pair with an action server is ready.
  [[nodiscard]] bool Ready() {
    return fake::WaitUntil([&] {
      return std::ranges::all_of(pairs, [&](const std::string &pair) {
        return pair == excluded[0] || pair == excluded[1] ||
               gripper->gripper_transport_readiness(pair).ready;
      });
    });
  }
  [[nodiscard]] bool Command(const std::string &pair) {
    return Send(pair) &&
           fake::WaitUntil([&] { return actions.held(prefix + "/" + pair + "/gripper_cmd"); });
  }
  /// The command accepted by the bridge (its goal sent; not yet accepted).
  [[nodiscard]] bool Send(const std::string &pair) {
    core::GripperCommandRequestDTO request;
    request.gripper_id = pair;
    request.group_id = "gripper_" + pair;
    request.joint_name = pair + "_joint";
    request.target_position = 0.0;
    request.duration_s = 0.0;
    request.max_effort = 1.0;
    request.transport_kind = "ros_gripper_command";
    request.completion_policy = "driver_result";
    request.state_authority = "sim_observed";
    request.completion_timeout_s = 5.0;
    return gripper->command_gripper(request).accepted;
  }
  /// Ends `server`'s held goal of `pair` as cancelled after a Stop. The Stop
  /// sends the cancel itself when the bridge already holds the goal's
  /// acceptance; an acceptance that reaches the bridge after the Stop has
  /// its cancel sent from the Stop scheduler (no leaf lock in a ROS
  /// callback), which runs in the product and is run here.
  [[nodiscard]] bool FinishStopCancelled(HeldJawPairActions &server, const std::string &pair) {
    const auto action = prefix + "/" + pair + "/gripper_cmd";
    return fake::WaitUntil([&] {
             scheduler.advance_to(clock->now(), core::SchedulerPriority::StopControl);
             return server.cancels(action) > 0U;
           }) &&
           server.finish_cancelled(action);
  }
  std::shared_ptr<core::FakeClock> clock{std::make_shared<core::FakeClock>()};
  core::ManualScheduler scheduler;
  std::string prefix;
  std::vector<std::string> pairs;
  std::array<std::string, 2> excluded;
  HeldJawPairActions actions;
  std::unique_ptr<HeldJawPairActions> outer_held;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle{RetainedRos2ControlRuntimeHandle::Create()};
  ros2_control_execution::Ros2GripperCommandBackend *gripper{};
};

// OD-467 (aa), E4: a multi-target Prepare or Enable checks every target's
// preconditions before it fences any target. A refusal leaves every target's
// admission and generations unchanged and is truthfully kNotSent.
struct JawPairAdmission final {
  bool closed{};
  std::uint64_t admission_generation{};
  std::uint64_t lifecycle_generation{};
  bool operator==(const JawPairAdmission &) const = default;
};

[[nodiscard]] std::vector<JawPairAdmission> Admissions(JawPairBridgeTool &tool) {
  std::vector<JawPairAdmission> admissions;
  for (const auto &pair : tool.pairs) {
    const auto status = tool.gripper->get_gripper_status(pair);
    admissions.push_back({status.admission_closed, status.admission_generation,
                          status.lifecycle_generation});
  }
  return admissions;
}

enum class ToolLifecycleRequest { kPrepare, kEnable };

/// `deadline`: how long the request waits for every target's command path.
[[nodiscard]] RetainedRos2ControlSwitchResult RequestToolLifecycle(
    JawPairBridgeTool &tool, const ToolLifecycleRequest request,
    const MockResetPositionStepDeadline deadline = Soon()) {
  return request == ToolLifecycleRequest::kPrepare
             ? tool.handle->PrepareGripperController({}, deadline)
             : tool.handle->SwitchGripperController(true, {}, deadline);
}

[[nodiscard]] const char *Name(const ToolLifecycleRequest request) {
  return request == ToolLifecycleRequest::kPrepare ? "Prepare" : "Enable";
}

enum class JawPairRefusal { kBusyCommand, kPendingDisable, kTransportNotReady, kUnknownTarget };

[[nodiscard]] const char *Name(const JawPairRefusal refusal) {
  switch (refusal) {
  case JawPairRefusal::kBusyCommand: return "busy command";
  case JawPairRefusal::kPendingDisable: return "pending disable";
  case JawPairRefusal::kTransportNotReady: return "transport not ready";
  case JawPairRefusal::kUnknownTarget: return "unknown target";
  }
  return "";
}

[[nodiscard]] std::string RefusalCode(const JawPairRefusal refusal) {
  return refusal == JawPairRefusal::kBusyCommand || refusal == JawPairRefusal::kPendingDisable
             ? "ros2_control_gripper_bridge_busy"
             : "ros2_control_gripper_bridge_not_ready";
}

[[nodiscard]] std::vector<std::vector<std::string>> TwoAndThreeJawPairs() {
  return {{"outer", "inner"}, {"outer", "middle", "inner"}};
}

// Each refusal at the first, middle or last of two and three targets, for
// Prepare and Enable.
void ExpectRefusalAtAnyTargetChangesNoTarget(const JawPairRefusal refusal) {
  for (const auto &pairs : TwoAndThreeJawPairs())
    for (std::size_t refusing = 0; refusing < pairs.size(); ++refusing)
      for (const auto request : {ToolLifecycleRequest::kPrepare, ToolLifecycleRequest::kEnable}) {
        const auto &pair = pairs[refusing];
        SCOPED_TRACE(std::string(Name(request)) + ", " + Name(refusal) + " at target " +
                     std::to_string(refusing + 1U) + " of " + std::to_string(pairs.size()));
        JawPairBridgeTool tool(false, pairs,
                               refusal == JawPairRefusal::kTransportNotReady ? pair : std::string{},
                               refusal == JawPairRefusal::kUnknownTarget ? pair : std::string{});
        ASSERT_TRUE(tool.Ready());
        const auto action = tool.prefix + "/" + pair + "/gripper_cmd";
        if (refusal == JawPairRefusal::kBusyCommand) {
          ASSERT_TRUE(tool.Command(pair));
        }
        if (refusal == JawPairRefusal::kPendingDisable) {
          // A Stop cancels the running command; its cancellation stays
          // pending (unconsumed by a Disable) after the goal ended.
          ASSERT_TRUE(tool.Command(pair));
          tool.gripper->invalidate_gripper_target_commands(pair, core::GripperInvalidationReason::kStop);
          ASSERT_TRUE(tool.FinishStopCancelled(tool.actions, pair));
          ASSERT_TRUE(fake::WaitUntil([&] {
            return tool.gripper->get_gripper_status(pair).state != core::GripperCommandState::kExecuting;
          }));
          ASSERT_TRUE(tool.gripper->lifecycle_disable_pending(pair));
        }
        const auto before = Admissions(tool);
        // A target whose command path never comes up is refused when
        // the request's wait for it ends.
        const bool never_ready = refusal == JawPairRefusal::kTransportNotReady ||
                                 refusal == JawPairRefusal::kUnknownTarget;
        const auto result = RequestToolLifecycle(
            tool, request,
            never_ready ? std::chrono::steady_clock::now() + std::chrono::milliseconds(200) : Soon());
        EXPECT_EQ(result.outcome, Outcome::kNotSent);
        ASSERT_TRUE(result.error.has_value());
        EXPECT_EQ(result.error->code, RefusalCode(refusal));
        EXPECT_EQ(Admissions(tool), before);
        if (refusal == JawPairRefusal::kBusyCommand) {
          tool.actions.finish_succeeded(action);
          EXPECT_TRUE(fake::WaitUntil([&] {
            return tool.gripper->get_gripper_status(pair).state != core::GripperCommandState::kExecuting;
          }));
        }
      }
}

TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedByABusyTargetChangesNoTarget) {
  ExpectRefusalAtAnyTargetChangesNoTarget(JawPairRefusal::kBusyCommand);
}

TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedByAPendingDisableChangesNoTarget) {
  ExpectRefusalAtAnyTargetChangesNoTarget(JawPairRefusal::kPendingDisable);
}

// OD-506 (76) H4: a Stop that reaches a command before the bridge has its
// goal's acceptance (the server already holds the goal) leaves the same
// pending Disable; the late acceptance's cancel is sent from the Stop
// scheduler. The refusal changes no target.
TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedByAPendingDisableOfALateAcceptance) {
  for (const auto request : {ToolLifecycleRequest::kPrepare, ToolLifecycleRequest::kEnable}) {
    SCOPED_TRACE(Name(request));
    JawPairBridgeTool tool(true);
    ASSERT_TRUE(tool.Ready());
    const auto outer = tool.prefix + "/outer/gripper_cmd";
    ASSERT_TRUE(tool.Send("outer"));
    ASSERT_TRUE(fake::WaitUntil([&] { return tool.outer_held->goal_requests() == 1U; }));
    tool.gripper->invalidate_gripper_target_commands("outer", core::GripperInvalidationReason::kStop);
    EXPECT_EQ(tool.outer_held->cancels(outer), 0U);
    tool.outer_held->release_acceptance();
    ASSERT_TRUE(fake::WaitUntil([&] { return tool.outer_held->held(outer); }));
    ASSERT_TRUE(tool.FinishStopCancelled(*tool.outer_held, "outer"));
    ASSERT_TRUE(tool.gripper->lifecycle_disable_pending("outer"));
    const auto before = Admissions(tool);
    const auto result = RequestToolLifecycle(tool, request);
    EXPECT_EQ(result.outcome, Outcome::kNotSent);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->code, "ros2_control_gripper_bridge_busy");
    EXPECT_EQ(Admissions(tool), before);
  }
}

TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedByANotReadyTransportChangesNoTarget) {
  ExpectRefusalAtAnyTargetChangesNoTarget(JawPairRefusal::kTransportNotReady);
}

TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedByAnUnknownTargetChangesNoTarget) {
  ExpectRefusalAtAnyTargetChangesNoTarget(JawPairRefusal::kUnknownTarget);
}

TEST(RetainedRos2ControlRuntimeHandle, ToolPrepareOrEnableChangesEveryTarget) {
  for (const auto &pairs : TwoAndThreeJawPairs()) {
    SCOPED_TRACE(std::to_string(pairs.size()) + " targets");
    JawPairBridgeTool tool(false, pairs);
    ASSERT_TRUE(tool.Ready());
    // Prepare, Prepare again (already prepared), Enable, Enable again
    // (already enabled), Prepare (from enabled): every step changes every
    // target's admission generation.
    for (const auto request : {ToolLifecycleRequest::kPrepare, ToolLifecycleRequest::kPrepare,
                               ToolLifecycleRequest::kEnable, ToolLifecycleRequest::kEnable,
                               ToolLifecycleRequest::kPrepare}) {
      SCOPED_TRACE(Name(request));
      const auto before = Admissions(tool);
      const auto result = RequestToolLifecycle(tool, request);
      ASSERT_EQ(result.outcome, Outcome::kSucceeded) << (result.error ? core::ErrorJson(*result.error) : "");
      const auto after = Admissions(tool);
      for (std::size_t index = 0; index < pairs.size(); ++index) {
        SCOPED_TRACE(pairs[index]);
        EXPECT_EQ(after[index].closed, request == ToolLifecycleRequest::kPrepare);
        EXPECT_GT(after[index].admission_generation, before[index].admission_generation);
        EXPECT_GT(after[index].lifecycle_generation, before[index].lifecycle_generation);
      }
    }
  }
}

// A target prepared before the request keeps its preparation when a later
// target refuses: nothing is reopened or fenced again.
TEST(RetainedRos2ControlRuntimeHandle, ToolRequestRefusedLeavesAnAlreadyPreparedTargetUnchanged) {
  for (const auto request : {ToolLifecycleRequest::kPrepare, ToolLifecycleRequest::kEnable}) {
    SCOPED_TRACE(Name(request));
    JawPairBridgeTool tool(false, {"outer", "middle", "inner"});
    ASSERT_TRUE(tool.Ready());
    ASSERT_TRUE(tool.Command("inner"));
    const std::vector<std::string> outer{"outer"};
    ASSERT_TRUE(tool.gripper->prepare_lifecycle_grippers(outer, false).succeeded);
    const auto before = Admissions(tool);
    ASSERT_TRUE(before.front().closed);
    const auto result = RequestToolLifecycle(tool, request);
    EXPECT_EQ(result.outcome, Outcome::kNotSent);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->code, "ros2_control_gripper_bridge_busy");
    EXPECT_EQ(Admissions(tool), before);
    tool.actions.finish_succeeded(tool.prefix + "/inner/gripper_cmd");
    EXPECT_TRUE(fake::WaitUntil([&] {
      return tool.gripper->get_gripper_status("inner").state != core::GripperCommandState::kExecuting;
    }));
  }
}

// An Enable after the transport closed is refused before any target is
// fenced; the closure's own fence stays as it was.
TEST(RetainedRos2ControlRuntimeHandle, ToolEnableAfterTransportCloseChangesNoTarget) {
  for (const auto &pairs : TwoAndThreeJawPairs()) {
    SCOPED_TRACE(std::to_string(pairs.size()) + " targets");
    JawPairBridgeTool tool(false, pairs);
    ASSERT_TRUE(tool.Ready());
    ASSERT_EQ(tool.gripper->CloseGripperLateCancels(std::chrono::steady_clock::now() + std::chrono::seconds(1)),
              ros2_control_execution::Ros2GripperCommandBackend::LateCancelShutdownStatus::kSettled);
    const auto before = Admissions(tool);
    const auto result = tool.handle->SwitchGripperController(true, {}, Soon());
    EXPECT_EQ(result.outcome, Outcome::kNotSent);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->code, "ros2_control_gripper_bridge_not_ready");
    EXPECT_EQ(Admissions(tool), before);
  }
}

// A Disable after a refused Prepare is unaffected: it fences every target
// and cancels the running command.
TEST(RetainedRos2ControlRuntimeHandle, ToolDisableAfterARefusedPrepareFencesEveryTarget) {
  JawPairBridgeTool tool(false, {"outer", "middle", "inner"});
  ASSERT_TRUE(tool.Ready());
  ASSERT_TRUE(tool.Command("middle"));
  ASSERT_EQ(tool.handle->PrepareGripperController({}, Soon()).outcome, Outcome::kNotSent);
  auto disable = std::async(std::launch::async, [&] {
    return tool.handle->SwitchGripperController(false, {}, Soon());
  });
  ASSERT_TRUE(tool.actions.finish_cancelled(tool.prefix + "/middle/gripper_cmd"));
  const auto disabled = disable.get();
  EXPECT_EQ(disabled.outcome, Outcome::kSucceeded) << (disabled.error ? core::ErrorJson(*disabled.error) : "");
  for (const auto &admission : Admissions(tool)) {
    EXPECT_TRUE(admission.closed);
  }
}

// A Disable fences both jaw pairs and dispatches both cancels before it waits
// for either: the second pair is never left admitting commands, or waiting to
// be cancelled, while the first settles.
TEST(RetainedRos2ControlRuntimeHandle, ToolDisableFencesAndCancelsEveryTargetBeforeWaiting) {
  JawPairBridgeTool tool;
  ASSERT_TRUE(tool.Ready());
  ASSERT_TRUE(tool.Command("outer"));
  ASSERT_TRUE(tool.Command("inner"));
  const auto outer = tool.prefix + "/outer/gripper_cmd";
  const auto inner = tool.prefix + "/inner/gripper_cmd";
  auto disable = std::async(std::launch::async, [&] {
    return tool.handle->SwitchGripperController(false, {}, Soon());
  });
  // Neither goal has ended, yet both are fenced and both cancels are sent.
  ASSERT_TRUE(fake::WaitUntil([&] {
    return tool.actions.cancels(outer) == 1U && tool.actions.cancels(inner) == 1U;
  }));
  EXPECT_TRUE(tool.gripper->get_gripper_status("outer").admission_closed);
  EXPECT_TRUE(tool.gripper->get_gripper_status("inner").admission_closed);
  EXPECT_EQ(disable.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
  ASSERT_TRUE(tool.actions.finish_cancelled(inner));
  ASSERT_TRUE(tool.actions.finish_cancelled(outer));
  const auto disabled = disable.get();
  EXPECT_EQ(disabled.outcome, Outcome::kSucceeded)
      << (disabled.error ? core::ErrorJson(*disabled.error) : "");
}

// With the tool's admission closed, a command naming no target of the tool
// is refused as not configured.
TEST(RetainedRos2ControlRuntimeHandle, ToolCommandForAnUnknownTargetIsNotConfiguredWhileAdmissionIsClosed) {
  JawPairBridgeTool tool;
  ASSERT_TRUE(tool.Ready());
  const auto prepared = tool.handle->PrepareGripperController({}, Soon());
  ASSERT_EQ(prepared.outcome, Outcome::kSucceeded) << (prepared.error ? core::ErrorJson(*prepared.error) : "");
  ASSERT_TRUE(tool.gripper->get_gripper_status("outer").admission_closed);
  core::GripperCommandRequestDTO request;
  request.gripper_id = "middle";
  request.target_position = 0.0;
  request.duration_s = 0.0;
  request.max_effort = 1.0;
  request.completion_timeout_s = 5.0;
  const auto refused = tool.gripper->command_gripper(request);
  EXPECT_FALSE(refused.accepted);
  ASSERT_TRUE(refused.error.has_value());
  EXPECT_EQ(refused.error->code, "gripper_not_configured");
}

// A position-commanded Stop of one jaw pair leaves the other pair's running
// command untouched.
TEST(RetainedRos2ControlRuntimeHandle, ToolStopOfOneTargetLeavesTheOtherTargetsCommandRunning) {
  JawPairBridgeTool tool;
  ASSERT_TRUE(tool.Ready());
  ASSERT_TRUE(tool.Command("outer"));
  ASSERT_TRUE(tool.Command("inner"));
  const auto outer = tool.prefix + "/outer/gripper_cmd";
  const auto inner = tool.prefix + "/inner/gripper_cmd";
  const auto inner_before = tool.gripper->get_gripper_status("inner");
  tool.gripper->invalidate_gripper_target_commands("outer", core::GripperInvalidationReason::kStop);
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.actions.cancels(outer) == 1U; }));
  EXPECT_TRUE(tool.gripper->get_gripper_status("outer").admission_closed);
  const auto inner_after = tool.gripper->get_gripper_status("inner");
  EXPECT_EQ(tool.actions.cancels(inner), 0U);
  EXPECT_EQ(inner_after.state, core::GripperCommandState::kExecuting);
  EXPECT_FALSE(inner_after.admission_closed);
  EXPECT_EQ(inner_after.admission_generation, inner_before.admission_generation);
  ASSERT_TRUE(tool.actions.finish_cancelled(outer));
  tool.actions.finish_succeeded(inner);
  EXPECT_TRUE(fake::WaitUntil([&] {
    return tool.gripper->get_gripper_status("inner").state != core::GripperCommandState::kExecuting;
  }));
}

// OD-467 (j), E5: a Disable dispatches a running pair's cancel without
// waiting for another pair's goal acceptance; that wait is its settle step's.
TEST(RetainedRos2ControlRuntimeHandle, ToolDisableCancelsWithoutWaitingForAnotherTargetsGoalAcceptance) {
  JawPairBridgeTool tool(true);
  ASSERT_TRUE(tool.Ready());
  ASSERT_TRUE(tool.Command("inner"));
  const auto outer = tool.prefix + "/outer/gripper_cmd";
  const auto inner = tool.prefix + "/inner/gripper_cmd";
  ASSERT_TRUE(tool.Send("outer"));
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.outer_held->goal_requests() == 1U; }));
  auto disable = std::async(std::launch::async, [&] {
    return tool.handle->SwitchGripperController(false, {}, Soon());
  });
  // The outer goal is still unaccepted, yet the inner cancel is sent.
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.actions.cancels(inner) == 1U; }));
  EXPECT_FALSE(tool.outer_held->held(outer));
  EXPECT_EQ(disable.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
  ASSERT_TRUE(tool.actions.finish_cancelled(inner));
  tool.outer_held->release_acceptance();
  ASSERT_TRUE(fake::WaitUntil([&] { return tool.outer_held->held(outer); }));
  // Its acceptance under the pending Disable dispatches its cancel on the
  // Stop scheduler.
  ASSERT_TRUE(fake::WaitUntil([&] {
    return tool.scheduler.pending_count(core::SchedulerPriority::StopControl) > 0U;
  }));
  tool.scheduler.advance_to(tool.clock->now(), core::SchedulerPriority::StopControl);
  ASSERT_TRUE(tool.outer_held->finish_cancelled(outer));
  const auto disabled = disable.get();
  EXPECT_EQ(disabled.outcome, Outcome::kSucceeded)
      << (disabled.error ? core::ErrorJson(*disabled.error) : "");
}

TEST(RetainedRos2ControlRuntimeHandle, InactiveJointStateSamplesAreMeasuredAndReadsNeverRefresh) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto descriptor = MeasuredSourceDescriptor(world);
  const auto &query = descriptor.publication.query_context;
  const auto configured = world.handle->StageMeasuredStateSources(
      {descriptor}, clock, world.binding, std::nullopt);
  ASSERT_TRUE(configured.ok()) << core::ErrorJson(configured.error());
  ASSERT_EQ(configured.value()->readers().size(), 1U);
  const auto reader = configured.value()->readers().front();
  EXPECT_FALSE(configured.value()->OwnerRebuildNextSequence(0).has_value());
  configured.value()->EnablePublication();
  EXPECT_FALSE(reader->current_state(query, 1000).ok());
  auto publisher = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.header.stamp.sec = 2;
  message.header.stamp.nanosec = 3;
  message.name = {"irrelevant_source", "source_joint_1"};
  message.position = {99.0, 0.25};
  message.velocity = {99.0, 0.5};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] { return reader->current_state(query, 1000).ok(); }));
  const auto sampled = reader->current_state(query, 1000);
  ASSERT_TRUE(sampled.ok());
  EXPECT_EQ(sampled.value().joint_names, query.joint_names);
  EXPECT_EQ(sampled.value().resources, query.resources);
  EXPECT_DOUBLE_EQ(std::get<core::AngularPositionDTO>(sampled.value().positions[0]).value_rad, 0.25);
  ASSERT_TRUE(sampled.value().velocities.has_value());
  EXPECT_DOUBLE_EQ(std::get<core::AngularVelocityDTO>((*sampled.value().velocities)[0]).value_rad_s, 0.5);
  EXPECT_EQ(sampled.value().source_kind, core::ObservedStateSourceKind::kJointState);
  EXPECT_EQ(sampled.value().state_authority_class, core::StateAuthorityClass::kMeasured);
  EXPECT_EQ(sampled.value().source_timestamp_ns, 2'000'000'003);
  EXPECT_EQ(sampled.value().received_timestamp_ns, 1000);
  // Every received sample is pushed to the component's stream.
  const auto streams = host_component_stream_health()->Read(
      world.binding.value().controllable_component_id);
  ASSERT_EQ(streams.size(), 1U);
  EXPECT_EQ(streams.front().stream_id, "measured_joints");
  EXPECT_EQ(streams.front().severity, core::StreamSeverityDTO::kFault);
  EXPECT_TRUE(streams.front().age_ns.has_value());
  clock->set(9'000'000);
  EXPECT_EQ(reader->current_state(query, 1050).value(), sampled.value());
  EXPECT_TRUE(reader->current_state(query, 1100).ok());
  EXPECT_FALSE(reader->current_state(query, 1101).ok());
  EXPECT_FALSE(reader->current_state(query, 1102).ok());
  EXPECT_EQ(world.manager.switch_requests(), 0U);
  EXPECT_FALSE(world.handle->arm_activity().controller_active);
  // A real new malformed sample invalidates completeness instead of leaving
  // the earlier complete sample as the apparent current measurement.
  clock->set(9'000'100);
  message.name = {"source_joint_1", "source_joint_1"};
  message.position = {0.1, 0.2};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto envelope = reader->publication(query.control_binding_id, query.control_binding_revision);
    return envelope.ok() && envelope.value().publication_sequence > sampled.value().sequence &&
           !envelope.value().snapshot.complete && envelope.value().received_timestamp_ns == 9'000'100;
  }));
  EXPECT_FALSE(reader->current_state(query, 9'000'100).ok());
  message.name = {"source_joint_1"};
  message.position = {0.75};
  message.velocity.clear();
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] { return reader->current_state(query, 9'000'100).ok(); }));
  EXPECT_FALSE(reader->current_state(query, 9'000'100).value().velocities.has_value());
}

TEST(RetainedRos2ControlRuntimeHandle, MeasuredRebindStagesSameReadersWithoutPublishing) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto descriptor = MeasuredSourceDescriptor(world);
  const auto configured = world.handle->StageMeasuredStateSources(
      {descriptor}, clock, world.binding, std::nullopt);
  ASSERT_TRUE(configured.ok());
  ASSERT_TRUE(configured.value());
  auto boundary_reader = MakeOwnerRebuildBoundaryReader(configured.value());
  EXPECT_FALSE(boundary_reader(0U));
  EXPECT_FALSE(boundary_reader(1U));
  const auto reader = configured.value()->readers().front();
  auto candidate = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_measured_rebind_" + fake::unique_suffix(), "/", 1U);
  auto stage = world.handle->StageMeasuredOwnerRebind(configured.value(), candidate);
  ASSERT_TRUE(stage);
  EXPECT_EQ(configured.value()->readers().front(), reader);
  EXPECT_FALSE(boundary_reader(0U));
  EXPECT_FALSE(world.handle->ActivateMeasuredOwnerRebind(stage).ok());
  stage.reset();
  candidate->quiesce();
}

TEST(RetainedRos2ControlRuntimeHandle, MeasuredRenderWakeAdvancesOnlyForVisibleChanges) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto descriptor = MeasuredSourceDescriptor(world);
  const auto &query = descriptor.publication.query_context;
  const auto wake = std::make_shared<RetainedObservationWake>();
  const auto configured = world.handle->StageMeasuredStateSources(
      {descriptor}, clock, world.binding, std::nullopt, wake);
  ASSERT_TRUE(configured.ok()) << core::ErrorJson(configured.error());
  const auto reader = configured.value()->readers().front();
  configured.value()->EnablePublication();
  auto publisher = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() == 1U; }));
  std::uint64_t received = 0U;
  const auto publish = [&](std::vector<std::string> names, std::vector<double> positions) {
    sensor_msgs::msg::JointState message;
    message.header.stamp.sec = 2;
    message.header.stamp.nanosec = static_cast<std::uint32_t>(received + 1U);
    message.name = std::move(names);
    message.position = std::move(positions);
    publisher->publish(message);
    ASSERT_TRUE(fake::WaitUntil([&] {
      const auto envelope =
          reader->publication(query.control_binding_id, query.control_binding_revision);
      return envelope.ok() && envelope.value().publication_sequence > received;
    }));
    received = reader->publication(query.control_binding_id, query.control_binding_revision)
                   .value().publication_sequence;
  };
  publish({"source_joint_1"}, {0.25});
  ASSERT_TRUE(fake::WaitUntil([&] { return wake->generation() == 1U; }));
  // An identical freshness sample does not wake; the next real change does.
  publish({"source_joint_1"}, {0.25});
  publish({"source_joint_1"}, {0.5});
  ASSERT_TRUE(fake::WaitUntil([&] { return wake->generation() >= 2U; }));
  // Losing completeness is visible once; regaining it is visible again.
  publish({"source_joint_1", "source_joint_1"}, {0.1, 0.2});
  publish({"source_joint_1", "source_joint_1"}, {0.1, 0.2});
  publish({"source_joint_1"}, {0.5});
  ASSERT_TRUE(fake::WaitUntil([&] { return wake->generation() >= 4U; }));
  EXPECT_EQ(wake->generation(), 4U);
}

TEST(RetainedRos2ControlRuntimeHandle,
     StagedMeasuredSuccessorStartsEmptyAndPreservesPinnedSource) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto original = MeasuredSourceDescriptor(world);
  auto configured = world.handle->StageMeasuredStateSources(
      {original}, clock, world.binding, std::nullopt);
  ASSERT_TRUE(configured.ok());
  configured.value()->EnablePublication();
  const auto old_reader = configured.value()->readers().front();
  auto publisher = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() == 1U; }));
  sensor_msgs::msg::JointState message;
  message.name = {"source_joint_1"};
  message.position = {0.25};
  publisher->publish(message);
  const auto &old_query = original.publication.query_context;
  ASSERT_TRUE(fake::WaitUntil([&] { return old_reader->current_state(old_query, 1000).ok(); }));
  const auto candidate = MeasuredRouteSuccessor(world.binding);
  const auto successor = MeasuredSourceDescriptor(candidate, world.prefix);
  const auto participant = world.handle->participant();
  const auto port = world.handle->current_port();
  auto replacement = world.handle->StageMeasuredStateSources(
      {successor}, clock, candidate, std::nullopt);
  ASSERT_TRUE(replacement.ok());
  EXPECT_TRUE(world.handle->OwnsBinding(world.binding));
  EXPECT_FALSE(world.handle->OwnsBinding(candidate));
  EXPECT_EQ(world.handle->participant(), participant);
  EXPECT_EQ(world.handle->current_port(), port);
  const auto new_reader = replacement.value()->readers().front();
  const auto &new_query = successor.publication.query_context;
  EXPECT_FALSE(new_reader->current_state(new_query, 1000).ok());
  EXPECT_FALSE(new_reader->current_state(old_query, 1000).ok());
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return publisher->get_subscription_count() == 2U; }));
  clock->set(1050);
  message.position = {0.5};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto sample = old_reader->current_state(old_query, 1050);
    return sample.ok() && sample.value().received_timestamp_ns == 1050;
  }));
  // Candidate preparation does not retire the predecessor or accept a sample
  // before the route owner's positive readback and coherent commit.
  EXPECT_FALSE(new_reader->current_state(new_query, 1050).ok());
  EXPECT_DOUBLE_EQ(
      std::get<core::AngularPositionDTO>(
          old_reader->current_state(old_query, 1050).value().positions[0])
          .value_rad,
      0.5);
  replacement.value()->EnablePublication();
  EXPECT_TRUE(world.handle->OwnsBinding(world.binding));
  EXPECT_FALSE(world.handle->OwnsBinding(candidate));
  EXPECT_EQ(world.handle->current_port(), port);
  EXPECT_FALSE(new_reader->current_state(new_query, 1050).ok());
  clock->set(1075);
  message.position = {0.75};
  publisher->publish(message);
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return new_reader->current_state(new_query, 1075).ok(); }));
  EXPECT_DOUBLE_EQ(
      std::get<core::AngularPositionDTO>(
          new_reader->current_state(new_query, 1075).value().positions[0])
          .value_rad,
      0.75);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto sample = old_reader->current_state(old_query, 1075);
    return sample.ok() && sample.value().received_timestamp_ns == 1075;
  }));
  EXPECT_FALSE(old_reader->current_state(new_query, 1075).ok());
  EXPECT_FALSE(new_reader->current_state(old_query, 1075).ok());
  configured.value().reset();
  replacement.value().reset();
  // Owning readers independently keep their subscription/node/clock lease.
  EXPECT_EQ(publisher->get_subscription_count(), 2U);
  const auto pinned = old_reader->current_state(old_query, 1075).value();
  publisher.reset();
  world.handle.reset();
  EXPECT_EQ(old_reader->current_state(old_query, 1100).value(), pinned);
  EXPECT_TRUE(new_reader->current_state(new_query, 1100).ok());
  EXPECT_FALSE(old_reader->current_state(old_query, 1176).ok());
  EXPECT_EQ(world.manager.switch_requests(), 0U);
}

// The inactive JTC fixture sends no controller samples. After its initial
// activity is drained, the next owner-clock read comes from the actual measured
// subscription receipt. Hold that boundary to exercise concurrent last-owner
// release without relying on a timing window or adding a product test hook.
class BlockingMeasuredReceiptClock final : public core::IClock {
public:
  ~BlockingMeasuredReceiptClock() override { Release(); }

  core::TimePoint now() const override {
    std::unique_lock lock(mutex_);
    ++reads_;
    if (armed_) {
      entered_ = true;
      cv_.notify_all();
      cv_.wait(lock, [&] { return released_; });
    }
    return 1000;
  }
  void Arm() {
    std::lock_guard lock(mutex_);
    armed_ = true;
  }
  [[nodiscard]] bool Entered() const {
    std::lock_guard lock(mutex_);
    return entered_;
  }
  void Release() {
    std::lock_guard lock(mutex_);
    armed_ = false;
    released_ = true;
    cv_.notify_all();
  }
  [[nodiscard]] std::size_t Reads() const {
    std::lock_guard lock(mutex_);
    return reads_;
  }
private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  bool armed_{false};
  mutable bool entered_{false};
  bool released_{false};
  mutable std::size_t reads_{};
};

TEST(RetainedRos2ControlRuntimeHandle, MeasuredReceiptDoesNotOwnHandleAndTeardownDrainsBeforeClockRelease) {
  auto clock = std::make_shared<BlockingMeasuredReceiptClock>();
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto descriptor = MeasuredSourceDescriptor(world);
  const auto &query = descriptor.publication.query_context;
  const auto configured = world.handle->StageMeasuredStateSources(
      {descriptor}, clock, world.binding, std::nullopt);
  ASSERT_TRUE(configured.ok());
  const auto reader = configured.value()->readers().front();
  configured.value()->EnablePublication();
  auto publisher = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    return publisher->get_subscription_count() == 1U && world.handle->arm_activity().observed;
  }));
  EXPECT_FALSE(world.handle->arm_activity().controller_active);
  EXPECT_EQ(world.manager.switch_requests(), 0U);
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> weak_owner = world.handle;
  clock->Arm();
  sensor_msgs::msg::JointState message;
  message.name = {"source_joint_1"};
  message.position = {0.375};
  publisher->publish(message);
  const bool receipt_entered =
      fake::WaitUntil([&] { return clock->Entered(); });
  if (!receipt_entered)
    clock->Release();
  ASSERT_TRUE(receipt_entered);
  std::atomic<bool> destroyed{false};
  std::jthread destroyer([retained = std::move(world.handle), &destroyed]() mutable {
    retained.reset();
    destroyed.store(true, std::memory_order_release);
  });
  const bool no_callback_owner = fake::WaitUntil([&] { return weak_owner.expired(); });
  // If the regression recurs, rescue the old implementation's last callback
  // owner before unblocking it. The assertion reports the ownership error
  // without deliberately causing executor self-join during the test cleanup.
  auto rescue = no_callback_owner ? std::shared_ptr<RetainedRos2ControlRuntimeHandle>{}
                                 : weak_owner.lock();
  EXPECT_TRUE(no_callback_owner);
  EXPECT_FALSE(destroyed.load(std::memory_order_acquire));
  clock->Release();
  destroyer.join();
  if (rescue) {
    // In the prior implementation join only drained the external reset, not
    // the callback's strong owner. Keep the rescue until that owner positively
    // releases; the inactive fixture has no other continuing handle owners.
    EXPECT_TRUE(fake::WaitUntil([&] { return rescue.use_count() == 1; }));
    // Even after a failed bounded assertion, never unwind borrowed fixture
    // lifetimes while the callback still owns the handle. Actual completion
    // remains required; the existing CTest timeout bounds a stuck callback.
    while (rescue.use_count() != 1) std::this_thread::yield();
  }
  rescue.reset();
  EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
  EXPECT_TRUE(weak_owner.expired());
  const auto frozen = reader->current_state(query, 1000);
  ASSERT_TRUE(frozen.ok());
  EXPECT_DOUBLE_EQ(std::get<core::AngularPositionDTO>(frozen.value().positions[0]).value_rad, 0.375);
  EXPECT_EQ(frozen.value().received_timestamp_ns, 1000);
  const auto clock_reads = clock->Reads();
  EXPECT_EQ(reader->current_state(query, 1050).value(), frozen.value());
  EXPECT_FALSE(reader->current_state(query, 1101).ok());
  EXPECT_TRUE(reader->publication(query.control_binding_id, query.control_binding_revision).ok());
  EXPECT_EQ(clock->Reads(), clock_reads);
  EXPECT_EQ(world.manager.switch_requests(), 0U);
}

TEST(RetainedRos2ControlRuntimeHandle,
     MeasuredReaderOwnsTheActualClockBeyondHandleAndPreparedLease) {
  std::shared_ptr<const core::IObservedStateProvider> reader;
  std::weak_ptr<core::IClock> clock_lifetime;
  {
    auto clock = std::make_shared<core::FakeClock>();
    clock->set(1000);
    clock_lifetime = clock;
    ArmWorld world("arm_controller", nullptr, ArmBinding(),
                   clock);
    auto prepared = world.handle->StageMeasuredStateSources(
        {MeasuredSourceDescriptor(world)}, clock, world.binding, std::nullopt);
    ASSERT_TRUE(prepared.ok());
    reader = prepared.value()->readers().front();
    prepared.value().reset();
  }
  EXPECT_FALSE(clock_lifetime.expired());
  reader.reset();
  EXPECT_TRUE(clock_lifetime.expired());
}

TEST(RetainedRos2ControlRuntimeHandle,
     SharedContextKeepsSiblingActiveAndRetiredMeasuredReaderFrozen) {
  std::shared_ptr<const core::IObservedStateProvider> retained_reader;
  std::weak_ptr<rclcpp::Context> context_lifetime;
  std::weak_ptr<core::IClock> clock_lifetime;
  {
    auto context = std::make_shared<rclcpp::Context>();
    int argc = 0;
    context->init(argc, nullptr);
    context_lifetime = context;
    auto clock = std::make_shared<core::FakeClock>();
    clock->set(1000);
    clock_lifetime = clock;
    auto provider = [context] { return context; };
    ArmWorld world("arm_controller", nullptr, ArmBinding(),
                   clock, false, {}, provider);
    auto sibling = ros2_control_execution::Ros2TransportResources::create(
        "shared_context_io_" + fake::unique_suffix(), "", 2U, provider);
    const auto descriptor = MeasuredSourceDescriptor(world);
    const auto &query = descriptor.publication.query_context;
    auto prepared = world.handle->StageMeasuredStateSources(
        {descriptor}, clock, world.binding, std::nullopt);
    ASSERT_TRUE(prepared.ok());
    retained_reader = prepared.value()->readers().front();
    prepared.value()->EnablePublication();
    auto publisher = sibling->node()->create_publisher<sensor_msgs::msg::JointState>(
        world.prefix + "/joint_states", rclcpp::QoS(1));
    auto sibling_receipts = std::make_shared<std::atomic<unsigned>>(0U);
    const auto subscription = sibling->node()->create_subscription<sensor_msgs::msg::JointState>(
        world.prefix + "/joint_states", rclcpp::QoS(1),
        [sibling_receipts](sensor_msgs::msg::JointState::ConstSharedPtr) { ++*sibling_receipts; });
    world.handle->StartBackend();
    sibling->start();
    ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() == 2U; }));
    sensor_msgs::msg::JointState message;
    message.name = {"source_joint_1"};
    message.position = {0.375};
    publisher->publish(message);
    ASSERT_TRUE(fake::WaitUntil([&] {
      return retained_reader->current_state(query, 1000).ok() && sibling_receipts->load() == 1U;
    }));
    const auto frozen = retained_reader->current_state(query, 1000).value();
    prepared.value().reset();
    world.handle.reset();
    ASSERT_TRUE(context->is_valid());
    clock->set(1050);
    message.position = {0.75};
    publisher->publish(message);
    ASSERT_TRUE(fake::WaitUntil([&] { return sibling_receipts->load() == 2U; }));
    EXPECT_EQ(retained_reader->current_state(query, 1050).value(), frozen);
    EXPECT_FALSE(retained_reader->current_state(query, 1101).ok());
    sibling->quiesce();
    EXPECT_TRUE(context->is_valid());
    EXPECT_EQ(world.manager.switch_requests(), 0U);
  }
  // The frozen reader pins its actual Node/Context and receipt clock even
  // after the host holder, both transports and the prepared lease are gone.
  ASSERT_FALSE(context_lifetime.expired());
  EXPECT_TRUE(context_lifetime.lock()->is_valid());
  EXPECT_FALSE(clock_lifetime.expired());
  retained_reader.reset();
  EXPECT_TRUE(context_lifetime.expired());
  EXPECT_TRUE(clock_lifetime.expired());
}

TEST(RetainedRos2ControlRuntimeHandle,
     InvalidMeasuredCandidateDoesNotAlterExistingSource) {
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1000);
  ArmWorld world("arm_controller", nullptr, ArmBinding(), clock);
  const auto descriptor = MeasuredSourceDescriptor(world);
  const auto configured = world.handle->StageMeasuredStateSources(
      {descriptor}, clock, world.binding, std::nullopt);
  ASSERT_TRUE(configured.ok());
  configured.value()->EnablePublication();
  auto publisher = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      world.prefix + "/joint_states", rclcpp::QoS(1));
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return publisher->get_subscription_count() == 1U; }));
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources(
                       {descriptor}, std::make_shared<core::FakeClock>(),
                       world.binding, std::nullopt)
                   .ok());
  auto invalid = descriptor;
  invalid.source_joint_names.clear();
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({invalid}, clock, world.binding,
                                               std::nullopt)
                   .ok());
  invalid = descriptor;
  invalid.publication.query_context.runtime_epoch =
      core::RuntimeEpoch("foreign.runtime.epoch");
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({invalid}, clock, world.binding,
                                               std::nullopt)
                   .ok());
  invalid = descriptor;
  invalid.publication.source_precedence.front().source_id =
      "/other/joint_states";
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({invalid}, clock, world.binding,
                                               std::nullopt)
                   .ok());
  invalid = descriptor;
  invalid.publication.query_context.freshness_budget_ns += 1;
  invalid.publication.source_precedence.front().freshness_budget_ns += 1;
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({invalid}, clock, world.binding,
                                               std::nullopt)
                   .ok());
  invalid = descriptor;
  invalid.publication.authority_generation += 1;
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({invalid}, clock, world.binding,
                                               std::nullopt)
                   .ok());
  const std::vector<std::function<void(core::RuntimeParticipantBindingDTO &)>>
      foreign_owners{
          [](auto &value) {
            value.control_path->provider_instance_id =
                core::ProviderInstanceId("foreign.provider");
          },
          [](auto &value) {
            value.control_path->provider_runtime_epoch =
                core::RuntimeEpoch("foreign.epoch");
            value.runtime_unit_epochs.front().runtime_epoch =
                core::RuntimeEpoch("foreign.epoch");
          },
          [](auto &value) {
            value.model_bindings.front().model_revision =
                core::ModelRevision("foreign.model.revision");
          },
          [](auto &value) {
            value.resources.front().source_joint_name = "foreign_source_joint";
          },
          [](auto &value) {
            value.control_path->state_authority_id =
                core::StateAuthorityId("foreign.execution.authority");
          },
          [](auto &value) {
            value.control_path->active_control_configuration_generation =
                core::ActiveControlConfigurationGeneration(2U);
          }};
  for (std::size_t index = 0; index < foreign_owners.size(); ++index) {
    SCOPED_TRACE(index);
    auto value = world.binding.value();
    foreign_owners[index](value);
    auto candidate = core::verify_runtime_participant_binding(std::move(value));
    ASSERT_TRUE(candidate.ok()) << core::ErrorJson(candidate.error());
    // Last case is physically valid but the predecessor descriptor is not
    // the complete candidate query. All other cases also provide a matching
    // descriptor so physical validation itself must reject them.
    const auto proposed =
        index + 1 == foreign_owners.size()
            ? descriptor
            : MeasuredSourceDescriptor(candidate.value(), world.prefix);
    EXPECT_FALSE(world.handle
                     ->StageMeasuredStateSources(
                         {proposed}, clock, candidate.value(), std::nullopt)
                     .ok());
    EXPECT_TRUE(world.handle->OwnsBinding(world.binding));
  }
  EXPECT_FALSE(world.handle
                   ->StageMeasuredStateSources({descriptor}, clock,
                                               world.binding, GripperBinding())
                   .ok());
  sensor_msgs::msg::JointState message;
  message.name = {"source_joint_1"};
  message.position = {0.5};
  publisher->publish(message);
  const auto &query = descriptor.publication.query_context;
  ASSERT_TRUE(fake::WaitUntil([&] {
    return configured.value()
        ->readers()
        .front()
        ->current_state(query, 1000)
        .ok();
  }));
  EXPECT_EQ(publisher->get_subscription_count(), 1U);
  EXPECT_EQ(world.manager.switch_requests(), 0U);
}

// Active TCP: the test robot and an entry of its list, named by the
// compiled frame of its row.
const core::ControllableComponentId kRobot("robot");
[[nodiscard]] core::TcpEntryReferenceDTO TcpEntry(const std::string &frame) {
  return {{kRobot, core::CommandTargetId("arm")}, {kRobot, core::FrameRoleId(frame)}};
}
/// Its TCP list: one row per frame; `end_effector` marks the first.
[[nodiscard]] std::vector<RobotTcp> TcpRows(const std::vector<std::string> &frames,
                                            bool end_effector = true) {
  std::vector<RobotTcp> rows;
  for (const auto &frame : frames)
    rows.push_back(RobotTcp{TcpEntry(frame),
                            core::ProgramFrameBindingDTO{
                                {kRobot, core::FrameRoleId(frame)}, core::ModelInstanceId("model"),
                                core::ModelRevision("revision"), frame},
                            {}, end_effector && rows.empty(), false});
  return rows;
}

[[nodiscard]] std::vector<TcpFrameAssociation> TcpAssociations(
    const std::vector<RobotTcp> &rows) {
  std::vector<TcpFrameAssociation> associations;
  for (const auto &row : rows) associations.push_back({row.entry, row.contact_body_role_ids});
  return associations;
}

// --- The Real arm's actions ---------------------------------------------

// Active TCP: the value starts at the
// End-effector TCP, with a greater registration generation and sequence 0 at
// install; every confirmed change increments the sequence and is one event
// (previous, new, source, offset sent, registration generation, sequence);
// the same entry or an unknown one changes nothing; a reset goes back to the
// End-effector TCP. A reinstall (another runtime) has a greater generation.
// Mock (no adapter): every change commits at once.
TEST(RetainedRos2ControlRuntimeHandleTest, DirectTcpEffectsRespectTransportClaim) {
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}),
                                 TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->InstallTransportEffectClaim([] {
    return core::Result<std::shared_ptr<void>>::Err(
        core::MakeError("component_busy"));
  });
  const auto before = world.handle->ReadActiveTcp();
  const auto set = world.handle->SetActiveTcp(TcpEntry("tool"),
                                               core::ActiveTcpChangeSource::kProgram);
  ASSERT_FALSE(set.ok());
  EXPECT_EQ(set.error().code, "component_busy");
  const auto reset = world.handle->ResetActiveTcp();
  ASSERT_FALSE(reset.ok());
  EXPECT_EQ(reset.error().code, "component_busy");
  EXPECT_EQ(world.handle->ReadActiveTcp().sequence, before.sequence);
}

TEST(RetainedRos2ControlRuntimeHandleTest,
     ActiveTcpStartsAtTheEndEffectorAndRecordsEachConfirmedChange) {
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  EXPECT_THROW(world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp"}), TcpAssociations(TcpRows({"tcp"})), true),
               std::logic_error);
  std::vector<core::ActiveTcpChangeDTO> events;
  world.handle->BindActiveTcpEvents(
      [&](const core::ActiveTcpChangeDTO &change) { events.push_back(change); });
  world.handle->StartBackend();
  auto reading = world.handle->ReadActiveTcp();
  EXPECT_EQ(reading.robot, std::optional(kRobot));
  ASSERT_TRUE(reading.value);
  EXPECT_EQ(reading.value->entry, TcpEntry("tcp"));
  const auto installed = reading.sequence;
  EXPECT_EQ(installed, 0U);
  EXPECT_GT(reading.registration_generation, 0U);
  const auto initial_snapshot = world.handle->ReadRobotTcps();
  ASSERT_TRUE(initial_snapshot.read_provenance().has_value());
  EXPECT_EQ(initial_snapshot.read_provenance()->first, reading.registration_generation);
  EXPECT_EQ(initial_snapshot.read_provenance()->second, installed);
  ASSERT_TRUE(initial_snapshot.reference());
  EXPECT_EQ(*initial_snapshot.reference(), TcpEntry("tcp"));

  ASSERT_TRUE(world.handle
                  ->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kRobotControl)
                  .ok());
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].component_id, kRobot);
  EXPECT_EQ(events[0].previous, std::optional(TcpEntry("tcp")));
  EXPECT_EQ(events[0].entry, std::optional(TcpEntry("tool")));
  EXPECT_EQ(events[0].source, core::ActiveTcpChangeSource::kRobotControl);
  EXPECT_FALSE(events[0].offset_sent);
  reading = world.handle->ReadActiveTcp();
  EXPECT_EQ(reading.value->entry, TcpEntry("tool"));
  EXPECT_EQ(reading.sequence, installed + 1U);
  EXPECT_EQ(events[0].sequence, installed + 1U);
  EXPECT_EQ(events[0].registration_generation, reading.registration_generation);
  // The same entry, or one outside the list: no event.
  ASSERT_TRUE(world.handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram)
                  .ok());
  const auto unknown =
      world.handle->SetActiveTcp(TcpEntry("other"), core::ActiveTcpChangeSource::kProgram);
  ASSERT_FALSE(unknown.ok());
  EXPECT_TRUE(core::HasReason(unknown.error(), core::ErrorReason::active_tcp_unknown));
  EXPECT_EQ(events.size(), 1U);
  // A reset: the End-effector TCP, once.
  ASSERT_TRUE(world.handle->ResetActiveTcp().ok());
  ASSERT_TRUE(world.handle->ResetActiveTcp().ok());
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[1].entry, std::optional(TcpEntry("tcp")));
  EXPECT_EQ(events[1].source, core::ActiveTcpChangeSource::kReset);
  EXPECT_EQ(world.handle->ReadActiveTcp().sequence, installed + 2U);
  const auto after_round_trip = world.handle->ReadRobotTcps();
  ASSERT_TRUE(after_round_trip.read_provenance());
  EXPECT_EQ(after_round_trip.read_provenance()->first, reading.registration_generation);
  EXPECT_EQ(after_round_trip.read_provenance()->second, installed + 2U);
  EXPECT_EQ(after_round_trip.reference(), initial_snapshot.reference());
  EXPECT_EQ(initial_snapshot.read_provenance()->second, installed);
  EXPECT_EQ(events[1].sequence, installed + 2U);
  ArmWorld restarted;
  restarted.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  EXPECT_GT(restarted.handle->ReadActiveTcp().registration_generation,
            reading.registration_generation);
  EXPECT_EQ(restarted.handle->ReadActiveTcp().sequence, 0U);
}

TEST(RetainedRos2ControlRuntimeHandleTest, ActiveTcpRetainsDistinctTargetAndFrameOwners) {
  ArmWorld world;
  auto rows = TcpRows({"tcp", "tool"});
  rows[1].entry.frame.component_id = core::ControllableComponentId("tool_component");
  rows[1].frame.reference = rows[1].entry.frame;
  world.handle->InstallActiveTcp(kRobot, rows, TcpAssociations(rows), true);
  std::vector<core::ActiveTcpChangeDTO> events;
  world.handle->BindActiveTcpEvents([&](const auto &event) { events.push_back(event); });
  world.handle->StartBackend();
  const core::TcpEntryReferenceDTO selected{
      {kRobot, core::CommandTargetId("arm")},
      {core::ControllableComponentId("tool_component"), core::FrameRoleId("tool")}};
  ASSERT_TRUE(world.handle->SetActiveTcp(selected, core::ActiveTcpChangeSource::kProgram).ok());
  const auto reading = world.handle->ReadActiveTcp();
  ASSERT_TRUE(reading.reference);
  EXPECT_EQ(*reading.reference, selected);
  ASSERT_EQ(events.size(), 1U);
  ASSERT_TRUE(events.front().entry);
  EXPECT_EQ(*events.front().entry, selected);
}

TEST(RetainedRos2ControlRuntimeHandleTest, TcpAssociationsKeepTargetSpecificBodySets) {
  auto rows = TcpRows({"tcp"});
  const auto first = rows.front().entry;
  auto second = first;
  second.target.command_target_id = core::CommandTargetId("other_target");
  ActiveTcp tcp(rows, {{first, {core::CollisionBodyRoleId("body_a")}},
                       {second, {core::CollisionBodyRoleId("body_b")}}});
  ASSERT_TRUE(tcp.commit(second));
  ASSERT_TRUE(tcp.reference());
  EXPECT_EQ(*tcp.reference(), second);
  ASSERT_EQ(tcp.associations().size(), 2U);
  EXPECT_EQ(tcp.associations()[0].contact_body_role_ids.front(), core::CollisionBodyRoleId("body_a"));
  EXPECT_EQ(tcp.associations()[1].contact_body_role_ids.front(), core::CollisionBodyRoleId("body_b"));
}

TEST(RetainedRos2ControlRuntimeHandleTest, RebindResetsOnlyWhenTcpAssociationDisappears) {
  ArmWorld world;
  const auto rows = TcpRows({"tcp", "tool"});
  world.handle->InstallActiveTcp(kRobot, rows, TcpAssociations(rows), true);
  world.handle->StartBackend();
  const auto selected = TcpEntry("tool");
  ASSERT_TRUE(world.handle->SetActiveTcp(selected, core::ActiveTcpChangeSource::kProgram).ok());
  ASSERT_TRUE(world.handle->RebindRetainedToolContext(
      rows, {{TcpEntry("tcp"), {}}, {selected, {}}}, std::nullopt, {}, {}, {}, {}, {}).ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(selected));
  ASSERT_TRUE(world.handle->RebindRetainedToolContext(
      rows, {{TcpEntry("tcp"), {}}}, std::nullopt, {}, {}, {}, {}, {}).ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tcp")));
}

// A robot without an End-effector TCP has no Active TCP; a
// reset keeps none, and an explicit entry still sets it.
TEST(RetainedRos2ControlRuntimeHandleTest, NoEndEffectorTcpMeansNoActiveTcpUntilChosen) {
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}, false), TcpAssociations(TcpRows({"tcp", "tool"}, false)), true);
  world.handle->StartBackend();
  EXPECT_FALSE(world.handle->ReadActiveTcp().value);
  ASSERT_TRUE(world.handle->ResetActiveTcp().ok());
  EXPECT_FALSE(world.handle->ReadActiveTcp().value);
  ASSERT_TRUE(world.handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram)
                  .ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().value->entry, TcpEntry("tool"));
}

// A TCP-changing move under the robot's direct-control binding is Robot
// control's change; any other binding's is a Program's.
TEST(RetainedRos2ControlRuntimeHandleTest, AMoveRecordsRobotControlUnderItsDirectBinding) {
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true,
                                 core::ProgramBindingId("binding.direct"));
  std::vector<core::ActiveTcpChangeDTO> events;
  world.handle->BindActiveTcpEvents(
      [&](const core::ActiveTcpChangeDTO &change) { events.push_back(change); });
  world.handle->StartBackend();
  ASSERT_TRUE(world.handle
                  ->ApplyMotionToolContext(TcpEntry("tool"), core::ProgramBindingId("binding.direct"))
                  .ok());
  ASSERT_TRUE(world.handle
                  ->ApplyMotionToolContext(TcpEntry("tcp"), core::ProgramBindingId("binding.program"))
                  .ok());
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].source, core::ActiveTcpChangeSource::kRobotControl);
  EXPECT_EQ(events[1].source, core::ActiveTcpChangeSource::kProgram);
}

// OD-220: every Active TCP change (Set TCP, a move's TCP step, Reset, and the
// reset of an Apply rebind) is built under the handle's lock and handed to
// the sink after it: the sink reads the handle (it would deadlock under the
// lock) and sees exactly the committed value, generation and sequence.
TEST(RetainedRos2ControlRuntimeHandleTest, ActiveTcpEventIsPostedAfterTheHandleLock) {
  ArmWorld world;
  const auto rows = TcpRows({"tcp", "tool"});
  world.handle->InstallActiveTcp(kRobot, rows, TcpAssociations(rows), true);
  auto *handle = world.handle.get();
  std::vector<core::ActiveTcpChangeDTO> events;
  std::vector<ActiveTcpReading> readings;
  handle->BindActiveTcpEvents([&](const core::ActiveTcpChangeDTO &change) {
    events.push_back(change);
    readings.push_back(handle->ReadActiveTcp());
  });
  world.handle->StartBackend();
  ASSERT_TRUE(handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram).ok());
  ASSERT_TRUE(handle->ApplyMotionToolContext(TcpEntry("tcp")).ok());
  ASSERT_TRUE(handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram).ok());
  ASSERT_TRUE(handle->ResetActiveTcp().ok());
  ASSERT_TRUE(handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram).ok());
  // The rebind drops the selected TCP's association: a reset on a new
  // registration generation.
  ASSERT_TRUE(handle->RebindRetainedToolContext(
      rows, {{TcpEntry("tcp"), {}}}, std::nullopt, {}, {}, {}, {}, {}).ok());
  ASSERT_EQ(events.size(), 6U);
  ASSERT_EQ(readings.size(), 6U);
  EXPECT_EQ(events[1].source, core::ActiveTcpChangeSource::kProgram);
  EXPECT_EQ(events[3].source, core::ActiveTcpChangeSource::kReset);
  EXPECT_EQ(events[5].source, core::ActiveTcpChangeSource::kReset);
  EXPECT_GT(events[5].registration_generation, events[4].registration_generation);
  for (std::size_t index = 0U; index < events.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(readings[index].registration_generation, events[index].registration_generation);
    EXPECT_EQ(readings[index].sequence, events[index].sequence);
    EXPECT_EQ(readings[index].reference, events[index].entry);
  }
}

// OD-220: the post runs inside the robot's arm step, so a later change of the
// same robot waits for an earlier change's post and the posts keep the
// commit order.
TEST(RetainedRos2ControlRuntimeHandleTest, ActiveTcpPostsOfOneRobotKeepTheCommitOrder) {
  ArmWorld world;
  const auto rows = TcpRows({"tcp", "tool"});
  world.handle->InstallActiveTcp(kRobot, rows, TcpAssociations(rows), true);
  auto *handle = world.handle.get();
  std::mutex events_mutex;
  std::vector<core::ActiveTcpChangeDTO> events;
  std::promise<void> first_entered;
  std::promise<void> release_first;
  const auto released = release_first.get_future().share();
  handle->BindActiveTcpEvents([&](const core::ActiveTcpChangeDTO &change) {
    {
      std::lock_guard lock(events_mutex);
      events.push_back(change);
    }
    if (change.entry == std::optional(TcpEntry("tool"))) {
      first_entered.set_value();
      released.wait();
    }
  });
  world.handle->StartBackend();
  auto first = std::async(std::launch::async, [&] {
    return handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram);
  });
  ASSERT_EQ(first_entered.get_future().wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  // The first change is committed and readable while its post runs.
  EXPECT_EQ(handle->ReadActiveTcp().reference, std::optional(TcpEntry("tool")));
  auto second = std::async(std::launch::async, [&] {
    return handle->SetActiveTcp(TcpEntry("tcp"), core::ActiveTcpChangeSource::kRobotControl);
  });
  EXPECT_EQ(second.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
  {
    std::lock_guard lock(events_mutex);
    EXPECT_EQ(events.size(), 1U);
  }
  release_first.set_value();
  ASSERT_TRUE(first.get().ok());
  ASSERT_TRUE(second.get().ok());
  std::lock_guard lock(events_mutex);
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].entry, std::optional(TcpEntry("tool")));
  EXPECT_EQ(events[1].entry, std::optional(TcpEntry("tcp")));
  EXPECT_EQ(events[1].sequence, events[0].sequence + 1U);
}

// Mock and Isaac have no tool-context hook: nothing to apply.
// Active TCP: a TCP change commits at once.
TEST(RetainedRos2ControlRuntimeHandleTest, WithoutAToolContextHookATcpChangeCommitsAlone) {
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  EXPECT_FALSE(world.handle->HasToolContext());
  EXPECT_TRUE(world.handle->ApplyMotionToolContext(TcpEntry("tool")).ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().value->entry, TcpEntry("tool"));
  EXPECT_TRUE(world.handle->ApplyLatestCommittedToolPayload().ok());
  // Nothing re-armed: nothing to rebind.
  EXPECT_TRUE(world.handle->RebindPendingRearm().ok());
}

// The vendor family's tool-context hook is the one path of the
// TCP offset; it is installed once, complete, with the tool context sources.
TEST(RetainedRos2ControlRuntimeHandleTest, TheToolContextHookSendsTheMovesTcpOffset) {
  ArmWorld world;
  std::vector<std::optional<core::Pose3DTO>> offsets;
  ToolContextHook hook{[&](const std::optional<core::Pose3DTO> &offset,
                           const std::optional<core::ToolContextPointMassDTO> &,
                           const bool at_enable, const auto &, const std::stop_token &) {
                         EXPECT_FALSE(at_enable);
                         offsets.push_back(offset);
                         return core::Result<bool>::Ok(false);
                       },
                       std::chrono::seconds(1)};
  core::ToolContextDTO tool;
  tool.tcp_pose_in_flange.position_m.z_m = 0.1;
  const auto source = [&](const std::optional<std::string> &frame) {
    return core::Result<core::ToolContextDTO>::Ok(frame ? tool : core::ToolContextDTO{});
  };
  const auto composed = [&](const std::optional<std::string> &frame,
                            const core::LogicalSceneSnapshotDTO &) { return source(frame); };
  EXPECT_THROW(world.handle->InstallToolContext(ToolContextHook{}, source, composed, composed),
               std::logic_error);
  world.handle->InstallToolContext(hook, source, composed, composed);
  EXPECT_TRUE(world.handle->HasToolContext());
  EXPECT_THROW(world.handle->InstallToolContext(hook, source, composed, composed),
               std::logic_error);
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  ASSERT_TRUE(world.handle->ApplyMotionToolContext(TcpEntry("tool")).ok());
  ASSERT_EQ(offsets.size(), 1U);
  EXPECT_EQ(offsets.front(), std::optional(tool.tcp_pose_in_flange));
  EXPECT_EQ(world.handle->ReadActiveTcp().value->entry, TcpEntry("tool"));
}

// A hook call that may still act is the component's tool-context fault
// until Recover; the Active TCP stays unchanged.
TEST(RetainedRos2ControlRuntimeHandleTest, AToolContextCallThatMayStillActFaultsTheComponent) {
  ArmWorld world;
  ToolContextHook hook{[](const std::optional<core::Pose3DTO> &,
                          const std::optional<core::ToolContextPointMassDTO> &, bool,
                          const auto &, const std::stop_token &) {
                         link::ErrorDetailsControllerCallT call;
                         call.effect = link::ErrorDetailsControllerCallEffect::possible;
                         auto error = core::MakeError("robot_controller_unresponsive", std::move(call));
                         core::SetExternalText(error, "no answer", link::kControllerTextBytes);
                         return core::Result<bool>::Err(std::move(error));
                       },
                       std::chrono::seconds(1)};
  const auto source = [](const std::optional<std::string> &) {
    return core::Result<core::ToolContextDTO>::Ok({});
  };
  const auto composed = [&](const std::optional<std::string> &frame,
                            const core::LogicalSceneSnapshotDTO &) { return source(frame); };
  world.handle->InstallToolContext(hook, source, composed, composed);
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  const auto refused = world.handle->ApplyMotionToolContext(TcpEntry("tool"));
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, "robot_controller_unresponsive");
  EXPECT_EQ(world.handle->ReadActiveTcp().value->entry, TcpEntry("tcp"));
  const auto fault = world.handle->ReadObservation(0).tool_context_fault;
  ASSERT_TRUE(fault.has_value());
  EXPECT_EQ(fault->reason, core::ErrorReason::tool_context_unconfirmed);
  ASSERT_TRUE(fault->external_text.has_value());
  EXPECT_EQ(fault->external_text->text, "no answer");
}

// A vendor driver may reactivate the trajectory controller itself after the
// Enable's tool-context re-arm: the reported active controller satisfies the
// Enable, bound with no switch (a strict activation would be refused).
TEST(RetainedRos2ControlRuntimeHandleTest,
     AnEnableWhoseHookLeftTheControllerActiveBindsItWithoutASwitch) {
  ArmWorld world;
  ToolContextHook hook{[&](const std::optional<core::Pose3DTO> &,
                           const std::optional<core::ToolContextPointMassDTO> &,
                           const bool at_enable, const auto &, const std::stop_token &) {
                         if (at_enable) {
                           world.manager.SetControllerActive(true);
                           EXPECT_TRUE(fake::WaitUntil(
                               [&] { return world.handle->arm_activity().controller_active; }));
                         }
                         return core::Result<bool>::Ok(at_enable);
                       },
                       std::chrono::seconds(1)};
  const auto source = [](const std::optional<std::string> &) {
    return core::Result<core::ToolContextDTO>::Ok({});
  };
  const auto composed = [&](const std::optional<std::string> &frame,
                            const core::LogicalSceneSnapshotDTO &) { return source(frame); };
  world.handle->InstallToolContext(hook, source, composed, composed);
  const auto committed = std::make_shared<const core::LogicalSceneSnapshotDTO>(
      core::LogicalSceneSnapshotDTO{
          {core::SceneId("sha256:" + std::string(64, 'a')), 1U,
           core::ContentDigest("sha256:" + std::string(64, 'b'))},
          core::CellId("cell"), 0U, 0U, 0U, core::CollisionPolicySnapshot{}, {}, {}});
  world.handle->InstallCommittedSceneSource([&] { return committed; });
  world.handle->StartBackend();
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  const auto switches = world.manager.switch_requests();
  const auto enabled = world.handle->ActivateArmController({}, Soon());
  EXPECT_EQ(enabled.outcome, Outcome::kSucceeded);
  EXPECT_EQ(world.manager.switch_requests(), switches);
  EXPECT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kEnabled));
}

// --- OD-69: lifecycle serialization without a lock across a call --------

[[nodiscard]] std::shared_ptr<const core::LogicalSceneSnapshotDTO> CommittedTestScene() {
  return std::make_shared<const core::LogicalSceneSnapshotDTO>(core::LogicalSceneSnapshotDTO{
      {core::SceneId("sha256:" + std::string(64, 'a')), 1U,
       core::ContentDigest("sha256:" + std::string(64, 'b'))},
      core::CellId("cell"), 0U, 0U, 0U, core::CollisionPolicySnapshot{}, {}, {}});
}

// A motion start's payload update never waits behind a lifecycle step: with
// a gripper Enable unanswered by the controller manager, the arm's changed
// payload is sent and confirmed while that step is still in flight.
TEST(RetainedRos2ControlRuntimeHandleTest,
     AMotionStartPayloadCompletesWhileAGripperSwitchIsUnanswered) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  GripperWorld world;
  std::atomic<double> mass{1.0};
  std::mutex loads_mutex;
  std::vector<core::ToolContextPointMassDTO> loads;
  ToolContextHook hook{[&](const std::optional<core::Pose3DTO> &,
                           const std::optional<core::ToolContextPointMassDTO> &load, bool,
                           const auto &, const std::stop_token &) {
                         if (load) {
                           std::lock_guard lock(loads_mutex);
                           loads.push_back(*load);
                         }
                         return core::Result<bool>::Ok(false);
                       },
                       std::chrono::seconds(1)};
  const auto source = [](const std::optional<std::string> &) {
    return core::Result<core::ToolContextDTO>::Ok({});
  };
  const auto composed = [&](const std::optional<std::string> &,
                            const core::LogicalSceneSnapshotDTO &) {
    core::ToolContextDTO tool;
    tool.payload_mass_kg = mass.load();
    return core::Result<core::ToolContextDTO>::Ok(tool);
  };
  world.handle->InstallToolContext(hook, source, composed, composed);
  const auto committed = CommittedTestScene();
  world.handle->InstallCommittedSceneSource([committed] { return committed; });
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}),
                                 TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::EndpointsSettled(*world.handle); }));
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->ActivateArmController({}, Soon()).outcome == Outcome::kSucceeded;
  }));
  world.manager.SetGripperRepliesPaused(true);
  auto gripper = std::async(std::launch::async, [&] {
    return world.handle->SwitchGripperController(true, {}, Soon());
  });
  const bool held = fake::WaitUntil([&] { return world.manager.gripper_reply_waiting(); });
  std::size_t sent_before = 0U;
  {
    std::lock_guard lock(loads_mutex);
    sent_before = loads.size();
  }
  mass = 2.0;
  auto payload = std::async(std::launch::async,
                            [&] { return world.handle->ApplyLatestCommittedToolPayload(); });
  const bool completed = payload.wait_for(2s) == std::future_status::ready;
  // A TCP step re-arms the robot (its driver cycles the controllers): any
  // lifecycle step in flight refuses it at once; the move's TCP already the
  // Active TCP needs no step.
  auto tcp_step = std::async(std::launch::async,
                             [&] { return world.handle->ApplyMotionToolContext(TcpEntry("tool")); });
  const bool tcp_step_returned = tcp_step.wait_for(2s) == std::future_status::ready;
  const auto unchanged = world.handle->ApplyMotionToolContext(TcpEntry("tcp"));
  const bool gripper_still_in_flight = Access::GripperStepInFlight(*world.handle);
  world.manager.SetGripperRepliesPaused(false);
  ASSERT_TRUE(held);
  ASSERT_TRUE(completed);
  ASSERT_TRUE(tcp_step_returned);
  EXPECT_TRUE(gripper_still_in_flight);
  const auto refused_tcp = tcp_step.get();
  ASSERT_FALSE(refused_tcp.ok());
  EXPECT_EQ(refused_tcp.error().code, "execution_rejected");
  EXPECT_TRUE(core::HasReason(refused_tcp.error(),
                              core::ErrorReason::component_lifecycle_step_in_flight));
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tcp")));
  EXPECT_TRUE(unchanged.ok());
  const auto applied = payload.get();
  ASSERT_TRUE(applied.ok()) << core::ErrorJson(applied.error());
  {
    std::lock_guard lock(loads_mutex);
    ASSERT_EQ(loads.size(), sent_before + 1U);
    EXPECT_EQ(loads.back().mass_kg, 2.0);
  }
  static_cast<void>(gripper.get());
}

// Two lifecycle steps still run one at a time, in the order they claim: a
// Set TCP behind a Disable whose switch is unanswered waits (holding no lock)
// and runs once the Disable ends.
TEST(RetainedRos2ControlRuntimeHandleTest, LifecycleStepsStillRunOneAtATime) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}),
                                 TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::EndpointsSettled(*world.handle); }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().controller_active; }));
  world.manager.SetSwitchRepliesPaused(true);
  auto disable = std::async(std::launch::async,
                            [&] { return world.handle->DeactivateArmController({}, Soon()); });
  const bool held = fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  const bool arm_in_flight = Access::ArmStepInFlight(*world.handle);
  auto set = std::async(std::launch::async, [&] {
    return world.handle->SetActiveTcp(TcpEntry("tool"), core::ActiveTcpChangeSource::kProgram);
  });
  const bool set_waited = set.wait_for(300ms) == std::future_status::timeout;
  const auto during = world.handle->ReadActiveTcp().reference;
  world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(held);
  EXPECT_TRUE(arm_in_flight);
  EXPECT_TRUE(set_waited);
  EXPECT_EQ(during, std::optional(TcpEntry("tcp")));
  const auto disabled = disable.get();
  EXPECT_EQ(disabled.outcome, Outcome::kSucceeded) << SwitchFailureText(disabled);
  ASSERT_TRUE(set.get().ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tool")));
  EXPECT_FALSE(Access::ArmStepInFlight(*world.handle));
}

// No lock is held across an unanswered controller-manager switch: during the
// Enable's wait the machine owner's activity callback (it takes the handle's
// state lock) is applied, and a motion start's payload check (Mock: no hook)
// completes; formerly both serialized on the switch mutex.
TEST(RetainedRos2ControlRuntimeHandleTest, NoLockIsHeldAcrossAnUnansweredSwitch) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  const auto committed = CommittedTestScene();
  world.handle->InstallCommittedSceneSource([committed] { return committed; });
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && activity.controller_loaded && activity.hardware_active &&
           Access::EndpointsSettled(*world.handle);
  }));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SwitchController>(
      world.handle->node(), world.prefix + "/controller_manager/switch_controller", 10s));
  world.manager.SetSwitchRepliesPaused(true);
  auto enable = std::async(std::launch::async,
                           [&] { return world.handle->ActivateArmController({}, Soon()); });
  const bool held = fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  const bool arm_in_flight = Access::ArmStepInFlight(*world.handle);
  world.manager.SetBroadcasterActive(true);
  const bool callback_applied = fake::WaitUntil(
      [&] { return world.handle->arm_activity().broadcaster_active; }, 2s);
  auto payload = std::async(std::launch::async,
                            [&] { return world.handle->ApplyLatestCommittedToolPayload(); });
  const bool payload_completed = payload.wait_for(1s) == std::future_status::ready;
  const bool still_unanswered = world.manager.reply_waiting();
  world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(held);
  EXPECT_TRUE(arm_in_flight);
  EXPECT_TRUE(callback_applied);
  EXPECT_TRUE(payload_completed);
  EXPECT_TRUE(still_unanswered);
  if (payload_completed) {
    EXPECT_TRUE(payload.get().ok());
  }
  const auto enabled = enable.get();
  EXPECT_EQ(enabled.outcome, Outcome::kSucceeded) << SwitchFailureText(enabled);
  // OD-644: the real handle's graph observer, clients, controller load and
  // lifecycle switch wait all ran; rclcpp's GraphListener never started in
  // the handle's context (GraphListener::is_started, rclcpp 32.0.3).
  const auto listener =
      world.handle->node()->get_node_base_interface()->get_context()->get_graph_listener();
  ASSERT_TRUE(listener);
  EXPECT_FALSE(listener->is_started());
}

// A motion start meeting an arm lifecycle step in flight is refused at once,
// typed, with nothing sent (OD-69); the payload follower waits instead.
TEST(RetainedRos2ControlRuntimeHandleTest, AMotionStartMeetingAnArmLifecycleStepIsRefusedAtOnce) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  std::atomic<double> mass{1.0};
  std::atomic<std::size_t> sends{0U};
  ToolContextHook hook{[&](const std::optional<core::Pose3DTO> &,
                           const std::optional<core::ToolContextPointMassDTO> &, bool,
                           const auto &, const std::stop_token &) {
                         ++sends;
                         return core::Result<bool>::Ok(false);
                       },
                       std::chrono::seconds(1)};
  const auto source = [](const std::optional<std::string> &) {
    return core::Result<core::ToolContextDTO>::Ok({});
  };
  const auto composed = [&](const std::optional<std::string> &,
                            const core::LogicalSceneSnapshotDTO &) {
    core::ToolContextDTO tool;
    tool.payload_mass_kg = mass.load();
    return core::Result<core::ToolContextDTO>::Ok(tool);
  };
  world.handle->InstallToolContext(hook, source, composed, composed);
  const auto committed = CommittedTestScene();
  world.handle->InstallCommittedSceneSource([committed] { return committed; });
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}),
                                 TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::EndpointsSettled(*world.handle); }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().controller_active; }));
  world.manager.SetSwitchRepliesPaused(true);
  auto disable = std::async(std::launch::async,
                            [&] { return world.handle->DeactivateArmController({}, Soon()); });
  const bool held = fake::WaitUntil([&] { return world.manager.reply_waiting(); });
  mass = 2.0;
  const auto sent_before = sends.load();
  auto start = std::async(std::launch::async, [&] {
    return std::pair{world.handle->ApplyLatestCommittedToolPayload(),
                     world.handle->ApplyMotionToolContext(TcpEntry("tcp"))};
  });
  const bool refused_at_once = start.wait_for(2s) == std::future_status::ready;
  auto follower = std::async(std::launch::async,
                             [&] { return world.handle->FollowLatestCommittedToolPayload(); });
  const bool follower_waited = follower.wait_for(300ms) == std::future_status::timeout;
  world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(held);
  ASSERT_TRUE(refused_at_once);
  EXPECT_TRUE(follower_waited);
  const auto [payload, tcp] = start.get();
  for (const auto *refused : {&payload, &tcp}) {
    ASSERT_FALSE(refused->ok());
    EXPECT_EQ(refused->error().code, "execution_rejected");
    EXPECT_TRUE(core::HasReason(refused->error(),
                                core::ErrorReason::component_lifecycle_step_in_flight));
  }
  EXPECT_EQ(sends.load(), sent_before);
  EXPECT_EQ(disable.get().outcome, Outcome::kSucceeded);
  // Disabled: the follower's update sends nothing (Enable re-syncs).
  EXPECT_TRUE(follower.get().ok());
}

// --- OD-619: the re-arm is the robot's action; a Stop never cuts it ----

/// A vendor hook whose TCP offset send re-arms the robot: the test holds
/// its vendor calls; released, the driver reactivates its controllers. The
/// hook holds its own state (the action thread may still be in it).
struct RearmingHook final {
  struct State final {
    std::atomic<int> sends{0};
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};
    std::atomic<bool> done{false};
  };
  explicit RearmingHook(ArmWorld &world, const bool reactivate = true)
      : entered_future(state->entered.get_future()) {
    hook = ToolContextHook{
        [state = state, manager = &world.manager, reactivate](
            const std::optional<core::Pose3DTO> &offset,
            const std::optional<core::ToolContextPointMassDTO> &, const bool at_enable,
            const auto &, const std::stop_token &) {
          if (!offset || at_enable) return core::Result<bool>::Ok(false);
          if (state->sends.fetch_add(1) == 0) state->entered.set_value();
          state->released.wait();  // the vendor calls: nothing here observes a Stop
          if (reactivate) {
            manager->SetHardwareActive(true);
            manager->SetAllControllersActive(true);
          }
          return core::Result<bool>::Ok(true);
        },
        std::chrono::seconds(30)};
  }
  /// Releases the held calls on every exit path (before the world goes).
  ~RearmingHook() { Release(); }
  void Release() {
    if (!state->done.exchange(true)) state->release.set_value();
  }
  [[nodiscard]] bool Entered() {
    return entered_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  }
  [[nodiscard]] int sends() const { return state->sends.load(); }
  std::shared_ptr<State> state{std::make_shared<State>()};
  std::future<void> entered_future;
  ToolContextHook hook;
};

void InstallRearmingArm(ArmWorld &world, const RearmingHook &rearm) {
  const auto source = [](const std::optional<std::string> &frame) {
    core::ToolContextDTO tool;
    if (frame) tool.tcp_pose_in_flange.position_m.z_m = 0.1;
    return core::Result<core::ToolContextDTO>::Ok(tool);
  };
  const auto composed = [source](const std::optional<std::string> &frame,
                                 const core::LogicalSceneSnapshotDTO &) { return source(frame); };
  world.handle->InstallToolContext(rearm.hook, source, composed, composed);
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}),
                                 TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
}

// A Stop during the motion's re-arm ends the motion's wait at once (the
// participant then refuses the goal as stopped: nothing sent), but never the
// re-arm: it runs to its end, rebind and Active TCP commit included, as the
// robot's own action.
TEST(RetainedRos2ControlRuntimeHandleTest, AStopEndsTheMotionsWaitButNeverTheRearm) {
  ArmWorld world;
  RearmingHook rearm(world);
  InstallRearmingArm(world, rearm);
  std::stop_source stop;
  auto motion = std::async(std::launch::async, [&] {
    return world.handle->ApplyMotionToolContext(TcpEntry("tool"), {}, stop.get_token());
  });
  ASSERT_TRUE(rearm.Entered());
  EXPECT_TRUE(world.handle->RearmInFlight());
  stop.request_stop();
  ASSERT_EQ(motion.wait_for(2s), std::future_status::ready) << "the Stop waited for the re-arm";
  const auto stopped = motion.get();
  ASSERT_FALSE(stopped.ok());
  EXPECT_TRUE(core::HasReason(stopped.error(), core::ErrorReason::execution_port_stop_in_flight));
  // Not cut: still running, the Active TCP committed only at its end.
  EXPECT_TRUE(world.handle->RearmInFlight());
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tcp")));
  rearm.Release();
  ASSERT_TRUE(world.handle->AwaitRearmAction({}, std::chrono::steady_clock::now() + 30s));
  EXPECT_FALSE(world.handle->RearmInFlight());
  EXPECT_EQ(rearm.sends(), 1);
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tool")));
  // Rebound by the action itself: the next motion's sync has nothing to do.
  EXPECT_TRUE(world.handle->RebindPendingRearm().ok());
  EXPECT_EQ(rearm.sends(), 1);
}

/// Starts a re-arm action for `tool` and stops its motion at once once its
/// vendor calls are held: the action keeps running (OD-619).
void StartStoppedRearm(ArmWorld &world, RearmingHook &rearm) {
  std::stop_source stop;
  auto first = std::async(std::launch::async, [&world, token = stop.get_token()] {
    return world.handle->ApplyMotionToolContext(TcpEntry("tool"), {}, token);
  });
  ASSERT_TRUE(rearm.Entered());
  stop.request_stop();
  ASSERT_EQ(first.wait_for(2s), std::future_status::ready);
  EXPECT_FALSE(first.get().ok());
  EXPECT_TRUE(world.handle->RearmInFlight());
}

// H1: a Start meanwhile never waits in its pre-planning sync (the action
// owns its rebind); its one wait is the tool-context step's, which its own
// Stop ends at once. After the action, the next motion sends nothing again.
TEST(RetainedRos2ControlRuntimeHandleTest, AStartsOnlyRearmWaitIsTheToolContextStepsAndAStopEndsIt) {
  ArmWorld world;
  RearmingHook rearm(world);
  InstallRearmingArm(world, rearm);
  StartStoppedRearm(world, rearm);
  auto sync = std::async(std::launch::async, [&] { return world.handle->RebindPendingRearm(); });
  ASSERT_EQ(sync.wait_for(2s), std::future_status::ready) << "the sync waited for the re-arm";
  EXPECT_TRUE(sync.get().ok());
  std::stop_source stop;
  auto waiting = std::async(std::launch::async,
                            [&] { return world.handle->AwaitRearmAction(stop.get_token(), std::nullopt); });
  EXPECT_EQ(waiting.wait_for(200ms), std::future_status::timeout);
  stop.request_stop();
  ASSERT_EQ(waiting.wait_for(2s), std::future_status::ready) << "the Stop waited for the re-arm";
  EXPECT_FALSE(waiting.get());
  EXPECT_TRUE(world.handle->RearmInFlight());
  rearm.Release();
  ASSERT_TRUE(world.handle->AwaitRearmAction({}, std::chrono::steady_clock::now() + 30s));
  EXPECT_TRUE(world.handle->ApplyMotionToolContext(TcpEntry("tool")).ok());
  EXPECT_EQ(rearm.sends(), 1);
}

// M1: a Stop before the re-arm starts prevents it: nothing sent, nothing
// committed, no action runs.
TEST(RetainedRos2ControlRuntimeHandleTest, AStopBeforeTheRearmStartsSendsNothing) {
  ArmWorld world;
  RearmingHook rearm(world);
  InstallRearmingArm(world, rearm);
  std::stop_source stop;
  stop.request_stop();
  const auto refused = world.handle->ApplyMotionToolContext(TcpEntry("tool"), {}, stop.get_token());
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(core::HasReason(refused.error(), core::ErrorReason::execution_port_stop_in_flight));
  EXPECT_FALSE(world.handle->RearmInFlight());
  EXPECT_EQ(rearm.sends(), 0);
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tcp")));
}

// M4: the action's thread holds no lease on its handle (its destructor and
// teardown never run there).
TEST(RetainedRos2ControlRuntimeHandleTest, ARunningRearmHoldsNoLeaseOnItsHandle) {
  ArmWorld world;
  RearmingHook rearm(world);
  InstallRearmingArm(world, rearm);
  const auto leases = world.handle.use_count();
  StartStoppedRearm(world, rearm);
  EXPECT_EQ(world.handle.use_count(), leases);
  rearm.Release();
  ASSERT_TRUE(world.handle->AwaitRearmAction({}, std::chrono::steady_clock::now() + 30s));
}

// Teardown waits for a running re-arm within its deadline only: past it the
// quiesce is unresolved ("rearm"); once the action ended it settles.
TEST(RetainedRos2ControlRuntimeHandleTest, QuiesceWithANeverEndingRearmIsUnresolvedAtItsDeadline) {
  using Outcome = RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome;
  ArmWorld world;
  RearmingHook rearm(world);
  InstallRearmingArm(world, rearm);
  StartStoppedRearm(world, rearm);
  const auto unresolved =
      world.handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 300ms);
  EXPECT_EQ(unresolved.outcome, Outcome::kUnresolved);
  EXPECT_STREQ(unresolved.stage, "rearm");
  EXPECT_EQ(unresolved.code, "component_quiesce_not_drained");
  EXPECT_TRUE(world.handle->RearmInFlight());
  rearm.Release();
  EXPECT_EQ(world.handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 30s).outcome,
            Outcome::kSettled);
  EXPECT_FALSE(world.handle->RearmInFlight());
  EXPECT_EQ(rearm.sends(), 1);
}

// A lifecycle step (Disable) and an Active TCP change wait for the running
// re-arm (it holds the arm step); none is refused or races it.
TEST(RetainedRos2ControlRuntimeHandleTest, LifecycleStepsWaitForARunningRearm) {
  ArmWorld world;
  RearmingHook rearm(world);
  // The Enable's tool-context re-sync reads the committed Scene (installed
  // before start); without one the Enable is not sent.
  const auto committed = CommittedTestScene();
  world.handle->InstallCommittedSceneSource([committed] { return committed; });
  InstallRearmingArm(world, rearm);
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  StartStoppedRearm(world, rearm);
  auto disable = std::async(std::launch::async, [&] {
    return world.handle->DeactivateArmController({}, std::chrono::steady_clock::now() + 30s);
  });
  EXPECT_EQ(disable.wait_for(200ms), std::future_status::timeout);
  EXPECT_FALSE(world.handle->AwaitRearmAction({}, std::chrono::steady_clock::now() + 50ms));
  rearm.Release();
  ASSERT_EQ(disable.wait_for(30s), std::future_status::ready);
  EXPECT_EQ(disable.get().outcome, Outcome::kSucceeded);
  EXPECT_FALSE(world.handle->RearmInFlight());
}

// The re-arm's rebind waits are woken by the activity report (WaitObserved),
// not polled: the reactivation reported, the action ends promptly although
// its bound is 30 s.
TEST(RetainedRos2ControlRuntimeHandleTest, ARearmRebindIsWokenByTheActivityReport) {
  ArmWorld world;
  RearmingHook rearm(world, /*reactivate=*/false);
  InstallRearmingArm(world, rearm);
  auto motion = std::async(std::launch::async,
                           [&] { return world.handle->ApplyMotionToolContext(TcpEntry("tool")); });
  ASSERT_TRUE(rearm.Entered());
  rearm.Release();
  EXPECT_EQ(motion.wait_for(200ms), std::future_status::timeout);  // waiting for the driver
  const auto reported = std::chrono::steady_clock::now();
  world.manager.SetHardwareActive(true);
  world.manager.SetAllControllersActive(true);
  ASSERT_EQ(motion.wait_for(30s), std::future_status::ready);
  EXPECT_LT(std::chrono::steady_clock::now() - reported, 5s);
  EXPECT_TRUE(motion.get().ok());
  EXPECT_EQ(world.handle->ReadActiveTcp().reference, std::optional(TcpEntry("tool")));
}

TEST(RetainedRos2ControlRuntimeHandleTest, MockMotionCheckWaitsForCommittedScene) {
  ArmWorld world;
  std::shared_ptr<const core::LogicalSceneSnapshotDTO> committed;
  world.handle->InstallCommittedSceneSource([&] { return committed; });
  world.handle->InstallActiveTcp(kRobot, TcpRows({"tcp", "tool"}), TcpAssociations(TcpRows({"tcp", "tool"})), true);
  world.handle->StartBackend();
  const auto unavailable = world.handle->ApplyLatestCommittedToolPayload();
  ASSERT_FALSE(unavailable.ok());
  EXPECT_TRUE(core::HasReason(unavailable.error(), core::ErrorReason::execution_port_not_ready));
  committed = std::make_shared<const core::LogicalSceneSnapshotDTO>(
      core::LogicalSceneSnapshotDTO{
          {core::SceneId("sha256:" + std::string(64, 'a')), 1U,
           core::ContentDigest("sha256:" + std::string(64, 'b'))},
          core::CellId("cell"), 0U, 0U, 0U, core::CollisionPolicySnapshot{}, {}, {}});
  EXPECT_TRUE(world.handle->ApplyLatestCommittedToolPayload().ok());
}

/// The arm display channel as the host's execution runtime builds it, over a
/// one-joint retained model.
[[nodiscard]] std::shared_ptr<RetainedObservedStateChannel>
ArmDisplayChannel(const core::RuntimeParticipantBinding &binding,
                  std::shared_ptr<core::IClock> clock) {
  const auto &value = binding.value();
  const auto &resource = value.resources.front();
  RetainedKinematicModelMapInput model_map{value.retained_bundle_id, value.graph_revision, {}};
  model_map.control_bindings.push_back(
      {value.control_path->control_binding_id, value.controllable_component_id,
       value.command_target_id,
       {{resource.resource_id,
         {{value.model_groups.front().model_instance_id, resource.compiled_resource_name,
           resource.coordinate_kind}}}}});
  const std::string urdf =
      "<robot name='display_fixture' version='1.0'><link name='base'/>"
      "<link name='joint_1_link'/><joint name='" + resource.compiled_resource_name +
      "' type='revolute'><parent link='base'/><child link='joint_1_link'/>"
      "<axis xyz='0 0 1'/><limit lower='-1' upper='1' effort='5' velocity='2'/>"
      "</joint></robot>";
  auto scene = std::make_shared<roboplan::Scene>(
      "display_fixture", roboplan::loadUrdfSceneDescriptionFromXml(urdf, {}));
  RetainedObservedStateChannelConfig config{
      core::ObservedStateSourceKind::kCommandedState, "commanded_state", 100'000'000, 1U};
  auto projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create(std::move(scene), std::make_shared<std::mutex>(),
                                              std::move(model_map), {binding},
                                              config.freshness_budget_ns));
  return std::make_shared<RetainedObservedStateChannel>(binding, std::move(projector),
                                                        std::move(config), std::move(clock));
}

// Display joint source: the arm's display follows the vendor's
// own joint topic. A sample the family's check ignores (all zero) or that
// doesn't name the bound joint keeps the last valid pose; a valid one moves
// the display.
TEST(RetainedRos2ControlRuntimeHandleTest, TheDisplayFollowsTheDisplayJointSource) {
  std::atomic<int> checked{0};  // outlives the handle's subscription
  ArmWorld world;
  const auto display = ArmDisplayChannel(world.binding, world.owning_clock);
  const auto topic = world.prefix + "/xarm/joint_states";
  world.handle->InstallDisplayJointSource(
      DisplayJointSource{topic,
                         [&](std::int64_t, const std::vector<double> &positions) {
                           ++checked;
                           return positions == std::vector<double>{0.0}
                                      ? DisplayJointSampleUse::kIgnore
                                      : DisplayJointSampleUse::kDisplay;
                         }},
      display);
  EXPECT_THROW(world.handle->InstallDisplayJointSource(
                   DisplayJointSource{topic, [](std::int64_t, const std::vector<double> &) {
                                        return DisplayJointSampleUse::kDisplay;
                                      }},
                   display),
               std::logic_error);
  world.handle->StartBackend();
  const auto vendor = world.handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      topic, rclcpp::SensorDataQoS());
  const auto publish = [&](const std::string &name, const double position) {
    sensor_msgs::msg::JointState message;
    message.name = {name};
    message.position = {position};
    vendor->publish(message);
  };
  const auto shown = [&](const double position) {
    const auto render = display->current_bound_render_state();
    return render.ok() && render.value().display_only &&
           render.value().positions_si == std::vector<double>{position};
  };
  ASSERT_TRUE(fake::WaitUntil([&] {
    publish("source_joint_1", 0.4);
    return shown(0.4);
  }));
  const auto seen = checked.load();
  // A sample the family ignores reaches its check but not the display. One
  // message per wait: the subscription keeps the latest sample only.
  ASSERT_TRUE(fake::WaitUntil([&] {
    publish("source_joint_1", 0.0);
    return checked.load() > seen;
  }));
  // Let any further zero sample published by the wait above arrive first.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  // A sample without the arm's joints never reaches the check.
  const auto ignored = checked.load();
  publish("other_joint", 0.7);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_EQ(checked.load(), ignored);
  EXPECT_TRUE(shown(0.4));
}

} // namespace
} // namespace manyforge::roboplan_backend

namespace manyforge::roboplan_backend {
namespace {

// The ros2_control lane adapter over the fake controller
// manager. The controller's own reports drive the state; the actions are the
// handle's primitives.
TEST(Ros2ControlComponentAdapterTest, ActionsFollowTheControllerManagerReports) {
  ArmWorld world;
  world.handle->StartBackend();
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  EXPECT_EQ(adapter.State(world.clock.now()).activity, core::ComponentActivity::kIdle);
  EXPECT_TRUE(adapter.capabilities().empty());

  const auto enabled = adapter.Run(core::ComponentAction::kEnable, {});
  EXPECT_EQ(enabled.outcome, core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kEnabled));
  // An already satisfied action succeeds at once, no switch.
  const auto switches = world.manager.switch_requests();
  EXPECT_EQ(adapter.Run(core::ComponentAction::kEnable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(world.manager.switch_requests(), switches);
  // Prepare on the arm this host enabled is refused, typed, nothing sent;
  // the arm stays enabled.
  const auto prepare_enabled = adapter.Run(core::ComponentAction::kPrepare, {});
  EXPECT_EQ(prepare_enabled.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(prepare_enabled.error.has_value());
  EXPECT_EQ(prepare_enabled.error->code, "component_enabled");
  EXPECT_EQ(world.manager.switch_requests(), switches);
  EXPECT_EQ(adapter.State(world.clock.now()).lifecycle, core::ComponentLifecycle::kEnabled);

  const auto disabled = adapter.Run(core::ComponentAction::kDisable, {});
  EXPECT_EQ(disabled.outcome, core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  EXPECT_EQ(adapter.Run(core::ComponentAction::kDisable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(world.manager.switch_requests(), switches + 1U);

  const auto refused = adapter.Run(core::ComponentAction::kPowerOff, {});
  EXPECT_EQ(refused.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(refused.error.has_value());
  EXPECT_EQ(refused.error->code, "component_action_unsupported");
}

// A switch's result is its reply (OD-488 (5, 29)): Enable and Disable end
// on it with no activity report, the adapter's state and the arm's
// readiness show it at once, and nothing is re-sent.
TEST(Ros2ControlComponentAdapterTest, EnableAndDisableEndOnTheSwitchReply) {
  ArmWorld world;
  world.handle->StartBackend();
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  world.manager.SetActivityPublicationEnabled(false);
  for (const auto &[action, shown, active] :
       {std::tuple{core::ComponentAction::kEnable, core::ComponentLifecycle::kEnabled, true},
        std::tuple{core::ComponentAction::kDisable, core::ComponentLifecycle::kPrepared, false}}) {
    SCOPED_TRACE(std::string(core::to_string(action)));
    const auto switches = world.manager.switch_requests();
    const auto result = adapter.Run(action, {});
    EXPECT_EQ(result.outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(world.manager.switch_requests(), switches + 1U);  // never resent
    EXPECT_EQ(adapter.State(world.clock.now()).lifecycle, shown);
    const auto readiness = world.handle->current_port()->ReadReadiness();
    EXPECT_EQ(readiness.controller_active, active);
    EXPECT_EQ(readiness.controller_bound, active);
  }
}

// A report that predates the activation's reply (the controller still
// inactive) doesn't end the new binding: only a report showing it active
// while bound arms the unbind on a later deactivation.
TEST(Ros2ControlComponentAdapterTest, AReportOlderThanTheActivationReplyKeepsTheBinding) {
  ArmWorld world;
  world.handle->StartBackend();
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  world.manager.SetActivityPublicationEnabled(false);
  ASSERT_EQ(adapter.Run(core::ComponentAction::kEnable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  // The stale report: the controller inactive.
  auto stale = world.handle->arm_activity();
  stale.controller_active = false;
  RetainedRos2ControlRuntimeHandleTestAccess::ObserveActivity(*world.handle, stale);
  EXPECT_TRUE(world.handle->current_port()->ReadReadiness().controller_bound);
  // The current report shows it active, then a deactivation unbinds.
  stale.controller_active = true;
  RetainedRos2ControlRuntimeHandleTestAccess::ObserveActivity(*world.handle, stale);
  stale.controller_active = false;
  RetainedRos2ControlRuntimeHandleTestAccess::ObserveActivity(*world.handle, stale);
  EXPECT_FALSE(world.handle->current_port()->ReadReadiness().controller_bound);
}

// A hardware transition's result is its reply: the known hardware state
// takes it with no activity report.
TEST(RetainedRos2ControlRuntimeHandleTest, AHardwareTransitionEndsOnItsReply) {
  ArmWorld world;
  world.handle->StartBackend();
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  world.manager.SetHardwareActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active && !activity.controller_active;
  }));
  world.manager.SetActivityPublicationEnabled(false);
  EXPECT_EQ(world.handle->SwitchArmHardware(true, std::nullopt, {}).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  EXPECT_TRUE(world.handle->arm_activity().hardware_active);
  EXPECT_TRUE(world.handle->current_port()->ReadReadiness().hardware_active);
}

// The component's lifecycle command time bounds its prepare, which waits
// for its own endpoints (the controller manager reporting the loaded
// controller) within it instead of refusing at once.
TEST(Ros2ControlComponentAdapterTest, PrepareWaitsForItsEndpointsWithinTheLifecycleCommandTime) {
  {
    ArmWorld world;  // its controller manager is never connected
    Ros2ControlComponentAdapter adapter(world.handle, std::chrono::milliseconds(300));
    const auto started = std::chrono::steady_clock::now();
    const auto failed = adapter.Run(core::ComponentAction::kPrepare, {});
    EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(300));
    EXPECT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  }
  ArmWorld world;
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  auto pending = std::async(std::launch::async,
                            [&] { return adapter.Run(core::ComponentAction::kPrepare, {}); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  world.handle->StartBackend();
  EXPECT_EQ(pending.get().outcome, core::ActionOutcome::kSucceeded);
}

// Live 2026-11-01: an Isaac gripper is its command bridge (an action server
// launched with the component), with no controller manager. Its lifecycle is
// the bridge's, as a command-bridge domain: Prepare waits for the action
// server only (its state is a stream, never the lifecycle); Enable and
// Disable send no controller switch.
TEST(Ros2ControlComponentAdapterTest, AnIsaacBridgeGripperNeedsNoControllerManager) {
  const auto bind = [](const std::string &prefix, core::IClock &clock,
                       const std::shared_ptr<core::IClock> &owner,
                       core::ManualScheduler &scheduler) {
    auto sink = std::make_shared<NullSink>();
    auto resources = ros2_control_execution::Ros2TransportResources::create(
        "manyforge_isaac_bridge_" + fake::unique_suffix(), "/", 3U, sink, "gripper", clock);
    auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
        resources, sink, clock, scheduler, true);
    ros2_control_execution::Ros2GripperActionConfig config;
    config.state_freshness_timeout_s = 1.0;
    config.action_name = prefix + "/gripper_controller/gripper_cmd";
    config.group_id = "gripper";
    config.joint_name = "gripper_joint";
    const auto tool = GripperBinding();
    backend->configure_gripper_action(tool.value().command_target_id.value(), config, 1'000'000'000);
    auto handle = RetainedRos2ControlRuntimeHandle::Create();
    static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
    EXPECT_TRUE(handle->BindGripperOnly(std::move(resources), clock, std::move(backend), {tool},
                                        {}, owner, std::nullopt)
                    .ok());
    handle->StartBackend();
    return handle;
  };
  auto clock = std::make_shared<WallClock>();
  core::ManualScheduler scheduler;
  {
    // No bridge running: Prepare waits its lifecycle time, then refuses
    // with the bridge's own code; the component is not prepared.
    const auto handle = bind("/manyforge_isaac_bridge_absent_" + fake::unique_suffix(), *clock,
                             clock, scheduler);
    Ros2ControlComponentAdapter adapter(handle, std::chrono::milliseconds(300));
    const auto failed = adapter.Run(core::ComponentAction::kPrepare, {});
    EXPECT_EQ(failed.outcome, core::ActionOutcome::kFailed);
    ASSERT_TRUE(failed.error.has_value());
    EXPECT_EQ(failed.error->code, "ros2_control_gripper_bridge_not_ready");
    EXPECT_EQ(adapter.State(clock->now()).lifecycle, core::ComponentLifecycle::kNotPrepared);
  }
  const auto prefix = "/manyforge_isaac_bridge_" + fake::unique_suffix();
  fake::FakeJtc jtc(prefix + "/arm_controller", {"source_joint_1"});
  GripperControllerManager bridge(prefix, jtc, true);  // only its action server is used
  const auto handle = bind(prefix, *clock, clock, scheduler);
  Ros2ControlComponentAdapter adapter(handle, std::chrono::seconds(30));
  EXPECT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.State(clock->now()).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kEnable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.State(clock->now()).lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kDisable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.State(clock->now()).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_TRUE(bridge.Requests().empty());
}

/// The controllers a Mock arm launch serves (ros2_control_launch_command).
[[nodiscard]] std::vector<ControllerLoadEntry> ArmLaunchControllers() {
  return {{std::string(kJointStateBroadcasterControllerName), true}, {"arm_controller", false}};
}

void InstallArmLaunch(ArmWorld &world, std::shared_ptr<ControllerLoadState> load,
                      const std::chrono::steady_clock::duration span = std::chrono::seconds(30),
                      const std::chrono::steady_clock::time_point started =
                          std::chrono::steady_clock::now()) {
  world.handle->InstallControllerLaunch(std::move(load), ArmLaunchControllers(), started, span,
                                        LaunchLane(world.scheduler));
}

/// Waits on the load's own wake (no poll) for `state`, at most `timeout`.
[[nodiscard]] bool AwaitLoadState(ControllerLoadState &load, const ControllerLoad state,
                                  const std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto until = std::chrono::steady_clock::now() + timeout;
  while (true) {
    const auto seen = load.wake().Generation();
    if (load.load() == state) return true;
    if (std::chrono::steady_clock::now() >= until) return false;
    static_cast<void>(load.wake().WaitAfter(seen, until, {}));
  }
}

/// The load stays as it is for `window` (its wake raised or not): a timed
/// wait on the load's wake, not a sleep.
[[nodiscard]] bool LoadStaysFor(ControllerLoadState &load, const std::chrono::milliseconds window) {
  const auto state = load.load();
  const auto until = std::chrono::steady_clock::now() + window;
  while (std::chrono::steady_clock::now() < until) {
    const auto seen = load.wake().Generation();
    if (load.load() != state) return false;
    static_cast<void>(load.wake().WaitAfter(seen, until, {}));
  }
  return load.load() == state;
}

/// OD-628: a controller-manager call's end reaches every caller as that
/// call's typed error, its controller and service in its details.
void ExpectCallRefusal(const std::optional<RetainedRos2ControlSwitchResult> &refused,
                       const core::ErrorReason reason, const std::string &controller,
                       const std::string_view service) {
  ASSERT_TRUE(refused.has_value() && refused->error.has_value());
  EXPECT_EQ(refused->outcome, RetainedRos2ControlSwitchOutcome::kNotSent);
  EXPECT_EQ(refused->error->code, "execution_rejected");
  ASSERT_TRUE(refused->error->reason.has_value());
  EXPECT_EQ(*refused->error->reason, reason);
  const auto *details = core::DetailsOf<link::ErrorDetailsKernelRefusalT>(*refused->error);
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->controller_name, controller);
  EXPECT_TRUE(details->controller_service.ends_with(service)) << details->controller_service;
}

TEST(Ros2ControlDriverRestartAdapterTest, RecoverReplacesTheLaunchAfterBroadcasterRefusalOnce) {
  using Action = core::ComponentAction;
  ArmWorld world;
  const auto ended = std::make_shared<ControllerLoadState>();
  const auto replacement = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, ended);
  world.manager.SetBroadcasterActive(true);  // the strict activation will be refused
  world.handle->StartBackend();
  int restarts = 0;
  Ros2ControlDriverRestartAdapter adapter(
      std::make_shared<Ros2ControlComponentAdapter>(world.handle, std::chrono::seconds(30)),
      world.handle, [&](std::stop_token) {
        ++restarts;
        world.manager.SetBroadcasterActive(false);  // also its report, after the replacement
        // The fake restart keeps its controller manager (and its name).
        world.handle->ReplaceControllerLaunch(replacement, std::chrono::steady_clock::now(),
                                              world.prefix + "/controller_manager");
        world.manager.SetActivityPublicationEnabled(true);  // publishes its report
        return core::Result<void>::Ok();
      });
  // OD-620 (1), (4): loaded (and refused) at start, shown at once.
  ASSERT_TRUE(AwaitLoadState(*ended, ControllerLoad::kEnded));
  EXPECT_TRUE(world.handle->ControllerLoadEnded());
  const auto refused_prepare = adapter.Run(Action::kPrepare, {});
  ASSERT_EQ(refused_prepare.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(refused_prepare.error);
  // The component action's refusal code; the handle's call refusal (below)
  // keeps its controller and service (OD-628).
  EXPECT_EQ(refused_prepare.error->code, "component_action_refused");
  EXPECT_EQ(refused_prepare.error->reason, core::ErrorReason::ros2_control_activation_refused);
  ExpectCallRefusal(world.handle->AwaitControllerLoad({}),
                    core::ErrorReason::ros2_control_activation_refused,
                    std::string(kJointStateBroadcasterControllerName), "/switch_controller");
  // The configured arm is visible even though the broadcaster switch failed.
  ASSERT_TRUE(world.WaitForLifecycle(core::ComponentLifecycle::kPrepared));
  EXPECT_TRUE(world.Observe().launch_restart_required);
  EXPECT_FALSE(world.Observe().fault);
  const auto switches_before_enable = world.manager.switch_history();
  const auto refused_enable = adapter.Run(Action::kEnable, {});
  EXPECT_EQ(refused_enable.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(refused_enable.error);
  EXPECT_EQ(refused_enable.error->code, "component_launch_not_settled");
  ASSERT_TRUE(refused_enable.error->cause);
  EXPECT_EQ(refused_enable.error->cause->reason,
            core::ErrorReason::ros2_control_activation_refused);
  EXPECT_EQ(world.manager.switch_history().size(), switches_before_enable.size());
  EXPECT_EQ(adapter.Run(Action::kPrepare, {}).outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(restarts, 0);
  EXPECT_EQ(world.manager.load_history().size(), 4U);
  EXPECT_EQ(adapter.Run(Action::kRecover, {}).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(ended->load(), ControllerLoad::kEnded);
  EXPECT_EQ(replacement->load(), ControllerLoad::kLoaded);
  EXPECT_FALSE(world.handle->ControllerLoadEnded());
  EXPECT_FALSE(world.Observe().launch_restart_required);
  EXPECT_EQ(world.Observe().lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(adapter.Run(Action::kRecover, {}).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(restarts, 1);
  EXPECT_EQ(world.manager.load_history().size(), 8U);
  EXPECT_EQ(world.manager.switch_history().size(), 2U);
}

// OD-620 (1): the handle loads its launch's controllers at its start, with
// no Prepare, reply-only and in order (load, configure per controller, then
// one strict switch activating the broadcaster); a Prepare then only awaits
// the result, and a kept launch is never loaded again.
TEST(Ros2ControlComponentAdapterTest, TheHandleLoadsItsLaunchAtStartWithoutAPrepare) {
  ArmWorld world;
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoaded));
  EXPECT_EQ(world.manager.load_history(),
            (std::vector<std::string>{"load:joint_state_broadcaster",
                                      "configure:joint_state_broadcaster", "load:arm_controller",
                                      "configure:arm_controller"}));
  const auto switches = world.manager.switch_history();
  ASSERT_EQ(switches.size(), 1U);
  EXPECT_EQ(switches.front().first,
            std::vector<std::string>{std::string(kJointStateBroadcasterControllerName)});
  EXPECT_TRUE(switches.front().second.empty());
  // The arm controller stays inactive (Enable unchanged).
  EXPECT_FALSE(world.handle->arm_activity().controller_active);
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  EXPECT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(world.manager.load_history().size(), 4U);
  EXPECT_EQ(world.manager.switch_history().size(), 1U);
}

// OD-620: many callers await one load (the xArm Connect and the lane's
// Prepare); none claims, and it is sent once.
TEST(Ros2ControlComponentAdapterTest, TwoAwaitingCallersShareOneLoad) {
  ArmWorld world;
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  auto prepare = std::async(std::launch::async,
                            [&] { return adapter.Run(core::ComponentAction::kPrepare, {}); });
  auto connect = std::async(std::launch::async,
                            [&] { return world.handle->AwaitControllerLoad({}); });
  EXPECT_TRUE(LoadStaysFor(*load, std::chrono::milliseconds(100)));
  EXPECT_EQ(connect.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  world.manager.SetLoadRepliesPaused(false);
  EXPECT_FALSE(connect.get().has_value());
  EXPECT_EQ(prepare.get().outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(load->load(), ControllerLoad::kLoaded);
  EXPECT_EQ(world.manager.load_history().size(), 4U);
  EXPECT_EQ(world.manager.switch_history().size(), 1U);
}

// OD-620 (2): a Stop ends only the Prepare's wait; the load is never cut and
// completes by itself, and a later Prepare sends nothing.
TEST(Ros2ControlComponentAdapterTest, AStopEndsOnlyThePrepareWaitNeverTheLoad) {
  ArmWorld world;
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  std::stop_source stop;
  auto waiting = std::async(std::launch::async,
                            [&] { return world.handle->AwaitControllerLoad(stop.get_token()); });
  stop.request_stop();
  const auto refused = waiting.get();
  ASSERT_TRUE(refused && refused->error);
  EXPECT_EQ(refused->outcome, RetainedRos2ControlSwitchOutcome::kNotSent);
  EXPECT_TRUE(core::HasReason(*refused->error, core::ErrorReason::ros2_control_controller_load_cancelled));
  EXPECT_EQ(load->load(), ControllerLoad::kLoading);
  world.manager.SetLoadRepliesPaused(false);
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoaded));
  EXPECT_FALSE(world.handle->AwaitControllerLoad({}));
  EXPECT_EQ(world.manager.load_history().size(), 4U);
  EXPECT_EQ(world.manager.switch_history().size(), 1U);
}

// A kept occurrence whose load another handle began (kLoading, no call
// here): this handle sends nothing, and a Prepare's wait ends at one call
// cap (a lost peer, OD-214), never unbounded.
TEST(Ros2ControlComponentAdapterTest, PrepareWaitIsBoundedWhenAnotherHandlesLoadNeverEnds) {
  ArmWorld world;
  const auto load = std::make_shared<ControllerLoadState>();
  ASSERT_TRUE(load->Begin());  // the other handle's claim
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  const auto entered = std::chrono::steady_clock::now();
  const auto refused = world.handle->AwaitControllerLoad({});
  const auto waited = std::chrono::steady_clock::now() - entered;
  ASSERT_TRUE(refused && refused->error);
  EXPECT_EQ(refused->outcome, RetainedRos2ControlSwitchOutcome::kNotSent);
  EXPECT_EQ(refused->error->code, "component_launch_not_settled");
  EXPECT_GE(waited, std::chrono::nanoseconds(core::kComponentCallResponseCapNs));
  EXPECT_LT(waited, std::chrono::nanoseconds(core::kComponentCallResponseCapNs) + 10s);
  EXPECT_EQ(load->load(), ControllerLoad::kLoading);
  EXPECT_TRUE(world.manager.load_history().empty());
}

// Q3: a load in flight when its handle closes (Apply keeps the launch) runs
// to its end within the quiesce deadline; the kept occurrence is loaded,
// not ended as retired.
TEST(Ros2ControlComponentAdapterTest, AKeptOccurrencesLoadInFlightAtRetireEndsLoaded) {
  using Outcome = RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome;
  // A lifecycle command time the load's remaining calls never reach, also on
  // a loaded machine: it bounds the close.
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, false, {}, {}, 3U, 100, false,
                 30'000'000'000);
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  auto quiesce = std::async(std::launch::async, [&] {
    return world.handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 30s);
  });
  EXPECT_TRUE(LoadStaysFor(*load, std::chrono::milliseconds(200)));
  world.manager.SetLoadRepliesPaused(false);
  ASSERT_EQ(quiesce.wait_for(30s), std::future_status::ready);
  EXPECT_EQ(quiesce.get().outcome, Outcome::kSettled);
  EXPECT_EQ(load->load(), ControllerLoad::kLoaded);
  EXPECT_EQ(load->cause(), nullptr);
  EXPECT_EQ(world.manager.load_history().size(), 4U);
}

// OD-599 (3), OD-620 (4): discovery expiration is a known failure to start,
// shown at once (no Prepare needed), and every later refusal carries its
// stored typed cause. A process-only handle whose controller manager never
// appears.
TEST(Ros2ControlComponentAdapterTest, ALoadNotStartedWithinItsBoundEndsWithItsStoredCause) {
  testing_support::ScopedHostErrorHistory history;
  const auto clock = std::make_shared<WallClock>();
  SimpleScheduler scheduler;
  const auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_TRUE(handle
                  ->BindProcessOnly(ros2_control_execution::Ros2TransportResources::create(
                                        "manyforge_load_bound_" + fake::unique_suffix(), "/", 1U),
                                    *clock,
                                    {"/manyforge_absent_" + fake::unique_suffix() + "/controller_manager",
                                     "", "TestSystem"},
                                    clock)
                  .ok());
  const auto load = std::make_shared<ControllerLoadState>();
  handle->InstallControllerLaunch(load, ArmLaunchControllers(), std::chrono::steady_clock::now(),
                                  std::chrono::milliseconds(300), LaunchLane(scheduler));
  handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kEnded));
  EXPECT_TRUE(handle->ControllerLoadEnded());
  for (int caller = 0; caller < 2; ++caller) {
    const auto refused = handle->AwaitControllerLoad({});
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->outcome, RetainedRos2ControlSwitchOutcome::kNotSent);
    ASSERT_TRUE(refused->error.has_value());
    EXPECT_EQ(refused->error->code, "component_launch_not_settled");
    ASSERT_NE(refused->error->cause, nullptr);
    EXPECT_EQ(refused->error->cause->code, "execution_rejected");
    EXPECT_EQ(refused->error->cause->reason,
              core::ErrorReason::ros2_control_controller_load_discovery_timeout);
    const auto action = ros2_control_action_result(core::ComponentAction::kPrepare, *refused);
    EXPECT_EQ(action.outcome, core::ActionOutcome::kFailed);
    ASSERT_TRUE(action.error && action.error->cause);
    EXPECT_EQ(action.error->cause->reason, refused->error->cause->reason);
    // The cause names History's one record of the failed start.
    EXPECT_NE(refused->error->cause->reference, nullptr);
  }
  ASSERT_EQ(history->reports().size(), 1U);
  EXPECT_EQ(history->reports().front().error.code, "execution_rejected");
  EXPECT_EQ(history->reports().front().error.reason,
            core::ErrorReason::ros2_control_controller_load_discovery_timeout);
}

// A refused load or configure ends the sequence at once; the launch's load
// has ended (shown at once), every caller gets the same typed refusal with
// the controller and service (OD-628), and nothing is re-sent.
TEST(Ros2ControlComponentAdapterTest, ARefusedLoadOrConfigureEndsTheLoadAndIsNeverResent) {
  for (const bool configure_only : {false, true}) {
    SCOPED_TRACE(configure_only ? "configure" : "load");
    ArmWorld world;
    world.manager.SetLoadRefused("arm_controller", configure_only);
    const auto load = std::make_shared<ControllerLoadState>();
    InstallArmLaunch(world, load);
    world.handle->StartBackend();
    ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kEnded));
    EXPECT_TRUE(world.handle->ControllerLoadEnded());
    std::vector<std::string> expected_calls{"load:joint_state_broadcaster",
                                            "configure:joint_state_broadcaster", "load:arm_controller"};
    if (configure_only) expected_calls.push_back("configure:arm_controller");
    for (int caller = 0; caller < 2; ++caller) {
      ExpectCallRefusal(world.handle->AwaitControllerLoad({}),
                        core::ErrorReason::ros2_control_controller_load_refused, "arm_controller",
                        configure_only ? "/configure_controller" : "/load_controller");
    }
    EXPECT_EQ(world.manager.load_history(), expected_calls);
    EXPECT_TRUE(world.manager.switch_history().empty());
  }
}

// A load call whose controller manager is lost ends unknown at once
// (controller_manager_unresponsive); it is never re-sent.
TEST(Ros2ControlComponentAdapterTest, AControllerManagerLostEndsALoadCallUnknownAndNeverResent) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  ASSERT_TRUE(fake::WaitUntil([&] { return !world.manager.load_history().empty(); }));
  // The controller manager reported, then lost (the matched count to zero).
  auto present = world.handle->arm_activity();
  present.controller_manager_present = true;
  Access::ObserveActivity(*world.handle, present);
  Access::ObserveActivity(*world.handle, {});
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kEnded));
  world.manager.SetLoadRepliesPaused(false);
  for (int caller = 0; caller < 2; ++caller)
    ExpectCallRefusal(world.handle->AwaitControllerLoad({}),
                      core::ErrorReason::controller_manager_unresponsive,
                      "joint_state_broadcaster", "/load_controller");
  EXPECT_EQ(world.manager.load_history(),
            std::vector<std::string>{"load:joint_state_broadcaster"});
}

// OD-620 (3): the bring-up bound ends discovery only; a sent call ends by
// its reply, the loss or the call cap, never by the bound (OD-240).
TEST(Ros2ControlComponentAdapterTest, ASentLoadOutlivesTheBoundAndEndsAtTheCallCap) {
  ArmWorld world;
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load, std::chrono::milliseconds(200));
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  // Well past the 200 ms bound: still in flight.
  EXPECT_TRUE(LoadStaysFor(*load, std::chrono::milliseconds(600)));
  EXPECT_EQ(load->load(), ControllerLoad::kLoading);
  // The cap (kComponentCallResponseCapNs) ends it unknown.
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kEnded,
                             std::chrono::milliseconds(core::kComponentCallResponseCapNs / 1'000'000 +
                                                       5'000)));
  world.manager.SetLoadRepliesPaused(false);
  for (int caller = 0; caller < 2; ++caller)
    ExpectCallRefusal(world.handle->AwaitControllerLoad({}),
                      core::ErrorReason::ros2_control_controller_load_timeout,
                      "joint_state_broadcaster", "/load_controller");
  EXPECT_EQ(world.manager.load_history(), std::vector<std::string>{"load:joint_state_broadcaster"});
  EXPECT_TRUE(world.manager.switch_history().empty());
}

// A launch that exits during its load ends it at once through the exit
// watch (the bound here is an hour): every awaiting caller gets
// component_launch_not_settled with the exit as its typed cause.
TEST(RetainedRos2ControlRuntimeHandle, TheLaunchExitEndsItsLoadAtOnce) {
  ArmWorld world;
  const auto exited = std::make_shared<std::atomic<bool>>(false);
  world.handle->InstallControllerProcessFaultSource(
      [exited] { return exited->load() ? std::optional<std::string>("exited") : std::nullopt; },
      [exited] {
        Ros2ControlProcessExit exit;
        exit.pid = 7;
        exit.core_dumped = true;
        return core::Result<std::optional<Ros2ControlProcessExit>>::Ok(
            exited->load() ? std::optional(exit) : std::nullopt);
      },
      [] {
        core::ExternalText tail;
        tail.text = "ros2_control_node: process has died";
        return tail;
      });
  world.manager.SetLoadRepliesPaused(true);
  const auto load = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, load, std::chrono::hours(1));
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoading));
  auto pending = std::async(std::launch::async, [&] { return world.handle->AwaitControllerLoad({}); });
  // The exit meets a load the manager holds.
  for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
       world.manager.load_history().empty() && std::chrono::steady_clock::now() < end;)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_FALSE(world.manager.load_history().empty());
  *exited = true;
  (*world.handle->ControllerLaunchExitWatch())();  // as the launch process does
  ASSERT_EQ(pending.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  world.manager.SetLoadRepliesPaused(false);
  const auto refused = pending.get();
  ASSERT_TRUE(refused.has_value() && refused->error.has_value());
  EXPECT_EQ(refused->outcome, RetainedRos2ControlSwitchOutcome::kNotSent);
  EXPECT_EQ(refused->error->code, "component_launch_not_settled");
  ASSERT_TRUE(refused->error->cause != nullptr);
  EXPECT_EQ(refused->error->cause->code, "fault_process_exited");
  ASSERT_TRUE(refused->error->cause->external_text != nullptr);
  EXPECT_EQ(refused->error->cause->external_text->text, "ros2_control_node: process has died");
  const auto again = world.handle->AwaitControllerLoad({});
  ASSERT_TRUE(again.has_value() && again->error.has_value() && again->error->cause);
  EXPECT_EQ(again->error->cause->code, "fault_process_exited");
  EXPECT_EQ(world.manager.load_history(), std::vector<std::string>{"load:joint_state_broadcaster"});
}

// Each start of a launch runs its controller manager under its own name
// (`controller_manager_g<N>`). A restarted occurrence binds every client and
// the activity subscription to its new manager: the stopped one, still on the
// ROS graph with its services listed and its last report latched (as one that
// ended abruptly stays until its DDS lease expires), never receives its load
// and never counts as its manager.
TEST(Ros2ControlComponentAdapterTest, ARestartedLaunchLoadsIntoItsOwnControllerManagerOnly) {
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoaded));
  const auto first_loads = world.manager.load_history();
  ASSERT_FALSE(first_loads.empty());
  ASSERT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().observed; }));
  const auto restarted = std::make_shared<ControllerLoadState>();
  const auto started_name = world.prefix + "/controller_manager_g2";
  world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                        started_name);
  // The stopped manager's report no longer holds.
  EXPECT_FALSE(world.handle->arm_activity().controller_manager_present);
  EXPECT_FALSE(world.handle->arm_activity().observed);
  ASSERT_NE(world.handle->ControllerSwitchClient(), nullptr);
  EXPECT_EQ(std::string(world.handle->ControllerSwitchClient()->get_service_name()),
            started_name + "/switch_controller");
  // While the restarted manager is not up, nothing is sent (the stopped one
  // still answers on its own name).
  EXPECT_TRUE(LoadStaysFor(*restarted, std::chrono::milliseconds(300)));
  EXPECT_EQ(restarted->load(), ControllerLoad::kPending);
  EXPECT_EQ(world.manager.load_history(), first_loads);
  fake::FakeControllerManager started(started_name, "arm_controller", "TestSystem", &world.jtc);
  ASSERT_TRUE(AwaitLoadState(*restarted, ControllerLoad::kLoaded));
  EXPECT_EQ(started.load_history(), first_loads);
  EXPECT_EQ(world.manager.load_history(), first_loads);
  EXPECT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.controller_manager_present && activity.observed;
  }));
  EXPECT_EQ(started.load_history(), first_loads);
}

// OD-620 (5): a relaunched occurrence loads only after an activity report
// received on its own manager's `/activity`, though its services are already
// discovered and its subscription matched; a report of the stopped manager
// never opens it.
TEST(Ros2ControlComponentAdapterTest, ARelaunchLoadsOnlyAfterItsOwnControllerManagersReport) {
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoaded));
  const auto first_loads = world.manager.load_history();
  const auto relaunched = std::make_shared<ControllerLoadState>();
  const auto started_name = world.prefix + "/controller_manager_g2";
  world.handle->ReplaceControllerLaunch(relaunched, std::chrono::steady_clock::now(),
                                        started_name);
  // Services up, no report yet.
  fake::FakeControllerManager started(started_name, "arm_controller", "TestSystem", &world.jtc,
                                      {}, false);
  EXPECT_TRUE(LoadStaysFor(*relaunched, std::chrono::milliseconds(300)));
  EXPECT_EQ(relaunched->load(), ControllerLoad::kPending);
  EXPECT_TRUE(started.load_history().empty());
  // The stopped manager's report is not the new one's.
  world.manager.SetBroadcasterActive(false);
  world.manager.SetActivityPublicationEnabled(true);
  EXPECT_TRUE(LoadStaysFor(*relaunched, std::chrono::milliseconds(300)));
  EXPECT_EQ(relaunched->load(), ControllerLoad::kPending);
  EXPECT_TRUE(started.load_history().empty());
  started.SetActivityPublicationEnabled(true);  // its first report
  ASSERT_TRUE(AwaitLoadState(*relaunched, ControllerLoad::kLoaded));
  EXPECT_EQ(started.load_history(), first_loads);
  EXPECT_EQ(world.manager.load_history(), first_loads);
}

// A graph wake while a replacement is being bound (its endpoints created on
// the owner) steps nothing: the new occurrence becomes eligible only with its
// own endpoints, published together with it, and sends to them only.
TEST(Ros2ControlComponentAdapterTest, AGraphWakeDuringAReplacementSendsNothingToTheStoppedManager) {
  using namespace std::chrono_literals;
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoaded));
  ASSERT_TRUE(fake::WaitUntil([&] {
    return world.handle->arm_activity().controller_manager_present;
  }));
  const auto first_loads = world.manager.load_history();
  const auto owner = RetainedRos2ControlRuntimeHandleTestAccess::MachineOwner(*world.handle);
  ASSERT_NE(owner, nullptr);
  ros2_control_execution::Ros2TransportOwnerTestPeer::set_wait_bound(*owner, 50ms);
  std::promise<void> entered;
  std::promise<void> release;
  auto release_signal = release.get_future().share();
  auto busy = std::async(std::launch::async, [&] {
    owner->invoke([&] { entered.set_value(); release_signal.wait(); });
  });
  entered.get_future().wait();
  const auto restarted = std::make_shared<ControllerLoadState>();
  const auto started_name = world.prefix + "/controller_manager_g2";
  auto replace = std::async(std::launch::async, [&] {
    world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                          started_name);
  });
  // The replacement has begun (the stopped manager's report dropped) and now
  // waits for its endpoints' creation on the busy owner.
  const bool begun = fake::WaitUntil([&] {
    return !world.handle->arm_activity().controller_manager_present;
  });
  if (begun) {
    for (int wake = 0; wake < 3; ++wake)
      RetainedRos2ControlRuntimeHandleTestAccess::StepControllerLoad(*world.handle);
  }
  EXPECT_NE(replace.wait_for(0ms), std::future_status::ready);
  release.set_value();
  busy.wait();
  replace.get();
  ASSERT_TRUE(begun);
  EXPECT_EQ(restarted->load(), ControllerLoad::kPending);
  EXPECT_EQ(world.manager.load_history(), first_loads);
  fake::FakeControllerManager started(started_name, "arm_controller", "TestSystem", &world.jtc);
  ASSERT_TRUE(AwaitLoadState(*restarted, ControllerLoad::kLoaded));
  EXPECT_EQ(started.load_history(), first_loads);
  EXPECT_EQ(world.manager.load_history(), first_loads);
}

// The stopped occurrence's activation answered after the replacement is
// never applied: the handle's known controller states are the new manager's.
TEST(Ros2ControlComponentAdapterTest, AStaleActivationReplyIsNotApplied) {
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  // The broadcaster's strict activation is held unanswered; no report shows it.
  world.manager.SetActivityPublicationEnabled(false);
  world.manager.SetSwitchRepliesPaused(true);
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return world.manager.switch_requests() > 0U; }));
  EXPECT_FALSE(world.handle->arm_activity().broadcaster_active);
  const auto restarted = std::make_shared<ControllerLoadState>();
  const auto started_name = world.prefix + "/controller_manager_g2";
  world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                        started_name);
  world.manager.SetSwitchRepliesPaused(false);  // the stale ok reply
  EXPECT_TRUE(LoadStaysFor(*restarted, std::chrono::milliseconds(300)));
  EXPECT_FALSE(world.handle->arm_activity().broadcaster_active);
  EXPECT_NE(first->load(), ControllerLoad::kLoaded);
  EXPECT_EQ(world.manager.switch_requests(), 1U);
  // The new manager's own activation is the one applied.
  fake::FakeControllerManager started(started_name, "arm_controller", "TestSystem", &world.jtc);
  ASSERT_TRUE(AwaitLoadState(*restarted, ControllerLoad::kLoaded));
  EXPECT_TRUE(world.handle->arm_activity().broadcaster_active);
  EXPECT_EQ(started.switch_requests(), 1U);
  EXPECT_EQ(world.manager.switch_requests(), 1U);
}

// The restarted occurrence's endpoints cannot be created (its owner
// faulted): the occurrence is still published, without any client of the
// stopped manager, and its load ends with the owner's typed error, so the
// next Prepare or Recover sees an ended load and restarts again.
TEST(Ros2ControlComponentAdapterTest, AReplacementOnAFaultedOwnerEndsItsLoadTyped) {
  using namespace std::chrono_literals;
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, first);
  const auto owner = RetainedRos2ControlRuntimeHandleTestAccess::MachineOwner(*world.handle);
  ASSERT_NE(owner, nullptr);
  std::atomic<bool> inject{false};
  auto timer = owner->node()->create_wall_timer(1ms, [&inject] {
    if (inject.load()) throw std::runtime_error("injected owner fault");
  });
  struct JoinBeforeFlagDestruction final {
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
    ~JoinBeforeFlagDestruction() {
      if (!owner->quiesce_until(std::chrono::steady_clock::now() + std::chrono::seconds(30)))
        std::fprintf(stderr, "fixture owner did not quiesce after failure\n");
    }
  } join{owner};
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoaded));
  const auto first_loads = world.manager.load_history();
  inject.store(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return owner->executor_fault().has_value(); }));
  const auto restarted = std::make_shared<ControllerLoadState>();
  std::optional<core::ErrorDTO> thrown;
  try {
    world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                          world.prefix + "/controller_manager_g2");
  } catch (const core::TypedError &error) {
    thrown.emplace(error.error());
  }
  ASSERT_TRUE(thrown.has_value());
  EXPECT_EQ(restarted->load(), ControllerLoad::kEnded);
  ASSERT_NE(restarted->cause(), nullptr);
  EXPECT_EQ(core::ErrorJson(*restarted->cause()), core::ErrorJson(*thrown));
  EXPECT_TRUE(world.handle->ControllerLoadEnded());
  EXPECT_EQ(world.handle->ControllerSwitchClient(), nullptr);
  EXPECT_EQ(world.manager.load_history(), first_loads);
}

// A ROS error thrown while the restarted occurrence's endpoints are created
// (here rclcpp refusing the manager's name) is the typed restart failure, its
// text as outside text: the occurrence is published ended with exactly that
// error, without any client of the stopped manager.
TEST(Ros2ControlComponentAdapterTest, ARosCreationErrorEndsTheReplacementsLoadTyped) {
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoaded));
  const auto first_loads = world.manager.load_history();
  const auto restarted = std::make_shared<ControllerLoadState>();
  std::optional<core::ErrorDTO> thrown;
  try {
    // Not a valid ROS name: create_subscription throws inside the creation.
    world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                          world.prefix + "/controller manager g2");
  } catch (const core::TypedError &error) {
    thrown.emplace(error.error());
  }
  ASSERT_TRUE(thrown.has_value());
  EXPECT_EQ(thrown->code, "component_driver_restart_failed");
  EXPECT_NE(thrown->external_text, nullptr);
  EXPECT_EQ(restarted->load(), ControllerLoad::kEnded);
  ASSERT_NE(restarted->cause(), nullptr);
  EXPECT_EQ(core::ErrorJson(*restarted->cause()), core::ErrorJson(*thrown));
  EXPECT_TRUE(world.handle->ControllerLoadEnded());
  EXPECT_EQ(world.handle->ControllerSwitchClient(), nullptr);
  EXPECT_EQ(world.manager.load_history(), first_loads);
}

// A load this handle began for the stopped occurrence ends when a restart
// replaces it (its answer would never be read).
TEST(Ros2ControlComponentAdapterTest, AReplacementSettlesTheStoppedOccurrencesLoad) {
  ArmWorld world;
  const auto first = std::make_shared<ControllerLoadState>();
  world.manager.SetLoadRepliesPaused(true);
  InstallArmLaunch(world, first);
  world.handle->StartBackend();
  ASSERT_TRUE(AwaitLoadState(*first, ControllerLoad::kLoading));
  ASSERT_TRUE(fake::WaitUntil([&] { return !world.manager.load_history().empty(); }));
  const auto restarted = std::make_shared<ControllerLoadState>();
  world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                        world.prefix + "/controller_manager_g2");
  EXPECT_EQ(first->load(), ControllerLoad::kEnded);
  world.manager.SetLoadRepliesPaused(false);  // the stale answer
  EXPECT_TRUE(LoadStaysFor(*restarted, std::chrono::milliseconds(300)));
  EXPECT_EQ(restarted->load(), ControllerLoad::kPending);
  EXPECT_EQ(world.manager.load_history().size(), 1U);
}

// OD-620: discovery is woken by the graph event (no poll exists): the
// controller manager appearing after the handle started is loaded well
// before the 30 s bound.
TEST(Ros2ControlComponentAdapterTest, DiscoveryIsWokenByTheGraphEvent) {
  const auto clock = std::make_shared<WallClock>();
  SimpleScheduler scheduler;
  const auto prefix = "/manyforge_late_manager_" + fake::unique_suffix();
  const auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  ASSERT_TRUE(handle
                  ->BindProcessOnly(ros2_control_execution::Ros2TransportResources::create(
                                        "manyforge_late_manager_" + fake::unique_suffix(), "/", 1U),
                                    *clock, {prefix + "/controller_manager", "", "TestSystem"},
                                    clock)
                  .ok());
  const auto load = std::make_shared<ControllerLoadState>();
  handle->InstallControllerLaunch(load, {{std::string(kJointStateBroadcasterControllerName), true}},
                                  std::chrono::steady_clock::now(), std::chrono::seconds(30),
                                  LaunchLane(scheduler));
  handle->StartBackend();
  EXPECT_TRUE(LoadStaysFor(*load, std::chrono::milliseconds(100)));
  EXPECT_EQ(load->load(), ControllerLoad::kPending);
  const auto started = std::chrono::steady_clock::now();
  fake::FakeJtc jtc(prefix + "/arm_controller", {"source_joint_1"});
  fake::FakeControllerManager manager(prefix + "/controller_manager", "arm_controller",
                                      "TestSystem", &jtc);
  ASSERT_TRUE(AwaitLoadState(*load, ControllerLoad::kLoaded));
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
}

// OD-620 (option (c)): the activity report raises the one wake every
// observed-state wait reads (Prepare, switch discovery, re-arm); see also
// ARearmRebindIsWokenByTheActivityReport.
TEST(RetainedRos2ControlRuntimeHandleTest, TheActivityReportWakesTheObservedWaits) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  world.handle->StartBackend();
  const auto before = Access::ObservationGeneration(*world.handle);
  Access::ObserveActivity(*world.handle, world.handle->arm_activity());
  EXPECT_NE(Access::ObservationGeneration(*world.handle), before);
}

// Live 2026-11-02 (Real Lite 6): a driver restart right after the Apply's
// launch stopped that launch before it was loaded; Prepare loads the
// restarted launch's controllers, within the same span from its start.
TEST(Ros2ControlComponentAdapterTest, PrepareLoadsTheRestartedLaunchAfterADriverRestart) {
  ArmWorld world;
  const auto stopped = std::make_shared<ControllerLoadState>();
  stopped->Begin();  // the stopped launch never finishes its load
  InstallArmLaunch(world, stopped, std::chrono::seconds(10),
                   std::chrono::steady_clock::now() - std::chrono::seconds(10));
  world.handle->StartBackend();
  EXPECT_FALSE(world.handle->ControllerLaunchSettling());  // past its bound
  const auto restarted = std::make_shared<ControllerLoadState>();
  // The fake restart keeps its controller manager (and its name).
  world.handle->ReplaceControllerLaunch(restarted, std::chrono::steady_clock::now(),
                                        world.prefix + "/controller_manager");
  EXPECT_TRUE(world.handle->ControllerLaunchSettling());
  // The restarted controller manager's first report.
  world.manager.SetActivityPublicationEnabled(true);
  Ros2ControlComponentAdapter adapter(world.handle, std::chrono::seconds(30));
  EXPECT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(restarted->load(), ControllerLoad::kLoaded);
  EXPECT_EQ(stopped->load(), ControllerLoad::kLoading);  // the stopped one untouched
  // The restarted launch's load activated the joint state broadcaster
  // while the hardware was inactive; Enable's hardware activation leaves it
  // active, and the Enable still succeeds (live 2026-11-02: a strict switch
  // was refused, "already active").
  world.manager.SetHardwareActive(false);
  world.manager.SetBroadcasterActive(true);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active && activity.broadcaster_active;
  }));
  EXPECT_EQ(world.handle->SwitchArmHardware(true, std::nullopt, {}).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  EXPECT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  // A hardware activation that deactivates the broadcaster: it is switched on.
  EXPECT_EQ(world.handle->DeactivateArmController({}, Soon()).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  world.manager.SetHardwareActive(false);
  world.manager.SetHardwareActivateHook([&] { world.manager.SetBroadcasterActive(false); });
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active && !activity.controller_active;
  }));
  EXPECT_EQ(world.handle->SwitchArmHardware(true, std::nullopt, {}).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  EXPECT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().broadcaster_active; }));
  // Live 2026-11-02 (Real Lite 6): the driver switched every controller off
  // after the activation and its reactivation failed; the arm adapter's
  // repeated request with the hardware on switches the broadcaster back on.
  world.manager.SetBroadcasterActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && activity.hardware_active && !activity.broadcaster_active;
  }));
  EXPECT_EQ(world.handle->SwitchArmHardware(true, std::nullopt, {}).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  EXPECT_TRUE(fake::WaitUntil([&] { return world.handle->arm_activity().broadcaster_active; }));
  EXPECT_TRUE(world.handle->arm_activity().hardware_active);
  EXPECT_EQ(world.handle->ActivateArmController({}, Soon()).outcome,
            RetainedRos2ControlSwitchOutcome::kSucceeded);
  EXPECT_TRUE(world.handle->arm_activity().broadcaster_active);
}

// OD-214: xArm Enable's hardware switch carries the Enable's step deadline;
// a broadcaster switch the controller manager accepts but never answers ends
// at that deadline as an unknown effect, instead of waiting until a Stop.
TEST(Ros2ControlComponentAdapterTest, ArmHardwareSwitchEndsAtTheStepDeadlineWithoutAnAnswer) {
  ArmWorld world;
  world.handle->StartBackend();
  world.manager.SetHardwareActive(false);
  world.manager.SetBroadcasterActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active && !activity.controller_active &&
           activity.broadcaster_loaded && !activity.broadcaster_active &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SwitchController>(
      world.handle->node(), world.prefix + "/controller_manager/switch_controller", 10s));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SetHardwareComponentState>(
      world.handle->node(), world.prefix + "/controller_manager/set_hardware_component_state", 10s));
  world.manager.SetSwitchRepliesPaused(true);
  const auto started = std::chrono::steady_clock::now();
  auto pending = std::async(std::launch::async, [&] {
    return world.handle->SwitchArmHardware(true, started + 2s, {});
  });
  EXPECT_TRUE(fake::WaitUntil([&] { return world.manager.reply_waiting(); }));
  const bool ended = pending.wait_for(10s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  // Release the fake before any fatal assertion, including failure teardown.
  world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(ended);
  const auto result = pending.get();
  EXPECT_GE(elapsed, 1900ms);
  EXPECT_LT(elapsed, 8s);
  EXPECT_EQ(result.outcome, RetainedRos2ControlSwitchOutcome::kUncertain);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(core::HasReason(*result.error, core::ErrorReason::ros2_control_switch_timeout));
  // The hardware request answered; one broadcaster request, never resent.
  EXPECT_EQ(world.manager.hardware_history(), std::vector<bool>{true});
  EXPECT_EQ(world.manager.switch_requests(), 1U);
  // As the arm adapter sees it: Enable ends unknown with the lane's code.
  const auto reported =
      ros2_control_action_result(core::ComponentAction::kEnable, result);
  EXPECT_EQ(reported.outcome, core::ActionOutcome::kUnknown);
  ASSERT_TRUE(reported.error.has_value());
  EXPECT_EQ(reported.error->code, "component_action_refused");
}

// OD-524 (3): a controller switch waiting for its answer ends at once, typed
// `controller_manager_unresponsive`, when the controller manager is lost.
TEST(RetainedRos2ControlRuntimeHandleTest, AControllerManagerLostWhileASwitchWaitsEndsItAtOnce) {
  UnansweredSwitchWorld unanswered;
  const auto started = std::chrono::steady_clock::now();
  auto pending = unanswered.Activate(30'000'000'000);  // 30 s remaining
  ASSERT_TRUE(fake::WaitUntil([&] { return unanswered.world.manager.reply_waiting(); }));
  unanswered.world.manager.Vanish();
  const bool ended = pending.wait_for(5s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  // The handle saw the controller manager go.
  EXPECT_FALSE(unanswered.world.handle->arm_activity().controller_manager_present);
  unanswered.world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(ended);
  const auto outcome = pending.get();
  EXPECT_LT(elapsed, 5s);
  EXPECT_EQ(outcome.outcome, Outcome::kUncertain);
  ASSERT_TRUE(outcome.error.has_value());
  EXPECT_TRUE(core::HasReason(*outcome.error, core::ErrorReason::controller_manager_unresponsive));
  EXPECT_EQ(unanswered.world.manager.switch_requests(), 1U);
}

// OD-524 (3): a gripper-only tool's controller manager lost while its switch
// waits for the answer ends that call at once, as the arm's.
TEST(RetainedRos2ControlRuntimeHandleTest, AGripperOnlyControllerManagerLostEndsItsWaitingSwitch) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  auto clock = std::make_shared<WallClock>();
  core::ManualScheduler scheduler;
  const auto tool = GripperBinding();
  const auto prefix = "/manyforge_gripper_loss_" + fake::unique_suffix();
  fake::FakeControllerManager manager(prefix + "/controller_manager", "gripper_controller",
                                       "TestSystem", nullptr);
  auto sink = std::make_shared<NullSink>();
  auto resources = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_gripper_loss_" + fake::unique_suffix(), "/", 3U, sink, "gripper", *clock);
  auto backend = std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
      resources, sink, *clock, scheduler, true);
  ros2_control_execution::Ros2GripperActionConfig config;
  config.state_freshness_timeout_s = 1.0;
  config.action_name = prefix + "/gripper_controller/gripper_cmd";
  config.group_id = "gripper";
  config.joint_name = "gripper_joint";
  backend->configure_gripper_action(tool.value().command_target_id.value(), config, 1'000'000'000);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
  ASSERT_TRUE(handle->BindGripperOnly(std::move(resources), *clock, std::move(backend), {tool},
                                      {{prefix + "/controller_manager", "gripper_controller",
                                        "TestSystem"}},
                                      clock, std::nullopt)
                  .ok());
  handle->StartBackend();
  manager.SetControllerActive(true);
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::GripperActive(*handle); }));
  manager.SetControllerActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] { return !Access::GripperActive(*handle); }));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SwitchController>(
      handle->node(), prefix + "/controller_manager/switch_controller", 10s));
  manager.SetSwitchRepliesPaused(true);
  const auto started = std::chrono::steady_clock::now();
  auto pending = std::async(std::launch::async, [&] {
    return handle->SwitchGripperController(true, {}, std::chrono::steady_clock::now() + 30s);
  });
  ASSERT_TRUE(fake::WaitUntil([&] { return manager.reply_waiting(); }));
  manager.Vanish();
  const bool ended = pending.wait_for(5s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(ended);
  const auto outcome = pending.get();
  EXPECT_LT(elapsed, 5s);
  EXPECT_EQ(outcome.outcome, Outcome::kUncertain);
  ASSERT_TRUE(outcome.error.has_value());
  EXPECT_TRUE(core::HasReason(*outcome.error, core::ErrorReason::controller_manager_unresponsive));
}

// OD-524 (3): the controller manager lost while a hardware transition waits
// for its answer ends that call at once as `controller_manager_unresponsive`,
// as a switch.
TEST(Ros2ControlComponentAdapterTest, AControllerManagerLostWhileAHardwareCallWaitsEndsItAtOnce) {
  ArmWorld world;
  world.handle->StartBackend();
  world.manager.SetHardwareActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SetHardwareComponentState>(
      world.handle->node(), world.prefix + "/controller_manager/set_hardware_component_state", 10s));
  // The hardware answer is held in the controller manager until released.
  struct Gate final {
    std::mutex mutex;
    std::condition_variable changed;
    bool released{false};
    std::atomic<bool> entered{false};
  };
  const auto gate = std::make_shared<Gate>();
  world.manager.SetHardwareActivateHook([gate] {
    gate->entered = true;
    std::unique_lock lock(gate->mutex);
    gate->changed.wait(lock, [&] { return gate->released; });
  });
  std::future<RetainedRos2ControlSwitchResult> pending;
  // Every exit releases the held answer before the call's future is destroyed.
  struct Release final {
    std::shared_ptr<Gate> gate;
    ~Release() {
      {
        std::lock_guard lock(gate->mutex);
        gate->released = true;
      }
      gate->changed.notify_all();
    }
  } release{gate};
  const auto started = std::chrono::steady_clock::now();
  pending = std::async(std::launch::async, [&] {
    return world.handle->SwitchArmHardware(true, std::nullopt, {});
  });
  ASSERT_TRUE(fake::WaitUntil([&] { return gate->entered.load(); }));
  world.manager.Vanish();
  const bool ended = pending.wait_for(5s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  ASSERT_TRUE(ended);
  const auto result = pending.get();
  EXPECT_LT(elapsed, 5s);
  EXPECT_EQ(result.outcome, RetainedRos2ControlSwitchOutcome::kUncertain);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(core::HasReason(*result.error, core::ErrorReason::controller_manager_unresponsive));
}

// OD-524 (3): a switch without a step deadline (here the broadcaster's after
// the hardware's) that the controller manager never answers ends at the
// component call cap, as the hardware transition does.
TEST(Ros2ControlComponentAdapterTest, AnUnansweredSwitchEndsAtTheComponentCallCap) {
  ArmWorld world;
  world.handle->StartBackend();
  world.manager.SetHardwareActive(false);
  world.manager.SetBroadcasterActive(false);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = world.handle->arm_activity();
    return activity.observed && !activity.hardware_active && !activity.controller_active &&
           activity.broadcaster_loaded && !activity.broadcaster_active &&
           RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle);
  }));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SwitchController>(
      world.handle->node(), world.prefix + "/controller_manager/switch_controller", 10s));
  ASSERT_TRUE(WaitForService<controller_manager_msgs::srv::SetHardwareComponentState>(
      world.handle->node(), world.prefix + "/controller_manager/set_hardware_component_state", 10s));
  world.manager.SetSwitchRepliesPaused(true);
  const auto started = std::chrono::steady_clock::now();
  auto pending = std::async(std::launch::async, [&] {
    return world.handle->SwitchArmHardware(true, std::nullopt, {});
  });
  EXPECT_TRUE(fake::WaitUntil([&] { return world.manager.reply_waiting(); }));
  const auto cap = std::chrono::nanoseconds(core::kComponentCallResponseCapNs);
  const bool ended = pending.wait_for(cap + 10s) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  // Release the fake before any fatal assertion, including failure teardown.
  world.manager.SetSwitchRepliesPaused(false);
  ASSERT_TRUE(ended);
  const auto result = pending.get();
  EXPECT_GE(elapsed, cap - 100ms);
  EXPECT_EQ(result.outcome, RetainedRos2ControlSwitchOutcome::kUncertain);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(core::HasReason(*result.error, core::ErrorReason::ros2_control_switch_timeout));
  EXPECT_EQ(world.manager.switch_requests(), 1U);
}

TEST(Ros2ControlComponentAdapterTest, MockResetPositionIsDeclaredWithTheHostPhase) {
  ArmWorld world("arm_controller", nullptr, ArmBinding(), {}, true);
  EXPECT_TRUE(Ros2ControlComponentAdapter(world.handle, std::chrono::seconds(30)).capabilities().empty());
  const Ros2ControlComponentAdapter adapter(
      world.handle, std::chrono::seconds(30), [](const MockResetPositionTransition &, MockResetPositionStepDeadline) {
        return core::Result<void>::Ok();
      });
  EXPECT_EQ(adapter.capabilities(),
            std::vector<core::Capability>{core::Capability::kResetPosition});
}

TEST(Ros2ControlComponentAdapterTest, PrimitiveOutcomesMapToActionResults) {
  using Outcome = RetainedRos2ControlSwitchOutcome;
  const auto error = core::MakeError(core::ErrorCode::kExecutionRejected,
                                     core::ErrorReason::ros2_control_switch_timeout,
                                     link::ErrorDetailsKernelRefusalT{});
  EXPECT_EQ(ros2_control_action_result(core::ComponentAction::kEnable,
                                       {Outcome::kSucceeded, std::nullopt})
                .outcome,
            core::ActionOutcome::kSucceeded);
  for (const auto failed : {Outcome::kNotSent, Outcome::kFailed, Outcome::kFailedNoEffect,
                            Outcome::kFailedEffectObserved}) {
    const auto result = ros2_control_action_result(core::ComponentAction::kEnable,
                                                   {failed, error});
    EXPECT_EQ(result.outcome, core::ActionOutcome::kFailed);
    ASSERT_TRUE(result.error.has_value());
    // Not the motion text "Motion refused" (live 2026-11-01).
    EXPECT_EQ(result.error->code, "component_action_refused");
    // The handle's reason stays the action's reason.
    EXPECT_EQ(result.error->reason, core::ErrorReason::ros2_control_switch_timeout);
  }
  const auto bridge = ros2_control_action_result(
      core::ComponentAction::kPrepare,
      {Outcome::kNotSent, core::MakeError("ros2_control_gripper_bridge_not_ready")});
  ASSERT_TRUE(bridge.error.has_value());
  EXPECT_EQ(bridge.error->code, "ros2_control_gripper_bridge_not_ready");
  // Never resent: an unknown effect stays unknown.
  EXPECT_EQ(ros2_control_action_result(core::ComponentAction::kDisable,
                                       {Outcome::kUncertain, error})
                .outcome,
            core::ActionOutcome::kUnknown);
}

// OD-499 (58) F12: each controller sample the state path stores is observed
// once, on the arm's sample consumer thread (off the ROS callbacks and with
// no state-rate timer), woken by the store itself.
TEST(RetainedRos2ControlRuntimeHandleTest, EachStoredControllerSampleIsObservedOnceOffTheRosCallbacks) {
  std::mutex observed_mutex;
  std::vector<std::uint64_t> receipts;
  std::vector<std::string> threads;
  ArmWorld world;
  world.handle->InstallSampleObserver([&](const core::ExecutionControllerSampleDTO &sample) {
    char name[16]{};
    static_cast<void>(::pthread_getname_np(::pthread_self(), name, sizeof(name)));
    std::lock_guard lock(observed_mutex);
    receipts.push_back(sample.local_receipt_count.value());
    threads.emplace_back(name);
  });
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil(
      [&] { return RetainedRos2ControlRuntimeHandleTestAccess::EndpointsSettled(*world.handle); }));
  ASSERT_EQ(world.handle->ActivateArmController({}, Soon()).outcome, Outcome::kSucceeded);
  ASSERT_TRUE(fake::WaitUntil([&] {
    std::lock_guard lock(observed_mutex);
    return receipts.size() >= 50U;
  }));
  std::lock_guard lock(observed_mutex);
  for (const auto &name : threads) EXPECT_EQ(name, "mf_arm_samples");
  // Never the same sample twice.
  for (std::size_t i = 1U; i < receipts.size(); ++i) EXPECT_LT(receipts[i - 1U], receipts[i]);
  // Every stored sample (the receipt count numbers them) is observed; a
  // consumer delayed past a whole state period on a loaded machine sees the
  // latest one only.
  const auto stored = receipts.back() - receipts.front() + 1U;
  EXPECT_GE(receipts.size() * 10U, stored * 9U) << receipts.size() << " of " << stored;
}

// OD-499 (58) F12: the endpoint counts refresh on the node's graph events.
// A second state publisher of an incompatible QoS never matches the
// subscription (no matched event), so only the graph event refreshes the
// count: the duplicate shows, and clears when it leaves, with no caller
// refreshing.
TEST(RetainedRos2ControlRuntimeHandleTest, EndpointCountsRefreshOnTheGraphEvent) {
  using Access = RetainedRos2ControlRuntimeHandleTestAccess;
  ArmWorld world;
  world.handle->InstallSampleObserver([](const core::ExecutionControllerSampleDTO &) {});
  world.handle->StartBackend();
  ASSERT_TRUE(fake::WaitUntil([&] { return Access::EndpointsSettled(*world.handle); }));
  const auto duplicate = [&] {
    const auto error = Access::EndpointDiagnostic(*world.handle);
    return error.has_value() && error->code == "duplicate_component_instance";
  };
  {
    fake::PeerNode second("manyforge_second_state_publisher");
    const auto publisher = second.node()->create_publisher<control_msgs::msg::JointTrajectoryControllerState>(
        world.prefix + "/arm_controller/controller_state", rclcpp::QoS(10).best_effort());
    EXPECT_TRUE(fake::WaitUntil(duplicate));
  }
  EXPECT_TRUE(fake::WaitUntil([&] { return !Access::EndpointDiagnostic(*world.handle).has_value(); }));
}

} // namespace
} // namespace manyforge::roboplan_backend
