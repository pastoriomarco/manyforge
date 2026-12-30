#include "fake_host_error_history.hpp"
#include "retired_composition_release.hpp"
#include <manyforge_core/testing/heap_resource_addressed_kernel.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/retained_ros2_control_lane_config.hpp>
#include <manyforge_roboplan/retained_ros2_control_backend_factory.hpp>

#include <gtest/gtest.h>
#include <roboplan/core/scene.hpp>
#include <manyforge_core/gripper_participant_engine.hpp>
#include <manyforge_core/observed_robot_state_publication.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <unistd.h>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
class RetainedRos2ControlRuntimeHandleTestAccess final {
 public:
  static bool Closing(const RetainedRos2ControlRuntimeHandle &h) {
    std::lock_guard lock(h.mutex_);
    return h.closing_;
  }
};
namespace {

constexpr core::Duration kTestLifecycleCommandTimeoutNs = 1'000'000'000;

/// The maintained provider manifest's catalog anchor
/// (resources/maintained/catalog/provider_manifest/manyforge.provider.ros2_control.json).
constexpr const char *kMaintainedRos2ControlCatalogSemanticDigest =
    "sha256:54f324571f97808d6ed86de3c5d9adf88314dd602e99aab82b022c5e2f3e1ff6";

class NullExecutionStateSink final : public core::IExecutionStateSink {
public:
  core::ExecutionStateSinkResult
  apply_group_joint_positions(const std::string &, const std::vector<double> &,
                              core::ExecutionStateUpdateMode) override {
    return {};
  }

  std::optional<double>
  group_joint_position(const std::string &,
                       const std::string &) const override {
    return 0.0;
  }

  core::ExecutionStateSinkResult
  apply_group_joint_position(const std::string &, const std::string &, double,
                             core::ExecutionStateUpdateMode) override {
    return {};
  }
};

[[nodiscard]] std::shared_ptr<ros2_control_execution::Ros2TransportResources>
make_test_transport_resources(
    const std::string &name,
    const std::shared_ptr<core::IExecutionStateSink> &sink,
    core::IClock &clock) {
  return ros2_control_execution::Ros2TransportResources::create(
      name, "/", 1U, sink, "arm", clock);
}

/// Arbitrary explicit timing inputs for the isolated participant fixtures;
/// builder tests below check the production lane values.
[[nodiscard]] core::ExecutionPortParticipantConfig test_participant_config() {
  core::ExecutionPortParticipantConfig config;
  config.stop.trip_authority = core::StateAuthorityClass::kCommanded;
  config.stop.stop_traj_delta_s = 0.1;
  config.stop.sample_period_s = 0.01;
  config.stop.replacement_start_allowance_s = 0.02;
  config.stop.hard_stop_completion_timeout_ns = 1'000'000'000;
  config.late_cycle_margin_s = 0.015;
  return config;
}

[[nodiscard]] RetainedRos2ControlArmTransport
test_arm_transport(const std::string &prefix) {
  RetainedRos2ControlArmTransport arm;
  arm.adapter.action_name = prefix + "/arm_controller/follow_joint_trajectory";
  arm.adapter.state_topic = prefix + "/arm_controller/controller_state";
  arm.adapter.scale_topic = prefix + "/arm_controller/speed_scaling_input";
  arm.adapter.lifecycle_command_timeout_ns = kTestLifecycleCommandTimeoutNs;
  arm.adapter.lane_facts.joint_names = {"source_joint_1"};
  arm.adapter.lane_facts.supports_scale = true;
  arm.adapter.lane_facts.state_rate_hz = 100.0;
  arm.adapter.lane_facts.feedback_rate_hz = 20.0;
  arm.adapter.lane_facts.controller_update_rate_hz = 100.0;
  arm.controller = {prefix + "/controller_manager", "arm_controller",
                    "TestSystem"};
  arm.compiled_joint_names = {"joint_1"};
  return arm;
}

[[nodiscard]] core::RuntimeParticipantBinding
commanded_binding(std::string component_id = "robot_1",
                  const core::StateAuthorityClass authority =
                      core::StateAuthorityClass::kCommanded) {
  core::RuntimeParticipantBindingDTO value{
      core::ProgramRevision("program-revision"),
      core::ProgramBindingId("program-binding"),
      core::RetainedBundleId("bundle"),
      core::GraphRevision("graph"),
      core::ControllableComponentId(component_id),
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
                                         core::ModelInstanceId("robot.model"),
                                         "arm",
                                         {"joint_1"}}},
      {core::ProgramFrameBindingDTO{
          {core::ControllableComponentId(component_id), core::FrameRoleId("tcp")}, core::ModelInstanceId("robot.model"),
          core::ModelRevision("model-revision"), "tcp"}},
      {core::RuntimeResourceBindingDTO{
          core::ResourceRoleId("joint_1"), core::ResourceId("robot.joint.1"),
          "source_joint_1", "joint_1", core::CoordinateKind::kAngular}},
      {},
      core::RuntimeControlPathDTO{
          core::ControlDomainId("domain.arm"),
          core::ControlDomainRevision("domain-revision"),
          core::ControlBindingId("binding.arm"),
          core::ControlBindingRevision("binding-revision"),
          core::ControlInterfaceContractId("interface.trajectory"),
          core::ControlInterfaceRevision("interface-revision"),
          core::ControllerTopologyId("topology.ros2_control"),
          core::TopologyRevision("topology-revision"),
          core::ControlRouteId("route.ros2_control"),
          core::ActivationSetId("activation.ros2_control"),
          core::ActiveControlConfigurationId("active.ros2_control"),
          core::ActiveControlConfigurationGeneration(1U),
          core::ProviderInstanceId("provider.ros2_control"),
          core::ProviderManifestId("provider-manifest.ros2_control"),
          core::ProviderManifestRevision("provider-manifest-revision"),
          core::RuntimeUnitId("runtime.ros2_control"),
          core::RuntimeEpoch("runtime-epoch.1"),
          core::StateAuthorityId(authority == core::StateAuthorityClass::kMeasured
                                     ? "state.measured"
                                     : "state.commanded"),
          authority,
          core::StopEvidencePolicyId("stop.ros2_control"),
          core::StopEvidencePolicyRevision("stop-revision"),
          core::ContainmentGranularity::kResource,
          std::nullopt},
      std::nullopt,
      {},
      {core::RuntimeUnitEpochBindingDTO{
          core::RuntimeUnitId("runtime.ros2_control"),
          core::RuntimeEpoch("runtime-epoch.1")}}};
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) {
    throw core::TypedError(sealed.error());
  }
  return std::move(sealed.value());
}

/// A Real arm's binding (measured authority).
[[nodiscard]] core::RuntimeParticipantBinding measured_binding() {
  return commanded_binding("robot_1", core::StateAuthorityClass::kMeasured);
}

[[nodiscard]] core::RuntimeParticipantBinding
commanded_gripper_binding(std::string component_id = "robot_1") {
  core::RuntimeParticipantBindingDTO value{
      core::ProgramRevision("program-revision"),
      core::ProgramBindingId("program-binding"),
      core::RetainedBundleId("bundle"),
      core::GraphRevision("graph"),
      core::ControllableComponentId(component_id),
      core::ComponentTypeId("robot.type"),
      core::ComponentTypeRevision("robot-type-revision"),
      core::CommandTargetId("gripper.target"),
      core::CapabilityId("tool.gripper.command"),
      core::CapabilityDefinitionRevision("capability-revision"),
      std::nullopt,
      {core::ProgramModelRoleBindingDTO{core::ModelRoleId("body"),
                                        core::ModelInstanceId("robot.model"),
                                        core::ModelRevision("model-revision")}},
      {core::RuntimeModelGroupBindingDTO{
          core::ModelGroupRoleId("gripper_group"),
          core::ModelInstanceId("robot.model"), "gripper",
          {"gripper_joint"}}},
      {core::ProgramFrameBindingDTO{
          {core::ControllableComponentId(component_id), core::FrameRoleId("tcp")}, core::ModelInstanceId("robot.model"),
          core::ModelRevision("model-revision"), "tcp"}},
      {core::RuntimeResourceBindingDTO{
          core::ResourceRoleId("fingers"),
          core::ResourceId("robot.gripper.1"), "source_gripper_joint",
          "gripper_joint", core::CoordinateKind::kLinear}},
      {},
      core::RuntimeControlPathDTO{
          core::ControlDomainId("domain.gripper"),
          core::ControlDomainRevision("domain-revision"),
          core::ControlBindingId("binding.gripper"),
          core::ControlBindingRevision("binding-revision"),
          core::ControlInterfaceContractId("interface.gripper"),
          core::ControlInterfaceRevision("interface-revision"),
          core::ControllerTopologyId("topology.ros2_control"),
          core::TopologyRevision("topology-revision"),
          core::ControlRouteId("route.ros2_control"),
          core::ActivationSetId("activation.ros2_control"),
          core::ActiveControlConfigurationId("active.ros2_control"),
          core::ActiveControlConfigurationGeneration(1U),
          core::ProviderInstanceId("provider.ros2_control"),
          core::ProviderManifestId("provider-manifest.ros2_control"),
          core::ProviderManifestRevision("provider-manifest-revision"),
          core::RuntimeUnitId("runtime.ros2_control"),
          core::RuntimeEpoch("runtime-epoch.1"),
          core::StateAuthorityId("state.commanded"),
          core::StateAuthorityClass::kCommanded,
          core::StopEvidencePolicyId("stop.ros2_control"),
          core::StopEvidencePolicyRevision("stop-revision"),
          core::ContainmentGranularity::kResource,
          std::nullopt},
      std::nullopt,
      {},
      {core::RuntimeUnitEpochBindingDTO{
          core::RuntimeUnitId("runtime.ros2_control"),
          core::RuntimeEpoch("runtime-epoch.1")}}};
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) {
    throw core::TypedError(sealed.error());
  }
  return std::move(sealed.value());
}

// These fixture rows supply the same strict actuation fact as the maintained
// Lite 6 pneumatic and UR position source rows. Transport/profile strings are
// never the production authority for actuation or output mode.
[[nodiscard]]
deployment::ros2_control_execution_runtime_contract::Configuration::
    GripperTargetConfiguration
    fixture_gripper_row(const std::string &component,
                        const std::string &actuation) {
  return {{core::ControllableComponentId(component),
           core::CommandTargetId("gripper.target"),
           "fixture gripper",
           actuation,
           "open",
           "closed",
           0.2,
           {},
           "mount",
           "attach",
           "tcp",
           {}},
          core::GripperOutputMode::kCommanded};
}

[[nodiscard]] RetainedRos2ControlBackendConfig
test_factory_config(bool measured_lane) {
  RetainedRos2ControlBackendConfig config;
  config.node_name = "manyforge_factory_clock_fixture";
  config.node_namespace = "/manyforge/robot_1";
  config.executor_thread_count = 1U;
  config.arm = test_arm_transport(config.node_namespace);
  config.participant = test_participant_config();
  config.observed_state_authority_profile_id = "commanded_simulation";
  config.defer_ros_start = true;
  if (measured_lane) {
    config.arm.measured_joint_state_lane = RetainedMeasuredJointStateLane{
        config.node_namespace + "/joint_states", 250'000'000,
        core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
        std::string(kMeasuredJointStateProfileId), core::StreamSeverityDTO::kFault,
        std::nullopt};
  }
  return config;
}

// The model projection of one-joint fixture bindings (chained in order), each
// registered with its own budget. `passive_finger` adds a model joint no
// target binds.
[[nodiscard]] std::shared_ptr<RetainedKinematicStateProjector>
test_projector(const std::vector<core::RuntimeParticipantBinding> &bindings,
               std::vector<std::int64_t> freshness_budgets_ns,
               const bool passive_finger = false) {
  RetainedKinematicModelMapInput model_map{
      bindings.front().value().retained_bundle_id,
      bindings.front().value().graph_revision,
      {}};
  std::string joints;
  std::string parent = "base";
  for (const auto &binding : bindings) {
    const auto &value = binding.value();
    if (value.resources.size() != 1U || value.model_groups.size() != 1U ||
        !value.control_path.has_value())
      throw std::logic_error("clock fixture requires one addressed model joint");
    const auto &resource = value.resources.front();
    const auto &joint = resource.compiled_resource_name;
    const std::string joint_type =
        resource.coordinate_kind == core::CoordinateKind::kAngular
            ? "revolute"
            : "prismatic";
    const std::string child = joint + "_link";
    joints += "<link name='" + child + "'/><joint name='" + joint +
              "' type='" + joint_type + "'><parent link='" + parent +
              "'/><child link='" + child +
              "'/><axis xyz='0 0 1'/><limit lower='-1' upper='1' "
              "effort='5' velocity='2'/></joint>";
    parent = child;
    model_map.control_bindings.push_back(
        {value.control_path->control_binding_id,
         value.controllable_component_id,
         value.command_target_id,
         {{resource.resource_id,
           {{value.model_groups.front().model_instance_id, joint,
             resource.coordinate_kind}}}}});
  }
  if (passive_finger)
    joints += "<link name='finger'/><joint name='finger_joint' "
              "type='prismatic'><parent link='" + parent +
              "'/><child link='finger'/><axis xyz='1 0 0'/><limit lower='0' "
              "upper='0.01' effort='5' velocity='1'/></joint>";
  const std::string urdf =
      "<robot name='clock_fixture' version='1.0'><link name='base'/>" + joints +
      "</robot>";
  auto scene = std::make_shared<roboplan::Scene>(
      "clock_fixture", roboplan::loadUrdfSceneDescriptionFromXml(urdf, {}));
  return std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create(
          std::move(scene), std::make_shared<std::mutex>(), std::move(model_map),
          bindings, std::move(freshness_budgets_ns)));
}

[[nodiscard]] std::shared_ptr<RetainedKinematicStateProjector>
test_projector(const core::RuntimeParticipantBinding &binding,
               const std::int64_t freshness_budget_ns,
               const bool passive_finger = false) {
  return test_projector(std::vector<core::RuntimeParticipantBinding>{binding},
                        std::vector<std::int64_t>{freshness_budget_ns},
                        passive_finger);
}

[[nodiscard]] std::shared_ptr<RetainedObservedStateChannel>
test_projected_channel(const core::RuntimeParticipantBinding &binding,
                       RetainedObservedStateChannelConfig config,
                       std::shared_ptr<core::IClock> clock) {
  // The factory fixtures bind a retained model coordinate, so their channel
  // needs the matching model projection even though no executor is started.
  auto projector = test_projector(binding, config.freshness_budget_ns);
  return std::make_shared<RetainedObservedStateChannel>(
      binding, std::move(projector), std::move(config), std::move(clock));
}

struct FactoryTeardownObservation final {
  std::atomic<bool> scheduler_destroyed{false};
  std::atomic<bool> owner_expired_at_scheduler_destruction{false};
  std::atomic<bool> callback_active_at_scheduler_destruction{false};
  std::atomic<bool> callback_ran{false};
  std::atomic<bool> callback_failed{false};
  std::atomic<bool> cancel_saw_dequeued_callback{false};
};

/// Holds a real factory-scheduled callback after dequeue so owner teardown
/// must drain it before the gripper adapter and transport can be released.
class HeldCallbackScheduler final : public core::IScheduler {
public:
  explicit HeldCallbackScheduler(
      std::shared_ptr<FactoryTeardownObservation> observation)
      : observation_(std::move(observation)) {}

  ~HeldCallbackScheduler() override {
    {
      std::lock_guard lock(mutex_);
      release_callback_ = true;
      run_callback_ = false;
      condition_.notify_all();
      observation_->owner_expired_at_scheduler_destruction.store(
          owner_.expired(), std::memory_order_release);
      observation_->callback_active_at_scheduler_destruction.store(
          in_flight_ || pending_.has_value(), std::memory_order_release);
    }
    if (worker_.joinable())
      worker_.join();
    observation_->scheduler_destroyed.store(true, std::memory_order_release);
  }

  core::ScheduleHandle schedule(core::TimePoint,
                                std::function<void()> callback,
                                core::SchedulerPriority priority) override {
    std::lock_guard lock(mutex_);
    if (priority != core::SchedulerPriority::ControllerCommand ||
        pending_.has_value() || in_flight_) {
      throw std::logic_error("factory teardown fixture expected one controller callback");
    }
    const auto handle = next_handle_++;
    pending_ = Task{handle, std::move(callback)};
    return handle;
  }

  void cancel(core::ScheduleHandle handle) override {
    static_cast<void>(cancel_before_dequeue(handle));
  }

  [[nodiscard]] bool
  cancel_before_dequeue(core::ScheduleHandle handle) override {
    std::lock_guard lock(mutex_);
    if (pending_ && pending_->handle == handle) {
      pending_.reset();
      return true;
    }
    if (in_flight_)
      observation_->cancel_saw_dequeued_callback.store(
          true, std::memory_order_release);
    return false;
  }

  void drain(core::SchedulerPriority priority) override {
    static_cast<void>(drain_for(priority, std::chrono::seconds(5)));
  }

  [[nodiscard]] bool drain_for(
      core::SchedulerPriority priority,
      std::chrono::nanoseconds timeout) override {
    if (priority != core::SchedulerPriority::ControllerCommand)
      return true;
    std::unique_lock lock(mutex_);
    drain_entered_ = true;
    condition_.notify_all();
    return condition_.wait_for(lock, timeout, [this] { return !in_flight_; });
  }

  void ObserveOwner(
      const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &owner) {
    std::lock_guard lock(mutex_);
    owner_ = owner;
  }

  [[nodiscard]] bool DequeueOneAndHold() {
    std::lock_guard lock(mutex_);
    if (!pending_ || in_flight_ || worker_.joinable())
      return false;
    auto callback = std::move(pending_->callback);
    pending_.reset();
    in_flight_ = true;
    release_callback_ = false;
    run_callback_ = false;
    worker_ = std::thread([this, callback = std::move(callback)]() mutable {
      {
        std::unique_lock worker_lock(mutex_);
        condition_.wait(worker_lock, [this] { return release_callback_; });
        if (!run_callback_) {
          in_flight_ = false;
          condition_.notify_all();
          return;
        }
      }
      try {
        callback();
        observation_->callback_ran.store(true, std::memory_order_release);
      } catch (...) {
        observation_->callback_failed.store(true, std::memory_order_release);
      }
      {
        std::lock_guard worker_lock(mutex_);
        in_flight_ = false;
      }
      condition_.notify_all();
    });
    return true;
  }

  [[nodiscard]] bool WaitForDrain(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout,
                               [this] { return drain_entered_; });
  }

  void ReleaseDequeuedCallback(bool run_callback) {
    std::lock_guard lock(mutex_);
    run_callback_ = run_callback;
    release_callback_ = true;
    condition_.notify_all();
  }

  [[nodiscard]] bool WaitForCallback(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, timeout,
                               [this] { return !in_flight_; });
  }

  void JoinWorker() {
    if (worker_.joinable())
      worker_.join();
  }

private:
  struct Task final {
    core::ScheduleHandle handle{};
    std::function<void()> callback;
  };

  std::shared_ptr<FactoryTeardownObservation> observation_;
  std::mutex mutex_;
  std::condition_variable condition_;
  std::optional<Task> pending_;
  std::weak_ptr<ros2_control_execution::Ros2TransportResources> owner_;
  std::thread worker_;
  core::ScheduleHandle next_handle_{1};
  bool in_flight_{};
  bool drain_entered_{};
  bool release_callback_{};
  bool run_callback_{};
};

TEST(RetainedRos2ControlBackendFactoryTest,
     MeasuredLaneRefusesMissingOrForeignClockBeforeTransportAndBind) {
  const auto motion = commanded_binding();
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  for (const bool foreign_owner : {false, true}) {
    auto config = test_factory_config(true);
    // An invalid node name makes premature ROS construction observable.
    config.node_name = "invalid/node/name";
    if (foreign_owner)
      config.measured_receiver_clock = std::make_shared<core::FakeClock>();
    auto handle = RetainedRos2ControlRuntimeHandle::Create();
    auto factory = make_retained_ros2_control_backend_factory(
        std::move(config), handle);
    try {
      // Clock ownership must refuse before the missing-channel guard too.
      static_cast<void>(factory(motion, nullptr, clock, scheduler));
      FAIL() << "measured lane requires the exact owning receiver clock";
    } catch (const core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, "measured_receiver_clock");
      EXPECT_EQ(error.problem().problem,
                foreign_owner ? core::ProblemKind::mismatch : core::ProblemKind::missing);
    }
    EXPECT_FALSE(handle->node());
    EXPECT_FALSE(handle->participant());
    EXPECT_FALSE(handle->current_port());
  }
}

TEST(RetainedRos2ControlBackendFactoryTest,
     LegacyLaneWithoutMeasuredSourceRetainsTheSharedClock) {
  const auto motion = commanded_binding();
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  auto config = test_factory_config(false);
  const auto motion_channel = test_projected_channel(
      motion, retained_ros2_control_motion_state_config(config), clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  auto factory = make_retained_ros2_control_backend_factory(
      std::move(config), handle);
  const auto backend = factory(motion, motion_channel, clock, scheduler);
  ASSERT_TRUE(backend.execution);
  EXPECT_TRUE(handle->OwnsBackend(backend.execution.get(), motion, std::nullopt));
}

TEST(RetainedRos2ControlBackendFactoryTest,
     MotionFactoryQuiescesTransportOwnersBeforeBorrowedSchedulerLeavesScope) {
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  const auto motion = commanded_binding();
  auto config = test_factory_config(false);
  config.measured_receiver_clock = clock;
  const auto motion_channel = test_projected_channel(
      motion, retained_ros2_control_motion_state_config(config), clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> handle_lifetime = handle;
  auto factory = make_retained_ros2_control_backend_factory(
      std::move(config), handle);
  auto backends = factory(motion, motion_channel, clock, scheduler);
  auto owners = handle->TransportOwnerSnapshot();
  ASSERT_NE(owners.machine, nullptr);
  ASSERT_NE(owners.epoch, nullptr);
  const std::weak_ptr<ros2_control_execution::Ros2TransportResources>
      machine_lifetime = owners.machine;
  const std::weak_ptr<ros2_control_execution::Ros2TransportResources>
      epoch_lifetime = owners.epoch;

  // The factory and route rebinder also retain the handle. Drop those owners
  // before releasing the aliased execution port, as the production host does.
  factory = {};
  backends.rebind_motion_route = {};
  backends.set_tcp.reset();
  handle.reset();
  backends.execution.reset();

  EXPECT_TRUE(handle_lifetime.expired());
  EXPECT_TRUE(owners.machine->joined());
  EXPECT_TRUE(owners.epoch->joined());
  EXPECT_EQ(scheduler.pending_count(core::SchedulerPriority::ControllerCommand),
            0U);
  owners = {};
  EXPECT_TRUE(machine_lifetime.expired());
  EXPECT_TRUE(epoch_lifetime.expired());
  // `scheduler` remains live through the entire teardown above and is released
  // only after both transport owners have joined.
}

[[nodiscard]] RetainedRos2ControlBackendConfig measured_factory_config() {
  auto config = test_factory_config(true);
  config.participant.stop.trip_authority = core::StateAuthorityClass::kMeasured;
  config.participant.progress_freshness_budget_ns = 250'000'000;
  config.participant.start_tolerance_rad = 0.02;
  config.participant.final_tolerance_rad = 0.02;
  config.participant.completion_state_timeout_ns = 1'000'000'000;
  config.observed_state_authority_profile_id =
      std::string(kMeasuredJointStateProfileId);
  return config;
}

template <typename Predicate>
[[nodiscard]] bool wait_until(Predicate predicate) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

TEST(RetainedRos2ControlBackendFactoryTest,
     MeasuredAuthorityComposesItsMeasuredLaneAsTheArmState) {
  const auto config = measured_factory_config();
  const auto state = retained_ros2_control_motion_state_config(config);
  EXPECT_EQ(state.source_kind, core::ObservedStateSourceKind::kJointState);
  EXPECT_EQ(state.source_id, "/manyforge/robot_1/joint_states");
  EXPECT_EQ(state.freshness_budget_ns, 250'000'000);
  ASSERT_EQ(state.source_precedence.size(), 1U);
  const auto &source = state.source_precedence.front();
  EXPECT_EQ(source.kind, core::ObservedRobotStateSourceKind::kJointState);
  EXPECT_EQ(source.source_id, "/manyforge/robot_1/joint_states");
  EXPECT_EQ(source.authority_profile,
            core::ObservedRobotStateAuthorityProfile::kMeasured);
  EXPECT_EQ(source.freshness_budget_ns, 250'000'000);
  EXPECT_EQ(source.authority_profile_id, kMeasuredJointStateProfileId);
  // No measured lane, a non-positive budget, a relative topic or a foreign
  // authority profile refuse: there is no commanded fallback.
  auto missing = config;
  missing.arm.measured_joint_state_lane.reset();
  auto zero = config;
  zero.arm.measured_joint_state_lane->freshness_budget_ns = 0;
  auto relative = config;
  relative.arm.measured_joint_state_lane->absolute_topic = "joint_states";
  auto foreign = config;
  foreign.observed_state_authority_profile_id = "commanded_simulation";
  for (const auto *refused : {&missing, &zero, &relative, &foreign}) {
    EXPECT_THROW(static_cast<void>(
                     retained_ros2_control_motion_state_config(*refused)),
                 std::invalid_argument);
  }
  // Commanded composition is unchanged.
  const auto commanded =
      retained_ros2_control_motion_state_config(test_factory_config(true));
  EXPECT_EQ(commanded.source_kind, core::ObservedStateSourceKind::kCommandedState);
  EXPECT_EQ(commanded.source_id, "commanded_state");
  EXPECT_EQ(commanded.freshness_budget_ns, 0);
}

TEST(RetainedRos2ControlBackendFactoryTest,
     MeasuredArmStateIsOnlyAFreshCompleteMeasurement) {
  const auto motion = measured_binding();
  auto clock = std::make_shared<core::FakeClock>();
  clock->set(1'000'000'000);
  core::ManualScheduler scheduler;
  auto config = measured_factory_config();
  config.measured_receiver_clock = clock;
  const auto motion_channel = test_projected_channel(
      motion, retained_ros2_control_motion_state_config(config), clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  auto factory =
      make_retained_ros2_control_backend_factory(std::move(config), handle);
  const auto backend = factory(motion, motion_channel, clock, scheduler);
  ASSERT_TRUE(backend.execution);
  EXPECT_EQ(motion_channel->query_context().state_authority_class,
            core::StateAuthorityClass::kMeasured);
  // A measured arm is never seeded: no state before the first measurement.
  EXPECT_FALSE(motion_channel->current_state(clock->now()).ok());

  auto publisher = handle->node()->create_publisher<sensor_msgs::msg::JointState>(
      "/manyforge/robot_1/joint_states", rclcpp::QoS(1));
  handle->StartBackend();
  ASSERT_TRUE(wait_until([&] { return publisher->get_subscription_count() == 1U; }));
  const auto incomplete = [&] {
    const auto metrics =
        motion_channel->publication().numeric_publication().source_metrics();
    return metrics.empty() ? 0U : metrics.front().incomplete_total;
  };
  sensor_msgs::msg::JointState message;
  message.header.stamp.sec = 7;
  message.name = {"unrelated_joint", "source_joint_1"};
  message.position = {9.0, 0.25};
  message.velocity = {9.0, 0.5};
  publisher->publish(message);
  ASSERT_TRUE(wait_until(
      [&] { return motion_channel->current_state(clock->now()).ok(); }));
  const auto sampled = motion_channel->current_state(clock->now());
  ASSERT_TRUE(sampled.ok());
  EXPECT_DOUBLE_EQ(
      std::get<core::AngularPositionDTO>(sampled.value().positions.front()).value_rad,
      0.25);
  EXPECT_EQ(sampled.value().source_kind, core::ObservedStateSourceKind::kJointState);
  EXPECT_EQ(sampled.value().state_authority_class, core::StateAuthorityClass::kMeasured);
  EXPECT_EQ(sampled.value().source_timestamp_ns, 7'000'000'000);

  // Stale: one nanosecond beyond the 0.25 s budget is not ready.
  clock->set(1'000'000'000 + 250'000'000);
  EXPECT_TRUE(motion_channel->current_state(clock->now()).ok());
  clock->set(1'000'000'000 + 250'000'001);
  EXPECT_FALSE(motion_channel->current_state(clock->now()).ok());

  // A fresh NaN (or missing-joint) measurement replaces the prior complete
  // one: not ready, and never filled with zero or the previous value.
  for (const bool nan : {true, false}) {
    SCOPED_TRACE(nan);
    clock->set(clock->now() + 10'000'000);
    message.position = {9.0, 0.25};
    publisher->publish(message);
    ASSERT_TRUE(wait_until(
        [&] { return motion_channel->current_state(clock->now()).ok(); }));
    const auto before = incomplete();
    clock->set(clock->now() + 10'000'000);
    if (nan) {
      message.position = {9.0, std::numeric_limits<double>::quiet_NaN()};
    } else {
      message.name = {"unrelated_joint", "other_joint"};
    }
    publisher->publish(message);
    ASSERT_TRUE(wait_until([&] { return incomplete() > before; }));
    EXPECT_FALSE(motion_channel->current_state(clock->now()).ok());
    message.name = {"unrelated_joint", "source_joint_1"};
  }
}

TEST(RetainedRos2ControlBackendFactoryTest,
     BindRefusesForeignClockOwnerBeforeParticipantConstruction) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  const auto sink = std::make_shared<NullExecutionStateSink>();
  auto resources = make_test_transport_resources(
      "manyforge_bind_clock_fixture", sink, clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  bool participant_constructed = false;
  const auto bound = handle->Bind(
      std::move(resources), clock, scheduler, test_arm_transport("/manyforge/robot_1"),
      [&](std::shared_ptr<core::IExecutionPort>) {
        participant_constructed = true;
        return std::shared_ptr<core::ExecutionPortParticipant>{};
      },
      nullptr, commanded_binding(), std::nullopt,
      std::make_shared<core::FakeClock>());
  ASSERT_FALSE(bound.ok());
  EXPECT_TRUE(core::HasReason(bound.error(),
                              core::ErrorReason::ros2_control_handle_clock_owner_mismatch));
  EXPECT_FALSE(participant_constructed);
  EXPECT_FALSE(handle->node());
  EXPECT_FALSE(handle->participant());
}

// This fixture owns the real ROS transport, the epoch-1 JTC adapter, the Core
// participant over it and the gripper adapter; no executor or remote
// controller is started by these tests.
struct InitialRosInstallationFixture final {
  bool include_gripper;
  std::shared_ptr<core::FakeClock> clock_owner = std::make_shared<core::FakeClock>();
  core::FakeClock &clock = *clock_owner;
  core::ManualScheduler scheduler;
  std::shared_ptr<NullExecutionStateSink> sink =
      std::make_shared<NullExecutionStateSink>();
  core::RuntimeParticipantBinding motion = commanded_binding();
  core::RuntimeParticipantBinding tool = commanded_gripper_binding();
  core::ObservedRobotStatePublication publication{
      {"joint_1"},
      {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState, "commanded_state",
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}}};
  core::IExecutionBackend *backend = nullptr;
  ros2_control_execution::Ros2GripperCommandBackend *gripper = nullptr;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle =
      RetainedRos2ControlRuntimeHandle::Create();
  // The test-only engine backend borrows the handle's transport resources.
  std::unique_ptr<ros2_control_execution::Ros2GripperCommandBackend>
      engine_backend_owner;
  std::unique_ptr<core::GripperParticipantEngine> motion_engine;
  std::unique_ptr<core::GripperParticipantEngine> gripper_engine;
  std::vector<core::RuntimeParticipantExecutionRegistration> registrations;

  explicit InitialRosInstallationFixture(
      bool with_gripper = true, bool component_local_gripper = false)
      : include_gripper(with_gripper) {
    if (component_local_gripper) {
      auto value = tool.value();
      value.model_groups.clear();
      for (auto &resource : value.resources)
        resource.source_joint_name.reset();
      auto sealed = core::verify_runtime_participant_binding(std::move(value));
      if (!sealed.ok())
        throw core::TypedError(sealed.error());
      tool = std::move(sealed.value());
    }
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> resources =
        make_test_transport_resources("manyforge_initial_install_fixture", sink, clock);
    auto owned_gripper =
        std::make_unique<ros2_control_execution::Ros2GripperCommandBackend>(
            resources, sink, clock, scheduler, true);
    ros2_control_execution::Ros2GripperActionConfig gripper_config;
    gripper_config.state_freshness_timeout_s = 1.0;
    gripper_config.group_id = "gripper";
    gripper_config.joint_name = "gripper_joint";
    owned_gripper->configure_gripper_action(
        tool.value().command_target_id.value(), gripper_config,
        kTestLifecycleCommandTimeoutNs);
    auto *engine_backend = owned_gripper.get();
    gripper = include_gripper ? engine_backend : nullptr;
    if (!include_gripper)
      engine_backend_owner = std::move(owned_gripper);
    const auto timeout = handle->SetOwnerShutdownTimeout(kTestLifecycleCommandTimeoutNs);
    if (!timeout.ok()) throw core::TypedError(timeout.error());
    const auto bound = handle->Bind(
        std::move(resources), clock, scheduler,
        test_arm_transport("/initial_install_fixture"),
        [this](std::shared_ptr<core::IExecutionPort> port) {
          return std::make_shared<core::ExecutionPortParticipant>(
              motion, std::move(port), clock, scheduler,
              core::StopStageWaiter{[] { return core::WakeGeneration{}; },
        [](core::WakeGeneration, core::TimePoint, const std::stop_token &) {}, {}},
              core::ExecutionPortParticipantStateAuthority{
                  &publication, [] { return core::Result<void>::Ok(); }},
              test_participant_config());
        },
        std::move(owned_gripper), motion,
        include_gripper ? std::optional(tool) : std::nullopt, clock_owner);
    if (!bound.ok())
      throw std::logic_error("initial ROS fixture binding failed: " +
                             core::ErrorJson(bound.error()));
    backend = handle->participant().get();
    // The registrations carry exact identity, not motion.
    motion_engine = std::make_unique<core::GripperParticipantEngine>(
        *engine_backend, clock);
    gripper_engine = std::make_unique<core::GripperParticipantEngine>(
        *engine_backend, clock);
    std::vector<const core::RuntimeParticipantBinding *> physical{&motion};
    if (include_gripper)
      physical.push_back(&tool);
    for (const auto *binding : physical) {
      core::RuntimeParticipantExecutionRegistration registration{
          *binding,     std::nullopt,
          {},           core::MotionInterruptNodeCategory::kGeneric,
          nullptr,      nullptr,
          std::nullopt, nullptr,
          std::nullopt, std::nullopt,
          std::nullopt};
      registration.engine =
          binding == &motion ? motion_engine.get() : gripper_engine.get();
      registration.stop_execution_port =
          binding == &motion
              ? static_cast<core::IControlDomainExecutionPort *>(handle->participant().get())
              : static_cast<core::IControlDomainExecutionPort *>(gripper_engine.get());
      registrations.push_back(std::move(registration));
    }
  }
};

TEST(RetainedCompositionReleaseTest, SharedBackendDistinctEnginesRefuseInUseAndAcceptExactAbsent) {
  using host_detail::Composition;
  InitialRosInstallationFixture fixture;
  auto backend = std::shared_ptr<core::IGripperCommandBackend>(fixture.handle, fixture.gripper);
  auto scheduler_owner = std::make_shared<core::ManualScheduler>();
  auto channel = test_projected_channel(
      fixture.tool, retained_ros2_control_gripper_state_config(fixture.tool), fixture.clock_owner);
  auto make_runtime = [&] {
    return std::make_shared<RetainedGripperRuntime>(RetainedGripperRuntimeInput{
        fixture.tool, backend, fixture.clock_owner, channel, nullptr, std::nullopt,
        false, {}, scheduler_owner, std::nullopt});
  };
  auto discarded_runtime = make_runtime();
  auto remaining_runtime = make_runtime();
  ASSERT_NE(discarded_runtime->participant_engine(), remaining_runtime->participant_engine());
  EXPECT_EQ(discarded_runtime->backend_owner().get(), remaining_runtime->backend_owner().get());
  auto view = [](const std::string &name) {
    return std::make_unique<Composition>(
        core::ControllableComponentId(name), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt, host_detail::CanonicalValue(nullptr),
        host_detail::CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
  };
  auto discarded = view("discarded");
  discarded->gripper_runtime = discarded_runtime;
  auto remaining = view("remaining");
  remaining->gripper_runtime = remaining_runtime;
  const auto database = std::filesystem::temp_directory_path() /
      ("manyforge-discard-engine-" + std::to_string(::getpid()) + ".sqlite");
  core::SqliteOperationJournal journal(database, core::CellId("discard-engine"), 16U);
  const auto discarded_registration = discarded_runtime->registration();
  core::ResourceAddressedExecutionKernelConfig registered_config{
      core::ApplicationStartId{1U}, core::CellId("discard-engine"), 16U};
  // A participant-backed Kernel must carry the bootstrap graph of its registrations.
  registered_config.graph_revision = discarded_registration.binding.value().graph_revision;
  auto registered_kernel = core::testing::make_heap_resource_addressed_kernel(
      {discarded_registration}, fixture.clock, fixture.scheduler, journal, registered_config);
  const auto snapshot = [](const Composition &v) {
    std::set<core::IResolvedParticipantExecutionEngine *> result;
    if (v.gripper_runtime)
      for (const auto &registration : v.gripper_runtime->registrations())
        result.insert(registration.engine);
    return result;
  };
  const std::array<const Composition *, 4> roots{remaining.get(), nullptr, nullptr, nullptr};
  const auto *original = discarded.get();
  const std::weak_ptr<RetainedGripperRuntime> discarded_pin = discarded_runtime;
  discarded_runtime.reset();
  const auto refused = host_detail::ReleaseDiscardedCompositionSubscriptions(
      *registered_kernel, discarded.get(), roots, snapshot);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(core::HasReason(refused.error(), core::ErrorReason::retired_participant_engine_in_use));
  EXPECT_EQ(discarded.get(), original);
  EXPECT_FALSE(discarded_pin.expired());
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*fixture.handle));
  EXPECT_EQ(fixture.gripper->get_gripper_status(fixture.tool.value().command_target_id.value()).state,
            core::GripperCommandState::kIdle);
  // A separate empty Kernel has no subscription for this exact engine: only
  // the helper's typed absent-subscription case is accepted as a no-op.
  registered_kernel.reset();
  core::ResourceAddressedExecutionKernelConfig empty_config{
      core::ApplicationStartId{1U}, core::CellId("discard-engine"), 16U};
  empty_config.empty_runtime_retained_bundle_id = core::RetainedBundleId("discard-bundle");
  empty_config.empty_runtime_graph_revision = core::GraphRevision("discard-graph");
  auto empty_kernel = core::testing::make_heap_resource_addressed_kernel(
      {}, fixture.clock, fixture.scheduler, journal, empty_config);
  const auto absent_direct = empty_kernel->release_retired_engine(
      discarded->gripper_runtime->participant_engine());
  ASSERT_FALSE(absent_direct.ok());
  EXPECT_EQ(absent_direct.error().code, "missing_reference");
  EXPECT_TRUE(core::HasReason(absent_direct.error(),
                              core::ErrorReason::retired_participant_engine_subscription_absent));
  const auto absent = host_detail::ReleaseDiscardedCompositionSubscriptions(
      *empty_kernel, discarded.get(), roots, snapshot);
  EXPECT_TRUE(absent.ok());
  EXPECT_EQ(discarded.get(), original);
  empty_kernel.reset();
  journal.Close();
  std::error_code ignored;
  std::filesystem::remove(database, ignored);
  std::filesystem::remove(database.string() + "-wal", ignored);
  std::filesystem::remove(database.string() + "-shm", ignored);
}

TEST(RetainedCompositionReleaseTest, FailedHandleKeepsSharedBackendGroupPending) {
  using host_detail::Composition;
  using Handle = RetainedRos2ControlRuntimeHandle;
  InitialRosInstallationFixture first;
  InitialRosInstallationFixture second;
  auto shared_backend = std::shared_ptr<core::IGripperCommandBackend>(first.handle, first.gripper);
  auto scheduler_owner = std::make_shared<core::ManualScheduler>();
  auto channel = test_projected_channel(first.tool,
      retained_ros2_control_gripper_state_config(first.tool), first.clock_owner);
  const auto make_runtime = [&] {
    return std::make_shared<RetainedGripperRuntime>(RetainedGripperRuntimeInput{
        first.tool, shared_backend, first.clock_owner, channel, nullptr, std::nullopt,
        false, {}, scheduler_owner, std::nullopt});
  };
  auto first_runtime = make_runtime();
  auto second_runtime = make_runtime();
  ASSERT_NE(first_runtime->participant_engine(), second_runtime->participant_engine());
  auto independent = Handle::Create();
  ASSERT_TRUE(independent->SetOwnerShutdownTimeout(kTestLifecycleCommandTimeoutNs).ok());
  const auto make_snapshot = [](std::shared_ptr<Handle> handle,
                                std::shared_ptr<RetainedGripperRuntime> gripper) {
    return host_detail::RetainedComponentSnapshot{
        nullptr, std::move(gripper), nullptr,
        {core::ProductId("fixture-product"), core::RetainedProductKind::kPlanningCollisionModel,
         core::ProductContractId("fixture-contract"), core::ProductContractRevision("fixture-revision"), {}},
        std::nullopt, host_detail::CanonicalValue(nullptr), host_detail::CanonicalValue(nullptr), std::move(handle), nullptr};
  };
  std::vector<host_detail::PendingDiscard> local;
  local.push_back({nullptr, {make_snapshot(first.handle, first_runtime)}, "group-first", false});
  local.push_back({nullptr, {make_snapshot(second.handle, second_runtime)}, "group-second", false});
  local.push_back({nullptr, {make_snapshot(independent, nullptr)}, "independent", false});
  std::vector<host_detail::PendingDiscard> pending;
  const auto database = std::filesystem::temp_directory_path() /
      ("manyforge-pending-group-" + std::to_string(::getpid()) + ".sqlite");
  core::SqliteOperationJournal journal(database, core::CellId("pending-group"), 16U);
  const auto first_registration = first_runtime->registration();
  core::ResourceAddressedExecutionKernelConfig pending_config{
      core::ApplicationStartId{1U}, core::CellId("pending-group"), 16U};
  pending_config.graph_revision = first_registration.binding.value().graph_revision;
  auto kernel = core::testing::make_heap_resource_addressed_kernel(
      {first_registration}, first.clock, first.scheduler, journal, pending_config);
  const auto registrations = [](const Composition &v) {
    std::set<core::IResolvedParticipantExecutionEngine *> result;
    if (v.gripper_runtime)
      for (const auto &registration : v.gripper_runtime->registrations()) result.insert(registration.engine);
    return result;
  };
  const auto collect = [&](const host_detail::PendingDiscard &entry, auto &pins, auto &engines) {
    host_detail::CollectRetainedPendingProtection(entry, pins, engines, registrations);
  };
  int first_calls = 0, second_calls = 0, independent_calls = 0;
  bool fail_first = true;
  const host_detail::PendingHandleSettle injected = [&](const auto &handle, auto deadline) {
    if (handle == first.handle) {
      ++first_calls;
      return fail_first
          ? Handle::HostQuiesceResult{Handle::HostQuiesceOutcome::kUnresolved,
                                      "leaf", "component_quiesce_not_drained"}
          : Handle::HostQuiesceResult{Handle::HostQuiesceOutcome::kSettled, "", ""};
    }
    if (handle == second.handle) {
      ++second_calls;
      return Handle::HostQuiesceResult{Handle::HostQuiesceOutcome::kSettled, "", ""};
    }
    if (handle == independent) ++independent_calls;
    return handle->QuiesceForHostShutdown(deadline);
  };
  testing_support::ScopedHostErrorHistory reported;
  host_detail::SettleApplyPendingSnapshots(
      local, pending, {nullptr, nullptr, nullptr, nullptr}, [&] { return kernel.get(); },
      registrations, collect, &injected);
  EXPECT_EQ(first_calls, 1);
  EXPECT_EQ(second_calls, 0); // same failed backend-owner group
  EXPECT_EQ(independent_calls, 1);
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*first.handle));
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*second.handle));
  EXPECT_TRUE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*independent));
  ASSERT_EQ(pending.size(), 2U);
  EXPECT_EQ(pending[0].snapshots.front().gripper_runtime.get(), first_runtime.get());
  EXPECT_EQ(pending[1].snapshots.front().gripper_runtime.get(), second_runtime.get());
  // Each held composition is one condition of History, with its cause.
  EXPECT_EQ(reported->count(HostErrorReport::Kind::kRaised, "retired_composition_not_released"), 2U);
  for (const auto &report : reported->reports()) {
    ASSERT_TRUE(report.source.has_value());
    EXPECT_EQ(report.source->code, "component_quiesce_not_drained");
  }
  const auto still_registered = kernel->release_retired_engine(first_runtime->participant_engine());
  ASSERT_FALSE(still_registered.ok());
  EXPECT_TRUE(core::HasReason(still_registered.error(),
                              core::ErrorReason::retired_participant_engine_in_use));
  EXPECT_EQ(first.gripper->get_gripper_status(first.tool.value().command_target_id.value()).state,
            core::GripperCommandState::kIdle);

  // Host persistent retry moves the whole batch into the same grouped settle.
  std::vector<host_detail::PendingDiscard> retry;
  retry.swap(pending);
  host_detail::SettleApplyPendingSnapshots(
      retry, pending, {nullptr, nullptr, nullptr, nullptr}, [&] { return kernel.get(); },
      registrations, collect, &injected);
  EXPECT_EQ(reported->reports().size(), 2U);  // held already: not raised again
  ASSERT_EQ(pending.size(), 2U);
  EXPECT_EQ(first_calls, 2);
  EXPECT_EQ(second_calls, 0);
  EXPECT_EQ(pending[0].snapshots.front().gripper_runtime.get(), first_runtime.get());
  EXPECT_EQ(pending[1].snapshots.front().gripper_runtime.get(), second_runtime.get());
  const auto still_registered_after_retry = kernel->release_retired_engine(first_runtime->participant_engine());
  ASSERT_FALSE(still_registered_after_retry.ok());
  EXPECT_TRUE(core::HasReason(still_registered_after_retry.error(),
                              core::ErrorReason::retired_participant_engine_in_use));
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*first.handle));
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*second.handle));

  // Empty Kernel covers injected success + typed absent no-op only.
  kernel.reset();
  core::ResourceAddressedExecutionKernelConfig empty_runtime_config{
      core::ApplicationStartId{1U}, core::CellId("pending-group"), 16U};
  empty_runtime_config.empty_runtime_retained_bundle_id = core::RetainedBundleId("pending-empty-bundle");
  empty_runtime_config.empty_runtime_graph_revision = core::GraphRevision("pending-empty-graph");
  auto empty_kernel = core::testing::make_heap_resource_addressed_kernel(
      {}, first.clock, first.scheduler, journal, empty_runtime_config);
  fail_first = false;
  retry.clear();
  retry.swap(pending);
  host_detail::SettleApplyPendingSnapshots(
      retry, pending, {nullptr, nullptr, nullptr, nullptr}, [&] { return empty_kernel.get(); },
      registrations, collect, &injected);
  EXPECT_TRUE(pending.empty());
  EXPECT_EQ(reported->count(HostErrorReport::Kind::kCleared), 2U);
  EXPECT_EQ(first_calls, 3);
  EXPECT_EQ(second_calls, 1);
  empty_kernel.reset();
  journal.Close();
  std::error_code ignored;
  std::filesystem::remove(database, ignored);
  std::filesystem::remove(database.string() + "-wal", ignored);
  std::filesystem::remove(database.string() + "-shm", ignored);
}

TEST(RetainedCompositionReleaseTest, SyntheticTwoHopProtectsThirdRealHandle) {
  using host_detail::Composition;
  InitialRosInstallationFixture fixture;
  InitialRosInstallationFixture fixture2;
  auto view = [](const std::string &name) {
    return std::make_unique<Composition>(
        core::ControllableComponentId(name), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt, host_detail::CanonicalValue(nullptr),
        host_detail::CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
  };
  auto active = view("active");
  active->ros2_control_runtime_handle = fixture.handle;
  std::unique_ptr<Composition> prepared, failed;
  auto retired = view("retired");
  const auto second = fixture2.handle;
  auto third = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(third->SetOwnerShutdownTimeout(kTestLifecycleCommandTimeoutNs).ok());
  // Synthetic crossed-owner topology tests fixed-point behavior only; it is
  // not asserted to be an authored or reachable production composition.
  auto indirect = view("indirect");
  indirect->ros2_control_runtime_handle = third;
  indirect->runtime = std::make_shared<RetainedExecutionHost>(fixture2.motion);
  indirect->runtime->execution = std::shared_ptr<core::IExecutionBackend>(fixture2.handle, fixture2.backend);
  retired->participant_compositions.push_back(std::move(indirect));
  auto bridge = view("bridge");
  bridge->ros2_control_runtime_handle = second;
  bridge->runtime = std::make_shared<RetainedExecutionHost>(fixture.motion);
  bridge->runtime->execution = std::shared_ptr<core::IExecutionBackend>(fixture.handle, fixture.backend);
  retired->participant_compositions.push_back(std::move(bridge));
  const auto path = std::filesystem::temp_directory_path() /
      ("manyforge-retired-alias-" + std::to_string(::getpid()) + ".sqlite");
  core::SqliteOperationJournal journal(path, core::CellId("retired-alias"), 16U);
  core::ResourceAddressedExecutionKernelConfig alias_config{
      core::ApplicationStartId{1U}, core::CellId("retired-alias"), 16U};
  alias_config.empty_runtime_retained_bundle_id = core::RetainedBundleId("alias-empty-bundle");
  alias_config.empty_runtime_graph_revision = core::GraphRevision("alias-empty-graph");
  auto kernel = core::testing::make_heap_resource_addressed_kernel(
      {}, fixture.clock, fixture.scheduler, journal, alias_config);
  std::mutex mutex;
  std::set<core::IResolvedParticipantExecutionEngine *> engines;
  const Composition *logged = nullptr;
  std::optional<manyforge::roboplan_backend::RetiringOccupancyMap> retiring_map;
  int reclaimed = 0;
  host_detail::TryReleaseRetiredComposition(
      mutex, active, prepared, failed, retired, engines, logged, retiring_map, [&] { return kernel.get(); },
      [](const Composition &) { return std::set<core::IResolvedParticipantExecutionEngine *>{}; },
      [](const Composition &v) { return std::vector<std::pair<int, const Composition *>>{{0, &v}}; },
      [](const auto &) { ADD_FAILURE() << "unexpected process"; return true; },
      [&] { ++reclaimed; },
      [](bool ok, const char *message) { if (!ok) throw std::runtime_error(message); });
  EXPECT_FALSE(retired);
  EXPECT_EQ(reclaimed, 1);
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*fixture.handle));
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*second));
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*third));
  EXPECT_EQ(fixture.backend->get_execution_snapshot().state, core::ExecutionState::kIdle);
  EXPECT_EQ(fixture2.backend->get_execution_snapshot().state, core::ExecutionState::kIdle);
  kernel.reset();
  journal.Close();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  std::filesystem::remove(path.string() + "-wal", ignored);
  std::filesystem::remove(path.string() + "-shm", ignored);
}


[[nodiscard]] RetainedRos2ControlBackendConfig gripper_only_factory_config(
    const std::string &component = "robot_1") {
  RetainedRos2ControlBackendConfig config;
  config.node_name = "manyforge_gripper_only_factory_fixture";
  config.node_namespace = "/manyforge/" + component;
  config.executor_thread_count = 1U;
  config.defer_ros_start = true;
  config.gripper_lifecycle_timeout_ns = kTestLifecycleCommandTimeoutNs;
  config.arm.gripper_controller = RetainedRos2ControlArmController{
      config.node_namespace + "/controller_manager", "gripper_controller", "TestSystem"};
  ros2_control_execution::Ros2GripperActionConfig gripper;
  gripper.state_freshness_timeout_s = 1.0;
  gripper.action_name = config.node_namespace + "/gripper_controller/gripper_cmd";
  gripper.group_id = "gripper";
  gripper.joint_name = "gripper_joint";
  config.gripper = std::move(gripper);
  config.arm.measured_joint_state_lane = RetainedMeasuredJointStateLane{
      config.node_namespace + "/joint_states", 1'000'000'000,
      core::StateAuthorityId(std::string(kMeasuredJointStateAuthorityId)),
      std::string(kMeasuredJointStateProfileId), core::StreamSeverityDTO::kFault,
      std::nullopt};
  return config;
}

TEST(RetainedRos2ControlBackendFactoryTest,
     RetainingOnlyTheGripperOnlyBackendRetainsItsActualTransportAndClock) {
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  const auto binding = commanded_gripper_binding();
  auto channel = test_projected_channel(
      binding, retained_ros2_control_gripper_state_config(binding), clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
  auto config = gripper_only_factory_config();
  config.measured_receiver_clock = clock;
  auto backend = make_retained_ros2_control_gripper_backends(
      {{config, binding, channel}}, clock, scheduler, handle).front();
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner = handle;
  const std::weak_ptr<core::IClock> clock_lifetime = clock;
  config.measured_receiver_clock.reset();
  clock.reset();
  handle.reset();
  channel.reset();
  EXPECT_FALSE(owner.expired());
  EXPECT_FALSE(clock_lifetime.expired());
  EXPECT_EQ(backend->get_gripper_status(binding.value().command_target_id.value()).state,
            core::GripperCommandState::kIdle);
  backend.reset();
  EXPECT_TRUE(owner.expired());
  EXPECT_TRUE(clock_lifetime.expired());
}

TEST(RetainedRos2ControlBackendFactoryTest,
     GripperFactoryDrainsDequeuedCallbackBeforeReleasingTransportAndScheduler) {
  auto observation = std::make_shared<FactoryTeardownObservation>();
  auto scheduler = std::make_unique<HeldCallbackScheduler>(observation);
  auto clock = std::make_shared<core::FakeClock>();
  const auto binding = commanded_gripper_binding();
  auto channel = test_projected_channel(
      binding, retained_ros2_control_gripper_state_config(binding), clock);
  const std::array initial_position{0.0}, initial_velocity{0.0};
  ASSERT_TRUE(channel->publish_state(initial_position, initial_velocity,
                                    clock->now(), clock->now())
                  .applied());
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  static_cast<void>(handle->SetOwnerShutdownTimeout(1'000'000'000));
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> handle_lifetime = handle;
  auto config = gripper_only_factory_config();
  config.arm.gripper_controller.reset();
  config.measured_receiver_clock = clock;
  config.gripper->actuation_kind =
      core::GripperActuationKind::kPositionCommanded;
  config.gripper->transport_kind = "isaac_joint_state_effort";
  config.gripper->action_name.clear();
  static std::atomic<std::uint64_t> topic_counter{0};
  config.gripper->command_topic =
      "/manyforge_factory_teardown_" +
      std::to_string(topic_counter.fetch_add(1, std::memory_order_relaxed));
  config.gripper->command_joint_names = {"gripper_joint"};
  config.gripper->completion_policy = "dwell_elapsed";
  config.gripper->open_position = 0.0;
  config.gripper->closed_position = 0.1;
  config.gripper->open_effort = 1.0;
  config.gripper->close_effort = -1.0;

  auto backend = make_retained_ros2_control_gripper_backends(
      {{config, binding, channel}}, clock, *scheduler, handle).front();
  auto resource = handle->TransportOwnerSnapshot().machine;
  ASSERT_NE(resource, nullptr);
  scheduler->ObserveOwner(resource);
  const std::weak_ptr<ros2_control_execution::Ros2TransportResources>
      resource_lifetime = resource;

  core::GripperCommandRequestDTO request;
  request.gripper_id = binding.value().command_target_id.value();
  request.group_id = "gripper";
  request.joint_name = "gripper_joint";
  request.target_position = 0.1;
  request.transport_kind = "isaac_joint_state_effort";
  request.duration_s = 0.1;
  request.completion_policy = "dwell_elapsed";
  request.state_authority = "sim_observed";
  const auto receipt = backend->command_gripper(request);
  ASSERT_TRUE(receipt.accepted)
      << (receipt.error ? core::ErrorJson(*receipt.error) : "");
  EXPECT_EQ(backend->get_gripper_status(request.gripper_id).state,
            core::GripperCommandState::kExecuting);
  ASSERT_TRUE(scheduler->DequeueOneAndHold());

  handle.reset();
  channel.reset();
  config.measured_receiver_clock.reset();
  auto release_backend = std::async(
      std::launch::async,
      [owned_backend = std::move(backend)]() mutable { owned_backend.reset(); });

  const bool drain_entered = scheduler->WaitForDrain(std::chrono::seconds(2));
  EXPECT_TRUE(drain_entered);
  if (!drain_entered) {
    scheduler->ReleaseDequeuedCallback(false);
    release_backend.wait();
    scheduler->JoinWorker();
    ADD_FAILURE() << "factory teardown did not drain the controller callback";
    return;
  }
  const auto before_callback_release = release_backend.wait_for(
      std::chrono::milliseconds(0));
  EXPECT_EQ(before_callback_release, std::future_status::timeout);
  if (before_callback_release != std::future_status::timeout) {
    scheduler->ReleaseDequeuedCallback(false);
    release_backend.wait();
    scheduler->JoinWorker();
    ADD_FAILURE() << "factory owner returned while its callback was dequeued";
    return;
  }

  scheduler->ReleaseDequeuedCallback(true);
  EXPECT_TRUE(scheduler->WaitForCallback(std::chrono::seconds(2)));
  EXPECT_EQ(release_backend.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  release_backend.get();
  scheduler->JoinWorker();

  EXPECT_TRUE(observation->callback_ran.load(std::memory_order_acquire));
  EXPECT_FALSE(observation->callback_failed.load(std::memory_order_acquire));
  EXPECT_TRUE(observation->cancel_saw_dequeued_callback.load(
      std::memory_order_acquire));
  EXPECT_TRUE(handle_lifetime.expired());
  EXPECT_TRUE(resource->joined());
  EXPECT_FALSE(resource_lifetime.expired());
  resource.reset();
  EXPECT_TRUE(resource_lifetime.expired());

  // The factory borrows its scheduler. The owner and its queued callback are
  // fully retired before the caller releases that scheduler.
  scheduler.reset();
  EXPECT_TRUE(observation->scheduler_destroyed.load(std::memory_order_acquire));
  EXPECT_TRUE(observation->owner_expired_at_scheduler_destruction.load(
      std::memory_order_acquire));
  EXPECT_FALSE(observation->callback_active_at_scheduler_destruction.load(
      std::memory_order_acquire));
}

TEST(RetainedRos2ControlBackendFactoryTest,
     ProductResealPreservesGripperOccurrenceAndChecksCandidateStateAuthority) {
  // This gate test needs an addressed channel, without retained-model geometry.
  // Construct a genuinely component-local gripper before binding its owner.
  InitialRosInstallationFixture fixture(true, true);
  const auto port = fixture.handle->current_port();
  const auto participant = fixture.handle->participant();
  const auto channel_for = [&](const auto &binding) {
    return std::make_shared<RetainedObservedStateChannel>(
        binding, nullptr,
        RetainedObservedStateChannelConfig{
            core::ObservedStateSourceKind::kCommandedState, "gripper.commanded",
            250'000'000, 1U},
        fixture.clock_owner);
  };
  auto value = fixture.tool.value();
  value.retained_bundle_id = core::RetainedBundleId("candidate.bundle");
  value.graph_revision = core::GraphRevision("candidate.graph");
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  ASSERT_TRUE(sealed.ok()) << core::ErrorJson(sealed.error());
  const auto candidate = std::move(sealed.value());
  const auto predecessor_channel = channel_for(fixture.tool);
  const auto candidate_channel = channel_for(candidate);
  // Product seals do not change the physical observed-state query authority.
  ASSERT_EQ(predecessor_channel->query_context(),
            candidate_channel->query_context());
  auto foreign_channel_value = fixture.tool.value();
  foreign_channel_value.control_path->control_binding_id =
      core::ControlBindingId("foreign.state-binding");
  auto foreign_channel_binding = core::verify_runtime_participant_binding(
      std::move(foreign_channel_value));
  ASSERT_TRUE(foreign_channel_binding.ok())
      << core::ErrorJson(foreign_channel_binding.error());
  const auto foreign_channel = channel_for(foreign_channel_binding.value());
  ASSERT_NE(foreign_channel->query_context(),
            candidate_channel->query_context());
  EXPECT_FALSE(
      fixture.handle->RebindGripperRoute(candidate, foreign_channel).ok());
  EXPECT_TRUE(fixture.handle->OwnsGripper(fixture.gripper, fixture.tool));
  const auto retained_channel_rebound =
      fixture.handle->RebindGripperRoute(candidate, predecessor_channel);
  ASSERT_TRUE(retained_channel_rebound.ok())
      << core::ErrorJson(retained_channel_rebound.error());
  const auto rebound =
      fixture.handle->RebindGripperRoute(candidate, candidate_channel);
  ASSERT_TRUE(rebound.ok()) << core::ErrorJson(rebound.error());
  EXPECT_TRUE(fixture.handle->OwnsGripper(fixture.gripper, candidate));
  EXPECT_FALSE(fixture.handle->OwnsGripper(fixture.gripper, fixture.tool));
  EXPECT_EQ(fixture.handle->current_port(), port);
  EXPECT_EQ(fixture.handle->participant(), participant);

  for (const bool change_provider : {false, true}) {
    auto foreign_value = candidate.value();
    if (change_provider) {
      foreign_value.control_path->provider_instance_id =
          core::ProviderInstanceId("foreign.provider");
    } else {
      foreign_value.control_path->control_binding_id =
          core::ControlBindingId("foreign.binding");
    }
    auto foreign =
        core::verify_runtime_participant_binding(std::move(foreign_value));
    ASSERT_TRUE(foreign.ok()) << core::ErrorJson(foreign.error());
    EXPECT_FALSE(
        fixture.handle
            ->RebindGripperRoute(foreign.value(), channel_for(foreign.value()))
            .ok());
    EXPECT_TRUE(fixture.handle->OwnsGripper(fixture.gripper, candidate));
  }
  ASSERT_TRUE(fixture.handle
                  ->RebindGripperRoute(fixture.tool, channel_for(fixture.tool))
                  .ok());
  EXPECT_TRUE(fixture.handle->OwnsGripper(fixture.gripper, fixture.tool));
  EXPECT_EQ(fixture.handle->current_port(), port);
}

TEST(RetainedRos2ControlBackendFactoryTest,
     RetainingOnlyTheGripperPortRetainsBothBorrowedResourceUsers) {
  InitialRosInstallationFixture fixture;
  fixture.motion_engine.reset();
  fixture.gripper_engine.reset();
  fixture.registrations.clear();
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner = fixture.handle;
  auto port = std::shared_ptr<core::IGripperCommandBackend>(
      fixture.handle, fixture.gripper);
  fixture.handle.reset();
  EXPECT_FALSE(owner.expired());
  EXPECT_EQ(port->get_gripper_status(
                    fixture.tool.value().command_target_id.value()).state,
            core::GripperCommandState::kIdle);
  port.reset();
  EXPECT_TRUE(owner.expired());
}

TEST(RetainedRos2ControlBackendFactoryTest,
     RetainingOnlyTheMotionPortRetainsTheSharedResourceOwner) {
  InitialRosInstallationFixture fixture;
  fixture.motion_engine.reset();
  fixture.gripper_engine.reset();
  fixture.registrations.clear();
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> owner = fixture.handle;
  auto port = std::shared_ptr<core::IExecutionBackend>(fixture.handle,
                                                       fixture.backend);
  fixture.handle.reset();
  EXPECT_FALSE(owner.expired());
  EXPECT_EQ(port->get_execution_snapshot().state, core::ExecutionState::kIdle);
  port.reset();
  EXPECT_TRUE(owner.expired());
}

} // namespace

namespace {

TEST(RetainedRos2ControlBackendFactoryTest,
     PneumaticNoneFactoryRetainsExactIdentityAndCommandedRequirements) {
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  const auto tool = commanded_gripper_binding();
  const auto foreign = commanded_gripper_binding("robot_foreign");
  const auto channel = test_projected_channel(
      tool, retained_ros2_control_gripper_state_config(tool), clock);
  const auto foreign_channel = test_projected_channel(
      foreign, retained_ros2_control_gripper_state_config(foreign), clock);
  auto none = gripper_only_factory_config();
  none.arm.gripper_controller.reset();
  none.gripper->actuation_kind = core::GripperActuationKind::kPneumatic;
  none.gripper->output_mode = core::GripperOutputMode::kNone;
  none.gripper->action_name.clear();
  none.gripper->transport_kind.clear();
  none.gripper->completion_policy = "no_output";
  EXPECT_THROW(static_cast<void>(make_retained_ros2_control_gripper_backends(
                   {{none, tool, foreign_channel}}, clock, scheduler,
                   RetainedRos2ControlRuntimeHandle::Create())),
               std::invalid_argument);
  auto physical = none;
  physical.arm.gripper_controller = RetainedRos2ControlArmController{};
  EXPECT_THROW(static_cast<void>(make_retained_ros2_control_gripper_backends(
                   {{physical, tool, channel}}, clock, scheduler,
                   RetainedRos2ControlRuntimeHandle::Create())),
               std::invalid_argument);
  auto commanded = none;
  commanded.gripper->output_mode = core::GripperOutputMode::kCommanded;
  EXPECT_THROW(static_cast<void>(make_retained_ros2_control_gripper_backends(
                   {{commanded, tool, channel}}, clock, scheduler,
                   RetainedRos2ControlRuntimeHandle::Create())),
               std::invalid_argument);
  commanded.arm.gripper_controller = gripper_only_factory_config().arm.gripper_controller;
  EXPECT_THROW(static_cast<void>(make_retained_ros2_control_gripper_backends(
                   {{commanded, tool, channel}}, clock, scheduler,
                   RetainedRos2ControlRuntimeHandle::Create())),
               std::invalid_argument);
}

// A lane-free pneumatic tool has no controller profile and no
// streams; its I/O-mapped gripper is the no-output logical owner.
TEST(RetainedRos2ControlBackendFactoryTest,
     LaneFreePneumaticToolIsAStreamlessNoOutputOwner) {
  deployment::ros2_control_execution_runtime_contract::Configuration runtime;
  auto row = fixture_gripper_row("tool_1", "pneumatic");
  row.pneumatic_io = deployment::ros2_control_execution_runtime_contract::
      Configuration::PneumaticIo{
          {{core::IoSignalId{core::ControllableComponentId("valve_io"), "valve"}, false, true}},
          {}};
  runtime.gripper_target_configurations.push_back(std::move(row));
  const auto tool = commanded_gripper_binding("tool_1");
  RetainedRos2ControlBackendConfig config;
  config.gripper = ros2_control_execution::Ros2GripperActionConfig{};
  configure_retained_gripper_output_mode(config, runtime, tool);
  ASSERT_TRUE(config.gripper.has_value());
  EXPECT_EQ(config.gripper->output_mode, core::GripperOutputMode::kNone);
  EXPECT_EQ(config.gripper->completion_policy, "no_output");
  EXPECT_FALSE(config.arm.gripper_controller.has_value());
}

// A robot controller whose arm member is deactivated has no arm
// composition to build its owner, so the host builds that owner on its own
// (running the robot controller's process where it has one); a robot controller with an arm
// member keeps its owner on the arm's composition.
TEST(RetainedRos2ControlLaneConfigTest, ArmlessRobotControllersAreThoseNoArmMemberNames) {
  using Configuration = deployment::ros2_control_execution_runtime_contract::Configuration;
  Configuration configuration{};
  configuration.robot_controllers = {
      {core::ControllableComponentId("lite6"), "mock", std::nullopt, std::nullopt},
      {core::ControllableComponentId("uf850"), "isaac", std::nullopt, std::nullopt},
  };
  const Configuration::ControllerProfile arm{
      core::ControllableComponentId("lite6_robot"), "mock", "{}", "ufactory.lite6", "",
      std::nullopt, std::nullopt, true, "lite6", "arm"};
  const Configuration::ControllerProfile ownerless{
      core::ControllableComponentId("ur10e"), "mock", "{}", "universal_robots.ur10e", "",
      std::nullopt, std::nullopt, true, std::nullopt, std::nullopt};
  configuration.controller_profiles = {arm, ownerless};

  const auto armless = retained_ros2_control_armless_robot_controllers(configuration);
  ASSERT_EQ(armless.size(), 1U);
  EXPECT_EQ(armless.front().controllable_component_id.value(), "uf850");
  EXPECT_EQ(armless.front().lane, "isaac");
  EXPECT_FALSE(armless.front().robot_controller_lane_row.has_value());

  configuration.controller_profiles = {ownerless};
  EXPECT_EQ(retained_ros2_control_armless_robot_controllers(configuration).size(), 2U);
  configuration.robot_controllers.clear();
  EXPECT_TRUE(retained_ros2_control_armless_robot_controllers(configuration).empty());
}


// OD-467 (b): a generated tool's jaw pairs are gripper targets of one
// component, each with its own binding (target id, control binding and
// joint).
[[nodiscard]] core::RuntimeParticipantBinding jaw_pair_binding(const std::string &pair) {
  auto value = commanded_gripper_binding("tool_1").value();
  value.command_target_id = core::CommandTargetId(pair);
  value.model_groups.front().compiled_group_name = "gripper_" + pair;
  value.model_groups.front().expanded_compiled_joint_names = {pair + "_joint"};
  value.resources.front().resource_id = core::ResourceId("tool_1." + pair);
  value.resources.front().source_joint_name = "source_" + pair + "_joint";
  value.resources.front().compiled_resource_name = pair + "_joint";
  value.control_path->control_binding_id = core::ControlBindingId("binding." + pair);
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) throw core::TypedError(sealed.error());
  return std::move(sealed.value());
}

[[nodiscard]] RetainedRos2ControlBackendConfig jaw_pair_config(const std::string &pair) {
  auto config = gripper_only_factory_config("tool_1");
  config.arm.gripper_controller.reset();
  config.arm.measured_joint_state_lane.reset();
  config.gripper->actuation_kind = core::GripperActuationKind::kPneumatic;
  config.gripper->output_mode = core::GripperOutputMode::kNone;
  config.gripper->action_name.clear();
  config.gripper->transport_kind.clear();
  config.gripper->completion_policy = "no_output";
  config.gripper->group_id = "gripper_" + pair;
  config.gripper->joint_name = pair + "_joint";
  return config;
}

TEST(RetainedRos2ControlBackendFactoryTest, StockGripperTargetsBindTheirOwnControllerOnOneHandle) {
  auto clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  const auto display = jaw_pair_binding("display");
  const auto inner = jaw_pair_binding("inner");
  const auto outer = jaw_pair_binding("outer");
  ModelLaneRow row;
  row.adapter = "mock";
  row.adapter_keys.emplace("gripper_stop_finish_tolerance", "0.001");
  ControllerLaunchArtifacts artifacts;
  artifacts.hardware_component_name = "TestSystem";
  artifacts.gripper_controller_names = {"inner_controller", "outer_controller"};
  const std::string node_namespace = "/manyforge/tool_1";
  const std::string controller_manager = node_namespace + "/controller_manager_g1";
  const auto physical_config = [&](const core::RuntimeParticipantBinding &binding, std::size_t index) {
    auto config = gripper_only_factory_config("tool_1");
    configure_retained_mock_gripper_action(config, binding, row, artifacts, node_namespace, index);
    EXPECT_TRUE(config.gripper->simulate_part_held);
    // The host binds it to the started launch's manager.
    EXPECT_TRUE(config.arm.gripper_controller->controller_manager.empty());
    bind_started_controller_manager(config, controller_manager);
    config.gripper->state_freshness_timeout_s = 1.0;
    return config;
  };
  const auto inner_config = physical_config(inner, 0U);
  const auto outer_config = physical_config(outer, 1U);
  EXPECT_THROW(static_cast<void>(physical_config(outer, 2U)), std::invalid_argument);
  ASSERT_TRUE(inner_config.arm.gripper_controller && outer_config.arm.gripper_controller);
  EXPECT_EQ(inner_config.arm.gripper_controller->controller_name, "inner_controller");
  EXPECT_EQ(outer_config.arm.gripper_controller->controller_name, "outer_controller");
  EXPECT_EQ(inner_config.arm.gripper_controller->controller_manager, controller_manager);
  EXPECT_EQ(outer_config.arm.gripper_controller->controller_manager, controller_manager);
  EXPECT_EQ(inner_config.gripper->action_name, node_namespace + "/inner_controller/gripper_cmd");
  EXPECT_EQ(outer_config.gripper->action_name, node_namespace + "/outer_controller/gripper_cmd");
  EXPECT_EQ(inner_config.gripper->command_joint_names, std::vector<std::string>{"source_inner_joint"});
  EXPECT_EQ(outer_config.gripper->command_joint_names, std::vector<std::string>{"source_outer_joint"});
  EXPECT_EQ(inner_config.gripper->state_joint_name, "source_inner_joint");
  EXPECT_EQ(outer_config.gripper->state_joint_name, "source_outer_joint");

  const auto channel_for = [&](const core::RuntimeParticipantBinding &binding) {
    return test_projected_channel(binding, retained_ros2_control_gripper_state_config(binding), clock);
  };
  const auto inner_channel = channel_for(inner);
  const auto outer_channel = channel_for(outer);
  auto duplicate = outer_config;
  duplicate.arm.gripper_controller = inner_config.arm.gripper_controller;
  EXPECT_THROW(static_cast<void>(make_retained_ros2_control_gripper_backends(
                   {{inner_config, inner, inner_channel}, {duplicate, outer, outer_channel}},
                   clock, scheduler, RetainedRos2ControlRuntimeHandle::Create())),
               std::invalid_argument);

  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(kTestLifecycleCommandTimeoutNs).ok());
  const auto backends = make_retained_ros2_control_gripper_backends(
      {{jaw_pair_config("display"), display, channel_for(display)},
       {inner_config, inner, inner_channel},
       {outer_config, outer, outer_channel}},
      clock, scheduler, handle);
  ASSERT_EQ(backends.size(), 3U);
  EXPECT_EQ(backends[0].get(), backends[1].get());
  EXPECT_EQ(backends[0].get(), backends[2].get());
  EXPECT_TRUE(handle->OwnsGripper(backends[0].get(), display));
  EXPECT_TRUE(handle->OwnsGripper(backends[1].get(), inner));
  EXPECT_TRUE(handle->OwnsGripper(backends[2].get(), outer));
  EXPECT_EQ(backends[0]->gripper_output_mode("display"), core::GripperOutputMode::kNone);
}

// OD-467 (b): a tool with two gripper targets has one transport handle, one
// ROS node and one gripper backend; both targets bind on it, each fenced and
// reopened on its own, and the installed membership has one entry for the
// component holding both targets' gripper runtimes.
TEST(RetainedRos2ControlBackendFactoryTest,
     ATwoTargetToolBindsBothTargetsOnOneHandleEachOnItsOwn) {
  using host_detail::Composition;
  auto clock = std::make_shared<core::FakeClock>();
  auto scheduler = std::make_shared<core::ManualScheduler>();
  const auto outer = jaw_pair_binding("outer");
  const auto inner = jaw_pair_binding("inner");
  const auto outer_channel = test_projected_channel(
      outer, retained_ros2_control_gripper_state_config(outer), clock);
  const auto inner_channel = test_projected_channel(
      inner, retained_ros2_control_gripper_state_config(inner), clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(kTestLifecycleCommandTimeoutNs).ok());
  auto backends = make_retained_ros2_control_gripper_backends(
      {{jaw_pair_config("outer"), outer, outer_channel},
       {jaw_pair_config("inner"), inner, inner_channel}},
      clock, *scheduler, handle);
  ASSERT_EQ(backends.size(), 2U);
  // One backend, one ROS node: both targets are channels of it.
  EXPECT_EQ(backends[0].get(), backends[1].get());
  ASSERT_NE(handle->TransportOwnerSnapshot().machine, nullptr);
  EXPECT_TRUE(handle->OwnsGripper(backends[0].get(), outer));
  EXPECT_TRUE(handle->OwnsGripper(backends[1].get(), inner));
  EXPECT_TRUE(handle->OwnsBinding(outer));
  EXPECT_TRUE(handle->OwnsBinding(inner));
  const auto *ros_backend =
      dynamic_cast<const ros2_control_execution::Ros2GripperCommandBackend *>(backends[0].get());
  ASSERT_NE(ros_backend, nullptr);
  EXPECT_TRUE(ros_backend->gripper_transport_readiness("outer").configured);
  EXPECT_TRUE(ros_backend->gripper_transport_readiness("inner").configured);
  EXPECT_FALSE(ros_backend->gripper_transport_readiness("gripper.target").configured);
  // Each target rebinds its own route only.
  EXPECT_FALSE(handle->RebindGripperRoute(jaw_pair_binding("other"), inner_channel).ok());
  EXPECT_TRUE(handle->RebindGripperRoute(inner, inner_channel).ok());

  // An engine's Stop or Reset of one target (the targeted fence) never
  // closes the other; the target reopens on its own.
  const auto inner_before = backends[1]->get_gripper_status("inner");
  backends[0]->invalidate_gripper_target_commands("outer", core::GripperInvalidationReason::kReset);
  EXPECT_TRUE(backends[0]->get_gripper_status("outer").admission_closed);
  const auto inner_after = backends[1]->get_gripper_status("inner");
  EXPECT_FALSE(inner_after.admission_closed);
  EXPECT_EQ(inner_after.admission_generation, inner_before.admission_generation);
  EXPECT_EQ(inner_after.lifecycle_generation, inner_before.lifecycle_generation);
  EXPECT_TRUE(backends[0]->try_authorize_gripper_target_commands("outer").ok());
  EXPECT_FALSE(backends[0]->get_gripper_status("outer").admission_closed);

  // The installed membership: one entry for the component, both targets.
  const auto make_runtime = [&](const core::RuntimeParticipantBinding &binding,
                                const std::shared_ptr<core::IGripperCommandBackend> &backend,
                                const std::shared_ptr<RetainedObservedStateChannel> &channel) {
    return std::make_shared<RetainedGripperRuntime>(RetainedGripperRuntimeInput{
        binding, backend, clock, channel, nullptr, std::nullopt, false, {}, scheduler,
        std::nullopt});
  };
  auto view = [&](const std::shared_ptr<RetainedRos2ControlRuntimeHandle> &transport,
                  std::shared_ptr<RetainedGripperRuntime> gripper) {
    auto result = std::make_unique<Composition>(
        core::ControllableComponentId("tool_1"), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt, host_detail::CanonicalValue(nullptr),
        host_detail::CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
    result->ros2_control_runtime_handle = transport;
    result->gripper_runtime = std::move(gripper);
    return result;
  };
  const auto outer_runtime = make_runtime(outer, backends[0], outer_channel);
  const auto inner_runtime = make_runtime(inner, backends[1], inner_channel);
  auto cell = view(handle, outer_runtime);
  cell->participant_compositions.push_back(view(handle, inner_runtime));
  const auto membership = host_detail::RetainedTransportMembershipOf(*cell);
  ASSERT_EQ(membership->entries.size(), 1U);
  EXPECT_EQ(membership->entries.front().component, "tool_1");
  EXPECT_EQ(membership->entries.front().handle, handle);
  EXPECT_EQ(membership->entries.front().grippers,
            (std::vector<std::shared_ptr<RetainedGripperRuntime>>{outer_runtime, inner_runtime}));
}

} // namespace

} // namespace manyforge::roboplan_backend
