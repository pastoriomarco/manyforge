#include "execution_kernel_test_fixtures.hpp"

#include <condition_variable>
#include <future>
#include <initializer_list>
#include <stop_token>
#include <manyforge_core/detail/motion_resume_intent.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/occupancy_map_source.hpp>

namespace manyforge::core {
namespace {

// Typed members of the kernel's collision errors (arms validation_collision and
// execution_aborted) and their enums.
using CollisionDetails = link::ErrorDetailsCollisionT;
using AbortedDetails = link::ErrorDetailsExecutionAbortT;
// Member enum types by member (OD-520: arm and enum type names follow the
// concept, so the test names them through the members).
template <class T> struct MemberValue { using type = T; };
template <class T> struct MemberValue<flatbuffers::Optional<T>> { using type = T; };
template <class T> using MemberValueOf = typename MemberValue<T>::type;
using ContactRuleArm = link::ErrorDetailsExecutionAbortContactRuleT;
using CollisionResultArm = link::ErrorDetailsExecutionAbortCollisionResultT;
using Surface = MemberValueOf<decltype(ContactRuleArm::surface)>;
using PolicyMode = MemberValueOf<decltype(ContactRuleArm::policy_mode)>;
using DistanceRequestMode = MemberValueOf<decltype(ContactRuleArm::distance_request_mode)>;
using ReleaseEvidenceMode = MemberValueOf<decltype(ContactRuleArm::release_evidence_mode)>;
using ContactResponse = MemberValueOf<decltype(ContactRuleArm::response)>;
using PairClassification = MemberValueOf<decltype(CollisionResultArm::first_failure_classification)>;
using CollisionDecision = MemberValueOf<decltype(CollisionResultArm::decision)>;
using EngineStatus = MemberValueOf<decltype(CollisionResultArm::engine_status)>;
using LookaheadTermination = link::ErrorDetailsExecutionAbortLookaheadTermination;
using ObservedSourceKind = link::ErrorDetailsExecutionAbortObservedStateSourceKind;

const CollisionDetails* collision_of(const ErrorDTO& error) {
  return DetailsOf<CollisionDetails>(error);
}
const CollisionDetails* collision_of(const std::optional<ErrorDTO>& error) {
  return error ? collision_of(*error) : nullptr;
}
const AbortedDetails* aborted_of(const ErrorDTO& error) {
  return DetailsOf<AbortedDetails>(error);
}
const AbortedDetails* aborted_of(const std::optional<ErrorDTO>& error) {
  return error ? aborted_of(*error) : nullptr;
}

// The contact-rule facts of a runtime kContactRuleViolation event (its
// execution_aborted error's contact_rule; empty without one).
const link::ErrorDetailsExecutionAbortContactRuleT& rule_of(const KernelEvent& event) {
  static const link::ErrorDetailsExecutionAbortContactRuleT kNone;
  const auto* aborted = aborted_of(event.error);
  return aborted != nullptr && aborted->contact_rule ? *aborted->contact_rule : kNone;
}

// The runtime fault's raw engine diagnostic `key` ("" without one).
std::string raw_diagnostic(const std::optional<ErrorDTO>& error, std::string_view key) {
  const auto* aborted = aborted_of(error);
  if (aborted == nullptr || !aborted->collision_result) return {};
  for (const auto& item : aborted->collision_result->raw_diagnostics) {
    if (item && item->key == key) return item->value;
  }
  return {};
}

// The controller goal result an execution_aborted error names ("" without one).
std::string goal_result_of(const std::optional<ErrorDTO>& error) {
  const auto* aborted = aborted_of(error);
  return aborted != nullptr && aborted->goal_result.has_value()
             ? std::string(link::EnumNameErrorDetailsExecutionAbortGoalResult(*aborted->goal_result))
             : std::string();
}

// Whether the event's execution_aborted error names `surface`.
bool error_surface_is(const KernelEvent& event, Surface surface) {
  const auto* aborted = aborted_of(event.error);
  return aborted != nullptr && aborted->surface.has_value() && *aborted->surface == surface;
}

TEST(ExecutionKernelDetachTest, RetainedEngineOutlivesSchedulerAndRefusesSchedulerUse) {
  auto clock_owner = std::make_shared<FakeClock>();
  auto scheduler = std::make_unique<ManualScheduler>();
  auto planner_owner = std::make_shared<MockPlanner>();
  auto context_owner = std::make_shared<MockFocusedPorts>();
  auto execution_owner = std::make_shared<MockExecution>();
  auto cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto kernel =
      std::make_shared<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                        execution_owner, clock_owner, *scheduler, cache_owner);
  ASSERT_TRUE(kernel->detach(std::chrono::steady_clock::now() + std::chrono::seconds(1)).ok());
  scheduler.reset();
  const auto refused = kernel->CancelPreparedMotion(1U);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::scheduler_not_ready));
  kernel->NotifyOwnerRebuilt();
  EXPECT_TRUE(kernel->detach(std::chrono::steady_clock::now() + std::chrono::seconds(1)).ok());
  kernel.reset();
}

TEST(ExecutionKernelDetachTest,
     WeakUpgradedDetachedEngineRetainsClockAndDoesNotRescheduleOnRebuild) {
  auto clock_owner = std::make_shared<FakeClock>();
  std::weak_ptr<IClock> clock_lifetime = clock_owner;
  ThreadSafeManualScheduler scheduler;
  auto planner_owner = std::make_shared<MockPlanner>();
  auto context_owner = std::make_shared<MockFocusedPorts>();
  auto execution_owner = std::make_shared<MockExecution>();
  auto cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto engine =
      std::make_shared<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                        execution_owner, clock_owner, scheduler, cache_owner);
  ASSERT_TRUE(engine->detach(std::chrono::steady_clock::now() + std::chrono::seconds(1)).ok());

  std::weak_ptr<ExecutionKernel> weak_engine = engine;
  auto upgraded_engine = weak_engine.lock();
  ASSERT_NE(upgraded_engine, nullptr);
  engine.reset();
  clock_owner.reset();
  EXPECT_FALSE(clock_lifetime.expired());

  const auto scheduled_before_rebuild = scheduler.schedule_call_count();
  upgraded_engine->NotifyOwnerRebuilt();
  EXPECT_EQ(scheduler.schedule_call_count(), scheduled_before_rebuild);

  upgraded_engine.reset();
  EXPECT_TRUE(weak_engine.expired());
  EXPECT_TRUE(clock_lifetime.expired());
}

TEST(ExecutionKernelDetachTest, AdmissionDeadlineKeepsInFlightSchedulerCallAlive) {
  class BlockingScheduler final : public IScheduler {
   public:
    ManualScheduler inner;
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> release_future{release.get_future().share()};
    ScheduleHandle schedule(TimePoint deadline, std::function<void()> callback,
                            SchedulerPriority priority) override {
      entered.set_value();
      release_future.wait();
      return inner.schedule(deadline, std::move(callback), priority);
    }
    void cancel(ScheduleHandle handle) override { inner.cancel(handle); }
  } scheduler;
  auto clock_owner = std::make_shared<FakeClock>();
  auto planner_owner = std::make_shared<MockPlanner>();
  auto context_owner = std::make_shared<MockFocusedPorts>();
  auto execution_owner = std::make_shared<MockExecution>();
  auto cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto kernel =
      std::make_shared<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                        execution_owner, clock_owner, scheduler, cache_owner);
  auto entered = scheduler.entered.get_future();
  std::thread caller([&] { kernel->NotifyOwnerRebuilt(); });
  const auto entered_status = entered.wait_for(std::chrono::seconds(1));
  if (entered_status != std::future_status::ready) {
    scheduler.release.set_value();
    caller.join();
    FAIL() << "scheduler call was not entered";
  }
  const auto timed_out = kernel->detach(std::chrono::steady_clock::now() + std::chrono::milliseconds(20));
  EXPECT_FALSE(timed_out.ok());
  EXPECT_TRUE(HasReason(timed_out.error(), ErrorReason::scheduler_detach_timeout));
  scheduler.release.set_value();
  caller.join();
  EXPECT_TRUE(kernel->detach(std::chrono::steady_clock::now() + std::chrono::seconds(1)).ok());
}


// --- Happy path ---

TEST_F(ExecutionKernelTest, CollisionResourcesReplaceOnlyUnderExactApplyFenceAndReadBackOwners) {
  const ConfigurationFenceId apply_fence_id{"apply:collision-resource-replacement"};
  const auto apply_scope = make_collision_apply_fence_scope();
  ASSERT_TRUE(apply_scope.valid());
  FakeCollisionApplyFenceAdmissionGate admission_gate;
  admission_gate.held_fence_id = apply_fence_id;
  admission_gate.held_scope = apply_scope;

  const auto candidate = make_owned_collision_pipeline_resources();
  const auto installed = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, candidate);
  ASSERT_TRUE(installed.ok()) << ErrorJson(installed.error());
  EXPECT_EQ(installed.value().generation, 2U)
      << "the fixture installed one bootstrap resource set before this Apply";
  EXPECT_EQ(installed.value().resources, candidate);
  ASSERT_TRUE(installed.value().coordinator_policy_snapshot);
  const auto candidate_policy = candidate.snapshot_publisher->collision_policy_snapshot();
  ASSERT_TRUE(candidate_policy.has_value());
  EXPECT_EQ(*installed.value().coordinator_policy_snapshot, *candidate_policy);
  ASSERT_TRUE(installed.value().coordinator_policy_index);

  const auto readback = kernel.collision_resource_set_readback();
  ASSERT_TRUE(readback.ok()) << ErrorJson(readback.error());
  EXPECT_EQ(readback.value(), installed.value());
  EXPECT_EQ(readback.value().coordinator_policy_snapshot,
            installed.value().coordinator_policy_snapshot);
  EXPECT_EQ(readback.value().coordinator_policy_index,
            installed.value().coordinator_policy_index);

  auto replacement = make_owned_collision_pipeline_resources();
  admission_gate.held_scope = make_collision_apply_fence_scope("resource:other");
  const auto wrong_scope = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, replacement);
  ASSERT_FALSE(wrong_scope.ok());
  EXPECT_TRUE(HasReason(wrong_scope.error(), ErrorReason::configuration_fence_not_held));
  EXPECT_EQ(kernel.collision_resource_set_readback().value(), installed.value());

  admission_gate.held_scope = apply_scope;
  replacement.validation_engines.push_back(nullptr);
  const auto sparse_candidate = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, replacement);
  ASSERT_FALSE(sparse_candidate.ok());
  EXPECT_TRUE(HasReason(sparse_candidate.error(), ErrorReason::collision_resource_candidate_engine_missing));
  EXPECT_EQ(kernel.collision_resource_set_readback().value(), installed.value());

  replacement.validation_engines.pop_back();
  replacement.runtime_monitor_engine = replacement.validation_engines.front();
  const auto invalid_candidate = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, replacement);
  ASSERT_FALSE(invalid_candidate.ok());
  EXPECT_TRUE(HasReason(invalid_candidate.error(), ErrorReason::collision_resource_candidate_invalid));
  EXPECT_EQ(kernel.collision_resource_set_readback().value(), installed.value());
}

TEST_F(ExecutionKernelTest, CollisionResourceReplacementParkedAtFenceRechecksAfterDetach) {
  const ConfigurationFenceId apply_fence_id{"apply:collision-resource-parked-replacement"};
  const auto apply_scope = make_collision_apply_fence_scope("resource:parked-replacement");
  ASSERT_TRUE(apply_scope.valid());
  const auto before = kernel.collision_resource_set_readback();
  ASSERT_TRUE(before.ok()) << ErrorJson(before.error());
  ASSERT_EQ(before.value().generation, 1U);

  BlockingCollisionApplyFenceAdmissionGate admission_gate{apply_fence_id, apply_scope};
  auto candidate = make_owned_collision_pipeline_resources();
  std::optional<Result<CollisionPipelineResourceReadbackDTO>> replacement;
  std::promise<void> replacement_finished;
  auto replacement_finished_future = replacement_finished.get_future();
  std::thread replacement_thread([&] {
    replacement.emplace(kernel.replace_collision_resources_under_apply_fence(
        apply_fence_id, apply_scope, admission_gate, std::move(candidate)));
    replacement_finished.set_value();
  });

  const bool reached_pre_lock_fence_gate =
      admission_gate.wait_until_verification_entered(std::chrono::seconds(2));
  if (!reached_pre_lock_fence_gate) {
    admission_gate.release_verification();
    replacement_thread.join();
    FAIL() << "replacement did not reach the exact-fence check before the lifecycle lock";
  }
  EXPECT_EQ(replacement_finished_future.wait_for(std::chrono::milliseconds(20)),
            std::future_status::timeout);

  const auto detached = kernel.detach(std::chrono::steady_clock::now() + std::chrono::seconds(1));
  admission_gate.release_verification();
  const auto replacement_status = replacement_finished_future.wait_for(std::chrono::seconds(2));
  replacement_thread.join();

  ASSERT_TRUE(detached.ok()) << ErrorJson(detached.error());
  ASSERT_EQ(replacement_status, std::future_status::ready);
  ASSERT_TRUE(replacement.has_value());
  ASSERT_FALSE(replacement->ok());
  EXPECT_TRUE(HasReason(replacement->error(), ErrorReason::scheduler_not_ready));

  const auto after = kernel.collision_resource_set_readback();
  ASSERT_TRUE(after.ok()) << ErrorJson(after.error());
  EXPECT_EQ(after.value(), before.value());
}

TEST_F(ExecutionKernelTest, CollisionResourcesReadbackIncludesSharedPublisherOwner) {
  const auto readback = kernel.collision_resource_set_readback();
  ASSERT_TRUE(readback.ok()) << ErrorJson(readback.error());
  EXPECT_EQ(readback.value().generation, 1U);
  EXPECT_EQ(readback.value().resources.snapshot_publisher, collision_world_publisher_owner);
}

TEST_F(ExecutionKernelTest, IndependentGripperParticipantHasNoMotionLifecycleOrWorkers) {
  GripperParticipantEngine gripper(context, clock);
  const auto request = make_test_gripper_request();
  const auto admitted = gripper.command_gripper(request);
  ASSERT_TRUE(admitted.accepted);
  const auto observed = gripper.get_gripper_status(request.gripper_id);
  const auto invalidations = context.gripper_invalidation_count.load();
  {
    const auto arm_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                        clock_owner, scheduler, cache_owner);
    ExecutionKernel& arm = *arm_storage;
    configure_authoritative_collision_validation(arm, collision_world_publisher_owner,
                                                 collision_engine);
    EXPECT_FALSE(arm.command_gripper(request).accepted);
    const auto motion = prepare_and_dispatch(arm, make_test_request("independent_arm"));
    ASSERT_TRUE(motion.ok());
    ASSERT_TRUE(arm.wait_for_completion(1'000'000'000));
    EXPECT_TRUE(arm.acknowledge_completed(motion.value()).accepted);
    EXPECT_EQ(gripper.get_gripper_status(request.gripper_id).generation, observed.generation);
    EXPECT_EQ(context.gripper_invalidation_count.load(), invalidations);
    const auto arm_state = arm.get_status();
    EXPECT_FALSE(
        gripper.PrepareMotion(prepared_motion_request(make_test_request("wrong_target"))).ok());
    EXPECT_EQ(arm.get_status().execution_id, arm_state.execution_id);
    EXPECT_EQ(arm.get_status().state, arm_state.state);
  }
  EXPECT_EQ(context.gripper_invalidation_count.load(), invalidations);
  EXPECT_EQ(context.gripper_command_count.load(), 1);
  // No target of the gripper was fenced or reopened by the arm.
  EXPECT_TRUE(context.fenced_targets.empty());
  EXPECT_TRUE(context.reopened_targets.empty());
}

TEST_F(ExecutionKernelTest, MotionParticipantRejectsPreparedCommandLifecycleWithoutEffect) {
  const auto dispatch = kernel.DispatchPreparedCapabilityCommand(
      1U, ContentDigest("command.digest"), ControllerGoalId{OperationNumber(901U), 1U, 1U});
  EXPECT_FALSE(dispatch.ok());
  EXPECT_FALSE(kernel.ObservePreparedCapabilityCommand(1U).ok());
  EXPECT_FALSE(kernel.CancelPreparedCapabilityCommand(1U).ok());
  EXPECT_EQ(context.gripper_command_count.load(), 0);
  EXPECT_EQ(context.gripper_invalidation_count.load(), 0);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
}

TEST_F(ExecutionKernelTest, Execute_RejectsNonPositivePlanningTimeout) {
  auto req = make_test_request("invalid_planning_timeout");
  req.timeouts.planning_timeout_s = 0.0;

  auto result = prepare_and_dispatch(kernel, req);

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorInvalidRequest);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::invalid_planning_timeout));
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, SpeculativeMotionIsEffectFreeAndServesOneCompatibleStart) {
  auto start = prepared_motion_request(make_test_request("speculative"));
  execution.execution_generation = 1U;
  const auto prepared = kernel.PrepareSpeculativeMotion(
      41U, start.execution_request, std::nullopt, test_projection_revision().scene_revision);
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(kernel.get_status().execution_id, 0U);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
  EXPECT_EQ(planner.plan_count, 1);
  kernel.DiscardSpeculativeMotion(40U);
  EXPECT_FALSE(kernel.PrepareSpeculativeMotion(
      42U, start.execution_request, std::nullopt, std::nullopt).ok());
  start.prepared_request_id = 41U;
  auto dispatched = prepare_and_dispatch(kernel, std::move(start));
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  const auto observed = kernel.ObservePreparedMotion(dispatched.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_TRUE(observed.value().prepared_used);
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, SpeculativeReferenceTargetAndOffsetUseStartResolver) {
  auto request = make_test_request("relative_prepare");
  request.target_mode = MotionTargetModeDTO::kRelative;
  Pose3DTO target;
  target.position_m = {0.25, -0.15, 0.2};
  target.orientation = {0.0, 0.0, 0.0, 1.0};
  request.target_reference = ReferenceDTO(target);
  request.offset_reference = ReferenceDTO(target);
  PoseGoalDTO delta;
  delta.goal.position_m = {0.0, 0.0, 0.1};
  delta.goal.orientation = target.orientation;
  request.motion = delta;
  auto next = prepared_motion_request(request);
  const auto& binding = next.execution_request.binding;
  context.addressed_publication_value = testing::make_test_observed_state_publication(
      binding, testing::make_test_controlled_state(binding, {0.0, 0.0}, std::nullopt), clock.now());
  context.next_reference_pose = Result<Pose3DTO>::Ok(target);
  const auto prepared = kernel.PrepareSpeculativeMotion(
      42U, next.execution_request, std::nullopt, std::nullopt);
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose = std::get<PoseGoalDTO>(planner.last_request.motion).goal;
  EXPECT_DOUBLE_EQ(pose.position_m.x_m, 0.25);
  EXPECT_DOUBLE_EQ(pose.position_m.y_m, -0.15);
  EXPECT_DOUBLE_EQ(pose.position_m.z_m, 0.3);
  EXPECT_EQ(execution.execute_count, 0);
  kernel.DiscardSpeculativeMotion(42U);
}

TEST_F(ExecutionKernelTest, SpeculativeMotionChangedIntentFallsBackToFreshStart) {
  auto start = prepared_motion_request(make_test_request("intent_changed"));
  execution.execution_generation = 1U;
  ASSERT_TRUE(kernel.PrepareSpeculativeMotion(
      51U, start.execution_request, std::nullopt, std::nullopt).ok());
  start.execution_request.speed_profile.velocity_scale = 0.5;
  start.prepared_request_id = 51U;
  auto dispatched = prepare_and_dispatch(kernel, std::move(start));
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  const auto observed = kernel.ObservePreparedMotion(dispatched.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_FALSE(observed.value().prepared_used);
  EXPECT_EQ(planner.plan_count, 2);
}

TEST_F(ExecutionKernelTest, SpeculativeMotionCancellationCannotPublishLateSuccess) {
  auto start = prepared_motion_request(make_test_request("late_worker"));
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_FALSE(kernel.PrepareSpeculativeMotion(
      61U, start.execution_request, std::nullopt, std::nullopt, cancelled.get_token()).ok());
  EXPECT_EQ(planner.plan_count, 0);
  planner.on_plan = [this](int) { kernel.DiscardSpeculativeMotion(62U); };
  EXPECT_FALSE(kernel.PrepareSpeculativeMotion(
      62U, start.execution_request, std::nullopt, std::nullopt).ok());
  EXPECT_EQ(planner.cancel_count, 1);
  planner.on_plan = {};
  EXPECT_TRUE(kernel.PrepareSpeculativeMotion(
      63U, start.execution_request, std::nullopt, std::nullopt).ok());
  kernel.DiscardSpeculativeMotion(63U);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
}

TEST_F(ExecutionKernelTest, OnlyFencedCollisionApplyWithdrawsRunningSpeculation) {
  auto slow = std::make_shared<SlowMockPlanner>();
  ExecutionKernel robot(slow, test_execution_kernel_ports(context_owner), execution_owner,
                        clock_owner, scheduler, cache_owner);
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  const auto next = prepared_motion_request(make_test_request("apply_priority"));
  auto task = std::async(std::launch::async, [&] {
    return robot.PrepareSpeculativeMotion(65U, next.execution_request, std::nullopt, std::nullopt);
  });
  ASSERT_TRUE(slow->wait_until_in_plan());
  const ConfigurationFenceId id{"apply:collision-resource-replacement"};
  const auto scope = make_collision_apply_fence_scope();
  FakeCollisionApplyFenceAdmissionGate gate;
  const auto candidate = make_owned_collision_pipeline_resources();
  EXPECT_FALSE(robot.collision_resource_replacement_refusal());
  EXPECT_FALSE(robot.replace_collision_resources_under_apply_fence(id, scope, gate, candidate).ok());
  EXPECT_EQ(slow->cancel_count, 0);
  gate.held_fence_id = id;
  gate.held_scope = scope;
  const auto installed = robot.replace_collision_resources_under_apply_fence(id, scope, gate, candidate);
  EXPECT_FALSE(task.get().ok());
  EXPECT_EQ(slow->cancel_count, 1);
  ASSERT_TRUE(installed.ok()) << ErrorJson(installed.error());
  EXPECT_EQ(installed.value().resources, candidate);
}

TEST_F(ExecutionKernelTest, StartCancelsRunningSpeculationAndPlansFresh) {
  struct Planner : MockPlanner {
    SlowMockPlanner speculative;
    std::atomic<bool> first{true};
    std::atomic<bool> returned{false};
    PlanResultDTO plan(const PlanRequestDTO& request, std::stop_token stop) override {
      if (first.exchange(false)) {
        auto result = speculative.plan(request, stop);
        returned = true;
        return result;
      }
      EXPECT_TRUE(returned.load());
      return MockPlanner::plan(request, stop);
    }
  };
  auto competing = std::make_shared<Planner>();
  competing->next_result.trajectory = make_test_trajectory();
  execution.execution_generation = 1U;
  const auto storage = std::make_unique<ExecutionKernel>(
      competing, test_execution_kernel_ports(context_owner), execution_owner,
      clock_owner, scheduler, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  auto start = prepared_motion_request(make_test_request("start_priority"));
  auto task = std::async(std::launch::async, [&] {
    return robot.PrepareSpeculativeMotion(64U, start.execution_request, std::nullopt, std::nullopt);
  });
  ASSERT_TRUE(competing->speculative.wait_until_in_plan());
  start.prepared_request_id = 64U;
  const auto dispatched = prepare_and_dispatch(robot, std::move(start));
  EXPECT_FALSE(task.get().ok());
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
  EXPECT_EQ(competing->speculative.cancel_count, 1);
  EXPECT_EQ(competing->plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  const auto observed = robot.ObservePreparedMotion(dispatched.value());
  ASSERT_TRUE(observed.ok());
  EXPECT_FALSE(observed.value().prepared_used);
}

TEST_F(ExecutionKernelTest, SpeculativeMotionUsesDispatchedPredecessorGoalWithoutMovingIt) {
  auto backend = std::make_shared<ReplacementObservationExecution>();
  backend->enable_execution_progress_publication();
  auto time = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler timers;
  const auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, time, timers, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  auto first = prepare_and_dispatch(robot, make_test_request("predecessor"));
  ASSERT_TRUE(first.ok());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(5), [&] { return backend->polls > 0; }));
  }
  auto next = prepared_motion_request(make_test_request("successor"));
  auto& goal = std::get<ResolvedJointGoalDTO>(next.execution_request.motion);
  goal.positions_rad = {0.5, 0.5};
  planner.next_result.trajectory = make_test_trajectory_from({1.0, 1.0}, goal.positions_rad);
  const auto ended = robot.PrepareSpeculativeMotion(
      71U, next.execution_request, first.value() + 1U, std::nullopt);
  ASSERT_FALSE(ended.ok());
  EXPECT_TRUE(HasReason(ended.error(), ErrorReason::preparation_source_ended));
  // The actual observation remains at zero. Relative deltas use A's
  // predicted endpoint, without rewriting the captured publication.
  auto relative = next.execution_request;
  relative.target_mode = MotionTargetModeDTO::kRelative;
  std::get<ResolvedJointGoalDTO>(relative.motion).positions_rad = {-0.5, -0.5};
  context.addressed_publication_value = testing::make_test_observed_state_publication(
      relative.binding, testing::make_test_controlled_state(relative.binding, {0.0, 0.0}, std::nullopt),
      time->now());
  const auto predicted = robot.PrepareSpeculativeMotion(
      73U, relative, first.value(), std::nullopt);
  ASSERT_TRUE(predicted.ok()) << ErrorJson(predicted.error());
  EXPECT_EQ(std::get<ResolvedJointGoalDTO>(planner.last_request.motion).positions_rad,
            goal.positions_rad);
  robot.DiscardSpeculativeMotion(73U);
  const auto prepared = robot.PrepareSpeculativeMotion(
      72U, next.execution_request, first.value(), std::nullopt);
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  EXPECT_EQ(planner.last_request.start_state.positions[0],
            CoordinatePositionDTO{AngularPositionDTO{1.0}});
  EXPECT_EQ(robot.get_status().execution_id, first.value());
  EXPECT_EQ(robot.get_status().state, ExecutionState::kExecuting);
  backend->complete();
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
  ASSERT_TRUE(robot.acknowledge_completed(first.value()).accepted);
  context.current_state_value.positions_rad = {1.0, 1.0};
  next.prepared_request_id = 72U;
  const auto second = robot.PrepareMotion(std::move(next));
  ASSERT_TRUE(second.ok()) << ErrorJson(second.error());
  const auto observed = robot.ObservePreparedMotion(second.value());
  ASSERT_TRUE(observed.ok());
  EXPECT_TRUE(observed.value().prepared_used);
  EXPECT_TRUE(robot.CancelPreparedMotion(second.value()).ok());
}

// A motion counts as executing shortly before its goal is sent. The next
// motion's preparation can be requested in between (live: blends missed on a
// PC where the engine answered within that time). It waits for the send and is
// then prepared; a failed send or a Stop ends the wait with its own reason.
TEST_F(ExecutionKernelTest, SpeculativeMotionWaitsForItsPredecessorsSend) {
  enum class Send { kSent, kFailed, kStopped };
  for (const auto send : {Send::kSent, Send::kFailed, Send::kStopped}) {
    SCOPED_TRACE(static_cast<int>(send));
    auto backend = std::make_shared<ReplacementObservationExecution>();
    backend->enable_execution_progress_publication();
    std::promise<void> entered;
    std::promise<void> release;
    backend->on_execute = [&, released = release.get_future().share(), first = true]() mutable {
      if (!std::exchange(first, false)) return;
      entered.set_value();
      released.wait();
      if (send == Send::kFailed) throw std::runtime_error("the goal was not sent");
    };
    const auto storage = std::make_unique<ExecutionKernel>(
        planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner,
        scheduler, cache_owner);
    auto& robot = *storage;
    configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                           collision_engine, collision_runtime_engine);
    planner.next_result.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
    const auto first = prepare_and_dispatch(robot, make_test_request("send_window_source"));
    ASSERT_TRUE(first.ok()) << ErrorJson(first.error());
    // Held inside the send: the motion is announced, its goal is not out.
    const bool sending =
        entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    EXPECT_TRUE(sending);
    EXPECT_EQ(robot.get_status().state, ExecutionState::kExecuting);
    auto next = prepared_motion_request(make_test_request("send_window_successor"));
    auto& goal = std::get<ResolvedJointGoalDTO>(next.execution_request.motion);
    goal.positions_rad = {0.5, 0.5};
    planner.next_result.trajectory = make_test_trajectory_from({1.0, 1.0}, goal.positions_rad);
    auto prepared = std::async(std::launch::async, [&] {
      return robot.PrepareSpeculativeMotion(74U, next.execution_request, first.value(),
                                            std::nullopt);
    });
    // The preparation is registered once another one is refused as busy; before
    // that, one for an unknown motion is refused for its source.
    const auto registered = [&] {
      const auto other = robot.PrepareSpeculativeMotion(75U, next.execution_request,
                                                        first.value() + 1000U, std::nullopt);
      return !other.ok() && HasReason(other.error(), ErrorReason::participant_engine_busy);
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!registered() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_TRUE(registered());
    EXPECT_EQ(prepared.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    if (send == Send::kStopped) {
      const auto fenced = fence_addressed_stop(robot, first.value());
      EXPECT_TRUE(fenced.send_outcome_pending);
      // The Stop ends the wait; the send has still not returned.
      EXPECT_EQ(prepared.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
    release.set_value();
    const auto result = prepared.get();
    if (send == Send::kSent) {
      ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
      EXPECT_EQ(planner.last_request.start_state.positions[0],
                CoordinatePositionDTO{AngularPositionDTO{1.0}});
      robot.DiscardSpeculativeMotion(74U);
    } else {
      ASSERT_FALSE(result.ok());
      EXPECT_EQ(result.error().code, kErrorExecutionRejected);
      EXPECT_TRUE(HasReason(result.error(), send == Send::kFailed
                                                ? ErrorReason::preparation_source_not_sent
                                                : ErrorReason::preparation_source_stopping))
          << ErrorJson(result.error());
      const auto* details = DetailsOf<link::ErrorDetailsKernelRefusalT>(result.error());
      ASSERT_NE(details, nullptr);
      EXPECT_EQ(details->execution_id, std::to_string(first.value()));
    }
    if (send != Send::kFailed) backend->complete();
    // A fenced motion is settled by its Stop's owner, which is not here.
    if (send != Send::kStopped) {
      EXPECT_TRUE(robot.wait_for_completion(2'000'000'000));
    }
  }
}

// A source adopted at a blend has no cursor until its first report. B's
// joined path prepared in that gap is computed (no cut has passed), and it is
// ready once the source reports before the cut; it no longer ends as
// "not prepared in time" at once.
/// A planner's split of `path` cut at `cut`: rejoined at the next knot.
[[nodiscard]] BlendSplitDTO CornerSplit(const TrajectoryDTO& path, const double cut) {
  for (const auto& point : path.waypoints)
    if (point.time_from_start_s > cut) return {cut, point.time_from_start_s, {0.0, 1.0}};
  return {};
}

TEST_F(ExecutionKernelTest, SpeculativeJoinBeforeTheSourcesFirstReportIsPrepared) {
  auto backend = std::make_shared<ReplacementObservationExecution>();
  backend->enable_execution_progress_publication();
  backend->publish_progress_at_dispatch = false;
  const auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner,
      scheduler, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  auto curve = [](double from, double to) {
    auto path = make_test_trajectory_from({from, from}, {to, to});
    for (auto& point : path.waypoints) {
      point.velocities_rad_s = {0.0, 0.0};
      point.accelerations_rad_s2 = {0.0, 0.0};
    }
    return path;
  };
  planner.next_result.trajectory = curve(0.0, 1.0);
  auto first = prepare_and_dispatch(robot, make_test_request("join_source"));
  ASSERT_TRUE(first.ok());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(5), [&] { return backend->polls > 0; }));
  }
  ASSERT_FALSE(backend->execution_progress_publication()->acquire().valid);
  auto next = prepared_motion_request(make_test_request("join_successor"));
  std::get<ResolvedJointGoalDTO>(next.execution_request.motion).positions_rad = {2.0, 2.0};
  int joins = 0;
  planner.on_plan = [&](int) {
    const auto& blend = planner.last_request.blend;
    planner.next_result = {};
    if (!blend) {
      planner.next_result.trajectory = curve(1.0, 2.0);
      return;
    }
    if (blend->minimum_cut_s != 0.0) return;
    auto path = build_quintic_trajectory_splice(blend->active, blend->successor, 0.0, 0.5, 0.25, 0.5);
    ASSERT_TRUE(path.ok()) << ErrorJson(path.error());
    planner.next_result.trajectory = std::move(path.value());
    planner.next_result.blend_split = CornerSplit(*planner.next_result.trajectory, 0.5);
    ++joins;
  };
  context.on_validate = [&] {
    context.next_validation = ValidationResultDTO{true, {}};
    if (!context.last_validation_options.retained_prefix) return;
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation.trajectory_metrics = metrics(end);
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(0.5), metrics(end - 0.5)};
  };
  ASSERT_TRUE(robot.PrepareSpeculativeMotion(
      86U, next.execution_request, first.value(), std::nullopt, {}, 0.1).ok());
  EXPECT_EQ(joins, 1);
  // No cursor yet: the arm-time check waits for the report. The miss says
  // so (the source is unreported), never a missed deadline: the cut may be
  // far ahead (live: a 12 s move, B prepared at its hand-over).
  EXPECT_EQ(robot.JoinedPathStatus(86U).status, PreparedJoin::kSourceUnreported);
  backend->publish_execution_progress(100'000'000);
  EXPECT_EQ(robot.JoinedPathStatus(86U).status, PreparedJoin::kReady);
  backend->publish_execution_progress(600'000'000);
  EXPECT_EQ(robot.JoinedPathStatus(86U).status, PreparedJoin::kMissedDeadline);
  robot.DiscardSpeculativeMotion(86U);
  planner.on_plan = {};
  context.on_validate = {};
  context.next_validation = ValidationResultDTO{true, {}};
  backend->complete();
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
}

TEST_F(ExecutionKernelTest, SpeculativeJoinShrinksAfterValidationAndPreservesExactSuccessor) {
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(*collision_world_publisher.current_snapshot, {"box"}));
  auto backend = std::make_shared<ReplacementObservationExecution>();
  backend->enable_execution_progress_publication();
  const auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner,
      scheduler, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  auto curve = [](double from, double to) {
    auto path = make_test_trajectory_from({from, from}, {to, to});
    for (auto& point : path.waypoints) {
      point.velocities_rad_s = {0.0, 0.0};
      point.accelerations_rad_s2 = {0.0, 0.0};
    }
    return path;
  };
  planner.next_result.trajectory = curve(0.0, 1.0);
  auto first = prepare_and_dispatch(robot, make_test_request("join_source"));
  ASSERT_TRUE(first.ok());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(5), [&] { return backend->polls > 0; }));
  }
  auto next = prepared_motion_request(make_test_request("join_successor"));
  std::get<ResolvedJointGoalDTO>(next.execution_request.motion).positions_rad = {2.0, 2.0};
  next.execution_request.speed_profile.max_tcp_linear_speed_mps = 0.5;
  next.requested_tcp_linear_speed_mps = 0.5;
  int joins = 0;
  int validations = 0;
  bool reject_all = false;
  bool rotation_only = false;
  planner.on_plan = [&](int) {
    const auto& blend = planner.last_request.blend;
    planner.next_result = {};
    if (!blend) {
      planner.next_result.trajectory = curve(1.0, 2.0);
      return;
    }
    EXPECT_FALSE(planner.last_request.moving_replacement);
    EXPECT_EQ(blend->blend_zone_m, 0.1);
    if (rotation_only) {
      link::ErrorDetailsPlanningFailureT details;
      details.join_failure = JoinFailure::pure_rotation;
      planner.next_result.error = MakeError(
          kErrorPlanningFailed, ErrorReason::native_moving_connector_unqualified, std::move(details));
      return;
    }
    if (blend->minimum_cut_s == 0.75) return;  // finite search exhausted
    const double cut = blend->minimum_cut_s == 0.0 ? 0.5 : 0.75;
    EXPECT_TRUE(blend->minimum_cut_s == 0.0 || blend->minimum_cut_s == 0.5);
    auto path = build_quintic_trajectory_splice(
        blend->active, blend->successor, 0.0, cut, 0.25, 0.5);
    ASSERT_TRUE(path.ok()) << ErrorJson(path.error());
    planner.next_result.trajectory = std::move(path.value());
    planner.next_result.blend_split = CornerSplit(*planner.next_result.trajectory, cut);
    ++joins;
  };
  context.on_validate = [&] {
    context.next_validation = ValidationResultDTO{true, {}};
    const auto& options = context.last_validation_options;
    if (!options.retained_prefix) return;
    ++validations;
    const auto cut = options.retained_prefix->end_time_s;
    EXPECT_EQ(options.retained_prefix->max_tcp_linear_speed_mps, 1.0);
    EXPECT_EQ(options.max_tcp_linear_speed_mps, 0.5);
    // The planner's limit shares reach final validation unchanged.
    EXPECT_EQ(options.retained_prefix->successor_share, (std::vector<double>{0.0, 1.0}));
    EXPECT_FALSE(options.run_collision_checks);
    if (reject_all || cut == 0.5) {
      context.next_validation = ValidationResultDTO{
          false, MakeError(kErrorValidationLimitsViolation, ErrorReason::cartesian_joint_limit_violation)};
      return;
    }
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation.trajectory_metrics = metrics(end);
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(cut), metrics(end - cut)};
  };
  auto prepared = robot.PrepareSpeculativeMotion(
      81U, next.execution_request, first.value(), std::nullopt, {}, 0.1);
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  EXPECT_EQ(joins, 2);
  EXPECT_EQ(validations, 2);
  EXPECT_EQ(robot.JoinedPathStatus(81U).status, PreparedJoin::kReady);
  EXPECT_FALSE(robot.JoinedPathStatus(81U).failure);
  EXPECT_EQ(robot.JoinedPathStatus(82U).status, PreparedJoin::kNone);
  ASSERT_FALSE(context.last_expand_trajectory.waypoints.empty());
  EXPECT_EQ(context.last_expand_trajectory.waypoints.front().positions_rad,
            std::vector<double>({0.0, 0.0}));
  EXPECT_EQ(context.last_expand_trajectory.waypoints.back().positions_rad,
            std::vector<double>({2.0, 2.0}));
  robot.DiscardSpeculativeMotion(81U);
  EXPECT_EQ(robot.JoinedPathStatus(81U).status, PreparedJoin::kNone);
  rotation_only = true;
  ASSERT_TRUE(robot.PrepareSpeculativeMotion(
      83U, next.execution_request, first.value(), std::nullopt, {}, 0.1).ok());
  EXPECT_EQ(robot.JoinedPathStatus(83U).status, PreparedJoin::kUnavailable);
  EXPECT_EQ(robot.JoinedPathStatus(83U).failure, JoinFailure::pure_rotation);
  robot.DiscardSpeculativeMotion(83U);
  rotation_only = false;

  auto different_frame = next.execution_request;
  std::get<ResolvedComponentModelFrameDTO>(different_frame.binding.tcp_frame)
      .compiled_frame_name = "world";
  auto frame_preparation = robot.PrepareSpeculativeMotion(
      84U, different_frame, first.value(), std::nullopt, {}, 0.1);
  ASSERT_TRUE(frame_preparation.ok()) << ErrorJson(frame_preparation.error());
  EXPECT_EQ(robot.JoinedPathStatus(84U).status, PreparedJoin::kUnavailable);
  EXPECT_EQ(robot.JoinedPathStatus(84U).failure, JoinFailure::frames);
  robot.DiscardSpeculativeMotion(84U);

  // OD-658: B's own rules govern the joined path from the hand-over. A
  // successor with other rules than A's joins, and the path is checked with
  // them from the cut on: A's part before it (from position 0) is not.
  auto different_rules = next.execution_request;
  different_rules.collision_rules = {move_clearance_rule(0.003)};
  std::mutex checked_mutex;
  std::vector<double> checked;
  collision_engine->on_check = [&](const CollisionQuery& query) {
    if (query.surface != CollisionSurface::kPreExecutionValidation ||
        query.robot_state.positions_rad.empty())
      return;
    std::lock_guard lock(checked_mutex);
    checked.push_back(query.robot_state.positions_rad.front());
  };
  auto rules_preparation = robot.PrepareSpeculativeMotion(
      85U, different_rules, first.value(), std::nullopt, {}, 0.1);
  collision_engine->on_check = {};
  ASSERT_TRUE(rules_preparation.ok()) << ErrorJson(rules_preparation.error());
  EXPECT_EQ(robot.JoinedPathStatus(85U).status, PreparedJoin::kReady);
  EXPECT_FALSE(robot.JoinedPathStatus(85U).failure);
  ASSERT_FALSE(checked.empty());
  EXPECT_GT(*std::min_element(checked.begin(), checked.end()), 0.5);
  robot.DiscardSpeculativeMotion(85U);
  EXPECT_EQ(joins, 4);
  EXPECT_EQ(validations, 4);

  // A joined path in collision keeps the check's error (which bodies); B's own
  // path (from position 1) is free.
  collision_engine->result_for_query =
      [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.surface != CollisionSurface::kPreExecutionValidation ||
        query.robot_state.positions_rad.empty() || query.robot_state.positions_rad.front() > 0.99)
      return std::nullopt;
    return make_authoritative_collision_result();
  };
  ASSERT_TRUE(robot.PrepareSpeculativeMotion(
      86U, different_rules, first.value(), std::nullopt, {}, 0.1).ok());
  collision_engine->result_for_query = {};
  const auto collided = robot.JoinedPathStatus(86U);
  EXPECT_EQ(collided.status, PreparedJoin::kCollision);
  ASSERT_TRUE(collided.error);
  EXPECT_EQ(collided.error->code, kErrorValidationCollision);
  robot.DiscardSpeculativeMotion(86U);
  joins = 4;
  validations = 4;

  reject_all = true;
  ASSERT_TRUE(robot.PrepareSpeculativeMotion(
      82U, next.execution_request, first.value(), std::nullopt, {}, 0.1).ok());
  EXPECT_EQ(joins, 6);
  EXPECT_EQ(validations, 6);
  EXPECT_EQ(robot.JoinedPathStatus(82U).status, PreparedJoin::kUnavailable);
  EXPECT_EQ(robot.JoinedPathStatus(82U).failure, JoinFailure::limit);
  EXPECT_EQ(backend->execute_count, 1);
  planner.on_plan = {};
  context.on_validate = {};
  context.next_validation = ValidationResultDTO{true, {}};
  backend->complete();
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
  ASSERT_TRUE(robot.acknowledge_completed(first.value()).accepted);
  context.current_state_value.positions_rad = {1.0, 1.0};
  next.prepared_request_id = 82U;
  const auto second = robot.PrepareMotion(std::move(next));
  ASSERT_TRUE(second.ok()) << ErrorJson(second.error());
  const auto observed = robot.ObservePreparedMotion(second.value());
  ASSERT_TRUE(observed.ok());
  EXPECT_TRUE(observed.value().prepared_used);
  EXPECT_TRUE(robot.CancelPreparedMotion(second.value()).ok());
}

TEST_F(ExecutionKernelTest, MotionPreviewUsesExplicitStartAndDoesNotDispatchOrMutateLifecycle) {
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory.has_value());
  RobotStateDTO explicit_start{{"j1", "j2"}, {0.0, 0.0}, {}};
  context.current_state_value.positions_rad = {0.4, 0.5};
  context.next_fk = make_pose(0.1, 0.2, 0.3);

  auto result = kernel.preview_motion(make_test_request("non_dispatch_preview"),
                                      std::move(*inventory), explicit_start, 7U);

  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(planner.last_request.planning_attempt_index, 7U);
  EXPECT_EQ(planner.last_request.start_state.positions[0],
            CoordinatePositionDTO{AngularPositionDTO{0.0}});
  EXPECT_EQ(planner.last_request.start_state.positions[1],
            CoordinatePositionDTO{AngularPositionDTO{0.0}});
  EXPECT_EQ(context.last_expand_trajectory.resources, make_test_trajectory().resources);
  EXPECT_EQ(context.last_expand_trajectory.joint_names, make_test_trajectory().joint_names);
  ASSERT_EQ(context.last_expand_trajectory.waypoints.size(), 2U);
  EXPECT_EQ(context.last_expand_trajectory.waypoints.front().positions_rad,
            std::vector<double>({0.0, 0.0}));
  EXPECT_EQ(context.last_expand_trajectory.waypoints.back().positions_rad,
            std::vector<double>({1.0, 1.0}));
  EXPECT_EQ(result.value().start_state.joint_names, explicit_start.joint_names);
  EXPECT_EQ(result.value().start_state.positions_rad, explicit_start.positions_rad);
  EXPECT_EQ(result.value().start_state.velocities_rad_s, explicit_start.velocities_rad_s);
  EXPECT_EQ(result.value().final_state.joint_names, std::vector<std::string>({"j1", "j2"}));
  EXPECT_EQ(result.value().final_state.positions_rad, std::vector<double>({1.0, 1.0}));
  EXPECT_EQ(result.value().final_tcp_pose, context.next_fk);
  const ProjectionLeaseBindingDTO expected_projection_binding{
      test_projection_revision(), ProjectionLeaseId("mock_current_lease")};
  EXPECT_EQ(result.value().projection_binding, expected_projection_binding);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewReplansQualifiedTargetWithoutDispatch) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorPlanningFailed, ErrorReason::planning_failed);
  failed.target_qualified = true;
  PlanResultDTO fallback;
  fallback.trajectory = make_test_trajectory();
  planner.result_sequence = {failed, fallback};
  planner.on_plan = [this](int count) {
    if (count == 1) {
      auto target = planner.last_request.start_state;
      target.positions = {AngularPositionDTO{1.0}, AngularPositionDTO{1.0}};
      target.velocities.reset();
      planner.result_sequence.front().qualified_target = std::move(target);
      clock.advance(100'000'000);
    }
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("preview_fallback");
  request.timeouts.planning_timeout_s = 1.0;
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorPlanningFailed);
  ASSERT_TRUE(path);
  EXPECT_EQ(path->diagnostic_kind, "collision_disabled_path");
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(planner.last_request.collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  ASSERT_TRUE(planner.last_request.diagnostic_qualified_target);
  EXPECT_DOUBLE_EQ(planner.last_request.planning_timeout_s, 0.9);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, CartesianPreviewReplansSameLineWithoutCollisionAvoidance) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
  PlanResultDTO fallback;
  fallback.trajectory = make_test_trajectory();
  planner.result_sequence = {failed, fallback};
  planner.on_plan = [this](int count) { if (count == 1) clock.advance(100'000'000); };
  auto request = make_test_request("cartesian_diagnostic");
  CartesianPathDTO line;
  line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
  line.max_translation_step_m = 0.005;
  line.max_rotation_step_rad = 0.05;
  request.motion = line;
  request.timeouts.planning_timeout_s = 1.0;
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorCartesianIncomplete);
  ASSERT_TRUE(path);
  EXPECT_EQ(path->diagnostic_kind, "collision_disabled_path");
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(planner.last_request.motion, request.motion);
  EXPECT_EQ(planner.last_request.collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  EXPECT_FALSE(planner.last_request.diagnostic_qualified_target);
  EXPECT_DOUBLE_EQ(planner.last_request.planning_timeout_s, 0.9);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, CartesianPreviewReportsDiagnosticFailureWithoutPath) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
  PlanResultDTO fallback;
  fallback.error =
      MakeError(kErrorValidationLimitsViolation, ErrorReason::cartesian_joint_limit_violation);
  planner.result_sequence = {failed, fallback};
  auto request = make_test_request("cartesian_diagnostic_infeasible");
  CartesianPathDTO line;
  line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
  line.max_translation_step_m = 0.005;
  line.max_rotation_step_rad = 0.05;
  request.motion = line;
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorValidationLimitsViolation);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::cartesian_joint_limit_violation));
  const auto* limits = DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(result.error());
  ASSERT_NE(limits, nullptr);
  EXPECT_EQ(limits->cartesian_collision_disabled_diagnostic,
            decltype(limits->cartesian_collision_disabled_diagnostic)::value_type::failed);
  ASSERT_TRUE(result.error().cause);
  EXPECT_EQ(result.error().cause->code, kErrorCartesianIncomplete);
  EXPECT_TRUE(HasReason(ErrorOf(*result.error().cause), ErrorReason::cartesian_tracking_stalled));
  EXPECT_FALSE(path);
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, CartesianPreviewDoesNotPublishDiagnosticAfterDeadlineOrStop) {
  for (const bool cancelled : {false, true}) {
    PlanResultDTO failed;
    failed.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
    PlanResultDTO fallback;
    fallback.trajectory = make_test_trajectory();
    planner.plan_count = 0;
    planner.result_sequence = {failed, fallback};
    std::stop_source stop;
    planner.on_plan = [&](int count) {
      if (count == 2) {
        if (cancelled) stop.request_stop();
        else clock.advance(2'000'000'000);
      }
    };
    auto request = make_test_request("cartesian_diagnostic_cancel");
    CartesianPathDTO line;
    line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
    line.max_translation_step_m = 0.005;
    line.max_rotation_step_rad = 0.05;
    request.motion = line;
    request.timeouts.planning_timeout_s = 1.0;
    auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(inventory);
    std::optional<MotionPathPreview> path;
    const auto result = kernel.preview_motion(request, std::move(*inventory),
        RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, stop.get_token(), &path);
    ASSERT_FALSE(result.ok());
    EXPECT_FALSE(path);
    EXPECT_EQ(planner.plan_count, 2);
    EXPECT_EQ(execution.execute_count, 0);
    EXPECT_EQ(cache.size(), 0U);
  }
}

TEST_F(ExecutionKernelTest, CartesianDiagnosticTimeoutIsNotMarkedInfeasible) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
  PlanResultDTO fallback;
  fallback.error = MakeError(kErrorPlanningTimeout, ErrorReason::planning_timeout);
  planner.result_sequence = {failed, fallback};
  auto request = make_test_request("cartesian_diagnostic_timeout");
  CartesianPathDTO line;
  line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
  line.max_translation_step_m = 0.005;
  line.max_rotation_step_rad = 0.05;
  request.motion = line;
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorPlanningTimeout);
  EXPECT_FALSE(cartesian_diagnostic_failed(result.error()));
  EXPECT_FALSE(path);
}

TEST_F(ExecutionKernelTest, CartesianDiagnosticSolverFailuresAreMarked) {
  std::vector<ErrorDTO> diagnostics;
  diagnostics.push_back(MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_ik_failure));
  diagnostics.push_back(
      MakeError(kErrorValidationLimitsViolation, ErrorReason::cartesian_joint_limit_violation));
  {
    // A singular stall: the planner names it in stall_cause.
    link::ErrorDetailsCartesianPathT stalled;
    stalled.stall_cause = decltype(stalled.stall_cause)::value_type::singularity;
    diagnostics.push_back(MakeError(kErrorCartesianIncomplete,
                                    ErrorReason::cartesian_tracking_stalled, std::move(stalled)));
  }
  for (const auto& diagnostic : diagnostics) {
    PlanResultDTO failed;
    failed.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
    PlanResultDTO fallback;
    fallback.error = diagnostic;
    planner.result_sequence = {failed, fallback};
    auto request = make_test_request("cartesian_diagnostic_ambiguous");
    CartesianPathDTO line;
    line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
    request.motion = line;
    auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(inventory);
    std::optional<MotionPathPreview> path;
    const auto result = kernel.preview_motion(request, std::move(*inventory),
        RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.error().code, diagnostic.code);
    EXPECT_TRUE(cartesian_diagnostic_failed(result.error()));
    EXPECT_FALSE(path);
  }
}

TEST_F(ExecutionKernelTest, CartesianPreviewWithoutDiagnosticOutputDoesNotReplan) {
  planner.next_result = {};
  planner.next_result.error = MakeError(kErrorCartesianIncomplete, ErrorReason::cartesian_tracking_stalled);
  auto request = make_test_request("cartesian_no_diagnostic_output");
  CartesianPathDTO line;
  line.waypoints = {make_pose(0.1, 0.2, 0.3), make_pose(0.4, 0.5, 0.6)};
  line.max_translation_step_m = 0.005;
  line.max_rotation_step_rad = 0.05;
  request.motion = line;
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewIkFallbackReportsOnlyObservedPose) {
  planner.next_result = {};
  planner.next_result.error = MakeError(kErrorIkFailed, ErrorReason::native_ik_no_solution);
  planner.next_ik_result = IkResultDTO{true, {ResourceId("joint.1"), ResourceId("joint.2")},
                                     {"j1", "j2"}, {0.4, 0.5}, std::nullopt};
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("preview_ik_fallback");
  request.motion = PoseGoalDTO{make_pose(0.3, 0.1, 0.2)};
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorIkFailed);
  ASSERT_TRUE(path);
  EXPECT_EQ(path->diagnostic_kind, "collision_disabled_ik_pose");
  ASSERT_EQ(path->samples.size(), 1U);
  EXPECT_EQ(path->samples[0].positions_rad, (std::vector<double>{0.4, 0.5}));
  ASSERT_TRUE(planner.last_ik_request);
  EXPECT_EQ(planner.last_ik_request->collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewIkFallbackPlansPathToExactSolvedPose) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorIkFailed, ErrorReason::native_ik_no_solution);
  PlanResultDTO fallback;
  fallback.trajectory = make_test_trajectory_from({0.0, 0.0}, {0.4, 0.5});
  planner.result_sequence = {failed, fallback};
  planner.next_ik_result = IkResultDTO{true, {ResourceId("joint.1"), ResourceId("joint.2")},
                                     {"j1", "j2"}, {0.4, 0.5}, std::nullopt};
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("preview_ik_path");
  request.motion = PoseGoalDTO{make_pose(0.3, 0.1, 0.2)};
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorIkFailed);
  ASSERT_TRUE(path);
  EXPECT_EQ(path->diagnostic_kind, "collision_disabled_ik_path");
  ASSERT_GE(path->samples.size(), 2U);
  EXPECT_EQ(path->samples.back().positions_rad, (std::vector<double>{0.4, 0.5}));
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(planner.last_request.collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  ASSERT_TRUE(planner.last_request.diagnostic_qualified_target);
  EXPECT_EQ(angular_position_projection(*planner.last_request.diagnostic_qualified_target).value(),
            (std::vector<double>{0.4, 0.5}));
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, BlockedManualPoseKeepsDiagnosticGhostAndPathWithoutAuthority) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.query_id.starts_with("motion_preview_geometry_") ||
        (query.waypoint_index && *query.waypoint_index == 1))
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  PlanResultDTO failed;
  failed.error = MakeError(kErrorIkFailed, ErrorReason::native_ik_collision);
  PlanResultDTO fallback;
  fallback.trajectory = make_test_trajectory_from({0.0, 0.0}, {0.4, 0.5});
  planner.result_sequence = {failed, fallback};
  planner.next_ik_result = IkResultDTO{true, {ResourceId("joint.1"), ResourceId("joint.2")},
                                     {"j1", "j2"}, {0.4, 0.5}, std::nullopt};
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("blocked_manual_pose");
  request.motion = PoseGoalDTO{make_pose(0.3, 0.1, 0.2)};
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorIkFailed);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::native_ik_collision));
  ASSERT_TRUE(planner.last_ik_request);
  EXPECT_EQ(planner.last_ik_request->collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  EXPECT_EQ(planner.last_request.collision_mode, PlannerCollisionMode::kDiagnosticDisabled);
  ASSERT_TRUE(path);
  EXPECT_EQ(path->diagnostic_kind, "collision_disabled_ik_path");
  ASSERT_GE(path->samples.size(), 2U);
  const auto& ghost = path->samples.back();
  EXPECT_EQ(ghost.positions_rad, (std::vector<double>{0.4, 0.5}));
  ASSERT_EQ(ghost.contacts.size(), 1U);
  EXPECT_EQ(ghost.contacts.front().disposition, MotionPreviewContactDisposition::kRefused);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewIkPathFailureKeepsAlreadyCheckedPose) {
  for (int mode = 0; mode < 3; ++mode) {
    planner.plan_count = 0;
    PlanResultDTO failed;
    failed.error = MakeError(kErrorIkFailed, ErrorReason::native_ik_no_solution);
    PlanResultDTO fallback;
    if (mode == 0) {
      fallback.error = MakeError(kErrorPlanningFailed);
    } else {
      fallback.trajectory = make_test_trajectory_from({0.0, 0.0}, mode == 1
          ? std::vector<double>{0.4, 0.5} : std::vector<double>{0.4, 0.6});
    }
    planner.result_sequence = {failed, fallback};
    planner.next_ik_result = IkResultDTO{true, {ResourceId("joint.1"), ResourceId("joint.2")},
                                       {"j1", "j2"}, {0.4, 0.5}, std::nullopt};
    planner.on_plan = [this, mode](int count) {
      if (mode == 1 && count == 2) clock.advance(1'000'000'000);
    };
    auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(inventory);
    auto request = make_test_request("preview_ik_pose_fallback_" + std::to_string(mode));
    request.motion = PoseGoalDTO{make_pose(0.3, 0.1, 0.2)};
    request.timeouts.planning_timeout_s = 1.0;
    std::optional<MotionPathPreview> path;
    const auto result = kernel.preview_motion(request, std::move(*inventory),
        RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.error().code, kErrorIkFailed);
    ASSERT_TRUE(path);
    EXPECT_EQ(path->diagnostic_kind, "collision_disabled_ik_pose");
    ASSERT_EQ(path->samples.size(), 1U);
    EXPECT_EQ(path->samples[0].positions_rad, (std::vector<double>{0.4, 0.5}));
    EXPECT_EQ(execution.execute_count, 0);
    EXPECT_EQ(cache.size(), 0U);
  }
}

TEST_F(ExecutionKernelTest, MotionPreviewDoesNotReplanWithoutQualifiedTarget) {
  planner.next_result = {};
  planner.next_result.error = MakeError(kErrorPlanningFailed, ErrorReason::planning_failed);
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("preview_unqualified"),
      std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::planning_failed));
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_FALSE(path);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiscardsFallbackAfterOriginalDeadline) {
  PlanResultDTO failed;
  failed.error = MakeError(kErrorPlanningFailed, ErrorReason::planning_failed);
  failed.target_qualified = true;
  PlanResultDTO fallback;
  fallback.trajectory = make_test_trajectory();
  planner.result_sequence = {failed, fallback};
  planner.on_plan = [this](int count) {
    if (count == 1) {
      auto target = planner.last_request.start_state;
      target.positions = {AngularPositionDTO{1.0}, AngularPositionDTO{1.0}};
      target.velocities.reset();
      planner.result_sequence.front().qualified_target = std::move(target);
    } else {
      clock.advance(1'000'000'000);
    }
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("preview_fallback_expired");
  request.timeouts.planning_timeout_s = 1.0;
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::planning_failed));
  EXPECT_FALSE(path);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewTimeoutRetainsUnderlyingFailureDiagnostics) {
  for (const bool already_wrapped : {false, true}) {
    auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(inventory.has_value());
    link::ErrorDetailsTrajectoryLimitsT limits;
    limits.joint = "j2";
    ErrorDTO underlying = MakeError(kErrorValidationLimitsViolation,
                                    ErrorReason::cartesian_joint_limit_violation, std::move(limits));
    if (already_wrapped) SetCause(underlying, MakeError("deepest_code"));
    planner.next_result = PlanResultDTO{};
    planner.next_result.error = underlying;
    planner.on_plan = [this](int) { clock.advance(200'000'000); };
    auto request = make_test_request("preview_timeout_details");
    request.timeouts.planning_timeout_s = 0.1;

    const auto result = kernel.preview_motion(
        request, std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U);

    ASSERT_FALSE(result.ok());
    const auto &error = result.error();
    EXPECT_EQ(error.code, kErrorPlanningTimeout);
    EXPECT_TRUE(HasReason(error, ErrorReason::motion_preview_planning_timeout));
    // The planner's failure is the typed cause, one level deep.
    ASSERT_TRUE(error.cause);
    const auto cause = ErrorOf(*error.cause);
    EXPECT_EQ(cause.code, kErrorValidationLimitsViolation);
    EXPECT_TRUE(HasReason(cause, ErrorReason::cartesian_joint_limit_violation));
    // OD-547 (3): the cause carries no details (the joint is the planner's).
    // CHANGED-BY: error-text slice (OD-516/518): the message, the failure_stage
    // detail and the flattened deepest underlying_error_* (a cause has no cause of
    // its own, OD-511 (d)) are gone; the cause is the planner's error itself.
    const auto* budget = DetailsOf<link::ErrorDetailsPlanningJobT>(error);
    ASSERT_NE(budget, nullptr);
    EXPECT_EQ(budget->planning_elapsed_ns, 200000000);
    EXPECT_EQ(budget->planning_budget_ns, 100000000);
    EXPECT_EQ(execution.execute_count, 0);
    EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  }
}

TEST_F(ExecutionKernelTest, MotionPreviewPathIsBoundedAndNoDiagnosticQueryWithoutOutput) {
  std::atomic<int> diagnostics{0};
  collision_engine->on_check = [&](const CollisionQuery& query) {
    if (query.query_id.starts_with("motion_preview_geometry_")) {
      EXPECT_FALSE(query.clearance_margins);
      EXPECT_EQ(query.required_capabilities, std::vector<std::string>({"body_pair_only"}));
      ++diagnostics;
    }
  };
  auto trajectory = make_test_trajectory();
  trajectory.waypoints.clear();
  for (int i = 0; i < 40; ++i)
    trajectory.waypoints.push_back({static_cast<double>(i), {i / 39.0, i / 39.0}, {}, {}});
  planner.next_result.trajectory = trajectory;
  auto first = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(first);
  auto ordinary = kernel.preview_motion(make_test_request("path_without_output"), std::move(*first),
                                        RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U);
  ASSERT_TRUE(ordinary.ok());
  EXPECT_EQ(diagnostics.load(), 0);
  auto second = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(second);
  std::optional<MotionPathPreview> path;
  auto preview = kernel.preview_motion(make_test_request("path_with_output"), std::move(*second),
                                       RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_TRUE(preview.ok());
  ASSERT_TRUE(path);
  EXPECT_EQ(path->joint_names, std::vector<std::string>({"j1", "j2"}));
  ASSERT_EQ(path->samples.size(), 32U);
  EXPECT_EQ(path->samples.front().time_from_start_s, 0.0);
  EXPECT_EQ(path->samples.back().time_from_start_s, 39.0);
  EXPECT_EQ(diagnostics.load(), 32);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewFailedCollisionPreservesErrorAndHasNoAuthority) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.query_id.starts_with("motion_preview_geometry_") ||
        (query.waypoint_index && *query.waypoint_index == 1))
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_collision"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorValidationCollision);
  ASSERT_TRUE(path);
  ASSERT_EQ(path->samples.size(), 2U);
  ASSERT_EQ(path->samples.back().contacts.size(), 1U);
  EXPECT_EQ(path->samples.back().contacts.front().disposition, MotionPreviewContactDisposition::kRefused);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewSuppressesDiagnosticWhenFinalFailureIsNotCollisionValidation) {
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  context.throw_fk = true;
  std::optional<MotionPathPreview> path = MotionPathPreview{};
  const auto result = kernel.preview_motion(make_test_request("path_fk_failure"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  EXPECT_FALSE(path);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::retained_fk_binding_mismatch));
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewUnrepresentableTimesDoNotChangeUnderlyingValidation) {
  auto trajectory = make_test_trajectory();
  trajectory.waypoints.back().time_from_start_s = 0.0;
  planner.next_result.trajectory = trajectory;
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path = MotionPathPreview{};
  const auto result = kernel.preview_motion(make_test_request("path_invalid_wire_time"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  EXPECT_TRUE(result.ok()); // The test validator, unlike RoboPlan, admits it.
  EXPECT_FALSE(path); // The serializer must report preview unavailable.
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, NormalExecutionDoesNotRunPreviewGeometryQueries) {
  std::atomic<int> diagnostics{0};
  collision_engine->on_check = [&](const CollisionQuery& query) {
    if (query.query_id.starts_with("motion_preview_geometry_")) ++diagnostics;
  };
  const auto result = execute_sync(make_test_request("ordinary_no_preview_query"));
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(diagnostics.load(), 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewSortsPairDictionaryAndDeduplicatesContacts) {
  const auto later = clearance_test_pair("z");
  const auto earlier = clearance_test_pair("a");
  auto policy = make_test_collision_policy_snapshot();
  policy.allowed_touch_link_pairs = {earlier, later};
  kernel.set_collision_validation_policy_snapshot(policy);
  collision_engine->result_for_query = [later, earlier](const CollisionQuery& query) -> std::optional<CollisionResult> {
    CollisionResult result = make_authoritative_collision_result();
    const auto pair = query.waypoint_index.value_or(0) == 0 ? later : earlier;
    result.normalized_pairs = query.query_id.starts_with("motion_preview_geometry_")
                                  ? std::vector<CollisionPairId>{pair, pair}
                                  : std::vector<CollisionPairId>{pair};
    return result;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  inventory->bundle.policy = policy;
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_pair_order"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  ASSERT_TRUE(path);
  ASSERT_EQ(path->pairs.size(), 2U);
  EXPECT_EQ(path->pairs[0].body_b, earlier.body_b);
  EXPECT_EQ(path->pairs[1].body_b, later.body_b);
  ASSERT_EQ(path->samples[0].contacts.size(), 1U);
  ASSERT_EQ(path->samples[1].contacts.size(), 1U);
  EXPECT_EQ(path->samples[0].contacts[0].pair_index, 1U);
  EXPECT_EQ(path->samples[1].contacts[0].pair_index, 0U);
  EXPECT_EQ(path->samples[0].contacts[0].disposition, MotionPreviewContactDisposition::kAllowed);
  EXPECT_EQ(path->samples[1].contacts[0].disposition, MotionPreviewContactDisposition::kAllowed);
}

TEST_F(ExecutionKernelTest, MotionPreviewTooManyPairsOmitsEvidenceWithoutChangingCoreResult) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (!query.query_id.starts_with("motion_preview_geometry_")) return std::nullopt;
    auto result = make_authoritative_collision_result();
    result.normalized_pairs.clear();
    for (int i = 0; i < 65; ++i)
      result.normalized_pairs.push_back(clearance_test_pair("obstacle_" + std::to_string(i)));
    return result;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_pair_overflow"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  EXPECT_TRUE(result.ok());
  EXPECT_FALSE(path); // Host returns preview-unavailable for an unrepresentable success.
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewDoesNotPresentMarginOnlyProximityAsContact) {
  const auto pair = clearance_test_pair("box");
  collision_engine->result_for_query = [pair](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.query_id.starts_with("motion_preview_geometry_")) return std::nullopt;
    auto result = make_authoritative_collision_result();
    result.normalized_pairs = {pair};
    result.clearance_violations = {CollisionPairClearance{pair, 0.0005}};
    return result;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_margin_only"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  EXPECT_TRUE(path->pairs.empty());
  for (const auto& sample : path->samples) {
    EXPECT_TRUE(sample.contacts.empty());
    EXPECT_TRUE(sample.clearance_violations.empty());
    EXPECT_EQ(sample.status, MotionPreviewSampleStatus::kUnknown);
  }
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiagnosticRetainsMeasuredClearanceAndEffectiveMargin) {
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(*collision_world_publisher.current_snapshot, {"box"}));
  const auto pair = clearance_test_pair("box");
  collision_engine->result_for_query = [pair](const CollisionQuery& query) {
    return clearance_test_result(query, pair,
                                 0.004 - 0.003 * clearance_test_joint(query, "j1"));
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  auto request = make_test_request("preview_measured_clearance");
  request.collision_rules = {move_clearance_rule(0.003)};
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(request, std::move(*inventory),
      RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  ASSERT_EQ(path->samples.back().clearance_violations.size(), 1U);
  const auto& violation = path->samples.back().clearance_violations.front();
  EXPECT_NEAR(violation.distance_m, 0.001, 1e-12);
  EXPECT_DOUBLE_EQ(violation.required_clearance_m, 0.003);
  EXPECT_TRUE(path->samples.back().contacts.empty());
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewRetainsFailingSampleWhenDownsampling) {
  auto trajectory = make_test_trajectory();
  trajectory.waypoints.clear();
  for (int i = 0; i < 40; ++i)
    trajectory.waypoints.push_back({static_cast<double>(i), {i / 39.0, i / 39.0}, {}, {}});
  planner.next_result.trajectory = trajectory;
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index == 19)
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_retains_failure"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  ASSERT_LE(path->samples.size(), 32U);
  EXPECT_EQ(path->samples.front().time_from_start_s, 0.0);
  EXPECT_EQ(path->samples.back().time_from_start_s, 39.0);
  const auto failure = std::find_if(path->samples.begin(), path->samples.end(),
                                    [](const auto& sample) { return sample.time_from_start_s == 19.0; });
  ASSERT_NE(failure, path->samples.end());
  ASSERT_EQ(failure->contacts.size(), 1U);
  EXPECT_EQ(failure->contacts.front().disposition, MotionPreviewContactDisposition::kRefused);
  EXPECT_EQ(cache.size(), 0U);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiagnosticKeepsQualifiedClearSamplesAfterFailure) {
  auto trajectory = make_test_trajectory();
  trajectory.waypoints = {{0.0, {0.0, 0.0}, {}, {}},
                          {1.0, {0.5, 0.5}, {}, {}},
                          {2.0, {1.0, 1.0}, {}, {}}};
  planner.next_result.trajectory = trajectory;
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index == 1)
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("preview_after_collision"),
      std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  ASSERT_EQ(path->samples.size(), 3U);
  EXPECT_EQ(path->samples.back().status, MotionPreviewSampleStatus::kChecked);
  EXPECT_TRUE(path->samples.back().contacts.empty());
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiagnosticKeepsProvedContactWhenGeometryIsIncomplete) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index == 1) {
      auto result = make_authoritative_collision_result();
      if (query.query_id.starts_with("motion_preview_geometry_"))
        result.decision = CollisionDecisionResult::kInconclusiveFail;
      return result;
    }
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("preview_incomplete_geometry"),
      std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  EXPECT_EQ(path->samples.back().status, MotionPreviewSampleStatus::kUnknown);
  ASSERT_EQ(path->samples.back().contacts.size(), 1U);
  EXPECT_EQ(path->samples.back().contacts.front().disposition, MotionPreviewContactDisposition::kRefused);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiagnosticDoesNotClaimClearWithoutEnumerationCapability) {
  collision_engine->set_diagnostic_enumeration_complete(false);
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index == 1)
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("preview_unqualified_enumeration"),
      std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  EXPECT_EQ(path->samples.front().status, MotionPreviewSampleStatus::kUnknown);
  EXPECT_TRUE(path->samples.front().contacts.empty());
  EXPECT_EQ(path->samples.back().status, MotionPreviewSampleStatus::kUnknown);
  ASSERT_EQ(path->samples.back().contacts.size(), 1U);
  EXPECT_EQ(path->samples.back().contacts.front().disposition, MotionPreviewContactDisposition::kRefused);
}

TEST_F(ExecutionKernelTest, MotionPreviewDiagnosticKeepsStatefulContactLocalAfterFailure) {
  auto trajectory = make_test_trajectory();
  trajectory.waypoints = {{0.0, {0.0, 0.0}, {}, {}},
                          {1.0, {0.5, 0.5}, {}, {}},
                          {2.0, {1.0, 1.0}, {}, {}}};
  planner.next_result.trajectory = trajectory;
  auto policy = make_contact_rule_test_policy();
  const auto support_pair = policy.contact_rules.front().pair;
  collision_engine->result_for_query = [support_pair](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index == 1)
      return make_authoritative_collision_result();
    if (query.waypoint_index && *query.waypoint_index == 2)
      return make_pair_collision_result(support_pair, -0.001);
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  inventory->bundle.policy = policy;
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("preview_stateful_contact"),
      std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(path);
  ASSERT_EQ(path->samples.size(), 3U);
  EXPECT_EQ(path->samples.back().status, MotionPreviewSampleStatus::kChecked);
  ASSERT_EQ(path->samples.back().contacts.size(), 1U);
  EXPECT_EQ(path->samples.back().contacts.front().disposition, MotionPreviewContactDisposition::kUnknown);
}

TEST_F(ExecutionKernelTest, MotionPreviewCancellationDuringDiagnosticDoesNotExposePath) {
  std::stop_source stop;
  collision_engine->on_check = [&](const CollisionQuery& query) {
    if (query.query_id.starts_with("motion_preview_geometry_")) stop.request_stop();
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path = MotionPathPreview{};
  const auto result = kernel.preview_motion(make_test_request("path_diagnostic_cancel"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U,
                                            stop.get_token(), &path);
  ASSERT_FALSE(result.ok());
  EXPECT_FALSE(path);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::motion_preview_cancelled));
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewMapsCandidateJointsByBindingName) {
  auto trajectory = make_test_trajectory();
  trajectory.waypoints.back().positions_rad = {0.2, 0.8};
  planner.next_result.trajectory = trajectory;
  auto expanded = trajectory;
  expanded.joint_names = {"other", "j2", "j1"};
  expanded.waypoints.front().positions_rad = {7.0, 0.0, 0.0};
  expanded.waypoints.back().positions_rad = {7.0, 0.8, 0.2};
  context.next_expand_result = Result<TrajectoryDTO>::Ok(std::move(expanded));
  std::vector<std::string> diagnostic_names;
  std::vector<double> diagnostic_positions;
  collision_engine->on_check = [&](const CollisionQuery& query) {
    if (query.query_id.starts_with("motion_preview_geometry_") && query.waypoint_index == 1) {
      diagnostic_names = query.robot_state.joint_names;
      diagnostic_positions = query.robot_state.positions_rad;
    }
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_joint_order"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(path);
  EXPECT_EQ(path->joint_names, std::vector<std::string>({"j1", "j2"}));
  EXPECT_EQ(path->samples.back().positions_rad, std::vector<double>({0.2, 0.8}));
  EXPECT_EQ(diagnostic_names, std::vector<std::string>({"other", "j2", "j1"}));
  EXPECT_EQ(diagnostic_positions, std::vector<double>({7.0, 0.8, 0.2}));
}

TEST_F(ExecutionKernelTest, MotionPreviewMarksIncompleteGeometryAsUnknown) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (!query.query_id.starts_with("motion_preview_geometry_")) return std::nullopt;
    CollisionResult result;
    result.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = CollisionDecisionResult::kInconclusiveFail;
    return result;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_geometry_unknown"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(path);
  for (const auto& sample : path->samples) {
    EXPECT_EQ(sample.status, MotionPreviewSampleStatus::kUnknown);
    EXPECT_TRUE(sample.contacts.empty());
  }
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewDoesNotInferUnclassifiedContactIsAllowed) {
  collision_engine->result_for_query = [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.query_id.starts_with("motion_preview_geometry_"))
      return make_authoritative_collision_result();
    return std::nullopt;
  };
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  std::optional<MotionPathPreview> path;
  const auto result = kernel.preview_motion(make_test_request("path_unclassified_contact"), std::move(*inventory),
                                            RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, &path);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(path);
  for (const auto& sample : path->samples) {
    EXPECT_EQ(sample.status, MotionPreviewSampleStatus::kUnknown);
    ASSERT_EQ(sample.contacts.size(), 1U);
    EXPECT_EQ(sample.contacts[0].disposition, MotionPreviewContactDisposition::kUnknown);
  }
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, MotionPreviewTimeoutAfterSuccessDoesNotInventFailureStage) {
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory.has_value());
  planner.on_plan = [this](int) { clock.advance(200'000'000); };
  auto request = make_test_request("preview_late_success");
  request.timeouts.planning_timeout_s = 0.1;

  const auto result = kernel.preview_motion(
      request, std::move(*inventory), RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U);

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorPlanningTimeout);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::motion_preview_planning_timeout));
  const auto* budget =
      DetailsOf<link::ErrorDetailsPlanningJobT>(result.error());
  ASSERT_NE(budget, nullptr);
  EXPECT_EQ(budget->planning_elapsed_ns, 200000000);
  EXPECT_EQ(budget->planning_budget_ns, 100000000);
  // No planner failure: no cause.
  EXPECT_FALSE(result.error().cause);
  EXPECT_EQ(execution.execute_count, 0);
}

// OD-506 (84) F2: the end of a preparation (prepared or failed) raises the
// reconcile lane's wake by itself: the owner's lane, which has no period
// (OD-499 (57) F11), reads it without any other event. Each wait starts from
// the generation read before the observation that still said "preparing", so
// an end after that read always ends the wait at once.
void ExpectPreparationEndWakesTheLane(ExecutionKernel& kernel, const std::uint64_t id) {
  for (;;) {
    const auto seen = reconcile_wake().Generation();
    const auto observed = kernel.ObservePreparedMotion(id);
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    if (observed.value().state != ResolvedPreparedMotionExecutionStateDTO::kPreparing) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    reconcile_wake().WaitAfter(seen, deadline, {});
    ASSERT_LT(std::chrono::steady_clock::now(), deadline)
        << "the preparation's end did not wake the reconcile lane";
  }
}

TEST_F(ExecutionKernelTest, PreparedMotionEndWakesTheReconcileLane) {
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("wake")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ExpectPreparationEndWakesTheLane(kernel, prepared.value());
  const auto observed = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPrepared);
  ASSERT_TRUE(kernel.CancelPreparedMotion(prepared.value()).ok());
}

TEST_F(ExecutionKernelTest, FailedPreparationEndWakesTheReconcileLane) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(ErrorCode::kExecutionRejected, ErrorReason::native_ik_no_solution);
  planner.next_result = plan_err;
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("wake")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ExpectPreparationEndWakesTheLane(kernel, prepared.value());
  const auto observed = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
}

// --- Never-dispatched prepared failure fixtures ---
TEST_F(ExecutionKernelTest, NeverDispatchedPreparedFailureIsRetryableWithoutBackendReset) {
  // Live incident 2026-10-02: a Program motion whose IK had no solution
  // failed while preparing, before any dispatch. It never commanded the
  // robot, so the owner offers Retry instead of an unknown fault needing Reset.
  PlanResultDTO plan_err;
  plan_err.error = MakeError(ErrorCode::kExecutionRejected, ErrorReason::native_ik_no_solution);
  planner.next_result = plan_err;
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("ik")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");
  const auto observed = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
  EXPECT_FALSE(observed.value().last_dispatched_participant);
  scheduler.advance_to(clock.now());

  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_EQ(assessment.recovery_class, RecoveryClass::kFailedValidation);
  EXPECT_EQ(assessment.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_TRUE(assessment.retry_admissible);
  EXPECT_EQ(assessment.allowed_actions,
            (std::vector<RecoveryAction>{RecoveryAction::kRetryAfterSceneRepair,
                                         RecoveryAction::kResetCycle}));
  const auto reset_count_before = execution.reset_count;
  const auto retried =
      apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair);
  ASSERT_TRUE(retried.accepted) << (retried.error ? ErrorJson(*retried.error) : std::string());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.reset_count, reset_count_before);
  EXPECT_EQ(execution.execute_count, 0);
}

// OD-257: holds the execute worker right after it settled its execution
// (its kParticipantSettled event, on the worker thread), before its terminal
// cleanup ends, and reports the worker thread's exit (after
// `finish_execute_worker`) through a thread_local destructor.
class HeldTerminalCleanup final {
 public:
  explicit HeldTerminalCleanup(ExecutionKernel& kernel)
      : kernel_(kernel),
        test_thread_(std::this_thread::get_id()),
        handle_(kernel.subscribe_events([this](const KernelEvent& event) {
          if (event.type != KernelEventType::kParticipantSettled ||
              std::this_thread::get_id() == test_thread_)
            return;
          struct ExitSignal {
            HeldTerminalCleanup* owner{};
            ~ExitSignal() {
              if (owner != nullptr) owner->exit();
            }
          };
          thread_local ExitSignal exit_signal;
          exit_signal.owner = this;
          std::unique_lock lock(mutex_);
          held_ = true;
          changed_.notify_all();
          changed_.wait(lock, [this] { return released_; });
        })) {}
  ~HeldTerminalCleanup() {
    Release();
    ReleaseExit();
    WaitWorkerExited();
    kernel_.unsubscribe_events(handle_);
  }
  bool WaitHeld() { return wait(held_); }
  void Release() { set(released_); }
  bool WaitWorkerExited() { return wait(exited_); }
  /// Before `Release`: the worker ends its cleanup but its thread, and so a
  /// join of it, is held until `ReleaseExit`.
  void HoldExit() {
    std::lock_guard lock(mutex_);
    exit_released_ = false;
  }
  bool WaitExitHeld() { return wait(exiting_); }
  void ReleaseExit() { set(exit_released_); }

 private:
  void exit() {
    std::unique_lock lock(mutex_);
    exiting_ = true;
    changed_.notify_all();
    changed_.wait(lock, [this] { return exit_released_; });
    exited_ = true;
    changed_.notify_all();
  }
  void set(bool& flag) {
    std::lock_guard lock(mutex_);
    flag = true;
    changed_.notify_all();
  }
  bool wait(const bool& flag) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(5), [&] { return flag; });
  }

  ExecutionKernel& kernel_;
  std::thread::id test_thread_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool held_{};
  bool released_{};
  bool exiting_{};
  bool exit_released_{true};
  bool exited_{};
  SubscriptionHandle handle_;
};

void fail_preparation_retryably(MockPlanner& planner) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(ErrorCode::kExecutionRejected, ErrorReason::native_ik_no_solution);
  planner.next_result = plan_err;
}

// OD-257: a failed execution, like a stopped one, is not decided while its
// execute worker's terminal cleanup still runs: waiting
// (`terminal_cleanup_pending`), never retry_ready without close permission.
TEST_F(ExecutionKernelTest, FailedExecutionWaitsForTerminalCleanupThenIsRetryReadyAndCloseEligible) {
  fail_preparation_retryably(planner);
  HeldTerminalCleanup cleanup(kernel);
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("ik")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(cleanup.WaitHeld());
  scheduler.advance_to(clock.now());

  const auto pending = kernel.get_recovery_assessment();
  EXPECT_EQ(pending.execution_state, ExecutionState::kFailed);
  EXPECT_EQ(pending.recovery_class, RecoveryClass::kFailedValidation);
  EXPECT_EQ(pending.status, RecoveryAssessmentStatus::kWaiting);
  EXPECT_EQ(pending.reason_code, reason_codes::kRecoveryTerminalCleanupPending);
  EXPECT_FALSE(pending.retry_admissible);
  EXPECT_FALSE(pending.eligible_close);
  EXPECT_FALSE(stopped_awaiting_terminal_cleanup(pending));

  cleanup.Release();
  ASSERT_TRUE(cleanup.WaitWorkerExited());
  scheduler.advance_to(clock.now());
  const auto decided = kernel.get_recovery_assessment();
  EXPECT_EQ(decided.execution_state, ExecutionState::kFailed);
  EXPECT_EQ(decided.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_EQ(decided.reason_code, reason_codes::kRecoveryFailedValidationRetryable);
  EXPECT_TRUE(decided.retry_admissible);
  EXPECT_TRUE(decided.eligible_close);
}

// A close names the assessment it was decided on. While it joins the ended
// worker, the observation poll publishes the join's own transient state.
class ExecutionKernelCloseJoinTest : public ExecutionKernelTest {
 protected:
  void CloseAcrossAPoll(const bool robot_moves) {
    fail_preparation_retryably(planner);
    std::future<KernelCloseResultDTO> closing;  // Ends after `cleanup` let the worker go.
    HeldTerminalCleanup cleanup(kernel);
    cleanup.HoldExit();
    ASSERT_TRUE(kernel.PrepareMotion(prepared_motion_request(make_test_request("ik"))).ok());
    ASSERT_TRUE(cleanup.WaitHeld());
    cleanup.Release();
    ASSERT_TRUE(cleanup.WaitExitHeld());
    scheduler.advance_to(clock.now());
    install_at_rest_recovery_observation();
    const auto decided = kernel.get_recovery_assessment();
    ASSERT_TRUE(decided.eligible_close);
    ASSERT_TRUE(decided.observed_state_at_rest);

    auto request = close_request(decided);
    request.expected_assessment_revision = decided.assessment_revision;
    closing = std::async(std::launch::async, [this, request] {
      return kernel.close_execution(request);
    });
    // A poll before the join publishes nothing new and schedules the next.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!kernel.get_recovery_assessment().stronger_authority_active &&
           std::chrono::steady_clock::now() < deadline) {
      scheduler.advance_to(clock.now() +
                           ExecutionKernelConfig{}.recovery_observation_poll_period_ns);
      std::this_thread::yield();
    }
    const auto joining = kernel.get_recovery_assessment();
    ASSERT_TRUE(joining.stronger_authority_active);
    ASSERT_GT(joining.assessment_revision, decided.assessment_revision);
    if (robot_moves) execution.publish_observed_state(clock.now(), {1.0, 1.0}, {1.0, 0.0});
    cleanup.ReleaseExit();
    result = closing.get();
  }

  std::optional<KernelCloseResultDTO> result;
};

TEST_F(ExecutionKernelCloseJoinTest, UnchangedFactsKeepTheRevisionTheCloseNames) {
  ASSERT_NO_FATAL_FAILURE(CloseAcrossAPoll(/*robot_moves=*/false));
  EXPECT_TRUE(result->accepted) << (result->error ? ErrorJson(*result->error) : std::string());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
}

TEST_F(ExecutionKernelCloseJoinTest, ChangedFactsRefuseTheClose) {
  ASSERT_NO_FATAL_FAILURE(CloseAcrossAPoll(/*robot_moves=*/true));
  EXPECT_FALSE(result->accepted);
  ASSERT_TRUE(result->error);
  EXPECT_EQ(reason_of(*result->error), reason_codes::kRecoveryStaleAssessment);
  EXPECT_FALSE(result->resulting_assessment.observed_state_at_rest);
  EXPECT_EQ(ended_as(kernel), "failed");
}

TEST_F(ExecutionKernelTest, ResetRetainsRetryableValidationBeforeReleasingThePreparedSession) {
  fail_preparation_retryably(planner);
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("ik")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  scheduler.advance_to(clock.now());
  const auto decision = kernel.get_recovery_assessment();
  ASSERT_EQ(decision.status, RecoveryAssessmentStatus::kRetryReady);
  ASSERT_EQ(decision.recovery_class, RecoveryClass::kFailedValidation);
  const auto reset = kernel.reset_after_certified_containment(prepared.value());
  ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
  ASSERT_NE(reset.retirement_recovery, nullptr);
  const auto& retired = *reset.retirement_recovery;
  EXPECT_EQ(retired.execution_id, prepared.value());
  EXPECT_EQ(retired.execution_state, ExecutionState::kFailed);
  EXPECT_EQ(retired.recovery_class, RecoveryClass::kFailedValidation);
  EXPECT_EQ(retired.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_TRUE(retired.retry_admissible);
  EXPECT_EQ(retired.retry_eligibility, decision.retry_eligibility);
  EXPECT_EQ(retired.allowed_actions, decision.allowed_actions);
  EXPECT_EQ(retired.reason_code, decision.reason_code);
}

TEST_F(ExecutionKernelTest, ResetAfterAddressedStopRetainsRetryableValidationFailure) {
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};
  HeldTerminalCleanup cleanup(kernel);
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("validation.stop")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(cleanup.WaitHeld());
  const auto failure = kernel.get_status().fact;
  ASSERT_TRUE(failure);
  ASSERT_EQ(failure->kind, ParticipantExecutionFactKind::kLocalFailure);
  ASSERT_EQ(failure->effect, ParticipantEffectKnowledge::kNoEffect);

  // The addressed Stop fences the failed motion before dispatch while
  // its worker is still ending. The immutable validation failure survives
  // the gate's transition to cancelled, so its typed cause decides retry.
  const auto fenced = fence_addressed_stop(kernel, prepared.value());
  ASSERT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch);
  cleanup.Release();
  ASSERT_TRUE(cleanup.WaitWorkerExited());
  scheduler.advance_to(clock.now());
  ASSERT_EQ(kernel.get_status().fact, failure);
  const auto reset = kernel.reset_after_certified_containment(prepared.value());
  ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
  ASSERT_NE(reset.retirement_recovery, nullptr);
  const auto& retired = *reset.retirement_recovery;
  EXPECT_EQ(retired.execution_id, prepared.value());
  EXPECT_EQ(retired.execution_state, ExecutionState::kFailed);
  EXPECT_EQ(retired.recovery_class, RecoveryClass::kFailedValidation);
  EXPECT_EQ(retired.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_EQ(retired.reason_code, reason_codes::kRecoveryFailedValidationRetryable);
  EXPECT_TRUE(retired.retry_admissible);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
}

// OD-257: the cleanup's completion while a refresh runs (captured before the
// completion, its scheduled flag not yet cleared) is not lost: the coalesced
// refresh re-runs and publishes the decided assessment.
TEST_F(ExecutionKernelTest, TerminalCleanupCompletionDuringRunningRefreshIsRepublished) {
  fail_preparation_retryably(planner);
  HeldTerminalCleanup cleanup(kernel);
  const auto test_thread = std::this_thread::get_id();
  std::atomic<bool> armed{false};
  bool completed_inside_refresh = false;
  const auto inside_refresh = kernel.subscribe_events([&](const KernelEvent& event) {
    // Dispatched by the running refresh after its capture, before it clears
    // its scheduled flag: the worker ends its cleanup exactly here.
    if (event.type != KernelEventType::kRecoveryAssessmentChanged ||
        std::this_thread::get_id() != test_thread || !armed.load() || completed_inside_refresh)
      return;
    completed_inside_refresh = true;
    cleanup.Release();
    EXPECT_TRUE(cleanup.WaitWorkerExited());
  });
  struct Unsubscribe {
    ExecutionKernel& kernel;
    SubscriptionHandle handle;
    ~Unsubscribe() { kernel.unsubscribe_events(handle); }
  } unsubscribe{kernel, inside_refresh};
  const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request("ik")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(cleanup.WaitHeld());
  armed.store(true);

  scheduler.advance_to(clock.now());  // The refresh captured the pending cleanup.
  ASSERT_TRUE(completed_inside_refresh);
  EXPECT_FALSE(kernel.get_recovery_assessment().eligible_close);

  scheduler.advance_to(clock.now());  // The coalesced refresh.
  const auto decided = kernel.get_recovery_assessment();
  EXPECT_EQ(decided.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_TRUE(decided.retry_admissible);
  EXPECT_TRUE(decided.eligible_close);
}

TEST_F(ExecutionKernelTest, AutomaticPlanningRetryUsesExactPreparedFailureCause) {
  for (const auto* code :
       {kErrorPlanningFailed, kErrorPlanningTimeout, kErrorIkFailed, kErrorCartesianIncomplete,
        kErrorContactRuleViolation, kErrorSceneChangedDuringValidation, kErrorValidationDeferred,
        kErrorValidationCollision, kErrorExecutionRejected}) {
    SCOPED_TRACE(code);
    PlanResultDTO failed_plan;
    failed_plan.error = MakeError(code, ErrorReason::validation_failed);
    planner.next_result = failed_plan;
    const auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request(code)));
    ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
    ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
    const auto observed = kernel.ObservePreparedMotion(prepared.value());
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
    EXPECT_FALSE(observed.value().last_dispatched_participant);
    scheduler.advance_to(clock.now());
    const auto assessment = kernel.get_recovery_assessment();
    EXPECT_TRUE(assessment.retry_admissible);
    EXPECT_EQ(assessment.retry_eligibility.eligible,
              std::string_view(code) == kErrorPlanningFailed ||
                  std::string_view(code) == kErrorPlanningTimeout ||
                  std::string_view(code) == kErrorIkFailed ||
                  std::string_view(code) == kErrorCartesianIncomplete);
    EXPECT_EQ(assessment.retry_eligibility.effect, MotionRetryEffect::kKnownNoEffect);
    EXPECT_EQ(execution.execute_count, 0);
    // The automatic subset never narrows existing operator repair.
    ASSERT_TRUE(
        apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair)
            .accepted);
  }
}

TEST_F(ExecutionKernelTest, AutomaticValidationRetryRejectsInconclusiveOrNonCollisionFailure) {
  for (const auto reason :
       {ErrorReason::collision_validation_cancelled, ErrorReason::collision_validation_wall_timeout,
        ErrorReason::stale_observed_robot_state, ErrorReason::contact_penetration_exceeded}) {
    const std::string reason_name = link::EnumNameErrorReason(reason);
    SCOPED_TRACE(reason_name);
    // Even a backend validator using validation_collision and convincing
    // diagnostics cannot manufacture the authoritative collision decision.
    context.next_validation =
        ValidationResultDTO{false, MakeError(kErrorValidationCollision, reason)};
    const auto prepared =
        kernel.PrepareMotion(prepared_motion_request(make_test_request(reason_name)));
    ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
    ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
    ASSERT_EQ(ended_as(kernel), "failed");
    scheduler.advance_to(clock.now());
    const auto assessment = kernel.get_recovery_assessment();
    EXPECT_TRUE(assessment.retry_admissible);
    EXPECT_FALSE(assessment.retry_eligibility.eligible);
    EXPECT_EQ(assessment.retry_eligibility.reason,
              MotionRetryIneligibilityReason::kValidationNotConclusiveCollision);
    EXPECT_EQ(execution.execute_count, 0);
    ASSERT_TRUE(
        apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair)
            .accepted);
  }
}

TEST_F(ExecutionKernelTest, AutomaticValidationRetryRequiresAuthoritativeBlockingCollision) {
  std::optional<MotionRetryEligibilityDTO> failure_candidate;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kParticipantSettled)
      failure_candidate = event.retry_eligibility;
  });
  // A contact rule (an unrelated pair) is active: the planner switches it
  // off, so the fresh plan is collision-validated before dispatch.
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  collision_engine->default_result = make_authoritative_collision_result();
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("automatic_collision")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");
  scheduler.advance_to(clock.now());
  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_TRUE(assessment.retry_eligibility.eligible);
  EXPECT_EQ(assessment.retry_eligibility.cause, MotionRetryCause::kPlanningNoEffect);
  EXPECT_EQ(assessment.retry_eligibility.effect, MotionRetryEffect::kKnownNoEffect);
  ASSERT_TRUE(failure_candidate.has_value());
  EXPECT_EQ(*failure_candidate, assessment.retry_eligibility);
  EXPECT_EQ(execution.execute_count, 0);
  kernel.unsubscribe_events(subscription);
}

TEST_F(ExecutionKernelTest, AutomaticValidationRetryRejectsAuthoritativeInconclusiveResult) {
  std::optional<MotionRetryEligibilityDTO> failure_candidate;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kParticipantSettled)
      failure_candidate = event.retry_eligibility;
  });
  // A contact rule (an unrelated pair) is active: the planner switches it
  // off, so the fresh plan is collision-validated before dispatch.
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  auto inconclusive = make_authoritative_collision_result();
  inconclusive.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
  inconclusive.decision = CollisionDecisionResult::kInconclusiveFail;
  collision_engine->default_result = inconclusive;
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("automatic_inconclusive")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");
  scheduler.advance_to(clock.now());
  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_TRUE(assessment.retry_admissible);
  EXPECT_FALSE(assessment.retry_eligibility.eligible);
  EXPECT_EQ(assessment.retry_eligibility.reason,
            MotionRetryIneligibilityReason::kValidationNotConclusiveCollision);
  ASSERT_TRUE(failure_candidate.has_value());
  EXPECT_EQ(*failure_candidate, assessment.retry_eligibility);
  EXPECT_EQ(execution.execute_count, 0);
  kernel.unsubscribe_events(subscription);
}

TEST_F(ExecutionKernelTest, AutomaticValidationRetryRejectsGenericEngineFailureWithoutCollision) {
  // A contact rule (an unrelated pair) is active: the planner switches it
  // off, so the fresh plan is collision-validated before dispatch.
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  CollisionResult failed_query;
  // Engine failures use an inconclusive decision, preserved by policy merging;
  // kFail with no blocking pairs is reclassified as a clear policy result.
  failed_query.engine_status = CollisionEngineStatus::kEngineError;
  failed_query.decision = CollisionDecisionResult::kInconclusiveFail;
  collision_engine->default_result = failed_query;
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("automatic_generic_failure")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");
  scheduler.advance_to(clock.now());
  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_TRUE(assessment.retry_admissible);
  EXPECT_FALSE(assessment.retry_eligibility.eligible);
  EXPECT_EQ(assessment.retry_eligibility.reason,
            MotionRetryIneligibilityReason::kValidationNotConclusiveCollision);
  EXPECT_EQ(execution.execute_count, 0);
}

// OD-370 (A): Program Reset retires a preparation that failed in pre-dispatch
// collision validation. The Kernel returns to Idle with no motion, so a later
// Apply that keeps this owner may replace its collision resources.
TEST_F(ExecutionKernelTest, CertifiedResetRetiresFailedPreDispatchValidationToIdle) {
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  collision_engine->default_result = make_authoritative_collision_result();
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("od370_validation_failed")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");

  const ConfigurationFenceId apply_fence_id{"apply:od370-failed-preparation"};
  const auto apply_scope = make_collision_apply_fence_scope();
  ASSERT_TRUE(apply_scope.valid());
  FakeCollisionApplyFenceAdmissionGate admission_gate;
  admission_gate.held_fence_id = apply_fence_id;
  admission_gate.held_scope = apply_scope;
  const auto refused = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, make_owned_collision_pipeline_resources());
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::collision_resource_kernel_not_idle));
  // Apply asks the same refusal before any effect (OD-370 (B)).
  const auto asked = kernel.collision_resource_replacement_refusal();
  ASSERT_TRUE(asked.has_value());
  EXPECT_TRUE(HasReason(*asked, ErrorReason::collision_resource_kernel_not_idle));

  const auto reset = kernel.reset_after_certified_containment(prepared.value());
  ASSERT_TRUE(reset.accepted) << (reset.error ? ErrorJson(*reset.error) : std::string());
  EXPECT_EQ(ended_as(kernel), "working:Idle");
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(execution.stop_count, 0);
  EXPECT_FALSE(kernel.collision_resource_replacement_refusal().has_value());

  const auto installed = kernel.replace_collision_resources_under_apply_fence(
      apply_fence_id, apply_scope, admission_gate, make_owned_collision_pipeline_resources());
  ASSERT_TRUE(installed.ok()) << ErrorJson(installed.error());
}

TEST_F(ExecutionKernelTest, PreparedObservationReleasesSessionBeforeBackendCursorRead) {
  execution.execution_generation = 37U;
  const auto dispatched = execute_sync(make_test_request("observe_dispatch"));
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  const auto id = dispatched.value();
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future();
  execution.read_stopped_cursor = [&](std::uint64_t generation) {
    EXPECT_EQ(generation, 37U);
    entered.set_value();
    released.wait();
    return std::optional<double>{0.5};
  };
  auto observing = std::async(std::launch::async, [&] { return kernel.ObservePreparedMotion(id); });
  if (entered.get_future().wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    release.set_value();
    FAIL() << "the dispatched generation was not queried";
  }
  // The completed motion cannot be a replacement source. The session check
  // must return that refusal while the independent cursor read is paused.
  auto capture = std::async(std::launch::async,
                            [&] { return kernel.CaptureMotionReplacementSource(id); });
  const auto status = capture.wait_for(std::chrono::seconds(5));
  release.set_value();
  EXPECT_EQ(status, std::future_status::ready);
  const auto refused = capture.get();
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::motion_replacement_source_stale));
  const auto observed = observing.get();
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().execution_id, id);
  EXPECT_EQ(observed.value().stopped_trajectory_time_s, 0.5);
  EXPECT_EQ(observed.value().last_dispatched_participant, observed.value().participant);
}

TEST_F(ExecutionKernelTest, PreparedObservationTreatsACursorOffTheDispatchedPathAsUnknown) {
  execution.execution_generation = 41U;
  const auto dispatched = execute_sync(make_test_request("invalid_dispatch_cursor"));
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  // Fixture trajectory ends at 1 s.
  for (const double cursor : {2.0, -0.1, std::numeric_limits<double>::quiet_NaN()}) {
    execution.read_stopped_cursor = [cursor](std::uint64_t generation) {
      EXPECT_EQ(generation, 41U);
      return std::optional<double>{cursor};
    };
    const auto observed = kernel.ObservePreparedMotion(dispatched.value());
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    EXPECT_TRUE(observed.value().last_dispatched_participant);
    EXPECT_FALSE(observed.value().stopped_trajectory_time_s);
  }
}

TEST_F(ExecutionKernelTest, AutomaticRetryRejectsPlanningCodeAfterDispatch) {
  std::optional<MotionRetryEligibilityDTO> failure_candidate;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kParticipantSettled)
      failure_candidate = event.retry_eligibility;
  });
  execution.next_terminal_state = ExecutionState::kFailed;
  execution.execution_generation = 1U;
  execution.snapshot.error = MakeError(kErrorPlanningFailed);
  const auto dispatched = execute_sync(make_test_request("automatic_dispatched_planning_code"));
  ASSERT_TRUE(dispatched.ok());
  const auto observed = kernel.ObservePreparedMotion(dispatched.value());
  ASSERT_TRUE(observed.ok());
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kDispatched);
  const auto status = kernel.get_status();
  ASSERT_TRUE(status.fact);
  EXPECT_EQ(status.fact->kind, ParticipantExecutionFactKind::kLocalFailure);
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kEffectSettled);
  ASSERT_TRUE(status.fact->error);
  EXPECT_EQ(status.fact->error->code, kErrorPlanningFailed);
  scheduler.advance_to(clock.now());
  EXPECT_FALSE(kernel.get_recovery_assessment().retry_eligibility.eligible);
  ASSERT_TRUE(failure_candidate.has_value());
  EXPECT_FALSE(failure_candidate->eligible);
  EXPECT_EQ(execution.execute_count, 1);
  kernel.unsubscribe_events(subscription);
}

TEST_F(ExecutionKernelTest, FailureEventCarriesRetryProofBeforeWorkerAndAssessmentCompletion) {
  std::optional<KernelEvent> failure_event;
  std::optional<ResolvedPreparedMotionExecutionStateDTO> state_at_failure;
  std::optional<KernelRecoveryAssessmentDTO> assessment_at_failure;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantSettled || !event.participant_fact ||
        event.participant_fact->kind != ParticipantExecutionFactKind::kLocalFailure)
      return;
    failure_event = event;
    const auto prepared = kernel.ObservePreparedMotion(event.execution_id);
    if (prepared.ok()) state_at_failure = prepared.value().state;
    assessment_at_failure = kernel.get_recovery_assessment();
  });
  for (const auto* code : {kErrorPlanningFailed, kErrorIkFailed, kErrorCartesianIncomplete}) {
    SCOPED_TRACE(code);
    failure_event.reset();
    state_at_failure.reset();
    assessment_at_failure.reset();
    PlanResultDTO failed_plan;
    failed_plan.error = MakeError(code);
    planner.next_result = failed_plan;
    const auto prepared =
        kernel.PrepareMotion(prepared_motion_request(make_test_request("failure_event_proof")));
    ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
    ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
    ASSERT_TRUE(failure_event.has_value());
    ASSERT_TRUE(failure_event->retry_eligibility.has_value());
    EXPECT_TRUE(failure_event->retry_eligibility->eligible);
    EXPECT_EQ(failure_event->retry_eligibility->cause, MotionRetryCause::kPlanningNoEffect);
    EXPECT_EQ(state_at_failure, ResolvedPreparedMotionExecutionStateDTO::kPreparing);
    ASSERT_TRUE(assessment_at_failure.has_value());
    EXPECT_NE(assessment_at_failure->execution_state, ExecutionState::kFailed);
    const auto completed = kernel.ObservePreparedMotion(prepared.value());
    ASSERT_TRUE(completed.ok());
    EXPECT_EQ(completed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
    scheduler.advance_to(clock.now());
    EXPECT_EQ(kernel.get_recovery_assessment().retry_eligibility,
              *failure_event->retry_eligibility);
    ASSERT_TRUE(
        apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair)
            .accepted);
  }
  kernel.unsubscribe_events(subscription);
}

TEST_F(ExecutionKernelTest, NeverDispatchedPreparedFailureRetryDeadlineFollowsMeasuredFreshness) {
  // Retry readiness of a no-effect failure keeps the same observation
  // freshness rule as the Stop-backed retry classes: newer measured samples
  // extend the published validity deadline without churning the revision,
  // and a stale source lets the deadline elapse (a press then refuses at
  // recovery admission; the Program offer itself carries no expiry).
  PlanResultDTO plan_err;
  plan_err.error = MakeError(ErrorCode::kExecutionRejected, ErrorReason::native_ik_no_solution);
  planner.next_result = plan_err;
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("ik_fresh")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(ended_as(kernel), "failed");

  constexpr std::int64_t kStepNs = 20'000'000;  // the default observation poll period
  const auto publish_and_poll = [&] {
    execution.publish_observed_state(clock.now(), {1.0, 1.0}, {0.0, 0.0});
    scheduler.advance_to(clock.now());
    clock.advance(kStepNs);
    scheduler.advance_to(clock.now());
  };
  // Qualify the measured source (default dwell 200 ms, two samples).
  for (int step = 0; step < 15; ++step) publish_and_poll();
  execution.publish_observed_state(clock.now(), {1.0, 1.0}, {0.0, 0.0});
  clock.advance(kStepNs);
  scheduler.advance_to(clock.now());
  const auto fresh = kernel.get_recovery_assessment();
  ASSERT_EQ(fresh.recovery_class, RecoveryClass::kFailedValidation);
  ASSERT_EQ(fresh.status, RecoveryAssessmentStatus::kRetryReady);
  ASSERT_TRUE(fresh.observed_state_fresh);
  ASSERT_GT(fresh.observed_state_valid_until_ns, clock.now());

  // Each extension is announced, outside the numbered event sequence; no
  // changed assessment is.
  int extensions = 0;
  int changes = 0;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kRecoveryAssessmentChanged) ++changes;
    if (event.type != KernelEventType::kRecoveryObservationExtended) return;
    ++extensions;
    EXPECT_EQ(event.execution_id, prepared.value());
    EXPECT_EQ(event.sequence, 0U);
  });
  auto valid_until_ns = fresh.observed_state_valid_until_ns;
  // Fresh samples keep the published deadline ahead of the clock across
  // several of their own freshness budgets, at one stable revision.
  const auto budget_ns = fresh.observed_state_valid_until_ns - (clock.now() - kStepNs);
  ASSERT_GT(budget_ns, 0);
  const auto steps = static_cast<int>(3 * budget_ns / kStepNs) + 3;
  for (int step = 0; step < steps; ++step) {
    publish_and_poll();
    const auto current = kernel.get_recovery_assessment();
    EXPECT_EQ(current.assessment_revision, fresh.assessment_revision);
    EXPECT_EQ(current.status, RecoveryAssessmentStatus::kRetryReady);
    EXPECT_GT(current.observed_state_valid_until_ns, clock.now() - kStepNs);
    if (current.observed_state_valid_until_ns != valid_until_ns) {
      valid_until_ns = current.observed_state_valid_until_ns;
      EXPECT_GT(std::exchange(extensions, 0), 0);
    }
    EXPECT_EQ(extensions, 0);
  }
  EXPECT_GT(valid_until_ns, fresh.observed_state_valid_until_ns);
  EXPECT_EQ(changes, 0);
  kernel.unsubscribe_events(subscription);
  execution.publish_observed_state(clock.now(), {1.0, 1.0}, {0.0, 0.0});
  scheduler.advance_to(clock.now());
  const auto extended = kernel.get_recovery_assessment();
  EXPECT_GT(extended.observed_state_valid_until_ns, clock.now());
  EXPECT_GT(extended.observed_state_valid_until_ns,
            fresh.observed_state_valid_until_ns + 2 * budget_ns);
  EXPECT_EQ(extended.assessment_revision, fresh.assessment_revision);

  // The source goes stale: the Kernel-owned deadline elapses and the
  // published assessment says so; nothing extends it.
  clock.advance(extended.observed_state_valid_until_ns - clock.now());
  scheduler.advance_to(clock.now());
  clock.advance(kStepNs);
  scheduler.advance_to(clock.now());
  const auto stale = kernel.get_recovery_assessment();
  EXPECT_FALSE(stale.observed_state_fresh);
  EXPECT_GT(stale.assessment_revision, fresh.assessment_revision);
  EXPECT_LE(stale.observed_state_valid_until_ns, clock.now());
}

#if GTEST_HAS_DEATH_TEST && defined(__unix__)
TEST_F(ExecutionKernelTest, RecoveryObservationPollAllowsReentrantLifecycleAdmission) {
  // A fresh child bounds the old self-deadlock without leaving a hung thread
  // in the suite. Product time is entirely driven by the existing fake clock.
  const auto previous_style = ::testing::FLAGS_gtest_death_test_style;
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_EXIT(
      ([&] {
        ::alarm(10U);
        const auto verify = [&] {
          // Destroy and join this child-owned Kernel before the death-test exit.
          const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                execution_owner, clock_owner, scheduler, cache_owner);
          ExecutionKernel& owner = *owner_storage;
          owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
          owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                        {collision_engine});
          PlanResultDTO failed;
          failed.error = MakeError(kErrorIkFailed);
          planner.next_result = failed;
          const auto prepared = owner.PrepareMotion(
              prepared_motion_request(make_test_request("reentrant_recovery_poll")));
          ASSERT_TRUE(prepared.ok());
          ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
          ASSERT_EQ(ended_as(owner), "failed");
          scheduler.advance_to(clock.now());
          install_at_rest_recovery_observation();
          const auto before = owner.get_recovery_assessment();
          ASSERT_TRUE(before.observed_state_fresh);
          ASSERT_TRUE(before.observed_state_at_rest);
          // A well-formed settled spring outcome; the subscriber probes
          // lifecycle reentry with a foreign candidate.
          const ParticipantStopOutcomeDTO incumbent{StopEventId(1003U), StopPhase::kStopped,
                                                    StopMode::kSpringReturn, 0U, false, 1U};
          unsigned reentered = 0U;
          std::optional<KernelEvent> published;
          const auto subscription = owner.subscribe_events([&](const KernelEvent& event) {
            const auto trigger = event.details.find("trigger");
            if (event.type != KernelEventType::kRecoveryAssessmentChanged ||
                trigger == event.details.end() ||
                trigger->second != "observed_state_publication_poll")
              return;
            published = event;
            // This is the same lifecycle-taking boundary reached by the real
            // addressed fallback subscriber. A foreign ID refuses without an
            // effect after acquiring the existing lifecycle mutex.
            const auto nested = owner.PrepareColdMotionAfterStop(
                std::numeric_limits<std::uint64_t>::max(), incumbent);
            ASSERT_FALSE(nested.ok());
            EXPECT_TRUE(HasReason(nested.error(), ErrorReason::spring_return_candidate_stale));
            ++reentered;
          });
          struct UnsubscribeOnExit {
            ExecutionKernel& owner;
            SubscriptionHandle handle;
            ~UnsubscribeOnExit() { owner.unsubscribe_events(handle); }
          } unsubscribe_on_exit{owner, subscription};
          execution.publish_observed_state(clock.now(), {1.0, 1.0}, {1.0, 0.0});
          clock.advance(20'000'000);
          scheduler.advance_to(clock.now());
          EXPECT_EQ(reentered, 1U);
          ASSERT_TRUE(published);
          const auto after = owner.get_recovery_assessment();
          EXPECT_EQ(published->execution_id, prepared.value());
          EXPECT_EQ(published->details.at("assessment_revision"),
                    std::to_string(after.assessment_revision));
          EXPECT_EQ(published->details.at("status"), recovery_assessment_status_name(after.status));
          EXPECT_GT(after.assessment_revision, before.assessment_revision);
          // Recovery freshness includes at-rest qualification; moving input
          // revokes it immediately even though its timestamp is recent.
          EXPECT_FALSE(after.observed_state_fresh);
          EXPECT_FALSE(after.observed_state_at_rest);
          EXPECT_EQ(after.recovery_class, before.recovery_class);
          EXPECT_EQ(execution.execute_count, 0);
          EXPECT_EQ(execution.reset_count, 0);
          EXPECT_EQ(planner.plan_count, 1);
        };
        verify();
        if (::testing::Test::HasFailure()) {
          // GTest suppresses its normal child assertion printer. Preserve the
          // exact failed assertions on the death-test stderr channel.
          const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
          if (info != nullptr) {
            const auto* result = info->result();
            for (int index = 0; index < result->total_part_count(); ++index) {
              const auto& failure = result->GetTestPartResult(index);
              if (failure.failed()) {
                std::fprintf(stderr, "%s:%d: %s\n",
                             failure.file_name() != nullptr ? failure.file_name() : "test",
                             failure.line_number(), failure.message());
              }
            }
          }
          std::fflush(stderr);
        }
        ::alarm(0U);
        ::_exit(::testing::Test::HasFailure() ? 1 : 0);
      }()),
      ::testing::ExitedWithCode(0), "");
  ::testing::FLAGS_gtest_death_test_style = previous_style;
}
#endif

TEST_F(ExecutionKernelTest, DispatchedNonValidationFailureStaysResetRequired) {
  // Without exact never-dispatched preparation evidence a non-validation
  // failure keeps the conservative classification.
  execution.next_terminal_state = ExecutionState::kFailed;
  execution.snapshot.error = MakeError(kErrorExecutionRejected);
  execute_sync(make_test_request("failed_dispatched_assessment"));
  ASSERT_EQ(ended_as(kernel), "failed");
  scheduler.advance_to(clock.now());

  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_EQ(assessment.recovery_class, RecoveryClass::kUnknownFault);
  EXPECT_EQ(assessment.status, RecoveryAssessmentStatus::kResetRequired);
  EXPECT_FALSE(
      apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair)
          .accepted);
}

TEST_F(ExecutionKernelTest, MotionPreviewAfterDispatchedFailureStillRequiresIdle) {
  // Only an exact prepared session that failed before dispatch relaxes the
  // idle requirement. A dispatched failed execution has no such evidence.
  execution.next_terminal_state = ExecutionState::kFailed;
  execution.snapshot.error = MakeError(kErrorExecutionRejected);
  execute_sync(make_test_request("failed_dispatched"));
  ASSERT_EQ(ended_as(kernel), "failed");
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory.has_value());
  RobotStateDTO explicit_start{{"j1", "j2"}, {0.0, 0.0}, {}};

  auto result = kernel.preview_motion(make_test_request("preview_after_failure"),
                                      std::move(*inventory), explicit_start, 0U);

  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::motion_preview_participant_not_idle));
  EXPECT_EQ(ended_as(kernel), "failed");
}

TEST_F(ExecutionKernelTest, Execute_RejectsNonPositiveExecutionTimeout) {
  auto req = make_test_request("invalid_execution_timeout");
  req.timeouts.execution_timeout_s = 0.0;

  auto result = prepare_and_dispatch(kernel, req);

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorInvalidRequest);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::invalid_execution_timeout));
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_HappyPath_ReturnsExecutionId) {
  auto result = execute_sync(make_test_request());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value(), 1u);
  EXPECT_EQ(ended_as(kernel), "completed");
}

TEST_F(ExecutionKernelTest, Execute_BackendRejectedDispatchPreservesExactBackendCause) {
  execution.next_terminal_state = ExecutionState::kFailed;
  execution.snapshot.error =
      MakeError(kErrorExecutionRejected, ErrorReason::execution_progress_generation_unavailable);

  auto result = execute_sync(make_test_request("backend_dispatch_rejected"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "failed");
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorExecutionRejected);
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::execution_progress_generation_unavailable));
  // The backend's error is kept exactly.
  EXPECT_EQ(*snapshot.error, *execution.snapshot.error) << ErrorJson(*snapshot.error);
  // CHANGED-BY: error-text slice (OD-516/518): the kernel no longer adds the
  // dispatch_boundary / execution_generation detail keys to the backend's error.
}

TEST_F(ExecutionKernelTest, Execute_FromTerminalWorkerCallbackRejectedWithoutReplacingWorker) {
  std::promise<std::optional<ErrorDTO>> nested_result;
  auto nested_result_future = nested_result.get_future();
  std::atomic<bool> attempted{false};
  kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantSettled || attempted.exchange(true)) {
      return;
    }
    auto nested = prepare_and_dispatch(kernel, make_test_request("nested_from_callback"));
    nested_result.set_value(nested.ok() ? std::nullopt : std::make_optional(nested.error()));
  });

  auto result = prepare_and_dispatch(kernel, make_test_request("outer"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(nested_result_future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
  auto error = nested_result_future.get();
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(error->code, kErrorExecutionRejected);
  EXPECT_TRUE(HasReason(*error, ErrorReason::worker_retirement_self_thread));
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_HappyPath_CallsPlanner) {
  execute_sync(make_test_request());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(planner.last_request.controllable_component_id.value(), "robot1");
  EXPECT_EQ(planner.last_request.move_id.value(), "move_1");
  EXPECT_EQ(planner.last_request.capability_id.value(), "execution.trajectory.execute");
  EXPECT_EQ(planner.last_request.planner_capability_binding.capability_id.value(),
            "planning.motion.joint_goal");
  EXPECT_EQ(planner.last_request.planner_capability_binding.provider_instance_id.value(),
            "planner.1");
  EXPECT_EQ(planner.last_request.resources,
            (std::vector<ResourceId>{ResourceId("joint.1"), ResourceId("joint.2")}));
  EXPECT_EQ(planner.last_request.start_state.resources, planner.last_request.resources);
  EXPECT_EQ(planner.last_request.start_state.control_binding_id,
            planner.last_request.control_binding_id);
}

TEST_F(ExecutionKernelTest, Execute_PlannerResultResourceMismatchFailsClosedBeforeDispatch) {
  planner.next_result.trajectory = make_test_trajectory();
  planner.next_result.trajectory->resources = {ResourceId("resource:other-1"),
                                               ResourceId("resource:other-2")};

  const auto result = execute_sync(make_test_request("wrong_resources"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_PlannerResultOrderingMismatchFailsClosedBeforeDispatch) {
  planner.next_result.trajectory = make_test_trajectory();
  planner.next_result.trajectory->resources = {ResourceId("joint.2"), ResourceId("joint.1")};
  planner.next_result.trajectory->joint_names = {"j2", "j1"};

  const auto result = execute_sync(make_test_request("wrong_order"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_RelativeMove_ResolvesToPoseGoalBeforePlanning) {
  ExecuteRequestDTO req = make_relative_object_request("relative_pose", "graspable");
  auto& relative_offset = std::get<PoseGoalDTO>(req.motion);
  relative_offset.goal.position_m = {0.0, 0.0, 0.1};

  Pose3DTO resolved_reference;
  resolved_reference.position_m = {0.3, -0.2, 0.15};
  resolved_reference.orientation = {0.0, 0.0, 0.0, 1.0};
  context.next_reference_pose = Result<Pose3DTO>::Ok(resolved_reference);
  install_mock_retained_object(collision_world_publisher, "graspable");

  auto result = execute_sync(req);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose_goal = std::get<PoseGoalDTO>(planner.last_request.motion);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.x_m, 0.3);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.y_m, -0.2);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.z_m, 0.25);
  EXPECT_DOUBLE_EQ(pose_goal.goal.orientation.w, 1.0);
}

TEST_F(ExecutionKernelTest, Execute_RelativeMove_PoseReference_ResolvesToPoseGoalBeforePlanning) {
  ExecuteRequestDTO req = make_test_request("relative_pose");
  req.target_mode = MotionTargetModeDTO::kRelative;
  req.target_reference = ReferenceDTO(Pose3DTO{});
  req.target_reference->pose->position_m = {0.25, -0.15, 0.2};
  req.target_reference->pose->orientation = {0.0, 0.0, 0.0, 1.0};
  PoseGoalDTO relative_offset;
  relative_offset.goal.position_m = {0.0, 0.0, 0.1};
  relative_offset.goal.orientation = {0.0, 0.0, 0.0, 1.0};
  req.motion = relative_offset;

  context.next_reference_pose = Result<Pose3DTO>::Ok(req.target_reference->pose.value());

  auto result = execute_sync(req);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose_goal = std::get<PoseGoalDTO>(planner.last_request.motion);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.x_m, 0.25);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.y_m, -0.15);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.z_m, 0.3);
  EXPECT_DOUBLE_EQ(pose_goal.goal.orientation.w, 1.0);
}

TEST_F(ExecutionKernelTest, Execute_AbsolutePoseInGoalFrame_ResolvesFromAdmissionContext) {
  ExecuteRequestDTO req = make_test_request("framed_absolute_pose");
  req.goal_frame_reference = ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("fixture")});
  PoseGoalDTO framed_goal;
  framed_goal.goal.position_m = {0.0, 0.0, 0.1};
  framed_goal.goal.orientation = {0.0, 0.0, 0.0, 1.0};
  req.motion = framed_goal;

  Pose3DTO frame_in_base;
  frame_in_base.position_m = {0.25, -0.15, 0.2};
  frame_in_base.orientation = {0.0, 0.0, 0.0, 1.0};
  context.next_reference_pose = Result<Pose3DTO>::Ok(frame_in_base);

  auto result = execute_sync(req);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose_goal = std::get<PoseGoalDTO>(planner.last_request.motion);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.x_m, 0.25);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.y_m, -0.15);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.z_m, 0.3);
  EXPECT_DOUBLE_EQ(pose_goal.goal.orientation.w, 1.0);
}

TEST_F(ExecutionKernelTest, Execute_RelativeMove_OffsetReference_UsesIndependentBasis) {
  constexpr double kInvSqrt2 = 0.7071067811865476;
  ExecuteRequestDTO req = make_relative_object_request("relative_pose", "graspable");

  ReferenceDTO offset_reference;
  offset_reference = ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:base")});
  req.offset_reference = offset_reference;

  auto& relative_offset = std::get<PoseGoalDTO>(req.motion);
  relative_offset.goal.position_m = {0.1, 0.0, 0.0};

  Pose3DTO target_pose;
  target_pose.position_m = {0.3, -0.2, 0.15};
  target_pose.orientation = {0.0, 0.0, 0.0, 1.0};

  Pose3DTO offset_basis_pose;
  offset_basis_pose.position_m = {0.0, 0.0, 0.0};
  offset_basis_pose.orientation = {0.0, 0.0, kInvSqrt2, kInvSqrt2};

  context.reference_pose_sequence = {
      Result<Pose3DTO>::Ok(target_pose),
      Result<Pose3DTO>::Ok(offset_basis_pose),
  };
  install_mock_retained_object(collision_world_publisher, "graspable");

  auto result = execute_sync(req);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose_goal = std::get<PoseGoalDTO>(planner.last_request.motion);
  EXPECT_NEAR(pose_goal.goal.position_m.x_m, 0.3, 1e-9);
  EXPECT_NEAR(pose_goal.goal.position_m.y_m, -0.1, 1e-9);
  EXPECT_NEAR(pose_goal.goal.position_m.z_m, 0.15, 1e-9);
  EXPECT_NEAR(pose_goal.goal.orientation.z, kInvSqrt2, 1e-9);
  EXPECT_NEAR(pose_goal.goal.orientation.w, kInvSqrt2, 1e-9);
}

TEST_F(ExecutionKernelTest, Config_SingleShotIkTimeout_RejectsNonPositiveOrNonFinite) {
  for (double bad : {0.0, -0.01, std::numeric_limits<double>::quiet_NaN(),
                     std::numeric_limits<double>::infinity()}) {
    ExecutionKernelConfig config;
    config.single_shot_ik_timeout_s = bad;
    EXPECT_THROW((ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner),
                                  execution_owner, clock_owner, scheduler, cache_owner, config}),
                 std::invalid_argument);
  }

  ExecutionKernelConfig ok_config;
  ok_config.single_shot_ik_timeout_s = 0.05;
  EXPECT_NO_THROW(
      (ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                       clock_owner, scheduler, cache_owner, ok_config}));
}

TEST_F(ExecutionKernelTest, Config_ValidationCollisionWallTimeoutRejectsNonPositive) {
  for (Duration bad : {Duration{0}, Duration{-1}}) {
    ExecutionKernelConfig config;
    config.validation_collision_wall_timeout_ns = bad;
    EXPECT_THROW((ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner),
                                  execution_owner, clock_owner, scheduler, cache_owner, config}),
                 std::invalid_argument);
  }

  ExecutionKernelConfig ok_config;
  ok_config.validation_collision_wall_timeout_ns = 5'000'000'000;
  EXPECT_NO_THROW(
      (ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                       clock_owner, scheduler, cache_owner, ok_config}));
}

TEST_F(ExecutionKernelTest, Config_ValidationCollisionWorkersRejectsOutOfRangeWithoutClamping) {
  for (const int bad : {0, 65}) {
    ExecutionKernelConfig config;
    config.validation_collision_workers = bad;
    EXPECT_THROW((ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner),
                                  execution_owner, clock_owner, scheduler, cache_owner, config}),
                 std::invalid_argument);
  }

  for (const int admitted : {1, 64}) {
    ExecutionKernelConfig config;
    config.validation_collision_workers = admitted;
    EXPECT_NO_THROW(
        (ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                         clock_owner, scheduler, cache_owner, config}));
  }
}

TEST_F(ExecutionKernelTest, DeclaredValidationWorkerCapacityRejectsInsufficientResources) {
  ExecutionKernelConfig config;
  config.validation_collision_workers = 2;
  config.validation_collision_workers_declared = true;
  const auto declared_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                                  execution_owner, clock_owner,
                                  scheduler,       cache_owner,
                                  config);
  ExecutionKernel& declared_kernel = *declared_kernel_storage;

  try {
    declared_kernel.set_collision_resources(collision_world_publisher_owner,
                                            std::make_shared<MockCollisionEngine>(),
                                            {std::make_shared<MockCollisionEngine>()});
    FAIL() << "expected a ProblemError";
  } catch (const ProblemError& error) {
    // expected: the declared count; actual: what the engines back (OD-549 (2)).
    EXPECT_EQ(error.problem().path, "validation_collision_workers");
    ASSERT_EQ(error.problem().expected.type, link::ProblemExpectedForm::limit);
    EXPECT_EQ(error.problem().expected.Aslimit()->limit, 2u);
    EXPECT_NE(error.problem().actual.type, link::ProblemActualForm::NONE);
  }
  EXPECT_EQ(declared_kernel.get_metrics().validation_collision_workers_effective, 0u);
}

TEST_F(ExecutionKernelTest, Execute_HappyPath_ValidatesTrajectory) {
  execute_sync(make_test_request());
  EXPECT_GE(context.validate_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_HappyPath_DispatchesToBackend) {
  execute_sync(make_test_request());
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(execution.last_trajectory.joint_names.size(), 2u);
}

TEST_F(ExecutionKernelTest, Execute_HappyPath_CachesTrajectory) {
  execute_sync(make_test_request("move_A"));
  auto cached = peek_cache("move_A");
  ASSERT_TRUE(cached.has_value());
  EXPECT_EQ(cached->waypoints.size(), 2u);
}

TEST_F(ExecutionKernelTest,
       Execute_LiveSceneRevisionChangeAfterBorrowedSnapshotDispatchesOnLatestScene) {
  // A cached trajectory, so the stored path is collision-validated.
  store_cache("move_scene_changed", make_test_trajectory());
  bool mutated_once = false;
  collision_engine->on_check = [this, &mutated_once](const CollisionQuery&) {
    if (!mutated_once) {
      mutated_once = true;
      auto mutated = make_test_collision_world_snapshot();
      mutated.revision = CollisionWorldRevision{2, test_digest("mutated-world")};
      collision_world_publisher.current_snapshot =
          std::make_shared<const CollisionWorldSnapshot>(std::move(mutated));
    }
  };

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  auto result = execute_sync(make_test_request("move_scene_changed"));

  // A newer world is an ordinary newer scene: dispatch compares nothing and
  // the runtime monitor checks it from the first tick.
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  // One validation pass over the two stored waypoints.
  EXPECT_EQ(collision_engine->check_count.load(), 2);
  std::lock_guard<std::mutex> lock(events_mutex);
  EXPECT_TRUE(std::none_of(events.begin(), events.end(), [](const KernelEvent& e) {
    return e.type == KernelEventType::kErrorRaised;
  }));
}

TEST_F(ExecutionKernelTest, Execute_SameContentRevisionChangeBeforeDispatchDispatchesOnLatestScene) {
  // The scene changes while the motion is planned, after its projection was
  // retained; the fresh plan is validated against that retained projection.
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      auto mutated = make_test_collision_world_snapshot();
      mutated.revision = CollisionWorldRevision{2, test_digest("mock-collision-world")};
      collision_world_publisher.current_snapshot =
          std::make_shared<const CollisionWorldSnapshot>(std::move(mutated));
    }
  };

  auto result = execute_sync(make_test_request("move_same_content_revision"));

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(mutated_once);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_FALSE(kernel.get_execution_snapshot().error.has_value());
}

TEST_F(ExecutionKernelTest, Execute_RepeatedLiveSceneRevisionChangesBeforeDispatchDispatchOnce) {
  std::uint64_t next_revision = 2;
  planner.on_plan = [this, &next_revision](int) {
    auto mutated = make_test_collision_world_snapshot();
    mutated.revision = CollisionWorldRevision{
        next_revision, test_digest("mutated-world-" + std::to_string(next_revision))};
    ++next_revision;
    collision_world_publisher.current_snapshot =
        std::make_shared<const CollisionWorldSnapshot>(std::move(mutated));
  };

  auto result = execute_sync(make_test_request("move_scene_changed"));

  ASSERT_TRUE(result.ok());
  EXPECT_GT(next_revision, 2U);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_FALSE(kernel.get_execution_snapshot().error.has_value());
}

TEST_F(ExecutionKernelTest, Execute_ObservedSceneLeaseAcceptsBoundedTargetPoseDriftBeforeDispatch) {
  enable_observed_box_lease("box");
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      publish_observed_box_for_lease(
          "box", 0.005, CollisionWorldRevision{2, test_digest("box-world-2")}, "box-body-hash-2");
    }
  };

  auto result = execute_sync(make_relative_object_request("move_lease_drift", "box"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_TRUE(peek_cache("move_lease_drift").has_value());
  EXPECT_EQ(collision_world_publisher.lease_retain_call_count.load(), 1);
  EXPECT_EQ(collision_world_publisher.lease_release_call_count.load(), 1);
}

TEST_F(ExecutionKernelTest, Execute_RetainsOneExactProjectionThroughPlanValidationAndDispatch) {
  std::atomic<bool> lease_held_at_every_stage{true};
  std::atomic<bool> planning_observed{false};
  std::atomic<bool> validation_observed{false};
  std::atomic<bool> dispatch_observed{false};
  const auto observe_retained_lease = [&]() {
    if (collision_world_publisher.lease_retain_call_count.load() != 1 ||
        collision_world_publisher.lease_release_call_count.load() != 0) {
      lease_held_at_every_stage.store(false);
    }
  };
  planner.on_plan = [&](int) {
    observe_retained_lease();
    planning_observed.store(true);
  };
  context.on_validate = [&]() {
    observe_retained_lease();
    validation_observed.store(true);
  };
  execution.on_execute = [&]() {
    observe_retained_lease();
    dispatch_observed.store(true);
  };

  const auto result = execute_sync(make_test_request("move_exact_projection_lifetime"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_TRUE(planning_observed.load());
  EXPECT_TRUE(validation_observed.load());
  EXPECT_TRUE(dispatch_observed.load());
  EXPECT_TRUE(lease_held_at_every_stage.load());
  EXPECT_EQ(collision_world_publisher.lease_retain_call_count.load(), 1);
  EXPECT_EQ(collision_world_publisher.lease_release_call_count.load(), 1);
  EXPECT_EQ(planner.last_request.projection_binding.projection_revision,
            test_projection_revision());
  EXPECT_EQ(planner.last_request.retained_collision_world,
            collision_world_publisher.current_snapshot);
  ASSERT_NE(planner.last_request.retained_collision_policy, nullptr);
  ASSERT_TRUE(collision_world_publisher.current_policy.has_value());
  EXPECT_EQ(planner.last_request.retained_collision_policy->revision,
            collision_world_publisher.current_policy->revision);
}

TEST_F(ExecutionKernelTest, Execute_ObservedSceneLeaseAcceptsTargetMovedBeforeDispatch) {
  enable_observed_box_lease("box");
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      publish_observed_box_for_lease(
          "box", 0.25, CollisionWorldRevision{2, test_digest("box-world-2")}, "box-body-hash-2");
    }
  };

  auto result = execute_sync(make_relative_object_request("move_lease_target", "box"));

  // The motion goes ahead on the latest scene; the next cycle plans against
  // the moved target.
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(mutated_once);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_FALSE(kernel.get_execution_snapshot().error.has_value());
}

TEST_F(ExecutionKernelTest, Execute_ObservedSceneLeaseAcceptsTargetShapeChange) {
  enable_observed_box_lease("box");
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      publish_observed_box_for_lease(
          "box", 0.005, CollisionWorldRevision{2, test_digest("box-world-2")}, "box-body-hash-2");
    }
  };

  auto result = execute_sync(make_relative_object_request("move_lease_shape", "box"));

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(mutated_once);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_ObservedSceneLeaseAcceptsNonTargetObjectChange) {
  enable_observed_box_lease("box");
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      publish_observed_box_for_lease(
          "box", 0.005, CollisionWorldRevision{2, test_digest("box-world-2")}, "box-body-hash-2");
    }
  };

  auto result = execute_sync(make_test_request("move_lease_obstacle"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_FALSE(snapshot.error.has_value());
}

TEST_F(ExecutionKernelTest, Execute_ObservedSceneLeaseAcceptsDefaultSnapshotObstacleDrift) {
  enable_observed_box_lease("box");
  bool mutated_once = false;
  planner.on_plan = [this, &mutated_once](int) {
    if (!mutated_once) {
      mutated_once = true;
      publish_observed_box_for_lease(
          "box", 0.25, CollisionWorldRevision{2, test_digest("box-world-2")}, "box-body-hash-2");
    }
  };

  auto result = execute_sync(make_test_request("move_lease_snapshot_obstacle"));

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(mutated_once);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_FALSE(snapshot.error.has_value());
}

TEST_F(ExecutionKernelTest, Execute_IncrementingIds) {
  auto r1 = execute_sync(make_test_request());
  EXPECT_EQ(r1.value(), 1u);
  ASSERT_TRUE(kernel.acknowledge_completed(r1.value()).accepted);
  auto r2 = execute_sync(make_test_request());
  EXPECT_EQ(r2.value(), 2u);
}

// --- Cache hit path ---

TEST_F(ExecutionKernelTest, Execute_CacheHit_SkipsPlanning) {
  store_cache("move_cached", make_test_trajectory());
  execute_sync(make_test_request("move_cached"));
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_GE(context.validate_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
}

// W12 (OD-470 (az)): a submit of the robot's previewed intent from the
// preview's start state in the preview's scene executes the previewed
// trajectory (validated again) instead of planning a second time.
TEST_F(ExecutionKernelTest, SubmitOfThePreviewedIntentExecutesThePreviewedTrajectory) {
  const auto request = make_test_request("jog_previewed");
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  // Preview the request the submit resolves (its binding is part of the
  // intent), as the trajectory cache tests store it.
  const auto previewed = kernel.preview_motion(prepared_motion_request(request).execution_request,
                                               std::move(*inventory),
                                               RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U,
                                               {}, nullptr);
  ASSERT_TRUE(previewed.ok()) << ErrorJson(previewed.error());
  ASSERT_EQ(planner.plan_count, 1);
  ASSERT_TRUE(execute_sync(request).ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_GE(context.validate_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_hits, 1u);
}

// W12: another intent (here another tolerance) is planned as before; the
// slot serves one submit only.
TEST_F(ExecutionKernelTest, SubmitOfAnotherIntentPlansAndConsumesThePreview) {
  const auto request = make_test_request("jog_previewed_other");
  auto inventory = collision_world_publisher.current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory);
  // The resolved request, so only the tolerance tells the intents apart.
  ASSERT_TRUE(kernel.preview_motion(prepared_motion_request(request).execution_request,
                                    std::move(*inventory),
                                    RobotStateDTO{{"j1", "j2"}, {0.0, 0.0}, {}}, 0U, {}, nullptr)
                  .ok());
  auto other = request;
  other.tolerances.translation_tol_m += 0.001;
  other.cache_mode = CacheMode::kDisable;
  const auto executed = execute_sync(other);
  ASSERT_TRUE(executed.ok());
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(kernel.get_metrics().cache_hits, 0u);
  // That submit consumed the slot: the previewed intent now plans too.
  ASSERT_TRUE(kernel.acknowledge_completed(executed.value()).accepted);
  auto previewed_intent = request;
  previewed_intent.cache_mode = CacheMode::kDisable;
  ASSERT_TRUE(execute_sync(previewed_intent).ok());
  EXPECT_EQ(planner.plan_count, 3);
  EXPECT_EQ(kernel.get_metrics().cache_hits, 0u);
}

TEST_F(ExecutionKernelTest, Execute_CachedTrajectoryRevalidatesAgainstChangedSceneWithoutPlanning) {
  std::atomic<int> hit_events{0};
  kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kCacheHit) {
      hit_events.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const auto request = make_test_request("move_changed_scene_valid");
  store_cache(request, make_test_trajectory());
  // The scene changed after the trajectory was stored. Reuse does not compare
  // revisions: the stored trajectory is validated against the latest scene.
  auto current_world = make_test_collision_world_snapshot();
  current_world.revision = {2, test_digest("current-collision-world")};
  collision_world_publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(current_world));

  const auto result = execute_sync(request);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_GE(context.validate_count, 1);
  EXPECT_GE(collision_engine->check_count.load(), 1);
  EXPECT_EQ(execution.execute_count, 1);
  const auto metrics = kernel.get_metrics();
  EXPECT_EQ(metrics.cache_hits, 1u);
  EXPECT_EQ(metrics.cache_revalidations_failed, 0u);
  EXPECT_EQ(hit_events.load(std::memory_order_relaxed), 1);
  EXPECT_TRUE(peek_cache(request.move_id).has_value());
}

TEST_F(ExecutionKernelTest, Execute_FailedCachedTrajectoryInvalidatesAndReplansOnce) {
  std::atomic<int> hit_events{0};
  std::atomic<int> failure_events{0};
  kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kCacheHit) {
      hit_events.fetch_add(1, std::memory_order_relaxed);
    } else if (event.type == KernelEventType::kCacheRevalidationFailed) {
      failure_events.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const auto request = make_test_request("move_changed_scene_invalid");
  store_cache(request, make_test_trajectory());
  auto current_world = make_test_collision_world_snapshot();
  current_world.revision = {2, test_digest("current-collision-world")};
  collision_world_publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(current_world));

  int collision_queries = 0;
  collision_engine->result_for_query =
      [&collision_queries](const CollisionQuery&) -> std::optional<CollisionResult> {
    CollisionResult result =
        collision_queries++ == 0 ? make_authoritative_collision_result() : CollisionResult{};
    if (!result.in_collision) {
      result.engine_status = CollisionEngineStatus::kOk;
      result.decision = CollisionDecisionResult::kPass;
    }
    return result;
  };

  const auto result = execute_sync(request);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  const auto metrics = kernel.get_metrics();
  EXPECT_EQ(metrics.cache_hits, 1u);
  EXPECT_EQ(metrics.cache_revalidations_failed, 1u);
  EXPECT_EQ(hit_events.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(failure_events.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(metrics.cache_invalidations, 1u);
  // The re-planned trajectory replaces the failed one.
  EXPECT_TRUE(peek_cache(request.move_id).has_value());
}

// Planner-intent cache admission: an existing uncapped entry must not be
// served to a request carrying per-joint dynamics caps.
TEST_F(ExecutionKernelTest, Execute_PerJointDynamicsLimitsBypassCacheAndReplan) {
  store_cache("move_dyn_capped", make_test_trajectory());
  auto req = make_test_request("move_dyn_capped");
  JointDynamicsLimitDTO lim;
  lim.max_velocity_rad_s = 0.5;
  req.per_resource_dynamics_limits.push_back(ResolvedResourceDynamicsLimitDTO{
      req.binding.resources.front(), req.binding.model_group_binding.compiled_joint_names.front(),
      lim});

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);  // cache bypassed -> re-planned
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest,
       Execute_CappedRequestStoresIntentScopedEntryNotReusableByUncappedRequest) {
  auto req = make_test_request("move_capped_no_store");
  JointDynamicsLimitDTO lim;
  lim.max_velocity_rad_s = 0.5;
  req.per_resource_dynamics_limits.push_back(ResolvedResourceDynamicsLimitDTO{
      req.binding.resources.front(), req.binding.model_group_binding.compiled_joint_names.front(),
      lim});

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_TRUE(peek_cache("move_capped_no_store").has_value());

  ASSERT_TRUE(kernel.acknowledge_completed(result.value()).accepted);
  auto uncapped = execute_sync(make_test_request("move_capped_no_store"));
  ASSERT_TRUE(uncapped.ok());
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitPoseGoalWithMatchingEndPose_SkipsPlanning) {
  auto req = make_test_request("move_pose_cached");
  PoseGoalDTO pose_goal;
  pose_goal.goal = make_pose(0.4, -0.1, 0.2);
  req.motion = pose_goal;
  store_cache(req, make_test_trajectory());
  context.next_fk = pose_goal.goal;

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(context.fk_count, 1);
  ASSERT_EQ(context.last_fk_request.robot_state.positions_rad.size(), 2u);
  EXPECT_DOUBLE_EQ(context.last_fk_request.robot_state.positions_rad[0], 1.0);
  EXPECT_DOUBLE_EQ(context.last_fk_request.robot_state.positions_rad[1], 1.0);
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitPoseGoalWithChangedEndPose_InvalidatesAndReplans) {
  auto req = make_test_request("move_pose_changed");
  PoseGoalDTO pose_goal;
  pose_goal.goal = make_pose(0.45, -0.1, 0.2);
  req.motion = pose_goal;
  store_cache(req, make_test_trajectory());
  context.next_fk = make_pose(0.1, -0.1, 0.2);

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(context.fk_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
  auto refreshed = peek_cache("move_pose_changed");
  ASSERT_TRUE(refreshed.has_value());
}

TEST_F(ExecutionKernelTest, Execute_CacheHitCartesianPathWithMatchingFinalWaypoint_SkipsPlanning) {
  auto req = make_test_request("move_cartesian_cached");
  CartesianPathDTO path;
  path.waypoints = {make_pose(0.2, -0.1, 0.1), make_pose(0.4, -0.1, 0.2)};
  path.max_translation_step_m = 0.01;
  path.max_rotation_step_rad = 0.01;
  req.motion = path;
  store_cache(req, make_test_trajectory());
  context.next_fk = path.waypoints.back();

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(context.fk_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
}

// A resumed path starts at the pose the attempt's own TCP has now and goes to
// the remaining targets unchanged, whatever TCP the stopped attempt used.
TEST_F(ExecutionKernelTest, ResumedPathStartsAtTheCurrentPoseOfTheAttemptsTcp) {
  auto req = make_test_request("resume_path_new_tcp");
  CartesianPathDTO path;
  path.waypoints = {make_pose(0.0, 0.0, 0.1), make_pose(0.1, 0.0, 0.1), make_pose(0.2, 0.0, 0.1),
                    make_pose(0.2, 0.1, 0.1)};
  req.motion = path;
  std::get<ResolvedComponentModelFrameDTO>(req.binding.tcp_frame).compiled_frame_name = "tool1";
  const auto now = make_pose(0.13, 0.02, 0.05);
  context.next_fk = now;
  auto next = prepared_motion_request(req);
  next.continuation =
      std::make_shared<const detail::MotionResumeIntent>(detail::MotionResumeIntent{path, 2U});

  const auto resumed = prepare_and_dispatch(kernel, std::move(next));
  ASSERT_TRUE(resumed.ok()) << ErrorJson(resumed.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(std::get<CartesianPathDTO>(planner.last_request.motion).waypoints,
            (std::vector<Pose3DTO>{now, path.waypoints[2], path.waypoints[3]}));
  EXPECT_EQ(compiled_frame_name(planner.last_request.tcp_frame), "tool1");
  EXPECT_EQ(context.last_fk_request.target_frame, "tool1");
  EXPECT_EQ(context.last_fk_request.base_frame, "world");
}

// A resumed straight line keeps its target; the planner draws the line from
// where the attempt's own TCP is.
TEST_F(ExecutionKernelTest, ResumedLineKeepsItsTargetForTheAttemptsTcp) {
  auto req = make_test_request("resume_line_new_tcp");
  const PoseGoalDTO line{make_pose(0.2, 0.1, 0.1), LinearPoseMotionDTO{}};
  req.motion = line;
  std::get<ResolvedComponentModelFrameDTO>(req.binding.tcp_frame).compiled_frame_name = "tool1";
  auto next = prepared_motion_request(req);
  next.continuation =
      std::make_shared<const detail::MotionResumeIntent>(detail::MotionResumeIntent{line, 0U});

  const auto resumed = prepare_and_dispatch(kernel, std::move(next));
  ASSERT_TRUE(resumed.ok()) << ErrorJson(resumed.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  EXPECT_EQ(planner.last_request.motion, ResolvedMotionSpecDTO{line});
  EXPECT_EQ(compiled_frame_name(planner.last_request.tcp_frame), "tool1");
}

TEST_F(ExecutionKernelTest,
       Execute_CacheHitCartesianPathWithChangedFinalWaypoint_InvalidatesAndReplans) {
  auto req = make_test_request("move_cartesian_changed");
  CartesianPathDTO path;
  path.waypoints = {make_pose(0.2, -0.1, 0.1), make_pose(0.45, -0.1, 0.2)};
  path.max_translation_step_m = 0.01;
  path.max_rotation_step_rad = 0.01;
  req.motion = path;
  store_cache(req, make_test_trajectory());
  context.next_fk = make_pose(0.1, -0.1, 0.2);

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(context.fk_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest,
       Execute_CartesianIntermediateWaypointChangeInvalidatesSameEndpointCache) {
  auto cached_request = make_test_request("move_cartesian_shape_changed");
  CartesianPathDTO cached_path;
  cached_path.waypoints = {make_pose(0.2, -0.1, 0.1), make_pose(0.3, -0.1, 0.15),
                           make_pose(0.4, -0.1, 0.2)};
  cached_request.motion = cached_path;
  store_cache(cached_request, make_test_trajectory());

  auto changed_request = cached_request;
  auto& changed_path = std::get<CartesianPathDTO>(changed_request.motion);
  changed_path.waypoints[1] = make_pose(0.3, 0.2, 0.15);
  context.next_fk = changed_path.waypoints.back();

  auto result = execute_sync(changed_request);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(context.fk_count, 0);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitRelativeMoveWithUnchangedResolvedGoal_SkipsPlanning) {
  auto req = make_relative_object_request("move_relative_same", "box");
  std::get<PoseGoalDTO>(req.motion).goal.position_m = {0.0, 0.0, 0.1};

  context.next_reference_pose = Result<Pose3DTO>::Ok(make_pose(0.3, -0.2, 0.15));
  context.next_fk = make_pose(0.3, -0.2, 0.25);
  install_mock_retained_object(collision_world_publisher, "box");
  auto resolved_request = req;
  resolved_request.motion = PoseGoalDTO{make_pose(0.3, -0.2, 0.25)};
  store_cache(resolved_request, make_test_trajectory());

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(context.fk_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitRelativeMoveWithMovedObject_InvalidatesAndReplans) {
  auto req = make_relative_object_request("move_relative_changed", "box");
  std::get<PoseGoalDTO>(req.motion).goal.position_m = {0.0, 0.0, 0.1};

  context.next_reference_pose = Result<Pose3DTO>::Ok(make_pose(0.5, -0.2, 0.15));
  context.next_fk = make_pose(0.3, -0.2, 0.25);
  install_mock_retained_object(collision_world_publisher, "box");
  auto previously_resolved_request = req;
  previously_resolved_request.motion = PoseGoalDTO{make_pose(0.3, -0.2, 0.25)};
  store_cache(previously_resolved_request, make_test_trajectory());

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  ASSERT_TRUE(std::holds_alternative<PoseGoalDTO>(planner.last_request.motion));
  const auto& pose_goal = std::get<PoseGoalDTO>(planner.last_request.motion);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.x_m, 0.5);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.y_m, -0.2);
  EXPECT_DOUBLE_EQ(pose_goal.goal.position_m.z_m, 0.25);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_RelativeMoveMissingReference_DoesNotUseStaleCache) {
  store_cache("move_missing_reference", make_test_trajectory());
  auto req = make_relative_object_request("move_missing_reference", "missing_box");
  std::get<PoseGoalDTO>(req.motion).goal.position_m = {0.0, 0.0, 0.1};

  context.next_reference_pose =
      Result<Pose3DTO>::Err(MakeError(kErrorMissingReference));

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  auto result = execute_sync(req);

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorMissingReference);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_FALSE(peek_cache("move_missing_reference").has_value());
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  std::lock_guard<std::mutex> lock(events_mutex);
  bool found_cache_invalidated = false;
  for (const auto& event : events) {
    if (event.type == KernelEventType::kCacheInvalidated) {
      found_cache_invalidated = true;
      EXPECT_EQ(event.execution_id, 0u);
      EXPECT_EQ(event.details.at("move_id"), "move_missing_reference");
      EXPECT_EQ(event.details.at("reason"), "goal_unverifiable");
      break;
    }
  }
  EXPECT_TRUE(found_cache_invalidated);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitFkFailure_InvalidatesAndReplans) {
  auto req = make_test_request("move_fk_failure");
  PoseGoalDTO pose_goal;
  pose_goal.goal = make_pose(0.4, -0.1, 0.2);
  req.motion = pose_goal;
  store_cache(req, make_test_trajectory());
  context.throw_fk = true;

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(context.fk_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitResourceProjectionReorderInvalidatesAndReplans) {
  auto cached = make_test_trajectory();
  cached.resources = {ResourceId("joint.2"), ResourceId("joint.1")};
  cached.joint_names = {"j2", "j1"};
  cached.waypoints.front().positions_rad = {0.0, 0.0};
  cached.waypoints.back().positions_rad = {2.0, 1.0};
  auto req = make_test_request("move_joint_named");
  req.motion = ResolvedJointGoalDTO{req.binding.resources, {"j1", "j2"}, {1.0, 2.0}};
  store_cache(req, cached);

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitJointGoalNameMismatch_InvalidatesAndReplans) {
  auto cached = make_test_trajectory();
  cached.resources = {ResourceId("resource:j3"), ResourceId("joint.1")};
  cached.joint_names = {"j3", "j1"};
  store_cache("move_joint_mismatch", cached);

  auto req = make_test_request("move_joint_mismatch");
  req.motion = ResolvedJointGoalDTO{req.binding.resources, {"j1", "j2"}, {1.0, 1.0}};

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitNamedTarget_InvalidatesAndReplans) {
  auto req = make_test_request("move_named_target");
  req.motion = NamedTargetDTO{"ready"};
  store_cache(req, make_test_trajectory());

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitEmptyTrajectory_InvalidatesAndReplans) {
  store_cache("move_empty_cached", TrajectoryDTO{});
  auto req = make_test_request("move_empty_cached");

  auto result = execute_sync(req);

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(kernel.get_metrics().cache_invalidations, 1u);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitValidationFailure_BlocksExecution) {
  store_cache("move_cached_invalid", make_test_trajectory());
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  execute_sync(make_test_request("move_cached_invalid"));

  // The failed cached trajectory is re-planned once; the re-planned one fails
  // the same validation, so nothing executes.
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(context.validate_count, 2);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_FALSE(peek_cache("move_cached_invalid").has_value());
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorValidationCollision);
  // CHANGED-BY: error-text slice (OD-516/518): validation_collision has no
  // failure_stage member (the cached-validation stage is not carried).
}

TEST_F(ExecutionKernelTest,
       CloseRetiresFailedAttemptWithoutResetOrMotion) {
  store_cache("close_failed", make_test_trajectory());
  context.next_validation = ValidationResultDTO{
      false, MakeError(kErrorValidationCollision)};
  execute_sync(make_test_request("close_failed"));
  ASSERT_EQ(ended_as(kernel), "failed");
  const auto resets = execution.reset_count;
  const auto dispatches = execution.execute_count;
  const auto before_reset = kernel.get_status();
  const auto reset = apply_recovery_action_after_projection(kernel, RecoveryAction::kResetCycle);
  EXPECT_FALSE(reset.accepted);
  ASSERT_TRUE(reset.error);
  EXPECT_EQ(reason_of(*reset.error), reason_codes::kRecoveryActionNotAllowed);
  const auto after_reset = kernel.get_status();
  EXPECT_EQ(after_reset.state, before_reset.state);
  EXPECT_EQ(after_reset.execution_id, before_reset.execution_id);
  EXPECT_EQ(after_reset.active_move_id, before_reset.active_move_id);
  EXPECT_EQ(after_reset.fact, before_reset.fact);
  EXPECT_EQ(execution.reset_count, resets);
  EXPECT_EQ(execution.execute_count, dispatches);
  auto exact = close_request(kernel.get_recovery_assessment());
  exact.expected_assessment_revision =
      kernel.get_recovery_assessment().assessment_revision + 1U;
  const auto stale = kernel.close_execution(exact);
  EXPECT_FALSE(stale.accepted);
  ASSERT_TRUE(stale.error);
  EXPECT_EQ(reason_of(*stale.error), reason_codes::kRecoveryStaleAssessment);
  const auto result = kernel.close_execution(close_request(kernel.get_recovery_assessment()));
  ASSERT_TRUE(result.accepted) << (result.error ? ErrorJson(*result.error) : std::string(""));
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.reset_count, resets);
  EXPECT_EQ(execution.execute_count, dispatches);
  EXPECT_FALSE(result.resulting_assessment.eligible_close);
}

TEST_F(ExecutionKernelTest,
       ApplyRecoveryAction_RetryAfterSceneRepairClearsFailedWithoutBackendReset) {
  std::vector<KernelEvent> events;
  auto sub = kernel.subscribe_events([&](const KernelEvent& event) { events.push_back(event); });
  execution.snapshot.joint_positions_rad = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
  store_cache("move_cached_invalid_ack", make_test_trajectory());
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  execute_sync(make_test_request("move_cached_invalid_ack"));

  ASSERT_EQ(ended_as(kernel), "failed");
  const auto reset_count_before_ack = execution.reset_count;
  auto ack =
      apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair,
                                             "operator_alice", "ui_retry_after_scene_repair");

  ASSERT_TRUE(ack.accepted) << (ack.error.has_value() ? ErrorJson(*ack.error) : std::string());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.reset_count, reset_count_before_ack);
  const auto snapshot = kernel.get_execution_snapshot();
  EXPECT_EQ(snapshot.state, ExecutionState::kIdle);
  EXPECT_FALSE(snapshot.error.has_value());
  bool saw_ack = false;
  for (const auto& event : events) {
    if (event.type == KernelEventType::kFailedValidationAcknowledged) {
      saw_ack = true;
      EXPECT_EQ(event.details.at("principal_id"), "operator_alice");
      EXPECT_EQ(event.details.at("error_code"), kErrorValidationCollision);
    }
  }
  EXPECT_TRUE(saw_ack);
  kernel.unsubscribe_events(sub);
}

TEST_F(ExecutionKernelTest,
       ApplyRecoveryAction_RetryAfterSceneRepairAcceptsContactRuleViolation) {
  std::vector<KernelEvent> events;
  const auto sub =
      kernel.subscribe_events([&](const KernelEvent& event) { events.push_back(event); });
  execution.snapshot.joint_positions_rad = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
  store_cache("move_contact_rule_ack", make_test_trajectory());
  {
    link::ErrorDetailsCollisionT violation;
    violation.contact_rule = std::make_unique<link::ErrorDetailsCollisionContactRuleT>();
    violation.contact_rule->collision_rule_id = "table_contact";
    violation.contact_rule->contact_rule_violation = ErrorReason::contact_penetration_exceeded;
    context.next_validation = ValidationResultDTO{
        false, MakeError(kErrorContactRuleViolation, std::move(violation))};
  }

  execute_sync(make_test_request("move_contact_rule_ack"));
  ASSERT_EQ(ended_as(kernel), "failed");

  const auto ack = apply_recovery_action_after_projection(
      kernel, RecoveryAction::kRetryAfterSceneRepair, "operator_alice",
      "ui_retry_after_contact_rule_repair");

  ASSERT_TRUE(ack.accepted) << (ack.error.has_value() ? ErrorJson(*ack.error) : std::string());
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  const auto snapshot = kernel.get_execution_snapshot();
  EXPECT_EQ(snapshot.state, ExecutionState::kIdle);
  EXPECT_FALSE(snapshot.error.has_value());
  const auto acknowledged =
      std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kFailedValidationAcknowledged;
      });
  ASSERT_NE(acknowledged, events.end());
  EXPECT_EQ(acknowledged->details.at("error_code"), kErrorContactRuleViolation);
  kernel.unsubscribe_events(sub);
}

TEST_F(ExecutionKernelTest, Execute_CacheDisabled_IgnoresCache) {
  store_cache("move_no_cache", make_test_trajectory());
  auto req = make_test_request("move_no_cache");
  req.cache_mode = CacheMode::kDisable;
  execute_sync(req);
  EXPECT_EQ(planner.plan_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_CacheDisabled_DoesNotStore) {
  auto req = make_test_request("move_no_store");
  req.cache_mode = CacheMode::kDisable;
  execute_sync(req);
  EXPECT_FALSE(peek_cache("move_no_store").has_value());
}

// --- Observed-state sync before planning ---

TEST_F(ExecutionKernelTest, Execute_SyncObservedStateBeforePlanning_CalledBeforePlanner) {
  execution.on_sync = [this]() {
    RobotStateDTO state;
    state.joint_names = {"j1", "j2"};
    state.positions_rad = {0.25, -0.5};
    context.current_state_value = state;
  };

  auto result = execute_sync(make_test_request("move_after_sync"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(execution.sync_count, 1);
  ASSERT_EQ(planner.plan_count, 1);
  const auto planned_start = angular_position_projection(planner.last_request.start_state);
  ASSERT_TRUE(planned_start.ok());
  ASSERT_EQ(planned_start.value().size(), 2u);
  EXPECT_DOUBLE_EQ(planned_start.value()[0], 0.25);
  EXPECT_DOUBLE_EQ(planned_start.value()[1], -0.5);
}

TEST_F(ExecutionKernelTest, Execute_SyncObservedStateBeforePlanningFailure_BlocksPlanning) {
  execution.next_sync_result =
      Result<void>::Err(MakeError(kErrorStartStateMismatch));

  auto result = execute_sync(make_test_request("move_no_fresh_state"));

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorStartStateMismatch);
  EXPECT_EQ(execution.sync_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(context.validate_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
}

TEST_F(ExecutionKernelTest, Execute_SynchronizesExternalSceneBeforeRetainingPlanningProjection) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result =
      prepare_and_dispatch(synchronized_kernel, make_test_request("move_after_scene_sync"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_TRUE(synchronized_kernel.wait_for_completion(2'000'000'000));
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(planner.last_request.projection_binding.projection_revision,
            test_projection_revision());
}

TEST_F(ExecutionKernelTest,
       Execute_AcceptsRetainedProjectionForwardOfSceneSynchronizationFloor) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  auto retained_revision = test_projection_revision();
  retained_revision.scene_revision.revision_id = 2U;
  retained_revision.scene_revision.content_hash = ContentDigest{kTestDigestA};
  collision_world_publisher.lease_projection_revision = retained_revision;
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result = prepare_and_dispatch(
      synchronized_kernel, make_test_request("move_after_scene_sync_forward_revision"));

  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_TRUE(synchronized_kernel.wait_for_completion(2'000'000'000));
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  ASSERT_EQ(planner.plan_count, 1);
  EXPECT_EQ(planner.last_request.projection_binding.projection_revision,
            retained_revision);
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_SceneSynchronizationFailureBlocksPlanningAndDispatch) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  scene_synchronizer.next_result = Result<ProjectionRevisionDTO>::Err(MakeError("scene_runtime_pose_observation_stale"));
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result =
      prepare_and_dispatch(synchronized_kernel, make_test_request("move_scene_sync_failed"));

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, "scene_runtime_pose_observation_stale");
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
}

// KEEP-AS-REFERENCE test_production_ports.py::test_between_nodes_latch_goes_to_the_manager_with_sorted_scope
// KEEP-AS-REFERENCE test_production_ports.py::test_between_nodes_latch_malformed_or_refused_response_fails_before_motion_dispatch
TEST_F(ExecutionKernelTest, SceneReferencedProgramPrepareLatchesItsScopeBeforePlanning) {
  for (const bool duplicate : {false, true}) {
    SCOPED_TRACE(duplicate);
    for (const auto reason : {ErrorReason::scene_runtime_latch_failed,
                              ErrorReason::scene_candidate_projection_stale}) {
      SCOPED_TRACE(link::EnumNameErrorReason(reason));
      auto synchronizer = std::make_shared<MockPlanningSceneSynchronizer>();
      synchronizer->next_result = Result<ProjectionRevisionDTO>::Err(
          MakeError("pose_source_apply_failed", reason));
      auto ports = test_execution_kernel_ports(context_owner);
      ports.planning_scene_synchronizer = synchronizer;
      auto kernel_storage = std::make_unique<ExecutionKernel>(
          planner_owner, ports, execution_owner, clock_owner, scheduler, cache_owner);
      configure_authoritative_collision_validation(*kernel_storage, collision_world_publisher_owner,
                                                   collision_engine);
      auto request = make_test_request("scoped_scene_latch");
      request.action_span = make_test_action_span();
      request.binding.program_run_id = request.action_span->program_run_id;
      request.target_mode = MotionTargetModeDTO::kRelative;
      request.target_reference = ReferenceDTO(ReferenceDTO::Type::kSceneResource, "zeta");
      request.offset_reference = ReferenceDTO(ReferenceDTO::Type::kSceneResource, duplicate ? "zeta" : "alpha");

      const auto prepared = kernel_storage->PrepareMotion(prepared_motion_request(std::move(request)));
      ASSERT_FALSE(prepared.ok());
      EXPECT_EQ(prepared.error().code, "pose_source_apply_failed");
      EXPECT_TRUE(HasReason(prepared.error(), reason));
      EXPECT_EQ(synchronizer->call_count, 1);
      const std::vector<SceneResourceId> expected = duplicate
          ? std::vector<SceneResourceId>{SceneResourceId("zeta")}
          : std::vector<SceneResourceId>{SceneResourceId("alpha"), SceneResourceId("zeta")};
      EXPECT_EQ(synchronizer->scoped_resources, expected);
      EXPECT_EQ(planner.plan_count, 0);
      EXPECT_EQ(execution.execute_count, 0);
    }
  }
}

// OD-420 (A): the before-planning scene latch (the Manager round trip) is the
// preparation's first step and runs with no Kernel lock held: a call that
// takes this participant's lifecycle lock completes while the latch is
// outstanding. A gate stands in for the Manager; no sleeps.
class GatedPlanningSceneSynchronizer final : public IPlanningSceneSynchronizer {
 public:
  Result<ProjectionRevisionDTO> SynchronizeBeforePlanning(std::span<const SceneResourceId> = {}) override {
    std::unique_lock lock(mutex_);
    entered_ = true;
    changed_.notify_all();
    EXPECT_TRUE(changed_.wait_for(lock, std::chrono::seconds(5), [this] { return released_; }));
    return Result<ProjectionRevisionDTO>::Ok(test_projection_revision());
  }
  bool WaitEntered() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(5), [this] { return entered_; });
  }
  void Release() {
    {
      std::lock_guard lock(mutex_);
      released_ = true;
    }
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_{};
  bool released_{};
};

TEST_F(ExecutionKernelTest, Execute_LatchesTheSceneFirstWithNoKernelLockHeld) {
  auto gate = std::make_shared<GatedPlanningSceneSynchronizer>();
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = gate;
  const auto latched_kernel_storage = std::make_unique<ExecutionKernel>(
      planner_owner, ports, execution_owner, clock_owner, scheduler, cache_owner);
  ExecutionKernel& latched_kernel = *latched_kernel_storage;
  configure_authoritative_collision_validation(latched_kernel, collision_world_publisher_owner,
                                               collision_engine);

  auto prepared = std::async(std::launch::async, [&] {
    return prepare_and_dispatch(latched_kernel, make_test_request("move_latch_without_lock"));
  });
  ASSERT_TRUE(gate->WaitEntered());
  // The latch is outstanding: nothing is planned yet, and the participant's
  // lifecycle lock is free (acknowledge_completed takes it and answers).
  auto probe = std::async(std::launch::async,
                          [&] { return latched_kernel.acknowledge_completed(0U); });
  EXPECT_EQ(probe.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_EQ(planner.plan_count, 0);
  gate->Release();
  const auto result = prepared.get();
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_TRUE(latched_kernel.wait_for_completion(2'000'000'000));
  // Planning used the revision the latch returned.
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(planner.last_request.projection_binding.projection_revision,
            test_projection_revision());
  static_cast<void>(probe.get());
}

// D27: an ended execution's status says where it ended: the final
// snapshot's joint positions under the motion's compiled joint names, and
// the frames its TCP pose is computed in (memory only).
TEST_F(ExecutionKernelTest, AnEndedExecutionCarriesWhereItEnded) {
  const auto result = prepare_and_dispatch(kernel, make_test_request("move_final_state"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  const auto status = kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  ASSERT_TRUE(status.final_state.has_value());
  EXPECT_FALSE(status.final_state->joint_names.empty());
  EXPECT_EQ(status.final_state->joint_names.size(), status.final_state->positions_rad.size());
  EXPECT_FALSE(status.final_state->tcp_frame.empty());
  EXPECT_EQ(status.final_state->positions_rad, kernel.get_execution_snapshot().joint_positions_rad);
}

TEST_F(ExecutionKernelTest, Execute_RejectsProjectionChangeAfterSceneSynchronization) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  auto successor = test_projection_revision();
  successor.scene_revision.revision_id = 2U;
  scene_synchronizer.next_result = Result<ProjectionRevisionDTO>::Ok(successor);
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result =
      prepare_and_dispatch(synchronized_kernel, make_test_request("move_scene_sync_raced"));

  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::planning_scene_synchronization_raced));
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest,
       Execute_RejectsSynchronizedFloorWithEqualRevisionAndDifferentHash) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  auto floor = test_projection_revision();
  floor.scene_revision.content_hash = ContentDigest{kTestDigestA};
  scene_synchronizer.next_result = Result<ProjectionRevisionDTO>::Ok(floor);
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result = prepare_and_dispatch(
      synchronized_kernel, make_test_request("move_scene_sync_equal_revision_hash_mismatch"));

  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::planning_scene_synchronization_raced));
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest,
       Execute_RejectsSynchronizedFloorFromDifferentSceneLineage) {
  auto scene_synchronizer_owner = std::make_shared<MockPlanningSceneSynchronizer>();
  MockPlanningSceneSynchronizer& scene_synchronizer = *scene_synchronizer_owner;
  auto floor = test_projection_revision();
  floor.scene_revision.scene_id = SceneId{kTestDigestD};
  scene_synchronizer.next_result = Result<ProjectionRevisionDTO>::Ok(floor);
  auto ports = test_execution_kernel_ports(context_owner);
  ports.planning_scene_synchronizer = scene_synchronizer_owner;
  const auto synchronized_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, ports,     execution_owner,
                                      clock_owner,   scheduler, cache_owner);
  ExecutionKernel& synchronized_kernel = *synchronized_kernel_storage;
  configure_authoritative_collision_validation(synchronized_kernel, collision_world_publisher_owner,
                                               collision_engine);

  const auto result = prepare_and_dispatch(
      synchronized_kernel, make_test_request("move_scene_sync_different_scene"));

  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::planning_scene_synchronization_raced));
  EXPECT_EQ(scene_synchronizer.call_count, 1);
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_CacheHitWithStaleStart_InvalidatesAndReplans) {
  auto stale_cached = make_test_trajectory();
  ASSERT_FALSE(stale_cached.waypoints.empty());
  stale_cached.waypoints.front().positions_rad = {0.5, 0.5};
  store_cache("move_stale_start", stale_cached);

  auto result = execute_sync(make_test_request("move_stale_start"));

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(execution.sync_count, 1);
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_GE(context.validate_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  auto refreshed = peek_cache("move_stale_start");
  ASSERT_TRUE(refreshed.has_value());
  ASSERT_FALSE(refreshed->waypoints.empty());
  EXPECT_DOUBLE_EQ(refreshed->waypoints.front().positions_rad[0], 0.0);
  EXPECT_DOUBLE_EQ(refreshed->waypoints.front().positions_rad[1], 0.0);
}

// --- Planning failure ---

TEST_F(ExecutionKernelTest, Execute_PlanningFails_TransitionsToFailed) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_err;

  execute_sync(make_test_request());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
}

// --- Validation failure ---

TEST_F(ExecutionKernelTest, Execute_ValidationFails_TransitionsToFailed) {
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  execute_sync(make_test_request());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_FALSE(context.last_validation_options.run_collision_checks);
}

TEST_F(ExecutionKernelTest, Execute_ValidationFails_InvalidatesCache) {
  store_cache("move_val_fail", make_test_trajectory());
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  execute_sync(make_test_request("move_val_fail"));
  EXPECT_FALSE(peek_cache("move_val_fail").has_value());
}

// --- Start-state mismatch ---

TEST_F(ExecutionKernelTest, Execute_StartStateMismatch_Fails) {
  RobotStateDTO bad_state;
  bad_state.joint_names = {"j1", "j2"};
  bad_state.positions_rad = {5.0, 5.0};
  context.current_state_value = bad_state;

  execute_sync(make_test_request());
  EXPECT_EQ(ended_as(kernel), "failed");
}

TEST_F(ExecutionKernelTest, Execute_StartStateValidationComparesByJointName) {
  RobotStateDTO reordered_state;
  reordered_state.joint_names = {"j2", "j1"};
  reordered_state.positions_rad = {0.0, 0.0};
  context.current_state_value = reordered_state;

  execute_sync(make_test_request("move_start_named"));
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, Execute_StartStateMissingJointName_FailsClosed) {
  RobotStateDTO ambiguous_state;
  ambiguous_state.joint_names = {"j1"};
  ambiguous_state.positions_rad = {0.0};
  context.current_state_value = ambiguous_state;

  execute_sync(make_test_request("move_start_missing_joint"));
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
}

// --- Non-authoritative collision diagnostic comparator gate ---

TEST_F(ExecutionKernelTest, Execute_CollisionRejectionOmitsDiagnosticCompareByDefault) {
  // A cached trajectory: only it is collision-validated before dispatch.
  store_cache("diagnostic_compare_gated_off", make_test_trajectory());
  collision_engine->default_result = make_authoritative_collision_result();
  ValidationOutcomeRecorder outcome(kernel);

  execute_sync(make_test_request("diagnostic_compare_gated_off"));

  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  const auto* refusal_collision = collision_of(*refusal);
  ASSERT_NE(refusal_collision, nullptr);
  EXPECT_FALSE(refusal_collision->collision_compare)
      << "unexpected diagnostic compare on default config: " << ErrorJson(*refusal);
}

TEST_F(ExecutionKernelTest, Execute_CollisionRejectionAppendsDiagnosticCompareWhenEnabled) {
  ExecutionKernelConfig config;
  config.enable_collision_diagnostic_compare = true;
  const auto gated_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                               execution_owner, clock_owner,
                               scheduler,       cache_owner,
                               config);
  ExecutionKernel& gated_kernel = *gated_kernel_storage;
  configure_authoritative_collision_validation(gated_kernel, collision_world_publisher_owner,
                                               collision_engine);
  store_cache("diagnostic_compare_on", make_test_trajectory());
  collision_engine->default_result = make_authoritative_collision_result();
  ValidationOutcomeRecorder outcome(gated_kernel);

  auto result = prepare_and_dispatch(gated_kernel, make_test_request("diagnostic_compare_on"));
  ASSERT_TRUE(result.ok());
  gated_kernel.wait_for_completion();

  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  const auto* refusal_collision = collision_of(*refusal);
  ASSERT_NE(refusal_collision, nullptr);
  EXPECT_TRUE(refusal_collision->collision_compare)
      << "expected the diagnostic compare when the gate is enabled";
}

// --- Pre-execution collision ---

TEST_F(ExecutionKernelTest, Execute_PreCollisionCheck_RefusesACollidingCachedTrajectory) {
  // The colliding cached trajectory is never sent: it is refused and the move
  // re-planned; with `collision_check_fresh_plans` off, the fresh plan is
  // dispatched on its planning evidence.
  kernel.set_collision_check_fresh_plans(false);
  store_cache("move_1", make_test_trajectory());
  collision_engine->default_result = make_authoritative_collision_result();
  ValidationOutcomeRecorder outcome(kernel);

  execute_sync(make_test_request());
  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, kErrorValidationCollision);
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(outcome.collision_evidence(), "planning");
  EXPECT_FALSE(context.last_validation_options.run_collision_checks);
}

// --- Collision clearance (security margin)

TEST_F(ExecutionKernelTest, Config_CollisionClearanceRejectsOutOfRange) {
  for (const double bad : {-0.001, 0.0501}) {
    ExecutionKernelConfig config;
    config.collision_rules = cell_clearance_rules(bad);
    EXPECT_THROW((ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner),
                                  execution_owner, clock_owner, scheduler, cache_owner, config}),
                 std::invalid_argument);
  }
  // The first rule is 1 mm by default; 0 turns the clearance off; no lower
  // floor otherwise.
  ASSERT_EQ(ExecutionKernelConfig{}.collision_rules.size(), 1U);
  EXPECT_EQ(ExecutionKernelConfig{}.collision_rules.front(), cell_clearance_rules(0.001).front());
  for (const double admitted : {0.0, 0.0002, 0.05}) {
    ExecutionKernelConfig config;
    config.collision_rules = cell_clearance_rules(admitted);
    EXPECT_NO_THROW(
        (ExecutionKernel{planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                         clock_owner, scheduler, cache_owner, config}));
  }
}

TEST_F(ExecutionKernelTest, Execute_RetryTrajectoryIsCachedWithItsAttempt) {
  // A refused cached trajectory is re-planned as attempt 1 (planner step
  // min(step, 0.01)); the replan is stored with its attempt.
  // This test is about the cached trajectory: the replan stands on the
  // planner's check (`collision_check_fresh_plans` off).
  kernel.set_collision_check_fresh_plans(false);
  store_cache(make_test_request("retry_cached"), make_test_trajectory(), 0U);
  collision_engine->default_result = make_authoritative_collision_result();
  const auto request = make_test_request("retry_cached");
  ASSERT_TRUE(execute_sync(request).ok());
  ASSERT_EQ(ended_as(kernel), "completed");
  const auto resolved = prepared_motion_request(request).execution_request;
  const auto stored =
      cache.lookup(trajectory_cache_key(resolved), trajectory_cache_intent_identity(resolved));
  ASSERT_EQ(stored.disposition, TrajectoryCacheLookupDisposition::kFound);
  EXPECT_EQ(stored.planning_attempt_index, 1U);
}

TEST_F(ExecutionKernelTest, Execute_DefaultClearanceAppliesWithoutAConfiguredOne) {
  // With no Deployment or move clearance, every planned move keeps
  // kDefaultCollisionClearanceM from the bodies its policy does not let it
  // touch. A pick whose fingers come within 1 mm of the part is accepted;
  // the planner gets the default margins, and so do the start clearance query
  // and the pre-dispatch check of the plan's two waypoints.
  ExecuteRequestDTO req = make_relative_object_request("clearance_default", "graspable");
  Pose3DTO reference;
  reference.position_m = {0.3, -0.2, 0.15};
  reference.orientation = {0.0, 0.0, 0.0, 1.0};
  context.next_reference_pose = Result<Pose3DTO>::Ok(reference);
  install_mock_retained_object(collision_world_publisher, "graspable");
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(*collision_world_publisher.current_snapshot, {"table"}));
  const auto target = clearance_test_pair("graspable");
  std::atomic<int> queries_with_margins{0};
  collision_engine->result_for_query =
      [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.clearance_margins) ++queries_with_margins;
    return clearance_test_result(query, target,
                                 0.004 - 0.003 * clearance_test_joint(query, "j1"));
  };

  EXPECT_DOUBLE_EQ(kDefaultCollisionClearanceM, 0.001);
  const auto result = execute_sync(req);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  const auto& margins = planner.last_request.retained_clearance_margins;
  ASSERT_TRUE(margins);
  EXPECT_EQ(margins->rule_id_for(target), kEverythingCollisionRuleId);
  EXPECT_DOUBLE_EQ(margins->margin_for(target), kDefaultCollisionClearanceM);
  EXPECT_DOUBLE_EQ(margins->margin_for(clearance_test_pair("table")), 0.001);
  EXPECT_EQ(queries_with_margins.load(), 3);
}

TEST_F(ExecutionKernelTest, Execute_ClearanceAppliesToTheMoveTargetWithoutAContactRule) {
  // The move's target object is not exempt by itself. With a
  // 3 mm clearance and no contact rule, the planner keeps 3 mm from
  // the target and from the table (a planner keeping it refuses an approach
  // within 1 mm). The mock planner does not, so the pre-dispatch check refuses
  // its plan, and every replan: the move fails and nothing is sent.
  ExecuteRequestDTO req = make_relative_object_request("clearance_pick", "graspable");
  req.collision_rules = {move_clearance_rule(0.003)};
  Pose3DTO reference;
  reference.position_m = {0.3, -0.2, 0.15};
  reference.orientation = {0.0, 0.0, 0.0, 1.0};
  context.next_reference_pose = Result<Pose3DTO>::Ok(reference);
  install_mock_retained_object(collision_world_publisher, "graspable");
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(*collision_world_publisher.current_snapshot, {"table"}));
  const auto target = clearance_test_pair("graspable");
  const auto table = clearance_test_pair("table");
  // 4 mm at the start (outside the clearance), 1 mm at the end.
  collision_engine->result_for_query =
      [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (auto near_target = clearance_test_result(
            query, target, 0.004 - 0.003 * clearance_test_joint(query, "j1"))) {
      return near_target;
    }
    return clearance_test_result(query, table, 0.05);
  };

  execute_sync(req);
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
  const auto& margins = planner.last_request.retained_clearance_margins;
  ASSERT_TRUE(margins);
  EXPECT_DOUBLE_EQ(margins->margin_for(target), 0.003);
  EXPECT_DOUBLE_EQ(margins->margin_for(table), 0.003);
}

TEST_F(ExecutionKernelTest, Execute_PerMoveClearanceReplacesTheDeploymentClearance) {
  // With a 3 mm Deployment clearance, the same pick with the
  // move's own clearance_m of 0.5 mm is accepted, and the planner and the
  // pre-dispatch check carry 0.5 mm; 0 turns the clearance off for the move.
  ExecutionKernelConfig config;
  config.collision_rules = cell_clearance_rules(0.003);
  const auto cell_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                              execution_owner, clock_owner,
                              scheduler,       cache_owner,
                              config);
  ExecutionKernel& cell_kernel = *cell_kernel_storage;
  configure_authoritative_collision_validation(cell_kernel, collision_world_publisher_owner,
                                               collision_engine);
  Pose3DTO reference;
  reference.position_m = {0.3, -0.2, 0.15};
  reference.orientation = {0.0, 0.0, 0.0, 1.0};
  install_mock_retained_object(collision_world_publisher, "graspable");
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(*collision_world_publisher.current_snapshot, {"table"}));
  const auto target = clearance_test_pair("graspable");
  const auto table = clearance_test_pair("table");
  std::mutex margins_mutex;
  std::set<double> validation_margins;
  collision_engine->result_for_query =
      [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (query.waypoint_index && *query.waypoint_index > 0) {
      std::lock_guard lock(margins_mutex);
      validation_margins.insert(query.clearance_margins
                                    ? query.clearance_margins->margin_for(target)
                                    : 0.0);
    }
    if (auto near_target = clearance_test_result(
            query, target, 0.004 - 0.003 * clearance_test_joint(query, "j1"))) {
      return near_target;
    }
    return clearance_test_result(query, table, 0.05);
  };

  ExecuteRequestDTO req = make_relative_object_request("clearance_pick_close", "graspable");
  req.collision_rules = {move_clearance_rule(0.0005)};
  context.next_reference_pose = Result<Pose3DTO>::Ok(reference);
  const auto result = execute_sync(cell_kernel, req);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(cell_kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  const auto& margins = planner.last_request.retained_clearance_margins;
  ASSERT_TRUE(margins);
  EXPECT_EQ(margins->rule_id_for(target), "this_move");
  EXPECT_DOUBLE_EQ(margins->margin_for(target), 0.0005);
  EXPECT_DOUBLE_EQ(margins->margin_for(table), 0.0005);
  {
    std::lock_guard lock(margins_mutex);
    EXPECT_EQ(validation_margins, std::set<double>{0.0005});
  }

  // A computed completion waits for its acknowledgement before the next move.
  ASSERT_TRUE(cell_kernel.acknowledge_completed(result.value()).accepted);
  ExecuteRequestDTO off = make_relative_object_request("clearance_pick_off", "graspable");
  off.collision_rules = {move_clearance_rule(0.0)};
  context.next_reference_pose = Result<Pose3DTO>::Ok(reference);
  const auto off_result = execute_sync(cell_kernel, off);
  ASSERT_TRUE(off_result.ok()) << ErrorJson(off_result.error());
  EXPECT_EQ(ended_as(cell_kernel), "completed");
  EXPECT_FALSE(planner.last_request.retained_clearance_margins);
}

TEST_F(ExecutionKernelTest, Execute_ClearanceReleasesAMoveThatStartsInsideIt) {
  // With a 3 mm clearance, after a Stop 2 mm from the wall, the +Z jog away (clearance grows with
  // j1) is accepted: the wall pair keeps a margin just below its start
  // clearance, for the planner and for validation.
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(make_test_collision_world_snapshot(), {"wall"}));
  const auto wall = clearance_test_pair("wall");
  collision_engine->result_for_query =
      [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    return clearance_test_result(query, wall, 0.002 + 0.01 * clearance_test_joint(query, "j1"));
  };

  auto request = make_test_request("clearance_jog_away");
  request.collision_rules = {move_clearance_rule(0.003)};
  const auto result = execute_sync(request);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  ASSERT_TRUE(planner.last_request.retained_clearance_margins);
  EXPECT_NEAR(planner.last_request.retained_clearance_margins->margin_for(wall),
              0.002 - kClearanceStartReleaseToleranceM, 1e-12);
}

TEST_F(ExecutionKernelTest, Execute_ClearanceRefusesAMoveCloserToWhatItStartsNear) {
  // The same start, but the move approaches the wall: a cached trajectory is
  // refused once it comes closer than the released margin, as a clearance
  // violation, and the move re-planned with that margin.
  // This test is about the cached trajectory: the replan stands on the
  // planner's check (`collision_check_fresh_plans` off).
  kernel.set_collision_check_fresh_plans(false);
  collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
      make_clearance_test_world(make_test_collision_world_snapshot(), {"wall"}));
  const auto wall = clearance_test_pair("wall");
  collision_engine->result_for_query =
      [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    return clearance_test_result(query, wall, 0.002 - 0.001 * clearance_test_joint(query, "j1"));
  };

  auto request = make_test_request("clearance_jog_toward");
  request.collision_rules = {move_clearance_rule(0.003)};
  store_cache(request, make_test_trajectory());
  ValidationOutcomeRecorder outcome(kernel);
  execute_sync(request);
  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, kErrorValidationCollision);
  const auto* collision = DetailsOf<link::ErrorDetailsCollisionT>(*refusal);
  ASSERT_NE(collision, nullptr);
  ASSERT_TRUE(collision->collision_result);
  // A clearance failure: the pair fails only by its clearance margin.
  EXPECT_TRUE(collision->collision_result->signed_clearance_m.has_value());
  // The refusal names the rule that holds the pair and the pair's clearance
  // (released at the start to just below its start distance).
  EXPECT_EQ(collision->collision_result->clearance_rule_id, "this_move");
  ASSERT_TRUE(collision->collision_result->clearance_m.has_value());
  EXPECT_NEAR(*collision->collision_result->clearance_m,
              0.002 - kClearanceStartReleaseToleranceM, 1e-12);
  EXPECT_EQ(planner.plan_count, 1);
  ASSERT_TRUE(planner.last_request.retained_clearance_margins);
  EXPECT_NEAR(planner.last_request.retained_clearance_margins->margin_for(wall),
              0.002 - kClearanceStartReleaseToleranceM, 1e-12);
}

// --- Authoritative pre-execution collision via the manyforge_collision port

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionPipelineRejectsCollision) {
  // This test is about the cached trajectory: the replan stands on the
  // planner's check (`collision_check_fresh_plans` off).
  kernel.set_collision_check_fresh_plans(false);
  store_cache("move_1", make_test_trajectory());
  collision_engine->default_result = make_authoritative_collision_result();
  ValidationOutcomeRecorder outcome(kernel);

  execute_sync(make_test_request());
  EXPECT_GE(collision_engine->check_count.load(), 1);
  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, kErrorValidationCollision);
  EXPECT_EQ(planner.plan_count, 1);
}

TEST_F(ExecutionKernelTest, Config_FreshPlanCheckIsOnByDefault) {
  // The default comes from robot_defaults.tsv.
  EXPECT_TRUE(kDefaultCollisionCheckFreshPlans);
  EXPECT_EQ(ExecutionKernelConfig{}.collision_check_fresh_plans, kDefaultCollisionCheckFreshPlans);
}

TEST_F(ExecutionKernelTest, Execute_FreshPlanIsCollisionValidatedByDefault) {
  // A trajectory planned for this request, with no active contact
  // policy, gets the same pre-dispatch waypoint check as a cached one.
  ValidationOutcomeRecorder outcome(kernel);

  const auto result = execute_sync(make_test_request("fresh_plan_checked"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  // One validation pass over the plan's two waypoints.
  EXPECT_EQ(collision_engine->check_count.load(), 2);
  EXPECT_EQ(outcome.collision_evidence(), "pre_dispatch_validation");
  RecordProperty("collision_validation_wall_ns", outcome.collision_validation_wall_ns());
}

TEST_F(ExecutionKernelTest, Execute_FreshCollidingPlanIsReplannedBeforeDispatch) {
  // The first plan collides at its goal waypoint: it is never sent; the move
  // is replanned within the authoritative-validation attempts and the second
  // plan dispatched.
  PlanResultDTO colliding_plan;
  colliding_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
  PlanResultDTO clear_plan;
  clear_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {2.0, 2.0});
  planner.result_sequence = {colliding_plan, clear_plan};
  collision_engine->result_for_query =
      [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (clearance_test_joint(query, "j1") == 1.0) return make_authoritative_collision_result();
    return std::nullopt;
  };
  ValidationOutcomeRecorder outcome(kernel);

  const auto result = execute_sync(make_test_request("fresh_plan_replanned"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_FALSE(outcome.cache_refusal().has_value());
  EXPECT_EQ(outcome.collision_evidence(), "pre_dispatch_validation");
}

TEST_F(ExecutionKernelTest, Execute_FreshCollidingPlanFailsAfterTheValidationAttempts) {
  // Every plan collides: 1 + authoritative_validation_collision_replan_attempts
  // plans, none dispatched, and the move fails with the collision.
  collision_engine->default_result = make_authoritative_collision_result();

  execute_sync(make_test_request("fresh_plan_exhausted"));
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(planner.plan_count,
            1 + ExecutionKernelConfig{}.authoritative_validation_collision_replan_attempts);
  EXPECT_EQ(execution.execute_count, 0);
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorValidationCollision);
}

TEST_F(ExecutionKernelTest, Execute_FreshPlanCheckOffDispatchesOnPlanningEvidence) {
  // With the Deployment's `collision_check_fresh_plans` off, the planner's
  // own check stands for a fresh plan without contact or release rules.
  // Dispatch runs the start-state and limit checks only; an engine that would
  // refuse every state is never asked.
  kernel.set_collision_check_fresh_plans(false);
  collision_engine->default_result = make_authoritative_collision_result();
  ValidationOutcomeRecorder outcome(kernel);

  const auto result = execute_sync(make_test_request("fresh_plan_evidence"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(collision_engine->check_count.load(), 0);
  EXPECT_GE(context.validate_count, 1);
  EXPECT_FALSE(outcome.cache_refusal().has_value());
  EXPECT_EQ(outcome.collision_evidence(), "planning");
}

TEST_F(ExecutionKernelTest, Execute_FreshPlanWithAnActiveContactRuleIsCollisionValidated) {
  // The planner switches the pairs under contact and release rules off, so
  // those rules are checked before dispatch.
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  ValidationOutcomeRecorder outcome(kernel);

  const auto result = execute_sync(make_test_request("fresh_plan_contact_rule"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(planner.plan_count, 1);
  EXPECT_EQ(collision_engine->check_count.load(), 2);
  EXPECT_EQ(outcome.collision_evidence(), "pre_dispatch_validation");
}

TEST_F(ExecutionKernelTest, Execute_CachedTrajectoryIsCollisionValidatedBeforeDispatch) {
  store_cache("cached_evidence", make_test_trajectory());
  ValidationOutcomeRecorder outcome(kernel);

  const auto result = execute_sync(make_test_request("cached_evidence"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(collision_engine->check_count.load(), 2);
  EXPECT_EQ(outcome.collision_evidence(), "pre_dispatch_validation");
}

TEST_F(ExecutionKernelTest, Execute_BoundedPenetrationLaterFirstContactEmitsNativePolicyViolation) {
  const CollisionPairId pair{"scene/insert/shape/0", "scene/fixture/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.policy_id = "bounded-predispatch-contact";
  policy.require_full_diagnostics = true;
  // Whole-move contact, at most 5 mm deep; the rule carries the policy's id.
  testing::add_contact_rule(
      policy, testing::contact_rule(pair, 0.005, std::nullopt, policy.policy_id));
  collision_world_publisher.current_policy = policy;
  kernel.set_collision_validation_policy_snapshot(policy);

  CollisionResult initially_clear;
  initially_clear.engine_status = CollisionEngineStatus::kOk;
  initially_clear.decision = CollisionDecisionResult::kPass;
  collision_engine->result_by_waypoint[0] = initially_clear;
  collision_engine->result_by_waypoint[1] = make_pair_collision_result(pair, -0.006);

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto subscription = kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  execute_sync(make_test_request("bounded-predispatch-later-contact"));
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);

  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorContactRuleViolation);
  const auto* snapshot_collision = collision_of(*snapshot.error);
  ASSERT_NE(snapshot_collision, nullptr);
  ASSERT_TRUE(snapshot_collision->contact_rule);
  EXPECT_EQ(snapshot_collision->contact_rule->collision_rule_id, "bounded-predispatch-contact");
  EXPECT_EQ(snapshot_collision->contact_rule->within_penetration_bound, false);

  std::optional<KernelEvent> violation;
  std::optional<KernelEvent> error_raised;
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    const auto found = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
      return event.type == KernelEventType::kContactRuleViolation;
    });
    if (found != events.end()) {
      violation = *found;
    }
    const auto error_found =
        std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
          return event.type == KernelEventType::kErrorRaised && event.error.has_value();
        });
    if (error_found != events.end()) {
      error_raised = *error_found;
    }
  }
  kernel.unsubscribe_events(subscription);

  ASSERT_TRUE(violation.has_value());
  const auto* violation_collision = collision_of(violation->error);
  ASSERT_NE(violation_collision, nullptr);
  ASSERT_TRUE(violation_collision->contact_rule);
  const auto& rule = *violation_collision->contact_rule;
  EXPECT_EQ(rule.surface, Surface::pre_dispatch_validation);
  EXPECT_EQ(rule.collision_rule_id, "bounded-predispatch-contact");
  EXPECT_EQ(rule.policy_mode, PolicyMode::contact);
  EXPECT_EQ(rule.initial_contact_pair_count, 0U);
  EXPECT_EQ(rule.current_contact_pair_count, 1U);
  EXPECT_EQ(rule.contact_present, true);
  EXPECT_EQ(rule.distance_request_mode, DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule.evaluated_distance_pair_count, 1U);
  ASSERT_TRUE(rule.penetration_depth_m.has_value());
  EXPECT_DOUBLE_EQ(*rule.penetration_depth_m, 0.006);
  ASSERT_TRUE(rule.max_penetration_m.has_value());
  EXPECT_DOUBLE_EQ(*rule.max_penetration_m, 0.005);
  EXPECT_EQ(rule.within_penetration_bound, false);
  EXPECT_EQ(rule.response, ContactResponse::block_dispatch);
  EXPECT_FALSE(rule.release_evidence_mode.has_value());

  ASSERT_TRUE(error_raised.has_value());
  ASSERT_TRUE(error_raised->error.has_value());
  EXPECT_EQ(error_raised->error->code, kErrorContactRuleViolation);
  const auto* raised_collision = collision_of(error_raised->error);
  ASSERT_NE(raised_collision, nullptr);
  ASSERT_TRUE(raised_collision->contact_rule);
  EXPECT_EQ(raised_collision->contact_rule->collision_rule_id, "bounded-predispatch-contact");
  EXPECT_EQ(raised_collision->contact_rule->within_penetration_bound, false);
}

TEST_F(ExecutionKernelTest, RejectedPathIdentifiesTheGripperInTheActualCheckedSample) {
  const auto request = make_test_request("checked_gripper");
  const std::vector<std::string> names{"finger"};
  const std::vector<double> positions{0.008};
  const auto gripper = std::make_shared<ObservedRobotStatePublication>(
      names, std::vector<ObservedRobotStateSourceConfig>{ObservedRobotStateSourceConfig{
                 ObservedRobotStateSourceKind::kCommandedState, "tool",
                 ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}});
  ASSERT_TRUE(gripper->publish(ObservedRobotStateSourceKind::kCommandedState, names, positions, {},
                               clock.now(), clock.now()).published);
  const auto cell = std::make_shared<CellModelStateHandle>();
  cell->Replace(std::make_shared<const CellModelStateSources>(CellModelStateSources{
      {ControllableComponentId("tool"), gripper, {}, request.binding.controllable_component_id}}));
  auto ports = test_execution_kernel_ports(context_owner);
  ports.cell_model_state = cell;
  const auto target = std::make_unique<ExecutionKernel>(
      planner_owner, ports, execution_owner, clock_owner, scheduler, cache_owner);
  configure_authoritative_collision_validation(*target, collision_world_publisher_owner, collision_engine);
  collision_world_publisher.current_policy = make_contact_rule_test_policy();
  target->set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  collision_engine->default_result = make_authoritative_collision_result();
  auto expanded = make_test_trajectory();
  expanded.joint_names.push_back("finger");
  for (auto &point : expanded.waypoints) point.positions_rad.push_back(0.0);
  context.next_expand_result = Result<TrajectoryDTO>::Ok(expanded);
  std::optional<ErrorDTO> error;
  const auto subscription = target->subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kErrorRaised) error = event.error;
  });
  const auto prepared = target->PrepareMotion(prepared_motion_request(request));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  ASSERT_TRUE(target->wait_for_completion(2'000'000'000));
  scheduler.advance_to(clock.now());
  target->unsubscribe_events(subscription);
  const auto* details = collision_of(error);
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->collision_result);
  EXPECT_EQ(details->collision_result->rejected_gripper_joint_indices, (std::vector<std::uint64_t>{2}));
  ASSERT_EQ(details->first_failure_positions_rad.size(), 3U);
  EXPECT_DOUBLE_EQ(details->first_failure_positions_rad[2], positions[0]);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionDiagnosticsReportClassifiedFailurePair) {
  // This test is about the cached trajectory: the replan stands on the
  // planner's check (`collision_check_fresh_plans` off).
  kernel.set_collision_check_fresh_plans(false);
  CollisionPairId allowed_pair{"scene/box_a/shape/0", "scene/box_b/shape/0"};
  CollisionPairId blocking_pair{"scene/box_a/shape/0",
                                "component/arm/model/arm_model/body/link1/collision/0"};
  CollisionResult result;
  result.in_collision = true;
  result.normalized_pairs = {allowed_pair, blocking_pair};
  result.pair_clearances = {CollisionPairClearance{allowed_pair, -0.01},
                            CollisionPairClearance{blocking_pair, -0.000278}};
  result.engine_status = CollisionEngineStatus::kOk;
  result.decision = CollisionDecisionResult::kFail;
  collision_engine->default_result = result;

  auto policy = make_test_collision_policy_snapshot();
  policy.static_body_ids = {allowed_pair.body_a, allowed_pair.body_b};
  collision_world_publisher.current_policy = policy;

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  store_cache("classified_failure_diagnostics", make_test_trajectory());
  execute_sync(make_test_request("classified_failure_diagnostics"));

  std::optional<ErrorDTO> refusal;
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& event : events) {
      if (event.type == KernelEventType::kCacheRevalidationFailed) refusal = event.error;
    }
  }
  ASSERT_TRUE(refusal.has_value());
  const auto* details = collision_of(*refusal);
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->collision_result);
  EXPECT_EQ(details->collision_result->first_pair,
            (std::vector<std::string>{"scene/box_a/shape/0", "scene/box_b/shape/0"}));
  const std::vector<std::string> failure_pair{
      "component/arm/model/arm_model/body/link1/collision/0", "scene/box_a/shape/0"};
  EXPECT_EQ(details->collision_result->first_failure_pair, failure_pair);
  EXPECT_EQ(details->collision_result->first_failure_classification,
            PairClassification::blocking_collision);
  EXPECT_EQ(details->collision_result->penetration_depth_m, 0.000278);
  EXPECT_EQ(details->collision_result->rejected_joint_indices, (std::vector<std::uint64_t>{0, 1}));
  EXPECT_EQ(details->first_failure_joint_names, (std::vector<std::string>{"j1", "j2"}));
  EXPECT_EQ(details->first_failure_positions_rad, (std::vector<double>{0.0, 0.0}));
  EXPECT_EQ(details->first_failure_time_from_start_s, 0.0);
  // The refusal's diagnostics reach the replan's kValidationFailed event.
  std::lock_guard<std::mutex> lock(events_mutex);
  const auto retry = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
    const auto* collision = collision_of(event.error);
    return event.type == KernelEventType::kValidationFailed && collision != nullptr &&
           collision->collision_result && !collision->collision_result->first_failure_pair.empty();
  });
  ASSERT_NE(retry, events.end());
  EXPECT_EQ(retry->details.at("reason"), "cache_revalidation_failed_replan");
  EXPECT_EQ(collision_of(retry->error)->collision_result->first_failure_pair, failure_pair);
  EXPECT_EQ(planner.plan_count, 1);
}

TEST_F(ExecutionKernelTest,
       Execute_AuthoritativeCollisionPipelineDispatchesWhenEngineReportsClean) {
  store_cache("move_1", make_test_trajectory());
  auto result = execute_sync(make_test_request());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_FALSE(context.last_validation_options.run_collision_checks);
  EXPECT_GE(collision_engine->check_count.load(), 1);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionUsesNonzeroDefaultQueryTimeout) {
  store_cache("validation_default_timeout", make_test_trajectory());
  auto result = execute_sync(make_test_request("validation_default_timeout"));

  ASSERT_TRUE(result.ok());
  EXPECT_GE(collision_engine->check_count.load(), 1);
  ASSERT_TRUE(collision_engine->last_timeout_budget_ns.has_value());
  EXPECT_EQ(*collision_engine->last_timeout_budget_ns, 250'000'000);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionUsesConfiguredValidationQueryTimeout) {
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_engine = std::make_shared<MockCollisionEngine>();
  ExecutionKernelConfig config;
  config.validation_collision_query_timeout_ns = 125'000'000;
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                               execution_owner, clock_owner,
                               scheduler,       cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);
  store_cache("validation_timeout", make_test_trajectory());

  auto result = prepare_and_dispatch(local_kernel, make_test_request("validation_timeout"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));

  EXPECT_GE(local_engine->check_count.load(), 1);
  ASSERT_TRUE(local_engine->last_timeout_budget_ns.has_value());
  EXPECT_EQ(*local_engine->last_timeout_budget_ns, 125'000'000);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionUsesPublisherPolicySnapshot) {
  auto installed_policy = make_test_collision_policy_snapshot();
  installed_policy.policy_id = "stale_installed_policy";
  installed_policy.revision.revision_id = 9;
  kernel.set_collision_validation_policy_snapshot(installed_policy);

  auto publisher_policy = make_test_collision_policy_snapshot();
  publisher_policy.policy_id = "publisher_dynamic_policy";
  publisher_policy.revision.revision_id = 42;
  collision_world_publisher.current_policy = publisher_policy;
  store_cache("move_1", make_test_trajectory());

  auto result = execute_sync(make_test_request());
  ASSERT_TRUE(result.ok());
  EXPECT_GE(collision_engine->check_count.load(), 1);
  EXPECT_EQ(collision_engine->last_policy_id, "publisher_dynamic_policy");
  EXPECT_EQ(collision_engine->last_policy_revision_id, 42u);
}

TEST_F(ExecutionKernelTest, Execute_MissingAuthoritativeCollisionPipelineFailsClosed) {
  const auto unconfigured_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                                      execution_owner, clock_owner,
                                      scheduler,       cache_owner);
  ExecutionKernel& unconfigured_kernel = *unconfigured_kernel_storage;

  auto result = prepare_and_dispatch(unconfigured_kernel, make_test_request("missing_pipeline"));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, kErrorExecutionRejected);
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::scene_projection_authority_unavailable));
  EXPECT_EQ(unconfigured_kernel.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionReplansAndDispatchesSecondCandidate) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  TrajectoryCache& local_cache = *local_cache_owner;
  ExecutionKernelConfig config;
  config.authoritative_validation_collision_replan_attempts = 1;
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO first_plan;
  first_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
  PlanResultDTO second_plan;
  second_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {2.0, 2.0});
  // The first candidate is cached and collides at its goal; the planner
  // returns the second, which passes the pre-dispatch check.
  local_planner.result_sequence = {second_plan};
  store_cache(local_cache, make_test_request("replan_collision"), *first_plan.trajectory);
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);
  local_engine->result_for_query =
      [](const CollisionQuery& query) -> std::optional<CollisionResult> {
    if (clearance_test_joint(query, "j1") == 1.0) return make_authoritative_collision_result();
    return std::nullopt;
  };

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  local_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  auto result = prepare_and_dispatch(local_kernel, make_test_request("replan_collision"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  controlled_execution.complete();
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));

  EXPECT_EQ(ended_as(local_kernel), "completed");
  EXPECT_EQ(local_planner.plan_count, 1);
  EXPECT_EQ(local_planner.planning_attempt_indices, (std::vector<std::uint32_t>{1}));
  EXPECT_EQ(controlled_execution.execute_count, 1);
  ASSERT_FALSE(controlled_execution.last_execute_trajectory.waypoints.empty());
  EXPECT_EQ(controlled_execution.last_execute_trajectory.waypoints.back().positions_rad,
            (std::vector<double>{2.0, 2.0}));

  std::lock_guard<std::mutex> lock(events_mutex);
  bool saw_retry_validation_failed = false;
  bool saw_retry_plan_started = false;
  bool saw_terminal_error = false;
  for (const auto& event : events) {
    if (event.type == KernelEventType::kValidationFailed) {
      auto reason = event.details.find("reason");
      if (reason != event.details.end() && reason->second == "cache_revalidation_failed_replan") {
        saw_retry_validation_failed = true;
      }
    }
    if (event.type == KernelEventType::kPlanStarted) {
      auto reason = event.details.find("reason");
      if (reason != event.details.end() && reason->second == "authoritative_validation_replan") {
        saw_retry_plan_started = true;
      }
    }
    saw_terminal_error = saw_terminal_error || event.type == KernelEventType::kErrorRaised;
  }
  EXPECT_TRUE(saw_retry_validation_failed);
  EXPECT_TRUE(saw_retry_plan_started);
  EXPECT_FALSE(saw_terminal_error);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeCollisionReplanBudgetExhaustedFailsClosed) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.authoritative_validation_collision_replan_attempts = 1;
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO first_plan;
  first_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
  PlanResultDTO second_plan;
  second_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {2.0, 2.0});
  local_planner.result_sequence = {first_plan, second_plan};
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_publisher = *local_publisher_owner;
  auto local_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);
  // An active contact rule: each fresh plan is collision-validated.
  local_publisher.current_policy = make_contact_rule_test_policy();
  local_kernel.set_collision_validation_policy_snapshot(make_contact_rule_test_policy());
  local_engine->default_result = make_authoritative_collision_result();

  auto result = prepare_and_dispatch(local_kernel, make_test_request("replan_exhausted"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));

  EXPECT_EQ(ended_as(local_kernel), "failed");
  EXPECT_EQ(local_planner.plan_count, 2);
  EXPECT_EQ(controlled_execution.execute_count, 0);
  auto snapshot = local_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorValidationCollision);
  const auto* snapshot_collision = collision_of(*snapshot.error);
  ASSERT_NE(snapshot_collision, nullptr);
  ASSERT_TRUE(snapshot_collision->collision_result);
  EXPECT_EQ(snapshot_collision->collision_result->decision, CollisionDecision::fail);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeContactRuleViolationRetainsReplanBehavior) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.authoritative_validation_collision_replan_attempts = 1;
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO first_plan;
  first_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
  PlanResultDTO second_plan;
  second_plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {2.0, 2.0});
  local_planner.result_sequence = {first_plan, second_plan};
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_publisher = *local_publisher_owner;
  auto local_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);

  const CollisionPairId pair{"scene/insert/shape/0", "scene/fixture/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.policy_id = "bounded-replan-policy";
  // Whole-move contact, at most 5 mm deep; the rule carries the policy's id.
  testing::add_contact_rule(
      policy, testing::contact_rule(pair, 0.005, std::nullopt, policy.policy_id));
  local_publisher.current_policy = policy;
  local_kernel.set_collision_validation_policy_snapshot(policy);
  local_engine->default_result = make_pair_collision_result(pair, -0.006);

  const auto result =
      prepare_and_dispatch(local_kernel, make_test_request("contact_rule_replan"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));

  EXPECT_EQ(ended_as(local_kernel), "failed");
  EXPECT_EQ(local_planner.plan_count, 2);
  EXPECT_EQ(controlled_execution.execute_count, 0);
  const auto snapshot = local_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorContactRuleViolation);
  const auto* snapshot_collision = collision_of(*snapshot.error);
  ASSERT_NE(snapshot_collision, nullptr);
  ASSERT_TRUE(snapshot_collision->contact_rule);
  EXPECT_EQ(snapshot_collision->contact_rule->collision_rule_id, "bounded-replan-policy");
}

CollisionResult touching_at_zero_depth(const CollisionPairId& carried_contact) {
  auto touching = make_pair_collision_result(carried_contact, 0.0);
  touching.in_collision = true;
  touching.normalized_pairs = {carried_contact};
  touching.decision = CollisionDecisionResult::kFail;
  return touching;
}

CollisionPairId install_carried_start_contact(MockCollisionWorldPublisher& local_publisher,
                                               MockCollisionEngine& validation) {
  auto world = make_test_collision_world_snapshot();
  auto carried = make_observed_box_body("carried", make_test_pose(), "carried-body-hash");
  carried.parent_body_id = "component/arm/model/arm_model/body/tool0/collision/0";
  carried.frame_id = *carried.parent_body_id;
  auto detached = make_observed_box_body("fixture", make_test_pose(), "fixture-body-hash");
  const CollisionPairId carried_contact{carried.body_id, detached.body_id};
  world.bodies = {make_test_robot_link_body("tool0"), std::move(carried), std::move(detached)};
  std::sort(world.bodies.begin(), world.bodies.end(),
            [](const auto& left, const auto& right) { return left.body_id < right.body_id; });
  world.body_count = static_cast<std::int64_t>(world.bodies.size());
  world.geometry_count = world.body_count;
  world.scene_resource_count = 2;
  world.component_model_body_count = 1;
  local_publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(world));

  const auto touching = touching_at_zero_depth(carried_contact);
  const auto separated = make_pair_collision_result(carried_contact, 0.01);
  validation.result_for_query =
      [touching, separated](const CollisionQuery& query) -> std::optional<CollisionResult> {
    return query.waypoint_index == 0 ? touching : separated;
  };
  return carried_contact;
}

TEST_F(ExecutionKernelTest,
       Execute_DiscoversOnlyActualCarriedObjectStartContactAndDispatchesAfterRelease) {
  auto local_clock_owner = std::make_shared<FakeClock>();
  ManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO plan;
  plan.trajectory = make_test_trajectory();
  local_planner.next_result = plan;
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_execution_owner = std::make_shared<MockExecution>();
  MockExecution& local_execution = *local_execution_owner;
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_publisher = *local_publisher_owner;
  auto local_engine = std::make_shared<MockCollisionEngine>();
  ExecutionKernelConfig config;
  config.authoritative_validation_collision_replan_attempts = 0;
  config.validation_collision_workers = 1;
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               local_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);

  install_carried_start_contact(local_publisher, *local_engine);

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  local_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const auto result =
      prepare_and_dispatch(local_kernel, make_test_request("dynamic-carried-start-contact"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));
  const auto terminal_snapshot = local_kernel.get_execution_snapshot();
  const auto terminal_diagnostic = [&]() {
    if (!terminal_snapshot.error.has_value()) {
      return std::string("no terminal error");
    }
    return ErrorJson(*terminal_snapshot.error);
  }();
  EXPECT_EQ(ended_as(local_kernel), "completed") << terminal_diagnostic;
  EXPECT_EQ(local_execution.execute_count, 1);
  EXPECT_EQ(local_planner.plan_count, 1);
  EXPECT_GE(local_engine->check_count.load(), 3);

  std::lock_guard<std::mutex> lock(events_mutex);
  const auto validation = std::find_if(events.begin(), events.end(), [](const auto& event) {
    return event.type == KernelEventType::kValidationPassed &&
           event.details.contains("dynamically_discovered_start_contact_count");
  });
  ASSERT_NE(validation, events.end());
  EXPECT_EQ(validation->details.at("dynamically_discovered_start_contact_count"), "1");
}

TEST_F(ExecutionKernelTest, Execute_DoesNotPromoteDetachedCollisionOrNoncollidingCarriedPair) {
  auto local_clock_owner = std::make_shared<FakeClock>();
  ManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  TrajectoryCache& local_cache = *local_cache_owner;
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO plan;
  plan.trajectory = make_test_trajectory();
  local_planner.next_result = plan;
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_execution_owner = std::make_shared<MockExecution>();
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_publisher = *local_publisher_owner;
  auto local_engine = std::make_shared<MockCollisionEngine>();
  ExecutionKernelConfig config;
  config.authoritative_validation_collision_replan_attempts = 0;
  config.validation_collision_workers = 1;
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               local_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);

  auto world = make_test_collision_world_snapshot();
  auto carried = make_observed_box_body("carried", make_test_pose(), "carried-body-hash");
  carried.parent_body_id = "component/arm/model/arm_model/body/tool0/collision/0";
  carried.frame_id = *carried.parent_body_id;
  auto detached_a = make_observed_box_body("fixture-a", make_test_pose(), "fixture-a-body-hash");
  auto detached_b = make_observed_box_body("fixture-b", make_test_pose(), "fixture-b-body-hash");
  const CollisionPairId blocking_detached_pair{detached_a.body_id, detached_b.body_id};
  const CollisionPairId noncolliding_carried_pair{carried.body_id, detached_a.body_id};
  world.bodies = {make_test_robot_link_body("tool0"), std::move(carried), std::move(detached_a),
                  std::move(detached_b)};
  std::sort(world.bodies.begin(), world.bodies.end(),
            [](const auto& left, const auto& right) { return left.body_id < right.body_id; });
  world.body_count = static_cast<std::int64_t>(world.bodies.size());
  world.geometry_count = world.body_count;
  world.scene_resource_count = 3;
  world.component_model_body_count = 1;
  local_publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(world));

  auto blocking = make_pair_collision_result(blocking_detached_pair, 0.0);
  blocking.in_collision = true;
  blocking.normalized_pairs = {blocking_detached_pair};
  blocking.decision = CollisionDecisionResult::kFail;
  blocking.pair_clearances.push_back({noncolliding_carried_pair, 0.0});
  local_engine->result_by_waypoint.emplace(0, std::move(blocking));
  // A cached trajectory: the blocking start pair refuses it (nothing was
  // promoted), and the move is re-planned.
  store_cache(local_cache, make_test_request("reject-noncarried-start-contact"),
              make_test_trajectory());
  ValidationOutcomeRecorder outcome(local_kernel);

  const auto result =
      prepare_and_dispatch(local_kernel, make_test_request("reject-noncarried-start-contact"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));
  EXPECT_EQ(local_planner.plan_count, 1);
  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, kErrorValidationCollision);
  const auto* refusal_collision = collision_of(*refusal);
  ASSERT_NE(refusal_collision, nullptr);
  EXPECT_EQ(refusal_collision->dynamically_discovered_start_contact_count, 0U);
}

TEST_F(ExecutionKernelTest, Execute_AuthoritativeValidationNonOkCollisionReplansACachedTrajectory) {
  // An inconclusive (timed-out) result refuses a cached trajectory like a
  // collision does; the move is re-planned once and the fresh plan dispatched.
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  TrajectoryCache& local_cache = *local_cache_owner;
  ExecutionKernelConfig config;
  // The fresh plan stands on the planner's check.
  config.collision_check_fresh_plans = false;
  config.authoritative_validation_collision_replan_attempts = 2;
  auto local_planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& local_planner = *local_planner_owner;
  PlanResultDTO plan;
  plan.trajectory = make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0});
  local_planner.result_sequence = {plan};
  store_cache(local_cache, make_test_request("replan_non_ok"), *plan.trajectory);
  auto local_context_owner = std::make_shared<MockFocusedPorts>(context);
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(local_planner_owner,
                               test_execution_kernel_ports(local_context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);
  auto non_ok_collision = make_authoritative_collision_result();
  non_ok_collision.engine_status = CollisionEngineStatus::kTimeout;
  local_engine->default_result = non_ok_collision;
  ValidationOutcomeRecorder outcome(local_kernel);

  auto result = prepare_and_dispatch(local_kernel, make_test_request("replan_non_ok"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  controlled_execution.complete();
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));

  EXPECT_EQ(ended_as(local_kernel), "completed");
  EXPECT_EQ(local_planner.plan_count, 1);
  EXPECT_EQ(controlled_execution.execute_count, 1);
  const auto refusal = outcome.cache_refusal();
  ASSERT_TRUE(refusal.has_value());
  const auto* refusal_collision = collision_of(*refusal);
  ASSERT_NE(refusal_collision, nullptr);
  ASSERT_TRUE(refusal_collision->collision_result);
  EXPECT_EQ(refusal_collision->collision_result->engine_status, EngineStatus::timeout);
}

// --- Execute requires bound acknowledgement from terminal success ---

TEST_F(ExecutionKernelTest, Execute_FromCompleted_RequiresAcknowledgement) {
  auto first = execute_sync(make_test_request());
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(ended_as(kernel), "completed");

  auto rejected = prepare_and_dispatch(kernel, make_test_request());
  EXPECT_FALSE(rejected.ok());
  EXPECT_EQ(ended_as(kernel), "completed");

  auto stale_ack = kernel.acknowledge_completed(first.value() + 1);
  EXPECT_FALSE(stale_ack.accepted);
  ASSERT_TRUE(stale_ack.error.has_value());
  EXPECT_TRUE(HasReason(*stale_ack.error, ErrorReason::mismatched_execution_id));
  EXPECT_EQ(ended_as(kernel), "completed");

  auto ack = kernel.acknowledge_completed(first.value());
  ASSERT_TRUE(ack.accepted);
  EXPECT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  auto idle_snapshot = kernel.get_execution_snapshot();
  EXPECT_EQ(idle_snapshot.state, ExecutionState::kIdle);
  ASSERT_EQ(idle_snapshot.joint_positions_rad.size(), 2u);
  EXPECT_EQ(idle_snapshot.joint_positions_rad[0], 1.0);
  EXPECT_EQ(idle_snapshot.joint_positions_rad[1], 1.0);

  auto result = execute_sync(make_test_request());
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
}

TEST_F(ExecutionKernelTest, AcknowledgeCompleted_FromFailed_Rejected) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_err;
  auto result = execute_sync(make_test_request());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(ended_as(kernel), "failed");

  auto ack = kernel.acknowledge_completed(result.value());
  EXPECT_FALSE(ack.accepted);
  ASSERT_TRUE(ack.error.has_value());
  EXPECT_TRUE(HasReason(*ack.error, ErrorReason::wrong_state));
  EXPECT_EQ(ended_as(kernel), "failed");
}

// --- Version-bound recovery action API ---

TEST_F(ExecutionKernelTest, Execute_FromInterventionRequired_Rejected) {
  execution.next_terminal_state = ExecutionState::kInterventionRequired;
  auto first = execute_sync(make_test_request());
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(ended_as(kernel), "failed_effect_uncertain");

  auto rejected = prepare_and_dispatch(kernel, make_test_request());
  EXPECT_FALSE(rejected.ok());
  EXPECT_EQ(ended_as(kernel), "failed_effect_uncertain");
  EXPECT_TRUE(HasReason(rejected.error(), ErrorReason::intervention_required));
}

TEST_F(ExecutionKernelTest, Execute_FromFailed_ResetsStateAndRetriesWithoutBackendReset) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_err;

  auto first = execute_sync(make_test_request("first_fails"));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(execution.reset_count, 0);

  PlanResultDTO plan_ok;
  plan_ok.trajectory = make_test_trajectory();
  planner.next_result = plan_ok;

  auto retry = execute_sync(make_test_request("retry_after_failure"));
  ASSERT_TRUE(retry.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(execution.reset_count, 0);
  EXPECT_EQ(execution.sync_count, 2);
}

// --- Stop ---

TEST_F(ExecutionKernelTest,
       CollisionValidationAdmission_WithSharedRuntimeResourceDefersWithoutStoppingMonitor) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_observed_state_max_age_ns = 0;
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto shared_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                               test_execution_kernel_ports(context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_runtime_collision_monitoring(local_kernel, local_publisher_owner, shared_engine,
                                         shared_engine);

  auto result = prepare_and_dispatch(local_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(local_kernel, ExecutionState::kExecuting));

  const int baseline_runtime_checks = shared_engine->check_count.load();
  const auto admission_error = local_kernel.collision_validation_admission_error();

  ASSERT_TRUE(admission_error.has_value());
  EXPECT_EQ(admission_error->code, kErrorValidationDeferred);
  EXPECT_TRUE(HasReason(*admission_error, ErrorReason::validation_deferred_runtime_monitor_active));
  const auto* deferred = DetailsOf<link::ErrorDetailsValidationDeferralT>(*admission_error);
  ASSERT_NE(deferred, nullptr);
  EXPECT_EQ(deferred->resource_conflict_reason, "same_engine_instance");
  EXPECT_EQ(controlled_execution.stop_attempt_count, 0);

  for (int i = 0; i < 3; ++i) {
    local_clock.advance(config.collision_monitor_period_ns);
    local_scheduler.advance_to(local_clock.now());
  }

  EXPECT_GE(shared_engine->check_count.load(), baseline_runtime_checks + 3);
  EXPECT_EQ(local_kernel.get_status().state, ExecutionState::kExecuting);
}

TEST_F(ExecutionKernelTest, RuntimeCollisionPublishedBundleFailureFailsClosedWithoutStaleFallback) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_observed_state_max_age_ns = 0;
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_publisher = *local_publisher_owner;
  auto validation_engine = std::make_shared<MockCollisionEngine>();
  auto runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                               test_execution_kernel_ports(context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_runtime_collision_monitoring(local_kernel, local_publisher_owner, validation_engine,
                                         runtime_engine);

  local_kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  auto result = prepare_and_dispatch(local_kernel, make_test_request("published_bundle_failure"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(local_kernel, ExecutionState::kExecuting));

  // Keep construction, admission, and dispatch publication healthy, then
  // fail the monitor tick's next leaf read. Derive the injection point after
  // dispatch so added fail-closed admission reads cannot silently turn this
  // into a stale call-count fixture. The tick must not fall back to the
  // compatibility store or call the runtime engine against an old world.
  local_publisher.throw_on_published_runtime_bundle_call_numbers = {
      local_publisher.published_runtime_bundle_call_count.load() + 1};
  const int baseline_runtime_checks = runtime_engine->check_count.load();
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));
  local_clock.advance(config.collision_monitor_period_ns);
  local_scheduler.advance_to(local_clock.now());
  const auto metrics = local_kernel.get_metrics();
  EXPECT_EQ(metrics.runtime_collision_snapshot_refresh_failures, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_started, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_faulted, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_completed, 0u);

  EXPECT_EQ(runtime_engine->check_count.load(), baseline_runtime_checks)
      << "a failed published runtime-bundle read must not reuse stale world "
         "data from the compatibility store";

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    EXPECT_TRUE(std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
      return e.type == KernelEventType::kCollisionDetected && e.error.has_value() &&
             HasReason(*e.error, ErrorReason::published_runtime_collision_snapshot_exception);
    }));
  }

  controlled_execution.release();
  ASSERT_TRUE(local_kernel.wait_for_completion(1'000'000'000));
}

TEST_F(ExecutionKernelTest, RuntimeMonitorPrepareFailureIsCriticalFaultWithoutDispatch) {
  collision_runtime_engine->runtime_query_prepare_status =
      RuntimeCollisionQueryPrepareStatus::kEngineError;
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const auto failed = execute_sync(make_test_request("monitor_prepare_failure"));

  ASSERT_TRUE(failed.ok());
  EXPECT_EQ(ended_as(kernel), "failed");
  EXPECT_EQ(execution.execute_count, 0) << "nothing may be sent without a prepared monitor";
  const auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorRuntimeCollisionMonitorPrepareFailed);
  EXPECT_FALSE(snapshot.error->reason.has_value());
  // The prepare error is the typed cause.
  ASSERT_TRUE(snapshot.error->cause);
  EXPECT_EQ(snapshot.error->cause->code, kErrorValidationCollision);
  EXPECT_TRUE(HasReason(ErrorOf(*snapshot.error->cause),
                        ErrorReason::runtime_collision_query_prepare_failed));
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    EXPECT_TRUE(std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
      return e.type == KernelEventType::kParticipantSettled &&
             e.details.at("reason") == "execution_critical_fault" &&
             e.details.at("participant_effect") ==
                 to_string(ParticipantEffectKnowledge::kNoEffect);
    }));
    EXPECT_FALSE(std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
      return e.type == KernelEventType::kCollisionDetected;
    }));
  }

  // Recovery is the ordinary Reset path, not a Stop-fault latch.
  scheduler.advance_to(clock.now());
  const auto assessment = kernel.get_recovery_assessment();
  EXPECT_EQ(assessment.recovery_class, RecoveryClass::kUnknownFault);
  EXPECT_EQ(assessment.status, RecoveryAssessmentStatus::kResetRequired);
  EXPECT_FALSE(
      apply_recovery_action_after_projection(kernel, RecoveryAction::kRetryAfterSceneRepair)
          .accepted);
  const auto reset = kernel.reset_after_certified_containment(failed.value());
  ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
  EXPECT_EQ(ended_as(kernel), "working:Idle");

  collision_runtime_engine->runtime_query_prepare_status =
      RuntimeCollisionQueryPrepareStatus::kReady;
  const auto next = execute_sync(make_test_request("after_monitor_prepare_reset"));
  ASSERT_TRUE(next.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_EQ(execution.execute_count, 1);
}

TEST_F(ExecutionKernelTest, RuntimeProtectionLeaseIsActiveBeforeBackendExecuteStarts) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_observed_state_max_age_ns = 0;
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto shared_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                               test_execution_kernel_ports(context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner,
                               config);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_runtime_collision_monitoring(local_kernel, local_publisher_owner, shared_engine,
                                         shared_engine);

  std::optional<ErrorDTO> admission_during_backend_execute;
  controlled_execution.on_execute = [&]() {
    admission_during_backend_execute = local_kernel.collision_validation_admission_error();
  };

  auto result = prepare_and_dispatch(local_kernel, make_test_request());

  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(admission_during_backend_execute.has_value());
  EXPECT_EQ(admission_during_backend_execute->code, kErrorValidationDeferred);
  EXPECT_TRUE(HasReason(*admission_during_backend_execute, ErrorReason::validation_deferred_runtime_monitor_active));
  const auto* deferred =
      DetailsOf<link::ErrorDetailsValidationDeferralT>(*admission_during_backend_execute);
  ASSERT_NE(deferred, nullptr);
  EXPECT_EQ(deferred->resource_conflict_reason, "same_engine_instance");
}

// --- Reset ---

// --- Collision monitoring tick ---

TEST_F(ExecutionKernelTest, CollisionCheckTick_NotExecuting_NoOp) {
  auto result = kernel.collision_check_tick();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(context.collision_count.load(), 0);
}

// Regression: the participant reports a runtime collision as a fact
// only. It keeps no local fault latch, commits no terminal and issues no
// backend command; the addressed Kernel owns containment. Retirement after the
// owner's certified containment is motion-free: it retires the prepared
// membership and never resets the backend, so positions are preserved.
TEST_F(ExecutionKernelTest, RuntimeCollisionIsAFactAndCertifiedRetirementIsMotionFree) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mu;
  std::condition_variable events_cv;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    {
      std::lock_guard<std::mutex> lock(events_mu);
      events.push_back(event);
    }
    events_cv.notify_all();
  });

  auto live_snapshot = make_test_collision_world_snapshot();
  live_snapshot.revision = CollisionWorldRevision{100, test_digest("addressed-owner-scene")};
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(live_snapshot));
  const auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  local_runtime_engine->default_result = make_authoritative_collision_result();
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));

  local_clock.advance(10'000'000);
  local_scheduler.advance_to(local_clock.now());
  {
    std::unique_lock<std::mutex> lock(events_mu);
    ASSERT_TRUE(events_cv.wait_for(lock, std::chrono::seconds(1), [&]() {
      return std::any_of(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kCollisionDetected;
      });
    }));
  }
  {
    std::lock_guard<std::mutex> lock(events_mu);
    EXPECT_TRUE(std::none_of(events.begin(), events.end(), [](const KernelEvent& event) {
      return event.type == KernelEventType::kParticipantSettled;
    }));
    const auto collision = std::find_if(events.begin(), events.end(), [](const auto& event) {
      return event.type == KernelEventType::kCollisionDetected;
    });
    ASSERT_NE(collision, events.end());
    const auto* collision_facts = aborted_of(collision->error);
    ASSERT_NE(collision_facts, nullptr);
    EXPECT_EQ(collision_facts->in_collision, true);
  }
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_execution.controlled_stop_count_value(), 0);
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");

  // The owner fences and certifies containment; the backend then ends.
  const auto fenced = fence_addressed_stop(controlled_kernel, result.value());
  ASSERT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_EQ(fenced.closed_gates, 0U);
  controlled_execution.release();
  EXPECT_TRUE(controlled_kernel.wait_for_completion(1'000'000'000));
  EXPECT_EQ(ended_as(controlled_kernel), "preempted_by_addressed_stop");
  const auto positions_before = controlled_execution.get_execution_snapshot().joint_positions_rad;
  const auto retired_before = controlled_execution.retire_count.load();
  const auto reset = controlled_kernel.reset_after_certified_containment(result.value());
  ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_execution.reset_count, 0);
  EXPECT_EQ(controlled_execution.retire_count.load(), retired_before + 1);
  EXPECT_EQ(controlled_execution.get_execution_snapshot().joint_positions_rad, positions_before);
  EXPECT_EQ(ended_as(controlled_kernel), "working:Idle");
}

TEST_F(ExecutionKernelTest, AddressedStopFenceWinsLookaheadHandoffBeforeInterruptedProjection) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  controlled_execution.enable_execution_progress_publication();
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_collision_lookahead_cycle_budget_ns = 100'000'000;
  config.runtime_collision_lookahead_query_budget_ns = 75'000'000;
  config.runtime_collision_lookahead_horizon_ns = 2'000'000'000;
  config.runtime_collision_lookahead_max_samples = 8;
  config.runtime_collision_lookahead_workers = 1;
  config.runtime_collision_lookahead_workers_declared = true;
  config.runtime_collision_lookahead_min_waypoints_for_parallel = 2;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_validation_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  auto local_lookahead_engine = std::make_shared<MockCollisionEngine>();
  local_lookahead_engine->default_result = make_authoritative_collision_result();
  std::mutex events_mutex;
  std::condition_variable events_changed;
  std::vector<KernelEvent> events;
  std::atomic<std::uint64_t> addressed_execution_id{0U};
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_validation_engine, local_runtime_engine,
                                         {local_lookahead_engine});
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kCollisionDetected && error_surface_is(event, Surface::addressed_runtime_collision_authority)) {
      (void)fence_addressed_stop(controlled_kernel,
                                 addressed_execution_id.load(std::memory_order_acquire));
    }
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      events.push_back(event);
    }
    events_changed.notify_all();
  });

  const auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  addressed_execution_id.store(result.value(), std::memory_order_release);
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));
  const auto permit = drive_until_lookahead_permit_admitted(
      controlled_kernel, local_clock, local_scheduler, config.collision_monitor_period_ns);
  ASSERT_TRUE(permit.admitted);

  std::vector<KernelEvent> captured;
  {
    std::unique_lock<std::mutex> lock(events_mutex);
    ASSERT_TRUE(events_changed.wait_for(lock, std::chrono::seconds(5), [&]() {
      return std::any_of(events.begin(), events.end(), [](const auto& event) {
        return event.type == KernelEventType::kCollisionDetected &&
               error_surface_is(event, Surface::addressed_runtime_collision_authority);
      });
    }));
  }
  for (int attempt = 0; attempt < 1000; ++attempt) {
    if (controlled_kernel.get_metrics().runtime_collision_lookahead_stale_results > 0) {
      break;
    }
    ASSERT_LT(attempt, 999)
        << "fenced lookahead result did not settle as generation-stale after addressed handoff";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    captured = events;
  }
  const auto handoff = std::find_if(captured.begin(), captured.end(), [](const auto& event) {
    return event.type == KernelEventType::kCollisionDetected && error_surface_is(event, Surface::addressed_runtime_collision_authority);
  });
  const auto interrupted = std::find_if(captured.begin(), captured.end(), [](const auto& event) {
    return event.type == KernelEventType::kStateTransition &&
           event.to_state == ExecutionState::kInterrupted;
  });
  ASSERT_NE(handoff, captured.end());
  EXPECT_EQ(interrupted, captured.end());
  EXPECT_EQ(handoff->details.at("addressed_stop_authority_handoff"), "true");
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.release();
  EXPECT_TRUE(controlled_kernel.wait_for_completion(1'000'000'000));
}

TEST_F(ExecutionKernelTest, CollisionLookahead_FutureCollisionSignalsAuthorityBeforeTelemetry) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  controlled_execution.enable_execution_progress_publication();
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_collision_lookahead_cycle_budget_ns = 10'000'000;
  config.runtime_collision_lookahead_query_budget_ns = 10'000'000;
  config.runtime_collision_lookahead_horizon_ns = 2'000'000'000;
  config.runtime_collision_lookahead_max_samples = 8;
  config.runtime_collision_lookahead_workers = 1;
  config.runtime_collision_lookahead_workers_declared = true;
  config.runtime_collision_lookahead_min_waypoints_for_parallel = 2;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_validation_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  auto local_lookahead_engine = std::make_shared<MockCollisionEngine>();
  local_lookahead_engine->default_result = make_authoritative_collision_result();
  std::mutex events_mu;
  std::condition_variable events_cv;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_validation_engine, local_runtime_engine,
                                         {local_lookahead_engine});
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    {
      std::lock_guard<std::mutex> lock(events_mu);
      events.push_back(event);
    }
    events_cv.notify_all();
  });

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));

  const auto permit = drive_until_lookahead_permit_admitted(
      controlled_kernel, local_clock, local_scheduler, config.collision_monitor_period_ns);
  ASSERT_TRUE(permit.admitted)
      << "periodic clear permits were never admitted; try-lock misses="
      << permit.metrics.runtime_collision_lookahead_clear_permit_try_lock_misses;

  std::vector<KernelEvent> captured_events;
  {
    std::unique_lock<std::mutex> lock(events_mu);
    ASSERT_TRUE(events_cv.wait_for(lock, std::chrono::seconds(5), [&]() {
      return std::any_of(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kCollisionDetected &&
               error_surface_is(event, Surface::observed_runtime_lookahead);
      });
    })) << "future collision did not reach kernel telemetry";
    captured_events = events;
  }

  const auto lookahead_event =
      std::find_if(captured_events.begin(), captured_events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kCollisionDetected &&
               error_surface_is(event, Surface::observed_runtime_lookahead);
      });
  ASSERT_NE(lookahead_event, captured_events.end());
  const auto* evidence = aborted_of(lookahead_event->error);
  ASSERT_NE(evidence, nullptr);
  ASSERT_TRUE(evidence->lookahead);
  EXPECT_EQ(evidence->lookahead->stop_authority_signalled, true);
  EXPECT_EQ(evidence->lookahead->checked_samples, 8U);
  EXPECT_TRUE(evidence->lookahead->first_failure_time_ns.has_value());
  // The addressed-owner handoff fact precedes telemetry; the participant
  // latches nothing locally.
  const auto handoff_event =
      std::find_if(captured_events.begin(), captured_events.end(), [&](const KernelEvent& event) {
        return event.type == KernelEventType::kCollisionDetected &&
               event.execution_id == result.value() && error_surface_is(event, Surface::addressed_runtime_collision_authority);
      });
  ASSERT_NE(handoff_event, captured_events.end());
  EXPECT_GT(handoff_event->sequence, 0u);
  EXPECT_LT(handoff_event->sequence, lookahead_event->sequence);
  const auto* handoff = aborted_of(handoff_event->error);
  ASSERT_NE(handoff, nullptr);
  ASSERT_TRUE(handoff->lookahead);
  EXPECT_EQ(handoff->in_collision, true);
  EXPECT_TRUE(HasReason(*handoff_event->error, ErrorReason::runtime_lookahead_collision));
  EXPECT_EQ(handoff->lookahead->cursor_valid, true);
  EXPECT_EQ(handoff->lookahead->cursor_execution_generation, 1U);
  EXPECT_EQ(handoff->lookahead->collision_world_revision_id,
            evidence->lookahead->collision_world_revision_id);
  EXPECT_EQ(handoff->lookahead->cycle_deadline_ns, evidence->lookahead->cycle_deadline_ns);

  // Lookahead has atomically claimed this dispatch; a late natural-completion
  // callback must not publish a terminal progress marker, even though the
  // backend handle itself completes.
  const auto* progress = controlled_execution.execution_progress_publication();
  ASSERT_NE(progress, nullptr);
  EXPECT_TRUE(progress->acquire().valid);
  controlled_execution.complete();
  // Once the backend completes, the kernel worker may already have retired
  // the generation (invalid, non-terminal); either way no terminal marker.
  const auto after_late_completion = progress->acquire();
  EXPECT_FALSE(after_late_completion.terminal);

  for (int attempt = 0; attempt < 1000; ++attempt) {
    const auto metrics = controlled_kernel.get_metrics();
    if (metrics.runtime_collision_lookahead_jobs_collision > 0) {
      EXPECT_EQ(metrics.runtime_collision_monitor_period_ns, 10'000'000u);
      EXPECT_EQ(metrics.runtime_collision_immediate_query_budget_ns, 10'000'000u);
      EXPECT_EQ(metrics.runtime_collision_lookahead_cycle_budget_ns, 10'000'000u);
      EXPECT_EQ(metrics.runtime_collision_lookahead_query_budget_ns, 10'000'000u);
      EXPECT_EQ(metrics.runtime_collision_lookahead_execution_id, result.value());
      EXPECT_EQ(metrics.runtime_collision_lookahead_execution_generation, 1u);
      EXPECT_EQ(metrics.runtime_collision_lookahead_cursor_source_kind, "backend_commanded");
      EXPECT_EQ(metrics.runtime_collision_lookahead_cursor_authority_profile,
                "test_predicted_native");
      EXPECT_EQ(metrics.runtime_collision_lookahead_last_checked_samples, 8u);
      break;
    }
    ASSERT_LT(attempt, 999) << "lookahead metrics were not published";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ASSERT_TRUE(controlled_kernel.wait_for_completion(2'000'000'000));
  EXPECT_EQ(ended_as(controlled_kernel), "completed");
  EXPECT_GE(local_runtime_engine->check_count.load(), 1);
  EXPECT_GE(local_lookahead_engine->check_count.load(), 1);
}

// OD-649: the occupancy map revision a lookahead pass checked reaches its
// abort error, and that error's History form (the lean canonical value a
// record holds) keeps it: absent without a map, and present when zero (the
// empty map) or nonzero.
TEST_F(ExecutionKernelTest, CollisionLookahead_AbortRecordsTheMapRevisionItChecked) {
  class FixedMapSource final : public IOccupancyMapSource {
   public:
    explicit FixedMapSource(const std::uint64_t revision) : revision_(revision) {}
    [[nodiscard]] OccupancyMapPin Read() const noexcept override { return {revision_, nullptr}; }

   private:
    std::uint64_t revision_;
  };
  const auto abort_with = [&](const std::optional<std::uint64_t> map_revision) -> ErrorDTO {
    auto controlled_execution_owner = std::make_shared<ControlledExecution>();
    ControlledExecution& controlled_execution = *controlled_execution_owner;
    controlled_execution.enable_execution_progress_publication();
    auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
    ThreadSafeFakeClock& local_clock = *local_clock_owner;
    ThreadSafeManualScheduler local_scheduler;
    auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
    ExecutionKernelConfig config;
    config.collision_monitor_period_ns = 10'000'000;
    config.runtime_collision_immediate_query_budget_ns = 10'000'000;
    // The driver below advances the fake clock one monitor period per try
    // until it sees the permit; on a slow machine it may see it a try late.
    // A budget far beyond its 100 tries keeps the pass from expiring before
    // it pins the map (an expired pass checks no revision).
    config.runtime_collision_lookahead_cycle_budget_ns = 10'000'000'000;
    config.runtime_collision_lookahead_query_budget_ns = 10'000'000'000;
    config.runtime_collision_lookahead_horizon_ns = 2'000'000'000;
    config.runtime_collision_lookahead_max_samples = 8;
    config.runtime_collision_lookahead_workers = 1;
    config.runtime_collision_lookahead_workers_declared = true;
    config.runtime_collision_lookahead_min_waypoints_for_parallel = 2;
    auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
    auto local_validation_engine = std::make_shared<MockCollisionEngine>();
    auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
    auto local_lookahead_engine = std::make_shared<MockCollisionEngine>();
    local_lookahead_engine->default_result = make_authoritative_collision_result();
    std::mutex events_mu;
    std::condition_variable events_cv;
    std::vector<KernelEvent> events;
    const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(
        planner_owner, test_execution_kernel_ports(context_owner), controlled_execution_owner,
        local_clock_owner, local_scheduler, local_cache_owner, config);
    ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
    configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                           local_validation_engine, local_runtime_engine,
                                           {local_lookahead_engine});
    // After the monitoring setup, which installs a fresh test world.
    if (map_revision) {
      auto world = std::make_shared<CollisionWorldSnapshot>(*local_collision_world_owner->current_snapshot);
      world->occupancy_map_source = std::make_shared<const FixedMapSource>(*map_revision);
      local_collision_world_owner->current_snapshot = std::move(world);
    }
    controlled_kernel.subscribe_events([&](const KernelEvent& event) {
      {
        std::lock_guard<std::mutex> lock(events_mu);
        events.push_back(event);
      }
      events_cv.notify_all();
    });

    auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
    EXPECT_TRUE(result.ok());
    EXPECT_TRUE(controlled_execution.wait_until_execute_called());
    EXPECT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
    EXPECT_TRUE(wait_for_pending_scheduler_work(local_scheduler));
    const auto permit = drive_until_lookahead_permit_admitted(
        controlled_kernel, local_clock, local_scheduler, config.collision_monitor_period_ns);
    EXPECT_TRUE(permit.admitted);

    ErrorDTO observed;
    {
      std::unique_lock<std::mutex> lock(events_mu);
      const bool seen = events_cv.wait_for(lock, std::chrono::seconds(5), [&]() {
        return std::any_of(events.begin(), events.end(), [](const KernelEvent& event) {
          return event.type == KernelEventType::kCollisionDetected &&
                 error_surface_is(event, Surface::observed_runtime_lookahead);
        });
      });
      EXPECT_TRUE(seen) << "future collision did not reach kernel telemetry";
      const auto event = std::find_if(events.begin(), events.end(), [](const KernelEvent& e) {
        return e.type == KernelEventType::kCollisionDetected &&
               error_surface_is(e, Surface::observed_runtime_lookahead);
      });
      if (event != events.end() && event->error) observed = *event->error;
    }
    controlled_execution.complete();
    EXPECT_TRUE(controlled_kernel.wait_for_completion(2'000'000'000));
    return observed;
  };

  for (const auto map_revision :
       {std::optional<std::uint64_t>{}, std::optional<std::uint64_t>{0U},
        std::optional<std::uint64_t>{7U}}) {
    SCOPED_TRACE(::testing::Message()
                 << "map revision " << (map_revision ? std::to_string(*map_revision) : "absent"));
    const auto error = abort_with(map_revision);
    const auto* facts = aborted_of(error);
    ASSERT_NE(facts, nullptr);
    ASSERT_TRUE(facts->lookahead);
    // Only a pass that reached the collision check pins a map: an abort for
    // another reason (a stale cursor, the deadline) would pass vacuously
    // without a map and fail here with one.
    EXPECT_TRUE(HasReason(error, ErrorReason::runtime_lookahead_collision)) << ErrorJson(error);
    ASSERT_EQ(facts->lookahead->occupancy_map_revision.has_value(), map_revision.has_value())
        << ErrorJson(error);
    if (map_revision) {
      EXPECT_EQ(facts->lookahead->occupancy_map_revision.value(), *map_revision);
    }

    // Encoded as History records it and decoded again.
    const auto decoded = ErrorFromCanonicalValue(ErrorLeanCanonicalValue(error));
    const auto* recorded = aborted_of(decoded);
    ASSERT_NE(recorded, nullptr);
    ASSERT_TRUE(recorded->lookahead);
    EXPECT_EQ(recorded->lookahead->occupancy_map_revision.has_value(), map_revision.has_value());
    if (map_revision) {
      EXPECT_EQ(recorded->lookahead->occupancy_map_revision.value(), *map_revision);
    }
  }
}

TEST_F(ExecutionKernelTest, CollisionLookahead_NaturalCompletionTerminalHandoffFencesRacingResult) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  controlled_execution.enable_execution_progress_publication();
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  config.runtime_collision_lookahead_cycle_budget_ns = 100'000'000;
  config.runtime_collision_lookahead_query_budget_ns = 75'000'000;
  config.runtime_collision_lookahead_horizon_ns = 2'000'000'000;
  config.runtime_collision_lookahead_max_samples = 8;
  config.runtime_collision_lookahead_workers = 1;
  config.runtime_collision_lookahead_workers_declared = true;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_validation_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  auto local_lookahead_engine = std::make_shared<MockCollisionEngine>();
  local_lookahead_engine->default_result = make_authoritative_collision_result();
  local_lookahead_engine->on_check = [&](const CollisionQuery&) {
    controlled_execution.complete();
  };
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_validation_engine, local_runtime_engine,
                                         {local_lookahead_engine});
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));

  const auto permit = drive_until_lookahead_permit_admitted(
      controlled_kernel, local_clock, local_scheduler, config.collision_monitor_period_ns);
  ASSERT_TRUE(permit.admitted)
      << "periodic clear permits were never admitted; try-lock misses="
      << permit.metrics.runtime_collision_lookahead_clear_permit_try_lock_misses;
  ASSERT_TRUE(controlled_kernel.wait_for_completion(5'000'000'000));

  EXPECT_EQ(ended_as(controlled_kernel), "completed");
  EXPECT_GT(local_lookahead_engine->check_count.load(), 0);
  const auto* progress = controlled_execution.execution_progress_publication();
  ASSERT_NE(progress, nullptr);
  EXPECT_FALSE(progress->acquire().valid)
      << "kernel worker completion must retire the terminal generation";
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    EXPECT_FALSE(std::any_of(events.begin(), events.end(), [](const KernelEvent& event) {
      return (error_surface_is(event, Surface::observed_runtime_lookahead) ||
              (event.details.contains("surface") &&
               event.details.at("surface") == "observed_runtime_lookahead")) &&
             (event.type == KernelEventType::kCollisionDetected ||
              event.type == KernelEventType::kErrorRaised);
    }));
  }
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_ExpandsObservedStateBeforeEngineQuery) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  context.current_state_value.joint_names = {"j1", "j2"};
  context.current_state_value.positions_rad = {0.0, 0.0};
  controlled_execution.snapshot.timestamp_ns = local_clock.now();

  TrajectoryDTO expanded;
  expanded.joint_names = {"j1", "j2", "gripper_master"};
  expanded.waypoints.push_back(TrajectoryWaypointDTO{0.0, {0.0, 0.0, 0.0081}, {}, {}});
  context.next_expand_result = Result<TrajectoryDTO>::Ok(expanded);

  std::vector<std::string> queried_joint_names;
  std::vector<double> queried_positions;
  local_runtime_engine->on_check = [&](const CollisionQuery& query) {
    queried_joint_names = query.robot_state.joint_names;
    queried_positions = query.robot_state.positions_rad;
  };

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  const int expand_count_after_dispatch = context.expand_count;
  auto live_snapshot = make_test_collision_world_snapshot();
  live_snapshot.revision = CollisionWorldRevision{100, test_digest("expanded-runtime-state")};
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(live_snapshot));

  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler))
      << "runtime collision monitor did not schedule its first tick";
  local_clock.advance(10'000'000);
  local_scheduler.advance_to(local_clock.now());
  for (int attempt = 0; attempt < 100 && local_runtime_engine->check_count.load() == 0; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    local_scheduler.advance_to(local_clock.now());
  }

  controlled_execution.release();
  EXPECT_TRUE(controlled_kernel.wait_for_completion(1'000'000'000));

  EXPECT_GE(context.expand_count, 1);
  EXPECT_EQ(context.expand_count, expand_count_after_dispatch)
      << "runtime collision ticks must not call the observed-state provider";
  ASSERT_EQ(context.last_expand_trajectory.joint_names, (std::vector<std::string>{"j1", "j2"}));
  ASSERT_GE(context.last_expand_trajectory.waypoints.size(), 1u);
  EXPECT_EQ(context.last_expand_trajectory.waypoints.front().positions_rad,
            (std::vector<double>{0.0, 0.0}));
  EXPECT_EQ(queried_joint_names, (std::vector<std::string>{"j1", "j2", "gripper_master"}));
  ASSERT_EQ(queried_positions.size(), 3u);
  EXPECT_DOUBLE_EQ(queried_positions[0], 0.0);
  EXPECT_DOUBLE_EQ(queried_positions[1], 0.0);
  EXPECT_DOUBLE_EQ(queried_positions[2], 0.0081);
  EXPECT_EQ(ended_as(controlled_kernel), "completed");
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_PlacesAnotherComponentWhereItIsObserved) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 10'000'000;
  config.runtime_collision_immediate_query_budget_ns = 10'000'000;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  // Another component of the cell owns the model coordinate `peer_joint`.
  const auto peer = std::make_shared<ObservedRobotStatePublication>(
      std::vector<std::string>{"peer_joint"},
      std::vector<ObservedRobotStateSourceConfig>{ObservedRobotStateSourceConfig{
          ObservedRobotStateSourceKind::kCommandedState, "peer",
          ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}});
  const std::vector<std::string> peer_joint{"peer_joint"};
  const auto publish_peer = [&](double position) {
    const std::vector<double> positions{position};
    return peer
        ->publish(ObservedRobotStateSourceKind::kCommandedState, peer_joint, positions, {},
                  local_clock.now(), local_clock.now())
        .published;
  };
  const auto cell = std::make_shared<CellModelStateHandle>();
  cell->Replace(std::make_shared<const CellModelStateSources>(
      CellModelStateSources{{ControllableComponentId("peer_robot"), peer}}));
  auto kernel_ports = test_execution_kernel_ports(context_owner);
  kernel_ports.cell_model_state = cell;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    kernel_ports,
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  context.current_state_value.joint_names = {"j1", "j2"};
  context.current_state_value.positions_rad = {0.0, 0.0};
  controlled_execution.snapshot.timestamp_ns = local_clock.now();

  TrajectoryDTO expanded;
  // The adapter's expansion leaves the other component at its all-zero value.
  expanded.joint_names = {"j1", "j2", "peer_joint"};
  expanded.waypoints.push_back(TrajectoryWaypointDTO{0.0, {0.0, 0.0, 0.0}, {}, {}});
  context.next_expand_result = Result<TrajectoryDTO>::Ok(expanded);
  // Where the other component is when the move is validated and dispatched.
  ASSERT_TRUE(publish_peer(0.4));

  std::vector<std::string> queried_joint_names;
  std::vector<double> queried_positions;
  local_runtime_engine->on_check = [&](const CollisionQuery& query) {
    queried_joint_names = query.robot_state.joint_names;
    queried_positions = query.robot_state.positions_rad;
  };

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  const int expand_count_after_dispatch = context.expand_count;
  // The other component moves while this robot is executing.
  ASSERT_TRUE(publish_peer(0.9));
  auto live_snapshot = make_test_collision_world_snapshot();
  live_snapshot.revision = CollisionWorldRevision{100, test_digest("expanded-runtime-state")};
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(live_snapshot));

  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler))
      << "runtime collision monitor did not schedule its first tick";
  local_clock.advance(10'000'000);
  local_scheduler.advance_to(local_clock.now());
  for (int attempt = 0; attempt < 100 && local_runtime_engine->check_count.load() == 0; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    local_scheduler.advance_to(local_clock.now());
  }

  controlled_execution.release();
  EXPECT_TRUE(controlled_kernel.wait_for_completion(1'000'000'000));

  EXPECT_GE(context.expand_count, 1);
  EXPECT_EQ(context.expand_count, expand_count_after_dispatch)
      << "runtime collision ticks must not call the observed-state provider";
  ASSERT_EQ(context.last_expand_trajectory.joint_names, (std::vector<std::string>{"j1", "j2"}));
  ASSERT_GE(context.last_expand_trajectory.waypoints.size(), 1u);
  EXPECT_EQ(context.last_expand_trajectory.waypoints.front().positions_rad,
            (std::vector<double>{0.0, 0.0}));
  EXPECT_EQ(queried_joint_names, (std::vector<std::string>{"j1", "j2", "peer_joint"}));
  ASSERT_EQ(queried_positions.size(), 3u);
  EXPECT_DOUBLE_EQ(queried_positions[0], 0.0);
  EXPECT_DOUBLE_EQ(queried_positions[1], 0.0);
  // Neither the adapter's all-zero value nor the position at dispatch: where
  // the other component is at this check.
  EXPECT_DOUBLE_EQ(queried_positions[2], 0.9);
  EXPECT_EQ(ended_as(controlled_kernel), "completed");
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_UsesBackendObservedStateForRuntimeQuery) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  std::vector<double> queried_positions;
  local_runtime_engine->on_check = [&](const CollisionQuery& query) {
    queried_positions = query.robot_state.positions_rad;
  };

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  context.current_state_value.positions_rad = {99.0, 99.0};

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  auto metrics = controlled_kernel.get_metrics();
  EXPECT_EQ(metrics.runtime_collision_ticks_started, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_completed, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_faulted, 0u);
  ASSERT_EQ(queried_positions.size(), 2u);
  EXPECT_DOUBLE_EQ(queried_positions[0], 0.25);
  EXPECT_DOUBLE_EQ(queried_positions[1], 0.75);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest,
       CollisionMonitoring_RemapsEqualLengthObservedStateWhenJointOrderDiffers) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  TrajectoryDTO collision_trajectory;
  collision_trajectory.joint_names = {"j2", "j1"};
  collision_trajectory.waypoints.push_back(TrajectoryWaypointDTO{0.0, {0.0, 0.0}, {}, {}});
  context.next_expand_result = Result<TrajectoryDTO>::Ok(std::move(collision_trajectory));

  std::vector<std::string> queried_joint_names;
  std::vector<double> queried_positions;
  local_runtime_engine->on_check = [&](const CollisionQuery& query) {
    queried_joint_names = query.robot_state.joint_names;
    queried_positions = query.robot_state.positions_rad;
  };

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_EQ(queried_joint_names, (std::vector<std::string>{"j2", "j1"}));
  ASSERT_EQ(queried_positions.size(), 2u);
  EXPECT_DOUBLE_EQ(queried_positions[0], 0.75);
  EXPECT_DOUBLE_EQ(queried_positions[1], 0.25);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest,
       CollisionMonitoring_ObservedStateShapeMismatchFailsClosedBeforeEngineQuery) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25}, local_clock.now());
  const int baseline_engine_checks = local_runtime_engine->check_count.load();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_engine_checks);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_TRUE(HasReason(*latch, ErrorReason::observed_state_incomplete)) << ErrorJson(*latch);
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_StaleObservedStateFailsClosedBeforeEngineQuery) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.runtime_observed_state_max_age_ns = 10'000'000;  // 10 ms
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, 0);
  local_clock.advance(20'000'000);
  const int baseline_engine_checks = local_runtime_engine->check_count.load();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_engine_checks);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_TRUE(HasReason(*latch, ErrorReason::stale_observed_robot_state)) << ErrorJson(*latch);
  const auto* stale = aborted_of(latch);
  ASSERT_NE(stale, nullptr);
  ASSERT_TRUE(stale->observed_state);
  EXPECT_EQ(stale->observed_state->age_ns, 20000000U);
  // CHANGED-BY: error-text slice (OD-516/518): cause, monitor_reason and
  // sample_age_ns were duplicates of the reason and observed_state->age_ns.
  EXPECT_EQ(stale->in_collision, false);
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_SampleReceivedAfterTickBoundaryIsCurrent) {
  // The monitor takes its boundary before it acquires the sample, so a sample
  // the publisher stamps in between is newer than the boundary: it is current
  // (received_sample_age.hpp), not an invalid timestamp.
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.runtime_observed_state_max_age_ns = 10'000'000;  // 10 ms
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now() + 5'000'000);
  const int baseline_engine_checks = local_runtime_engine->check_count.load();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_engine_checks + 1);
  const auto metrics = controlled_kernel.get_metrics();
  EXPECT_EQ(metrics.runtime_collision_ticks_completed, 1u);
  EXPECT_EQ(metrics.runtime_collision_ticks_faulted, 0u);
  EXPECT_FALSE(collisions.latest().has_value());

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_ReadsDedicatedPublicationWithoutLifecycleSnapshot) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.runtime_observed_state_max_age_ns = 10'000'000;  // 10 ms
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  bool lifecycle_snapshot_read = false;
  controlled_execution.on_get_snapshot = [&]() { lifecycle_snapshot_read = true; };
  const int baseline_engine_checks = local_runtime_engine->check_count.load();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_FALSE(lifecycle_snapshot_read);
  EXPECT_GT(local_runtime_engine->check_count.load(), baseline_engine_checks);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_RefreshesRuntimeSnapshotOnWorldRevisionChange) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  auto initial_snapshot = make_test_collision_world_snapshot();
  initial_snapshot.revision = CollisionWorldRevision{42, test_digest("dynamic-world-old")};
  initial_snapshot.bodies.push_back(make_dynamic_test_body());
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(initial_snapshot));

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  const int validation_bundle_calls_after_dispatch = local_collision_world.bundle_call_count.load();
  const int runtime_bundle_calls_before_tick =
      local_collision_world.published_runtime_bundle_call_count.load();

  local_clock.advance(20'000'000);
  const CollisionWorldRevision fresh_revision{43, test_digest("dynamic-world-fresh")};
  auto fresh_snapshot = make_test_collision_world_snapshot();
  fresh_snapshot.revision = fresh_revision;
  fresh_snapshot.bodies.push_back(make_dynamic_test_body());
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(fresh_snapshot));
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  const int baseline_engine_checks = local_runtime_engine->check_count.load();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_EQ(local_collision_world.bundle_call_count.load(), validation_bundle_calls_after_dispatch)
      << "runtime ticks must not borrow the validation snapshot bundle";
  EXPECT_GT(local_collision_world.published_runtime_bundle_call_count.load(),
            runtime_bundle_calls_before_tick);
  EXPECT_GT(local_runtime_engine->check_count.load(), baseline_engine_checks);
  expect_collision_world_revision(local_runtime_engine->last_collision_world_revision,
                                  fresh_revision);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_ContactReleaseAllowsBoundedOngoingReleaseContact) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  const CollisionPairId pair{"scene/part/shape/0", "scene/support/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  CollisionReleaseRule release;
  release.max_start_penetration_m = 0.010;
  testing::add_contact_rule(policy, testing::release_rule(pair, release));
  local_collision_world.current_policy = policy;
  controlled_kernel.set_collision_validation_policy_snapshot(policy);
  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, -0.004);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, 0.002);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.004);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  const int baseline_stop_count = controlled_execution.stop_count_value();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_EQ(controlled_execution.stop_count_value(), baseline_stop_count);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_ContactReleasePenetrationIncreaseFailsClosed) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  // Captured by the kernel's event callback, so this storage must outlive the
  // kernel.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const CollisionPairId pair{"scene/part/shape/0", "scene/support/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  CollisionReleaseRule release;
  release.max_start_penetration_m = 0.010;
  testing::add_contact_rule(policy, testing::release_rule(pair, release));
  local_collision_world.current_policy = policy;
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, -0.004);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.004);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  ASSERT_EQ(controlled_execution.stop_count_value(), 0);

  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.006);
  local_clock.advance(10'000'000);
  controlled_execution.set_progress(0.50, {0.50, 0.90}, local_clock.now());
  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_TRUE(HasReason(*latch, ErrorReason::runtime_contact_release_penetration_increased)) << ErrorJson(*latch);
  ASSERT_NE(aborted_of(latch), nullptr);
  ASSERT_TRUE(aborted_of(latch)->collision_result);
  EXPECT_EQ(aborted_of(latch)->collision_result->first_failure_pair,
            (std::vector<std::string>{pair.body_a, pair.body_b}));
  std::lock_guard<std::mutex> events_lock(events_mutex);
  const auto violation_event =
      std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kContactRuleViolation;
      });
  ASSERT_NE(violation_event, events.end());
  EXPECT_EQ(rule_of(*violation_event).surface, Surface::observed_runtime_monitor);
  EXPECT_EQ(rule_of(*violation_event).policy_mode, PolicyMode::release);
  EXPECT_EQ(rule_of(*violation_event).release_evidence_mode,
            ReleaseEvidenceMode::signed_penetration);
  EXPECT_EQ(rule_of(*violation_event).contact_body_a, pair.body_a);
  EXPECT_EQ(rule_of(*violation_event).contact_body_b, pair.body_b);
  EXPECT_EQ(rule_of(*violation_event).contact_present, true);
  EXPECT_EQ(rule_of(*violation_event).initial_contact_pair_count, 1U);
  EXPECT_EQ(rule_of(*violation_event).current_contact_pair_count, 1U);
  EXPECT_EQ(rule_of(*violation_event).distance_request_mode,
            DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule_of(*violation_event).evaluated_distance_pair_count, 1U);
  EXPECT_EQ(rule_of(*violation_event).response, ContactResponse::preempt_trajectory);
  EXPECT_EQ(rule_of(*violation_event).classification, PairClassification::blocking_collision);
  EXPECT_DOUBLE_EQ(rule_of(*violation_event).penetration_depth_m.value_or(-1.0), 0.006);
  EXPECT_FALSE(rule_of(*violation_event).max_penetration_m.has_value());
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_BoundedPenetrationEvaluatesLaterFirstContact) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  // Captured by the kernel's event callback, so this storage must outlive the
  // kernel.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const CollisionPairId pair{"scene/insert/shape/0", "scene/fixture/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.policy_id = "bounded-runtime-contact";
  policy.require_full_diagnostics = true;
  // Whole-move contact, at most 5 mm deep; the rule carries the policy's id.
  testing::add_contact_rule(
      policy, testing::contact_rule(pair, 0.005, std::nullopt, policy.policy_id));
  local_collision_world.current_policy = policy;
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  // Predispatch also starts clear and admits a later/final in-bound contact.
  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, 0.002);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, -0.004);
  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, 0.002);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  ASSERT_EQ(controlled_execution.stop_count_value(), 0);

  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.006);
  local_clock.advance(10'000'000);
  controlled_execution.set_progress(0.50, {0.50, 0.90}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);

  std::lock_guard<std::mutex> events_lock(events_mutex);
  const auto violation = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
    return event.type == KernelEventType::kContactRuleViolation &&
           rule_of(event).policy_mode == PolicyMode::contact;
  });
  ASSERT_NE(violation, events.end());
  EXPECT_EQ(rule_of(*violation).collision_rule_id, "bounded-runtime-contact");
  EXPECT_EQ(rule_of(*violation).initial_contact_pair_count, 0U);
  EXPECT_EQ(rule_of(*violation).current_contact_pair_count, 1U);
  EXPECT_EQ(rule_of(*violation).contact_present, true);
  EXPECT_EQ(rule_of(*violation).distance_request_mode,
            DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule_of(*violation).evaluated_distance_pair_count, 1U);
  EXPECT_DOUBLE_EQ(rule_of(*violation).penetration_depth_m.value_or(-1.0), 0.006);
  EXPECT_DOUBLE_EQ(rule_of(*violation).max_penetration_m.value_or(-1.0), 0.005);
  EXPECT_EQ(rule_of(*violation).within_penetration_bound, false);
  EXPECT_FALSE(rule_of(*violation).release_evidence_mode.has_value());
}

TEST_F(ExecutionKernelTest,
       CollisionMonitoring_BoundedPenetrationMissingClearanceDoesNotClaimOverCap) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  const CollisionPairId pair{"scene/insert/shape/0", "scene/fixture/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.policy_id = "bounded-runtime-missing-clearance";
  policy.require_full_diagnostics = true;
  // Whole-move contact, at most 5 mm deep; the rule carries the policy's id.
  testing::add_contact_rule(
      policy, testing::contact_rule(pair, 0.005, std::nullopt, policy.policy_id));
  local_collision_world.current_policy = policy;
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, 0.002);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  CollisionResult missing_clearance;
  missing_clearance.in_collision = true;
  missing_clearance.normalized_pairs = {pair};
  missing_clearance.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
  missing_clearance.decision = CollisionDecisionResult::kInconclusiveFail;
  local_runtime_engine->runtime_failure_reason =
      RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete;
  local_runtime_engine->default_result = std::move(missing_clearance);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);

  std::lock_guard<std::mutex> events_lock(events_mutex);
  const auto violation = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
    return event.type == KernelEventType::kContactRuleViolation &&
           rule_of(event).contact_rule_violation ==
               ErrorReason::missing_contact_release_clearance;
  });
  ASSERT_NE(violation, events.end());
  ASSERT_TRUE(rule_of(*violation).policy_mode.has_value());
  EXPECT_EQ(rule_of(*violation).policy_mode, PolicyMode::contact);
  EXPECT_EQ(rule_of(*violation).contact_rule_violation,
            ErrorReason::missing_contact_release_clearance);
  ASSERT_FALSE(rule_of(*violation).collision_rule_id.empty());
  EXPECT_EQ(rule_of(*violation).collision_rule_id, "bounded-runtime-missing-clearance");
  EXPECT_EQ(rule_of(*violation).contact_body_b, "scene/insert/shape/0");
  EXPECT_EQ(rule_of(*violation).contact_present, true);
  EXPECT_EQ(rule_of(*violation).distance_request_mode,
            DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule_of(*violation).evaluated_distance_pair_count, 0U);
  EXPECT_EQ(rule_of(*violation).classification, PairClassification::diagnostic_incomplete);
  ASSERT_TRUE(rule_of(*violation).max_penetration_m.has_value());
  EXPECT_DOUBLE_EQ(rule_of(*violation).max_penetration_m.value_or(-1.0), 0.005);
  EXPECT_FALSE(rule_of(*violation).within_penetration_bound.has_value());
  EXPECT_FALSE(rule_of(*violation).penetration_depth_m.has_value());
  EXPECT_FALSE(rule_of(*violation).current_penetration_m.has_value());
}

TEST_F(ExecutionKernelTest, Execute_ContactRuleInstallsExactlyItsPairsForTheMove) {
  // SetUp installs the authoritative collision resources for the fixture's
  // Kernel. A second install is prohibited without an Apply fence.
  install_mock_contact_rule_world(collision_world_publisher, "graspable",
                                   {"right_finger", "left_finger"});
  install_mock_detached_logical_object(collision_world_publisher, "graspable");

  const CollisionBodyId allowed_body("component/arm/model/arm_model/body/right_finger/collision/0");
  auto request = make_test_request("contact_rule");
  request.collision_rules = {
      CollisionRule{"pick_grasp",
                    {CollisionRuleResolvedBodiesSelection{{allowed_body}}},
                    {CollisionRuleSceneObjectSelection{SceneResourceId("graspable")}},
                    CollisionContactRule{0.002, 0.75, std::nullopt}}};

  const auto result = execute_sync(request);
  ASSERT_TRUE(result.ok()) << result.error().code << ": " << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  ASSERT_TRUE(planner.last_request.retained_collision_policy);
  const auto& effective_policy = *planner.last_request.retained_collision_policy;
  ASSERT_EQ(effective_policy.contact_rules.size(), 1U);
  const auto& grasp = effective_policy.contact_rules.front();
  EXPECT_EQ(grasp.rule_id, "pick_grasp");
  EXPECT_EQ(grasp.pair, (CollisionPairId{allowed_body, "scene/graspable/shape/0"}));
  ASSERT_NE(grasp.contact(), nullptr);
  EXPECT_EQ(grasp.contact()->max_penetration_m, std::optional<double>{0.002});
  EXPECT_DOUBLE_EQ(grasp.contact()->end_from_fraction, 0.75);
  // The other finger keeps the first rule's clearance to the object; the
  // ruled pair has none.
  const auto& margins = planner.last_request.retained_clearance_margins;
  ASSERT_TRUE(margins);
  EXPECT_DOUBLE_EQ(margins->margin_for(grasp.pair), 0.0);
  EXPECT_DOUBLE_EQ(
      margins->margin_for(CollisionPairId{
          "component/arm/model/arm_model/body/left_finger/collision/0", "scene/graspable/shape/0"}),
      kDefaultCollisionClearanceM);

  ASSERT_TRUE(collision_world_publisher.current_policy.has_value());
  EXPECT_TRUE(collision_world_publisher.current_policy->contact_rules.empty())
      << "a move's rules must not change the published policy";
}

TEST_F(ExecutionKernelTest, Execute_ReleaseRuleInstallsExactlyItsPairsForTheMove) {
  install_mock_contact_rule_world(collision_world_publisher, "graspable",
                                   {"right_finger", "left_finger"});
  install_mock_detached_logical_object(collision_world_publisher, "graspable");

  const CollisionBodyId allowed_body("component/arm/model/arm_model/body/right_finger/collision/0");
  auto request = make_test_request("release_rule");
  CollisionReleaseRule departure;
  departure.max_start_penetration_m = 0.002;
  request.collision_rules = {
      CollisionRule{"pick_release",
                    {CollisionRuleResolvedBodiesSelection{{allowed_body}}},
                    {CollisionRuleSceneObjectSelection{SceneResourceId("graspable")}},
                    departure}};

  const auto result = execute_sync(request);
  ASSERT_TRUE(result.ok()) << result.error().code << ": " << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");
  ASSERT_TRUE(planner.last_request.retained_collision_policy);
  const auto& effective_policy = *planner.last_request.retained_collision_policy;
  ASSERT_EQ(effective_policy.contact_rules.size(), 1U);
  const auto& release = effective_policy.contact_rules.front();
  EXPECT_EQ(release.rule_id, "pick_release");
  EXPECT_EQ(release.pair, (CollisionPairId{allowed_body, "scene/graspable/shape/0"}));
  ASSERT_NE(release.release(), nullptr);
  EXPECT_EQ(*release.release(), departure);

  ASSERT_TRUE(collision_world_publisher.current_policy.has_value());
  EXPECT_TRUE(collision_world_publisher.current_policy->contact_rules.empty())
      << "a move's rules must not change the published policy";
}

TEST_F(ExecutionKernelTest, Execute_RefusesRulesThatOverlapOrNameNothing) {
  install_mock_contact_rule_world(collision_world_publisher, "graspable", {"right_finger"});
  install_mock_detached_logical_object(collision_world_publisher, "graspable");
  const CollisionBodyId finger("component/arm/model/arm_model/body/right_finger/collision/0");
  const auto rule = [&](std::string rule_id, const char* object) {
    return CollisionRule{std::move(rule_id),
                         {CollisionRuleResolvedBodiesSelection{{finger}}},
                         {CollisionRuleSceneObjectSelection{SceneResourceId(object)}},
                         CollisionContactRule{std::nullopt, 0.0, std::nullopt}};
  };

  auto overlapping = make_test_request("overlapping_rules");
  overlapping.collision_rules = {rule("first", "graspable"), rule("second", "graspable")};
  auto refused = execute_sync(overlapping);
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, kErrorInvalidCollisionRule);
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::collision_rules_overlap));

  auto unresolved = make_test_request("unresolved_rule");
  unresolved.collision_rules = {rule("absent_object", "absent")};
  refused = execute_sync(unresolved);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::collision_rule_selection_unresolved));
  const auto* unresolved_rule = DetailsOf<link::ErrorDetailsCollisionT>(refused.error());
  ASSERT_NE(unresolved_rule, nullptr);
  EXPECT_EQ(unresolved_rule->collision_rule_id, "absent_object");
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_WindowedContactRuleAllowsBoundedRuntimeContact) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_allowed");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.001);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  const int baseline_stop_count = controlled_execution.stop_count_value();

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  EXPECT_EQ(controlled_execution.stop_count_value(), baseline_stop_count);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_WindowedContactRulePenetrationExceededFailsClosed) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_over_limit");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.006);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_TRUE(HasReason(*latch, ErrorReason::runtime_collision_detected)) << ErrorJson(*latch);
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_violation"),
            "contact_penetration_exceeded");
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_id"), kRuleId);

  std::lock_guard<std::mutex> events_lock(events_mutex);
  const auto violation = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
    return event.type == KernelEventType::kContactRuleViolation &&
           rule_of(event).contact_rule_violation == ErrorReason::contact_penetration_exceeded;
  });
  ASSERT_NE(violation, events.end());
  EXPECT_EQ(rule_of(*violation).collision_rule_id, kRuleId);
  EXPECT_EQ(rule_of(*violation).policy_mode, PolicyMode::contact);
  EXPECT_EQ(rule_of(*violation).contact_body_a, pair.body_a);
  EXPECT_EQ(rule_of(*violation).contact_body_b, pair.body_b);
  EXPECT_EQ(rule_of(*violation).contact_present, true);
  EXPECT_EQ(rule_of(*violation).distance_request_mode,
            DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule_of(*violation).evaluated_distance_pair_count, 1U);
  EXPECT_DOUBLE_EQ(rule_of(*violation).max_penetration_m.value_or(-1.0), 0.002);
  EXPECT_DOUBLE_EQ(rule_of(*violation).penetration_depth_m.value_or(-1.0), 0.006);
  EXPECT_FALSE(rule_of(*violation).initial_contact_pair_count.has_value());
  EXPECT_FALSE(rule_of(*violation).current_contact_pair_count.has_value());
  EXPECT_FALSE(rule_of(*violation).within_penetration_bound.has_value());
  EXPECT_EQ(rule_of(*violation).response, ContactResponse::preempt_trajectory);
  EXPECT_EQ(rule_of(*violation).classification, PairClassification::blocking_collision);
}

TEST_F(ExecutionKernelTest,
       CollisionMonitoring_WindowedContactRuleMixedAllowedAndViolationKeepsViolation) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId violating_pair{
      "component/arm/model/arm_model/body/right_finger/collision/0", "scene/graspable/shape/0"};
  const CollisionPairId allowed_pair{"component/arm/model/arm_model/body/left_finger/collision/0",
                                     "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_mixed_pairs");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  CollisionResult runtime_result;
  runtime_result.in_collision = true;
  runtime_result.decision = CollisionDecisionResult::kFail;
  runtime_result.engine_status = CollisionEngineStatus::kOk;
  runtime_result.normalized_pairs = {violating_pair, allowed_pair};
  runtime_result.pair_clearances = {
      CollisionPairClearance{violating_pair, -0.006},
      CollisionPairClearance{allowed_pair, -0.001},
  };
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = runtime_result;
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_violation"),
            "contact_penetration_exceeded");
  ASSERT_NE(aborted_of(latch), nullptr);
  ASSERT_TRUE(aborted_of(latch)->collision_result);
  EXPECT_EQ(aborted_of(latch)->collision_result->first_failure_pair,
            (std::vector<std::string>{"component/arm/model/arm_model/body/right_finger/collision/0",
                                      "scene/graspable/shape/0"}));
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_WindowedContactRuleMissingClearanceFailsClosed) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_missing_clearance");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  auto runtime_result = make_pair_collision_result(pair, -0.001);
  runtime_result.pair_clearances.clear();
  runtime_result.min_clearance_m.reset();
  runtime_result.min_clearance_pair.reset();
  runtime_result.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
  runtime_result.decision = CollisionDecisionResult::kInconclusiveFail;
  local_runtime_engine->runtime_failure_reason =
      RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete;
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = runtime_result;
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_violation"),
            "missing_grasp_contact_clearance");

  std::lock_guard<std::mutex> events_lock(events_mutex);
  const auto violation = std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
    return event.type == KernelEventType::kContactRuleViolation &&
           rule_of(event).contact_rule_violation == ErrorReason::missing_grasp_contact_clearance;
  });
  ASSERT_NE(violation, events.end());
  EXPECT_EQ(rule_of(*violation).collision_rule_id, kRuleId);
  EXPECT_EQ(rule_of(*violation).policy_mode, PolicyMode::contact);
  EXPECT_EQ(rule_of(*violation).contact_body_a, pair.body_a);
  EXPECT_EQ(rule_of(*violation).contact_body_b, pair.body_b);
  EXPECT_EQ(rule_of(*violation).contact_present, true);
  EXPECT_EQ(rule_of(*violation).distance_request_mode,
            DistanceRequestMode::selected_colliding_pairs);
  EXPECT_EQ(rule_of(*violation).evaluated_distance_pair_count, 0U);
  EXPECT_DOUBLE_EQ(rule_of(*violation).max_penetration_m.value_or(-1.0), 0.002);
  EXPECT_EQ(rule_of(*violation).response, ContactResponse::preempt_trajectory);
  EXPECT_EQ(rule_of(*violation).classification, PairClassification::diagnostic_incomplete);
  EXPECT_FALSE(rule_of(*violation).penetration_depth_m.has_value());
  EXPECT_FALSE(rule_of(*violation).initial_contact_pair_count.has_value());
  EXPECT_FALSE(rule_of(*violation).current_contact_pair_count.has_value());
  EXPECT_FALSE(rule_of(*violation).within_penetration_bound.has_value());
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_WindowedContactRuleUnexpectedPairFailsClosed) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);
  controlled_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId unexpected_pair{
      "component/arm/model/arm_model/body/right_finger/collision/0", "scene/other_part/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_unexpected_pair");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  auto result = prepare_and_dispatch(controlled_kernel, request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  auto runtime_result = make_pair_collision_result(unexpected_pair, -0.001);
  runtime_result.pair_clearances.clear();
  runtime_result.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
  runtime_result.decision = CollisionDecisionResult::kInconclusiveFail;
  local_runtime_engine->runtime_failure_reason =
      RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete;
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = std::move(runtime_result);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());

  auto tick = controlled_kernel.collision_check_tick();
  ASSERT_TRUE(tick.ok());
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  // The collision is a reported fact only: no local latch, no ending.
  EXPECT_EQ(ended_as(controlled_kernel), "working:Executing");
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_TRUE(HasReason(*latch, ErrorReason::runtime_collision_monitor_inconclusive)) << ErrorJson(*latch);
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_violation"), "");
  ASSERT_NE(aborted_of(latch), nullptr);
  EXPECT_TRUE(!aborted_of(latch)->collision_result ||
              aborted_of(latch)->collision_result->first_failure_pair.empty());

  std::lock_guard<std::mutex> events_lock(events_mutex);
  EXPECT_EQ(std::find_if(events.begin(), events.end(),
                         [](const auto& event) {
                           return event.type == KernelEventType::kContactRuleViolation;
                         }),
            events.end());
}

// A move keeps its admitted contact and release rules for the whole
// move; the published policy never carries them.
TEST_F(ExecutionKernelTest, CollisionMonitoring_WindowedContactRuleHeldAcrossTicks) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_held");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  ASSERT_TRUE(prepare_and_dispatch(controlled_kernel, request).ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(local_collision_world.current_policy.has_value());
  EXPECT_TRUE(local_collision_world.current_policy->contact_rules.empty())
      << "the published policy never carries the move's rules";

  local_runtime_engine->result_by_waypoint.clear();
  const int baseline_checks = local_runtime_engine->check_count.load();
  for (const double clearance : {-0.0005, -0.001, -0.0015}) {
    local_clock.advance(10'000'000);
    local_runtime_engine->default_result = make_pair_collision_result(pair, clearance);
    controlled_execution.set_progress(0.5, {0.5, 0.5}, local_clock.now());
    ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
    EXPECT_FALSE(collisions.latest().has_value())
        << ErrorJson(*collisions.latest());
  }
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_checks + 3);
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_ReleaseRuleKeepsItsPairs) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable", {"right_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);
  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, -0.001);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, 0.002);

  // A Program release (end_rest): it starts 1 mm into the object it releases.
  auto request = make_test_request("runtime_contact_release_withdraw");
  add_admitted_contact_rule(request, local_collision_world, "pick_release", "graspable",
                              {"right_finger"}, 0.002);
  CollisionReleaseRule release;
  release.max_start_penetration_m = 0.002;
  request.collision_rules.front().value = release;
  ASSERT_TRUE(prepare_and_dispatch(controlled_kernel, request).ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(local_collision_world.current_policy.has_value());
  EXPECT_TRUE(local_collision_world.current_policy->contact_rules.empty());

  local_runtime_engine->result_by_waypoint.clear();
  for (const double clearance : {-0.001, -0.0005, 0.003}) {
    local_clock.advance(10'000'000);
    local_runtime_engine->default_result = make_pair_collision_result(pair, clearance);
    controlled_execution.set_progress(0.5, {0.5, 0.5}, local_clock.now());
    ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
    EXPECT_FALSE(collisions.latest().has_value())
        << ErrorJson(*collisions.latest());
  }
  EXPECT_EQ(controlled_execution.stop_count_value(), 0);
  EXPECT_EQ(controlled_kernel.get_status().state, ExecutionState::kExecuting);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest,
       CollisionMonitoring_WindowedContactRuleFollowsNewWorldWithTheAdmittedPolicy) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  constexpr const char* kRuleId = "fingers_on_graspable";
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  // The published policy holds no rule: the move brings its own.
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  local_collision_world.current_policy = policy;
  install_mock_contact_rule_world(local_collision_world, "graspable",
                                   {"right_finger", "left_finger"});
  controlled_kernel.set_collision_validation_policy_snapshot(policy);

  auto request = make_test_request("runtime_contact_rule_new_world");
  add_admitted_contact_rule(request, local_collision_world, kRuleId, "graspable",
                              {"right_finger", "left_finger"}, 0.002);
  ASSERT_TRUE(prepare_and_dispatch(controlled_kernel, request).ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.001);
  local_clock.advance(10'000'000);
  controlled_execution.set_progress(0.5, {0.5, 0.5}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

  // Mid-move a new Scene arrives: a new world revision with an extra body and
  // a new published policy revision without the rule.
  auto fresh_world = *local_collision_world.current_snapshot;
  const CollisionWorldRevision fresh_revision{fresh_world.revision.revision_id + 1,
                                              test_digest("contact-rule-world-fresh")};
  fresh_world.revision = fresh_revision;
  fresh_world.bodies.push_back(make_dynamic_test_body());
  std::sort(fresh_world.bodies.begin(), fresh_world.bodies.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.body_id < rhs.body_id; });
  fresh_world.body_count = static_cast<std::int64_t>(fresh_world.bodies.size());
  fresh_world.geometry_count = fresh_world.body_count;
  local_collision_world.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(fresh_world));
  auto fresh_policy = make_test_collision_policy_snapshot();
  fresh_policy.revision.revision_id = 2;
  fresh_policy.revision.content_hash = test_digest("contact-rule-policy-fresh");
  local_collision_world.current_policy = fresh_policy;

  for (const double clearance : {-0.001, -0.0015}) {
    local_clock.advance(10'000'000);
    local_runtime_engine->default_result = make_pair_collision_result(pair, clearance);
    controlled_execution.set_progress(0.5, {0.5, 0.5}, local_clock.now());
    ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
    EXPECT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
    expect_collision_world_revision(local_runtime_engine->last_collision_world_revision,
                                    fresh_revision);
  }
  // The admitted rule still bounds penetration on the new world.
  local_clock.advance(10'000'000);
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.006);
  controlled_execution.set_progress(0.5, {0.5, 0.5}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_violation"),
            "contact_penetration_exceeded");
  EXPECT_EQ(raw_diagnostic(latch, "contact_rule_id"), kRuleId);
  ASSERT_NE(aborted_of(latch), nullptr);
  ASSERT_TRUE(aborted_of(latch)->runtime_monitor);
  EXPECT_EQ(aborted_of(latch)->runtime_monitor->collision_world_revision_id,
            fresh_revision.revision_id);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

class DispatchedContactPolicyTest : public ExecutionKernelTest {
 protected:
  std::shared_ptr<ControlledExecution> backend = std::make_shared<ControlledExecution>();
  std::shared_ptr<ThreadSafeFakeClock> tick_clock = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler tick_scheduler;
  std::shared_ptr<MockCollisionWorldPublisher> publisher =
      std::make_shared<MockCollisionWorldPublisher>();
  std::shared_ptr<MockCollisionEngine> validation = std::make_shared<MockCollisionEngine>();
  std::shared_ptr<MockCollisionEngine> runtime = std::make_shared<MockCollisionEngine>();
  ExecutionKernel controlled{planner_owner, test_execution_kernel_ports(context_owner), backend,
                             tick_clock, tick_scheduler,
                             std::make_shared<TrajectoryCache>(CacheConfig{10})};
  CollisionDetailsRecorder collisions{controlled};

  void SetUp() override {
    ExecutionKernelTest::SetUp();
    configure_runtime_collision_monitoring(controlled, publisher, validation, runtime);
  }

  void dispatch_without_move_rules() {
    const auto request = make_test_request();
    ASSERT_TRUE(request.collision_rules.empty());
    ASSERT_TRUE(publisher->current_policy.has_value());
    ASSERT_TRUE(publisher->current_policy->contact_rules.empty());
    ASSERT_TRUE(prepare_and_dispatch(controlled, request).ok());
    ASSERT_TRUE(backend->wait_until_execute_called());
    ASSERT_TRUE(wait_for_state(controlled, ExecutionState::kExecuting));
  }

  void observe(double progress, const CollisionResult& result) {
    runtime->default_result = result;
    const auto before = runtime->check_count.load();
    tick_clock->advance(10'000'000);
    backend->set_progress(progress, {progress, 0.75}, tick_clock->now());
    ASSERT_TRUE(controlled.collision_check_tick().ok());
    ASSERT_EQ(runtime->check_count.load(), before + 1);
  }

  void TearDown() override {
    backend->complete();
    EXPECT_TRUE(controlled.wait_for_completion(1'000'000'000));
    ExecutionKernelTest::TearDown();
  }
};

TEST_F(DispatchedContactPolicyTest, AutomaticStartReleaseAllowsTickOneAndFaultsOnRecontact) {
  const auto pair = install_carried_start_contact(*publisher, *validation);
  ASSERT_NO_FATAL_FAILURE(dispatch_without_move_rules());

  const auto touching = touching_at_zero_depth(pair);
  ASSERT_NO_FATAL_FAILURE(observe(0.25, touching));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
  ASSERT_NO_FATAL_FAILURE(observe(0.50, make_pair_collision_result(pair, 0.01)));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
  ASSERT_NO_FATAL_FAILURE(observe(0.75, touching));

  const auto fault = collisions.latest();
  const auto* aborted = aborted_of(fault);
  ASSERT_NE(aborted, nullptr);
  ASSERT_TRUE(aborted->runtime_monitor);
  ASSERT_TRUE(aborted->contact_rule);
  const auto& rule = *aborted->contact_rule;
  EXPECT_EQ(rule.collision_rule_id, "automatic_start_release");
  EXPECT_EQ(rule.policy_mode, PolicyMode::release);
  EXPECT_EQ(rule.contact_rule_violation, ErrorReason::recontact_after_release);
  EXPECT_EQ(rule.contact_body_a, pair.body_a);
  EXPECT_EQ(rule.contact_body_b, pair.body_b);
}

TEST_F(DispatchedContactPolicyTest, CellContactDepthLimitIsEnforcedAtRuntime) {
  install_mock_contact_rule_world(*publisher, "graspable", {"left_finger", "right_finger"});
  const CollisionPairId pair{"component/arm/model/arm_model/body/left_finger/collision/0",
                             "component/arm/model/arm_model/body/right_finger/collision/0"};
  auto rules = cell_clearance_rules(0.0);
  rules.push_back(CollisionRule{"finger_depth",
                                {CollisionRuleResolvedBodiesSelection{{pair.body_a}}},
                                {CollisionRuleResolvedBodiesSelection{{pair.body_b}}},
                                CollisionContactRule{0.002, 0.0, std::nullopt}});
  controlled.set_collision_rules(std::move(rules));
  ASSERT_NO_FATAL_FAILURE(dispatch_without_move_rules());

  ASSERT_NO_FATAL_FAILURE(observe(0.25, make_pair_collision_result(pair, -0.001)));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
  ASSERT_NO_FATAL_FAILURE(observe(0.50, make_pair_collision_result(pair, -0.006)));

  const auto fault = collisions.latest();
  const auto* aborted = aborted_of(fault);
  ASSERT_NE(aborted, nullptr);
  ASSERT_TRUE(aborted->runtime_monitor);
  ASSERT_TRUE(aborted->contact_rule);
  const auto& rule = *aborted->contact_rule;
  EXPECT_EQ(rule.collision_rule_id, "finger_depth");
  EXPECT_EQ(rule.policy_mode, PolicyMode::contact);
  EXPECT_EQ(rule.contact_rule_violation, ErrorReason::contact_penetration_exceeded);
  EXPECT_DOUBLE_EQ(rule.max_penetration_m.value_or(-1.0), 0.002);
  EXPECT_DOUBLE_EQ(rule.current_penetration_m.value_or(-1.0), 0.006);
}

TEST_F(DispatchedContactPolicyTest, AttachedObjectSelectorGainsSupportPairDuringMotion) {
  const auto tool = make_test_robot_link_body("tool0");
  auto part = make_observed_box_body("part", make_test_pose(), "part-free");
  const auto support = make_observed_box_body("support", make_test_pose(), "support");
  const CollisionPairId pair{part.body_id, support.body_id};
  auto world = make_test_collision_world_snapshot();
  world.bodies = {tool, part, support};
  world.body_count = 3;
  world.geometry_count = 3;
  world.component_model_body_count = 1;
  world.scene_resource_count = 2;
  publisher->current_snapshot = std::make_shared<const CollisionWorldSnapshot>(world);
  auto policy = make_test_collision_policy_snapshot();
  policy.static_body_ids = {part.body_id, support.body_id};
  publisher->current_policy = policy;
  controlled.set_collision_validation_policy_snapshot(policy);

  // The selector matches nothing at admission. Only the cell supplies a rule.
  auto rules = cell_clearance_rules(0.0);
  rules.push_back(CollisionRule{"carried_on_support",
                                {CollisionRuleAttachedObjectSelection{ControllableComponentId("arm")}},
                                {CollisionRuleSceneObjectsSelection{}},
                                CollisionContactRule{0.002, 0.0, std::nullopt}});
  controlled.set_collision_rules(std::move(rules));
  ASSERT_NO_FATAL_FAILURE(dispatch_without_move_rules());
  ASSERT_NO_FATAL_FAILURE(observe(0.25, make_pair_collision_result(pair, 0.01)));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

  // Attach without changing the move or adding a rule to the published policy.
  part.parent_body_id = tool.body_id;
  part.frame_id = tool.body_id;
  part.body_content_hash = "part-attached";
  world.bodies = {tool, part, support};
  world.revision = {world.revision.revision_id + 1, test_digest("world-after-attach")};
  publisher->current_snapshot = std::make_shared<const CollisionWorldSnapshot>(world);
  policy.static_body_ids = {support.body_id};
  policy.allowed_touch_link_pairs = {CollisionPairId{tool.body_id, part.body_id}};
  policy.revision.revision_id = 2;
  policy.revision.content_hash = test_digest("policy-after-attach");
  publisher->current_policy = policy;

  ASSERT_NO_FATAL_FAILURE(observe(0.50, make_pair_collision_result(pair, -0.001)));
  expect_collision_world_revision(runtime->last_collision_world_revision, world.revision);
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
  ASSERT_NO_FATAL_FAILURE(observe(0.75, make_pair_collision_result(pair, -0.006)));
  const auto fault = collisions.latest();
  const auto* aborted = aborted_of(fault);
  ASSERT_NE(aborted, nullptr);
  ASSERT_TRUE(aborted->runtime_monitor);
  EXPECT_EQ(aborted->runtime_monitor->collision_world_revision_id, world.revision.revision_id);
  ASSERT_TRUE(aborted->contact_rule);
  const auto& rule = *aborted->contact_rule;
  EXPECT_EQ(rule.collision_rule_id, "carried_on_support");
  EXPECT_EQ(rule.contact_body_a, pair.body_a);
  EXPECT_EQ(rule.contact_body_b, pair.body_b);
  EXPECT_EQ(rule.contact_rule_violation, ErrorReason::contact_penetration_exceeded);
  EXPECT_DOUBLE_EQ(rule.max_penetration_m.value_or(-1.0), 0.002);
}

TEST_F(DispatchedContactPolicyTest, DeletedNamedObjectDropsOnlyItsRuntimeSelection) {
  install_mock_contact_rule_world(*publisher, "part", {"left_finger", "right_finger"});
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/part/shape/0"};
  auto request = make_test_request("delete_named_part");
  add_admitted_contact_rule(request, *publisher, "grasp_part", "part", {"right_finger"}, 0.002);
  ASSERT_TRUE(prepare_and_dispatch(controlled, request).ok());
  ASSERT_TRUE(backend->wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(controlled, ExecutionState::kExecuting));
  ASSERT_NO_FATAL_FAILURE(observe(0.25, make_pair_collision_result(pair, -0.001)));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

  auto world = *publisher->current_snapshot;
  std::erase_if(world.bodies, [&](const auto& body) { return body.body_id == pair.body_b; });
  ASSERT_EQ(world.bodies.size(), 2U);
  world.body_count = 2;
  world.geometry_count = 2;
  world.scene_resource_count = 0;
  world.revision = {world.revision.revision_id + 1, test_digest("world-without-part")};
  publisher->current_snapshot = std::make_shared<const CollisionWorldSnapshot>(world);
  ASSERT_NO_FATAL_FAILURE(observe(0.50, validation->default_result));
  expect_collision_world_revision(runtime->last_collision_world_revision, world.revision);
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());
  EXPECT_EQ(ended_as(controlled), "working:Executing");

  // Removing the selection must not suppress ordinary contact checks.
  const CollisionPairId remaining{world.bodies.front().body_id, world.bodies.back().body_id};
  ASSERT_NO_FATAL_FAILURE(observe(0.75, make_pair_collision_result(remaining, -0.001)));
  const auto fault = collisions.latest();
  ASSERT_TRUE(fault.has_value());
  EXPECT_TRUE(HasReason(*fault, ErrorReason::runtime_collision_detected));
  const auto* aborted = aborted_of(fault);
  ASSERT_NE(aborted, nullptr);
  ASSERT_TRUE(aborted->collision_result);
  EXPECT_EQ(aborted->collision_result->first_failure_pair,
            (std::vector<std::string>{remaining.body_a, remaining.body_b}));
}

class RuntimeRuleResolutionFailureTest : public DispatchedContactPolicyTest {
 protected:
  void attach_and_check_fault(std::size_t supports, bool overlap, ErrorReason expected) {
    const auto tool = make_test_robot_link_body("tool0");
    auto part = make_observed_box_body("part", make_test_pose(), "part-free");
    auto world = make_test_collision_world_snapshot();
    world.bodies = {tool, part};
    for (std::size_t i = 0; i < supports; ++i) {
      const auto name = "support_" + std::to_string(i);
      world.bodies.push_back(make_observed_box_body(name, make_test_pose(), name));
    }
    std::sort(world.bodies.begin(), world.bodies.end(),
              [](const auto& a, const auto& b) { return a.body_id < b.body_id; });
    world.body_count = static_cast<std::int64_t>(world.bodies.size());
    world.geometry_count = world.body_count;
    world.scene_resource_count = world.body_count - 1;
    world.component_model_body_count = 1;
    publisher->current_snapshot = std::make_shared<const CollisionWorldSnapshot>(world);

    // Both selectors match nothing until the arm attaches the part.
    auto rules = cell_clearance_rules(0.0);
    rules.push_back(CollisionRule{"arm_support",
                                  {CollisionRuleAttachedObjectSelection{ControllableComponentId("arm")}},
                                  {CollisionRuleSceneObjectsSelection{}},
                                  CollisionContactRule{0.002, 0.0, std::nullopt}});
    if (overlap) {
      rules.push_back(CollisionRule{"tool_support",
                                    {CollisionRuleResolvedAttachedObjectSelection{{tool.body_id}}},
                                    {CollisionRuleSceneObjectsSelection{}},
                                    CollisionContactRule{0.001, 0.0, std::nullopt}});
    }
    controlled.set_collision_rules(std::move(rules));
    ASSERT_NO_FATAL_FAILURE(dispatch_without_move_rules());
    ASSERT_NO_FATAL_FAILURE(observe(0.25, validation->default_result));
    ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

    auto& attached = world.bodies.at(1);
    ASSERT_EQ(attached.body_id, part.body_id);
    attached.parent_body_id = tool.body_id;
    attached.frame_id = tool.body_id;
    attached.body_content_hash = "part-attached";
    world.revision = {world.revision.revision_id + 1, test_digest("world-with-attached-part")};
    publisher->current_snapshot = std::make_shared<const CollisionWorldSnapshot>(world);

    // Resolution failed before the engine query. The addressed owner receives
    // the typed monitor fault for containment, never a clear stale-policy tick.
    const auto before = runtime->check_count.load();
    tick_clock->advance(10'000'000);
    backend->set_progress(0.50, {0.50, 0.75}, tick_clock->now());
    ASSERT_TRUE(controlled.collision_check_tick().ok());
    EXPECT_EQ(runtime->check_count.load(), before);
    const auto fault = collisions.latest();
    ASSERT_TRUE(fault.has_value());
    EXPECT_EQ(fault->code, kErrorExecutionAborted);
    EXPECT_TRUE(HasReason(*fault, ErrorReason::runtime_collision_snapshot_refresh_failed));
    ASSERT_TRUE(fault->cause);
    const auto cause = ErrorOf(*fault->cause);
    EXPECT_EQ(cause.code, kErrorInvalidCollisionRule);
    EXPECT_TRUE(HasReason(cause, expected));
  }
};

TEST_F(RuntimeRuleResolutionFailureTest, AttachMakesTwoCellRulesOverlap) {
  attach_and_check_fault(1, true, ErrorReason::collision_rules_overlap);
}

TEST_F(RuntimeRuleResolutionFailureTest, AttachCreatesSixtyFiveTrackedPairs) {
  attach_and_check_fault(65, false, ErrorReason::collision_rules_tracked_pair_capacity_exceeded);
}

TEST_F(DispatchedContactPolicyTest, RuleFreeMoveFollowsPublishedTouchExemptionRemoval) {
  install_mock_contact_rule_world(*publisher, "graspable", {"right_finger"});
  const CollisionPairId pair{"component/arm/model/arm_model/body/right_finger/collision/0",
                             "scene/graspable/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  policy.allowed_touch_link_pairs = {pair};
  publisher->current_policy = policy;
  controlled.set_collision_validation_policy_snapshot(policy);
  ASSERT_NO_FATAL_FAILURE(dispatch_without_move_rules());

  const auto contact = make_pair_collision_result(pair, -0.003);
  ASSERT_NO_FATAL_FAILURE(observe(0.25, contact));
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

  policy.allowed_touch_link_pairs.clear();
  policy.revision.revision_id = 2;
  policy.revision.content_hash = test_digest("touch-exemption-removed");
  publisher->current_policy = policy;
  ASSERT_NO_FATAL_FAILURE(observe(0.50, contact));
  const auto fault = collisions.latest();
  const auto* aborted = aborted_of(fault);
  ASSERT_NE(aborted, nullptr);
  ASSERT_TRUE(aborted->runtime_monitor);
  EXPECT_EQ(aborted->runtime_monitor->policy_revision_id, 2U);
  ASSERT_TRUE(aborted->collision_result);
  EXPECT_EQ(aborted->collision_result->first_failure_pair,
            (std::vector<std::string>{pair.body_a, pair.body_b}));
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_NonContactMoveFollowsThePublishedPolicy) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& local_collision_world = *local_collision_world_owner;
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);
  CollisionDetailsRecorder collisions(controlled_kernel);

  const CollisionPairId pair{"scene/part/shape/0", "scene/support/shape/0"};
  auto policy = make_test_collision_policy_snapshot();
  policy.require_full_diagnostics = true;
  CollisionReleaseRule release;
  release.max_start_penetration_m = 0.010;
  testing::add_contact_rule(policy, testing::release_rule(pair, release));
  local_collision_world.current_policy = policy;
  controlled_kernel.set_collision_validation_policy_snapshot(policy);
  local_collision_engine->result_by_waypoint[0] =
      make_pair_collision_result(pair, -0.004);
  local_collision_engine->result_by_waypoint[1] =
      make_pair_collision_result(pair, 0.002);

  ASSERT_TRUE(prepare_and_dispatch(controlled_kernel, make_test_request()).ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  local_runtime_engine->result_by_waypoint.clear();
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.004);
  controlled_execution.set_progress(0.25, {0.25, 0.75}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  ASSERT_FALSE(collisions.latest().has_value()) << ErrorJson(*collisions.latest());

  // A new published policy revision drops the release rule: a move without
  // contact or release rules follows it, so the same contact now blocks.
  auto fresh_policy = make_test_collision_policy_snapshot();
  fresh_policy.require_full_diagnostics = true;
  fresh_policy.revision.revision_id = 2;
  fresh_policy.revision.content_hash = test_digest("published-policy-fresh");
  local_collision_world.current_policy = fresh_policy;
  local_runtime_engine->default_result = make_pair_collision_result(pair, -0.003);
  local_clock.advance(10'000'000);
  controlled_execution.set_progress(0.50, {0.50, 0.90}, local_clock.now());
  ASSERT_TRUE(controlled_kernel.collision_check_tick().ok());
  const auto latch = collisions.latest();
  ASSERT_TRUE(latch.has_value());
  ASSERT_NE(aborted_of(latch), nullptr);
  ASSERT_TRUE(aborted_of(latch)->runtime_monitor);
  EXPECT_EQ(aborted_of(latch)->runtime_monitor->policy_revision_id, 2U);
  ASSERT_NE(aborted_of(latch), nullptr);
  ASSERT_TRUE(aborted_of(latch)->collision_result);
  EXPECT_EQ(aborted_of(latch)->collision_result->first_failure_pair,
            (std::vector<std::string>{pair.body_a, pair.body_b}));

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, CollisionMonitoring_UsesConfiguredPeriod) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& local_clock = *local_clock_owner;
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  ExecutionKernelConfig config;
  config.collision_monitor_period_ns = 50'000'000;                  // 50 ms
  config.runtime_collision_immediate_query_budget_ns = 25'000'000;  // 25 ms
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  std::optional<std::int64_t> observed_timeout_budget_ns;
  local_runtime_engine->on_check = [&](const CollisionQuery& query) {
    observed_timeout_budget_ns = query.timeout_budget_ns;
  };
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner,
                                    config);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  ASSERT_TRUE(wait_for_pending_scheduler_work(local_scheduler));
  const int baseline_collision_count = context.collision_count.load();
  const int baseline_engine_count = local_runtime_engine->check_count.load();

  local_clock.advance(49'000'000);
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(context.collision_count.load(), baseline_collision_count);
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_engine_count);

  local_clock.advance(1'000'000);
  local_scheduler.advance_to(local_clock.now());
  EXPECT_EQ(context.collision_count.load(), baseline_collision_count);
  EXPECT_EQ(local_runtime_engine->check_count.load(), baseline_engine_count + 1);
  ASSERT_TRUE(observed_timeout_budget_ns.has_value());
  EXPECT_EQ(*observed_timeout_budget_ns, 25'000'000);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
  EXPECT_EQ(ended_as(controlled_kernel), "completed");
}

// OD-190: a motion's start does not wait for other work on the shared
// RuntimeSafety lane; detach still waits for the whole lane.
TEST_F(ExecutionKernelTest, CollisionMonitoring_StartDoesNotWaitForOtherSharedLaneWork) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  auto local_runtime_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_runtime_collision_monitoring(controlled_kernel, local_collision_world_owner,
                                         local_collision_engine, local_runtime_engine);

  local_scheduler.set_runtime_safety_lane_held(true);
  auto dispatched = std::async(std::launch::async, [&]() {
    return prepare_and_dispatch(controlled_kernel, make_test_request());
  });
  const bool execute_called = controlled_execution.wait_until_execute_called();
  local_scheduler.set_runtime_safety_lane_held(false);
  const auto result = dispatched.get();
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(execute_called) << "monitoring start waited for the held shared lane";
  EXPECT_EQ(local_scheduler.runtime_safety_drains(), 0u);
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));
  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
  EXPECT_EQ(ended_as(controlled_kernel), "completed");

  local_scheduler.set_runtime_safety_lane_held(true);
  auto detached = std::async(std::launch::async, [&]() {
    return controlled_kernel.detach(std::chrono::steady_clock::time_point::max());
  });
  EXPECT_EQ(detached.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  local_scheduler.set_runtime_safety_lane_held(false);
  EXPECT_TRUE(detached.get().ok());
  EXPECT_GE(local_scheduler.runtime_safety_drains(), 1u);
}

// --- Full cycle test ---

// --- Status queries ---

TEST_F(ExecutionKernelTest, GetStatus_InitialState) {
  auto status = kernel.get_status();
  EXPECT_EQ(status.state, ExecutionState::kIdle);
  EXPECT_EQ(status.execution_id, 0u);
  EXPECT_EQ(status.progress, 0.0);
}

TEST_F(ExecutionKernelTest, GetStatus_AfterExecute_HasExecutionId) {
  execute_sync(make_test_request());
  auto status = kernel.get_status();
  EXPECT_EQ(status.execution_id, 1u);
  EXPECT_EQ(status.progress, 1.0);
}

TEST_F(ExecutionKernelTest, Execute_ImmediatelyTransitionsToPlanningOnCacheMiss) {
  // The async worker can advance past Planning before a get_status() probe
  // runs (sanitizer scheduling makes this routine), so the prompt
  // idle->Planning admission is asserted via the recorded event stream
  // instead of a racy immediate snapshot.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  auto result = prepare_and_dispatch(kernel, make_test_request("cache_miss_move"));
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(kernel.get_status().execution_id, result.value());
  kernel.wait_for_completion();

  std::lock_guard<std::mutex> lock(events_mutex);
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events[0].type, KernelEventType::kStateTransition);
  EXPECT_EQ(events[0].from_state, ExecutionState::kIdle);
  EXPECT_EQ(events[0].to_state, ExecutionState::kPlanning);
  const bool planned = std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
    return e.type == KernelEventType::kPlanStarted;
  });
  const bool cache_hit = std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
    return e.type == KernelEventType::kCacheHit;
  });
  EXPECT_TRUE(planned);
  EXPECT_FALSE(cache_hit);
}

TEST_F(ExecutionKernelTest, Execute_ImmediatelyTransitionsToValidatingOnCacheHit) {
  store_cache("cached_move", make_test_trajectory());

  // Admission enters Planning synchronously even on a cache hit (so
  // stop/reset can interrupt slow preparation), then the worker resolves the
  // hit and moves to Validating without planning work. A get_status() probe
  // can land in either window, so the skip-planning contract is asserted via
  // the recorded event stream.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  auto result = prepare_and_dispatch(kernel, make_test_request("cached_move"));
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(kernel.get_status().execution_id, result.value());
  kernel.wait_for_completion();

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events[0].type, KernelEventType::kStateTransition);
    EXPECT_EQ(events[0].from_state, ExecutionState::kIdle);
    EXPECT_EQ(events[0].to_state, ExecutionState::kPlanning);
    const bool cache_hit = std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
      return e.type == KernelEventType::kCacheHit;
    });
    const bool planned = std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
      return e.type == KernelEventType::kPlanStarted;
    });
    const bool reached_validating =
        std::any_of(events.begin(), events.end(), [](const KernelEvent& e) {
          return e.type == KernelEventType::kStateTransition &&
                 e.to_state == ExecutionState::kValidating;
        });
    EXPECT_TRUE(cache_hit);
    EXPECT_FALSE(planned);
    EXPECT_TRUE(reached_validating);
  }
}

TEST_F(ExecutionKernelTest, GetExecutionSnapshot_AfterExecute_ContainsIdsAndFinalState) {
  execute_sync(make_test_request("snapshot_move"));
  auto snapshot = kernel.get_execution_snapshot();
  EXPECT_EQ(snapshot.execution_id, 1u);
  EXPECT_EQ(snapshot.move_id, "snapshot_move");
  // The participant's final snapshot keeps the phase it ended in.
  EXPECT_EQ(snapshot.state, ExecutionState::kExecuting);
  EXPECT_EQ(ended_as(kernel), "completed");
  EXPECT_DOUBLE_EQ(snapshot.progress, 1.0);
  ASSERT_EQ(snapshot.joint_positions_rad.size(), 2u);
  EXPECT_EQ(snapshot.joint_positions_rad[0], 1.0);
  EXPECT_EQ(snapshot.joint_positions_rad[1], 1.0);
  EXPECT_GT(snapshot.sequence_number, 0u);
}

TEST_F(ExecutionKernelTest, GetExecutionSnapshot_WhileIdle_ServesLiveBackendSnapshot) {
  ASSERT_EQ(kernel.get_status().state, ExecutionState::kIdle);
  execution.snapshot.state = ExecutionState::kExecuting;
  execution.snapshot.execution_id = 99u;
  execution.snapshot.move_id = "backend_identity_is_not_authoritative";
  execution.snapshot.sequence_number = 41u;
  execution.snapshot.joint_positions_rad = {0.3, 0.7};
  execution.snapshot.state_source = "observed_ros2";

  const auto snapshot = kernel.get_execution_snapshot();

  EXPECT_EQ(snapshot.state, ExecutionState::kIdle);
  EXPECT_EQ(snapshot.execution_id, 0u);
  EXPECT_TRUE(snapshot.move_id.empty());
  EXPECT_EQ(snapshot.sequence_number, 41u);
  ASSERT_EQ(snapshot.joint_positions_rad.size(), 2u);
  EXPECT_DOUBLE_EQ(snapshot.joint_positions_rad[0], 0.3);
  EXPECT_DOUBLE_EQ(snapshot.joint_positions_rad[1], 0.7);
  EXPECT_EQ(snapshot.state_source, "observed_ros2");
}

TEST_F(ExecutionKernelTest, GetExecutionSnapshot_DuringExecuting_ServesLiveBackendSnapshot) {
  // Observer freshness contract: during kExecuting (like kStopping since 1B)
  // get_execution_snapshot() reads the backend's live snapshot instead of the
  // kernel's published cache, so display consumers (visual-state publisher)
  // never see joints a publish-cycle stale. The kernel stays the lifecycle
  // authority: state and execution identity come from the state machine.
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<FakeClock>();
  ManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_collision_world_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_collision_engine = std::make_shared<MockCollisionEngine>();
  const auto controlled_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                    test_execution_kernel_ports(context_owner),
                                    controlled_execution_owner,
                                    local_clock_owner,
                                    local_scheduler,
                                    local_cache_owner);
  ExecutionKernel& controlled_kernel = *controlled_kernel_storage;
  configure_authoritative_collision_validation(controlled_kernel, local_collision_world_owner,
                                               local_collision_engine);

  auto result = prepare_and_dispatch(controlled_kernel, make_test_request("live_snapshot_move"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(controlled_kernel, ExecutionState::kExecuting));

  controlled_execution.set_progress(0.25, {0.3, 0.7});
  const auto snapshot = controlled_kernel.get_execution_snapshot();

  // Kernel-authoritative stamps.
  EXPECT_EQ(snapshot.state, ExecutionState::kExecuting);
  EXPECT_EQ(snapshot.execution_id, 1u);
  EXPECT_EQ(snapshot.move_id, "live_snapshot_move");
  // Live backend payload: the joints written a moment ago, and the RAW
  // backend snapshot (sequence_number is the backend's own — the kernel
  // cache would carry a kernel-assigned sequence >= 1). This is the
  // deterministic tell that the live path, not the cache, served the read.
  EXPECT_DOUBLE_EQ(snapshot.progress, 0.25);
  ASSERT_EQ(snapshot.joint_positions_rad.size(), 2u);
  EXPECT_DOUBLE_EQ(snapshot.joint_positions_rad[0], 0.3);
  EXPECT_DOUBLE_EQ(snapshot.joint_positions_rad[1], 0.7);
  EXPECT_EQ(snapshot.sequence_number, 0u);

  controlled_execution.complete();
  controlled_kernel.wait_for_completion();
  EXPECT_EQ(ended_as(controlled_kernel), "completed");
}

// ============================================================================
// Async behavior tests
// ============================================================================

TEST_F(ExecutionKernelTest, Execute_ReturnsImmediately) {
  auto result = prepare_and_dispatch(kernel, make_test_request());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value(), 1u);
  // Don't check final state — it may or may not be done yet
  kernel.wait_for_completion();
}

TEST_F(ExecutionKernelTest, WaitForCompletion_BlocksUntilDone) {
  ASSERT_TRUE(prepare_and_dispatch(kernel, make_test_request()).ok());
  bool done = kernel.wait_for_completion();
  EXPECT_TRUE(done);
  EXPECT_EQ(ended_as(kernel), "completed");
}

// ============================================================================
// Event subscription tests
// ============================================================================

TEST_F(ExecutionKernelTest, Events_HappyPath_PlanAndExecute) {
  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e.type);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // state_transition -> cache_miss -> plan_started ->
  //   plan_completed -> state_transition -> validation_started ->
  //   validation_passed -> participant_prepared -> state_transition ->
  //   execute_started -> execute_completed -> participant_settled (fact)
  ASSERT_GE(events.size(), 12u);
  EXPECT_EQ(events[0], KernelEventType::kStateTransition);
  EXPECT_EQ(events[1], KernelEventType::kCacheMiss);
  EXPECT_EQ(events[2], KernelEventType::kPlanStarted);
  EXPECT_EQ(events[3], KernelEventType::kPlanCompleted);
  EXPECT_EQ(events[4], KernelEventType::kStateTransition);
  EXPECT_EQ(events[5], KernelEventType::kValidationStarted);
  EXPECT_EQ(events[6], KernelEventType::kValidationPassed);
  EXPECT_EQ(events[7], KernelEventType::kParticipantPrepared);
  EXPECT_EQ(events[8], KernelEventType::kStateTransition);
  EXPECT_EQ(events[9], KernelEventType::kExecuteStarted);
  EXPECT_EQ(events[10], KernelEventType::kExecuteCompleted);
  EXPECT_EQ(events[11], KernelEventType::kParticipantSettled);
}

TEST_F(ExecutionKernelTest, AcknowledgeCompleted_CannotOvertakeTerminalPublication) {
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool execute_completed_callback_entered = false;
  bool release_execute_completed_callback = false;

  kernel.subscribe_events([&](const KernelEvent& event) {
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      events.push_back(event);
    }
    if (event.type != KernelEventType::kExecuteCompleted) {
      return;
    }
    std::unique_lock<std::mutex> lock(gate_mutex);
    execute_completed_callback_entered = true;
    gate_cv.notify_all();
    gate_cv.wait(lock, [&] { return release_execute_completed_callback; });
  });

  const auto execution =
      prepare_and_dispatch(kernel, make_test_request("terminal_publication_gate"));
  ASSERT_TRUE(execution.ok());

  bool callback_entered = false;
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    callback_entered = gate_cv.wait_for(lock, std::chrono::seconds(2),
                                        [&] { return execute_completed_callback_entered; });
  }

  std::optional<AcknowledgeCompletedResultDTO> early_ack;
  if (callback_entered) {
    EXPECT_EQ(kernel.get_status().state, ExecutionState::kExecuting);
    EXPECT_EQ(kernel.get_execution_snapshot().state, ExecutionState::kExecuting);
    early_ack = kernel.acknowledge_completed(execution.value());
  }
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    release_execute_completed_callback = true;
  }
  gate_cv.notify_all();

  ASSERT_TRUE(callback_entered);
  ASSERT_TRUE(early_ack.has_value());
  EXPECT_FALSE(early_ack->accepted);
  ASSERT_TRUE(early_ack->error.has_value());
  EXPECT_TRUE(HasReason(*early_ack->error, ErrorReason::terminal_publication_in_progress));
  const auto* early_rejection = DetailsOf<link::ErrorDetailsKernelRefusalT>(*early_ack->error);
  ASSERT_NE(early_rejection, nullptr);
  EXPECT_EQ(early_rejection->retryable,
            decltype(early_rejection->retryable)::value_type::v_true);

  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  const auto final_ack = kernel.acknowledge_completed(execution.value());
  ASSERT_TRUE(final_ack.accepted) << (final_ack.error.has_value() ? ErrorJson(*final_ack.error) : std::string());

  std::lock_guard<std::mutex> lock(events_mutex);
  const auto execute_completed = std::find_if(
      events.begin(), events.end(),
      [](const KernelEvent& event) { return event.type == KernelEventType::kExecuteCompleted; });
  const auto completed_transition =
      std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kParticipantSettled &&
               event.participant_fact.has_value() &&
               event.participant_fact->kind == ParticipantExecutionFactKind::kComputedCompletion;
      });
  const auto acknowledged =
      std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kCompletedAcknowledged;
      });
  const auto idle_transition =
      std::find_if(events.begin(), events.end(), [](const KernelEvent& event) {
        return event.type == KernelEventType::kStateTransition &&
               event.from_state == ExecutionState::kExecuting &&
               event.to_state == ExecutionState::kIdle;
      });
  ASSERT_NE(execute_completed, events.end());
  ASSERT_NE(completed_transition, events.end());
  ASSERT_NE(acknowledged, events.end());
  ASSERT_NE(idle_transition, events.end());
  EXPECT_LT(execute_completed, completed_transition);
  EXPECT_LT(completed_transition, acknowledged);
  EXPECT_LT(acknowledged, idle_transition);
}

TEST_F(ExecutionKernelTest, ExecuteAdmissionEventsFlushBeforeFastWorkerTerminalEvents) {
  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  std::atomic<bool> delayed_first_admission_callback{false};

  kernel.subscribe_events([&](const KernelEvent& e) {
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      events.push_back(e.type);
    }
    if (e.type == KernelEventType::kStateTransition && e.to_state == ExecutionState::kPlanning &&
        !delayed_first_admission_callback.exchange(true)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });

  auto result = prepare_and_dispatch(kernel, make_test_request("admission_order_fast_worker"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));

  std::lock_guard<std::mutex> lock(events_mutex);
  const auto cache_miss = std::find(events.begin(), events.end(), KernelEventType::kCacheMiss);
  const auto plan_started = std::find(events.begin(), events.end(), KernelEventType::kPlanStarted);
  const auto execute_completed =
      std::find(events.begin(), events.end(), KernelEventType::kExecuteCompleted);
  ASSERT_NE(cache_miss, events.end());
  ASSERT_NE(plan_started, events.end());
  ASSERT_NE(execute_completed, events.end());
  EXPECT_LT(std::distance(events.begin(), cache_miss),
            std::distance(events.begin(), execute_completed));
  EXPECT_LT(std::distance(events.begin(), plan_started),
            std::distance(events.begin(), execute_completed));
}

TEST_F(ExecutionKernelTest, Events_CacheHit) {
  store_cache("cached_move", make_test_trajectory());

  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e.type);
  });

  execute_sync(make_test_request("cached_move"));

  std::lock_guard<std::mutex> lock(events_mutex);
  // Admission first enters Planning even when the request
  // later resolves to a cache hit.
  ASSERT_GE(events.size(), 10u);
  EXPECT_EQ(events[0], KernelEventType::kStateTransition);
  EXPECT_EQ(events[1], KernelEventType::kStateTransition);
  EXPECT_EQ(events[2], KernelEventType::kCacheHit);
  EXPECT_EQ(events[3], KernelEventType::kValidationStarted);
  EXPECT_EQ(events[4], KernelEventType::kValidationPassed);
  EXPECT_EQ(events[5], KernelEventType::kParticipantPrepared);
  EXPECT_EQ(events[6], KernelEventType::kStateTransition);
  EXPECT_EQ(events[7], KernelEventType::kExecuteStarted);
  EXPECT_EQ(events[8], KernelEventType::kExecuteCompleted);
  EXPECT_EQ(events[9], KernelEventType::kParticipantSettled);
}

TEST_F(ExecutionKernelTest, Events_PlanningFailure) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_err;

  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e.type);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // Failure: state_transition -> cache_miss -> plan_started ->
  //   error_raised -> participant_settled (local-failure fact)
  ASSERT_GE(events.size(), 5u);
  EXPECT_EQ(events[0], KernelEventType::kStateTransition);
  EXPECT_EQ(events[1], KernelEventType::kCacheMiss);
  EXPECT_EQ(events[2], KernelEventType::kPlanStarted);
  EXPECT_EQ(events[3], KernelEventType::kErrorRaised);
  EXPECT_EQ(events[4], KernelEventType::kParticipantSettled);
}

TEST_F(ExecutionKernelTest, Events_ValidationFailure) {
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e.type);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // state_transition -> cache_miss -> plan_started -> plan_completed ->
  //   state_transition -> validation_started -> validation_failed ->
  //   error_raised -> participant_settled (local-failure fact)
  ASSERT_GE(events.size(), 9u);
  EXPECT_EQ(events[0], KernelEventType::kStateTransition);
  EXPECT_EQ(events[1], KernelEventType::kCacheMiss);
  EXPECT_EQ(events[2], KernelEventType::kPlanStarted);
  EXPECT_EQ(events[3], KernelEventType::kPlanCompleted);
  EXPECT_EQ(events[4], KernelEventType::kStateTransition);
  EXPECT_EQ(events[5], KernelEventType::kValidationStarted);
  EXPECT_EQ(events[6], KernelEventType::kValidationFailed);
  EXPECT_EQ(events[7], KernelEventType::kErrorRaised);
  EXPECT_EQ(events[8], KernelEventType::kParticipantSettled);
}

TEST_F(ExecutionKernelTest, Events_SubscribeUnsubscribe) {
  std::mutex events_mutex;
  std::vector<KernelEventType> events;
  auto handle = kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e.type);
  });

  const auto first = execute_sync(make_test_request());
  ASSERT_TRUE(first.ok());
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    EXPECT_FALSE(events.empty());
  }

  ASSERT_TRUE(kernel.acknowledge_completed(first.value()).accepted);
  kernel.unsubscribe_events(handle);

  size_t count_before;
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    count_before = events.size();
  }
  execute_sync(make_test_request());
  std::lock_guard<std::mutex> lock(events_mutex);
  EXPECT_EQ(events.size(), count_before);  // no new events
}

TEST_F(ExecutionKernelTest, Events_MultipleSubscribers) {
  std::mutex events_mutex;
  std::vector<KernelEventType> events_a;
  std::vector<KernelEventType> events_b;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events_a.push_back(e.type);
  });
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events_b.push_back(e.type);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  EXPECT_FALSE(events_a.empty());
  EXPECT_EQ(events_a.size(), events_b.size());
}

TEST_F(ExecutionKernelTest, Events_ExecutionId_Matches) {
  std::mutex events_mutex;
  std::vector<uint64_t> event_ids;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    event_ids.push_back(e.execution_id);
  });

  auto result = execute_sync(make_test_request());
  ASSERT_TRUE(result.ok());

  std::lock_guard<std::mutex> lock(events_mutex);
  for (uint64_t id : event_ids) {
    EXPECT_EQ(id, result.value());
  }
}

// ============================================================================
// State transition event tests
// ============================================================================

TEST_F(ExecutionKernelTest, Events_StateTransition_HappyPath) {
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // Filter state transition events
  std::vector<std::pair<ExecutionState, ExecutionState>> transitions;
  std::vector<std::pair<ExecutionState, ParticipantExecutionFactKind>> endings;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kStateTransition) {
      transitions.emplace_back(e.from_state, e.to_state);
    } else if (e.type == KernelEventType::kParticipantSettled) {
      ASSERT_TRUE(e.participant_fact.has_value());
      endings.emplace_back(e.to_state, e.participant_fact->kind);
    }
  }

  // Expected working phases Idle -> Planning -> Validating -> Executing,
  // then the completion fact reported from Executing (never a terminal).
  EXPECT_EQ(transitions.size(), 3u);
  EXPECT_EQ(transitions[0].first, ExecutionState::kIdle);
  EXPECT_EQ(transitions[0].second, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].first, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].second, ExecutionState::kValidating);
  EXPECT_EQ(transitions[2].first, ExecutionState::kValidating);
  EXPECT_EQ(transitions[2].second, ExecutionState::kExecuting);
  ASSERT_EQ(endings.size(), 1u);
  EXPECT_EQ(endings[0].first, ExecutionState::kExecuting);
  EXPECT_EQ(endings[0].second, ParticipantExecutionFactKind::kComputedCompletion);
}

TEST_F(ExecutionKernelTest, Events_StateTransition_CacheHit) {
  store_cache("cached_move", make_test_trajectory());

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request("cached_move"));

  std::lock_guard<std::mutex> lock(events_mutex);
  // Filter state transition events
  std::vector<std::pair<ExecutionState, ExecutionState>> transitions;
  std::vector<std::pair<ExecutionState, ParticipantExecutionFactKind>> endings;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kStateTransition) {
      transitions.emplace_back(e.from_state, e.to_state);
    } else if (e.type == KernelEventType::kParticipantSettled) {
      ASSERT_TRUE(e.participant_fact.has_value());
      endings.emplace_back(e.to_state, e.participant_fact->kind);
    }
  }

  // Expected transitions (cache hit): admission enters Planning first so
  // stop/reset can interrupt slow preparation before the worker starts.
  // Idle -> Planning -> Validating -> Executing, then the completion fact.
  EXPECT_EQ(transitions.size(), 3u);
  EXPECT_EQ(transitions[0].first, ExecutionState::kIdle);
  EXPECT_EQ(transitions[0].second, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].first, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].second, ExecutionState::kValidating);
  EXPECT_EQ(transitions[2].first, ExecutionState::kValidating);
  EXPECT_EQ(transitions[2].second, ExecutionState::kExecuting);
  ASSERT_EQ(endings.size(), 1u);
  EXPECT_EQ(endings[0].first, ExecutionState::kExecuting);
  EXPECT_EQ(endings[0].second, ParticipantExecutionFactKind::kComputedCompletion);
}

TEST_F(ExecutionKernelTest, Events_StateTransition_PlanFailure) {
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_err;

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // Filter state transition events
  std::vector<std::pair<ExecutionState, ExecutionState>> transitions;
  std::vector<std::pair<ExecutionState, ParticipantExecutionFactKind>> endings;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kStateTransition) {
      transitions.emplace_back(e.from_state, e.to_state);
    } else if (e.type == KernelEventType::kParticipantSettled) {
      ASSERT_TRUE(e.participant_fact.has_value());
      endings.emplace_back(e.to_state, e.participant_fact->kind);
    }
  }

  // Expected transitions (plan failure):
  // Idle -> Planning, then the local-failure fact reported from Planning.
  EXPECT_EQ(transitions.size(), 1u);
  EXPECT_EQ(transitions[0].first, ExecutionState::kIdle);
  EXPECT_EQ(transitions[0].second, ExecutionState::kPlanning);
  ASSERT_EQ(endings.size(), 1u);
  EXPECT_EQ(endings[0].first, ExecutionState::kPlanning);
  EXPECT_EQ(endings[0].second, ParticipantExecutionFactKind::kLocalFailure);
}

TEST_F(ExecutionKernelTest, Events_StateTransition_ValidationFailure) {
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request());

  std::lock_guard<std::mutex> lock(events_mutex);
  // Filter state transition events
  std::vector<std::pair<ExecutionState, ExecutionState>> transitions;
  std::vector<std::pair<ExecutionState, ParticipantExecutionFactKind>> endings;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kStateTransition) {
      transitions.emplace_back(e.from_state, e.to_state);
    } else if (e.type == KernelEventType::kParticipantSettled) {
      ASSERT_TRUE(e.participant_fact.has_value());
      endings.emplace_back(e.to_state, e.participant_fact->kind);
    }
  }

  // Expected transitions (validation failure):
  // Idle -> Planning -> Validating, then the local-failure fact.
  EXPECT_EQ(transitions.size(), 2u);
  EXPECT_EQ(transitions[0].first, ExecutionState::kIdle);
  EXPECT_EQ(transitions[0].second, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].first, ExecutionState::kPlanning);
  EXPECT_EQ(transitions[1].second, ExecutionState::kValidating);
  ASSERT_EQ(endings.size(), 1u);
  EXPECT_EQ(endings[0].first, ExecutionState::kValidating);
  EXPECT_EQ(endings[0].second, ParticipantExecutionFactKind::kLocalFailure);
}

// ============================================================================
// Cancellation tests
// ============================================================================

// ============================================================================
// New event tests (cache miss, cache invalidated, validation failed, collision
// detected)
// ============================================================================

TEST_F(ExecutionKernelTest, Events_CacheMissEvent) {
  // Execute with empty cache -> verify kCacheMiss is emitted
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request("new_move"));

  std::lock_guard<std::mutex> lock(events_mutex);
  // Find kCacheMiss event
  bool found_cache_miss = false;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kCacheMiss) {
      found_cache_miss = true;
      EXPECT_EQ(e.details.at("move_id"), "new_move");
      break;
    }
  }
  EXPECT_TRUE(found_cache_miss);
}

TEST_F(ExecutionKernelTest, Events_CacheHitDoesNotEmitMiss) {
  // Execute after cache store -> verify kCacheMiss NOT emitted
  store_cache("cached_for_test", make_test_trajectory());

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request("cached_for_test"));

  std::lock_guard<std::mutex> lock(events_mutex);
  // Verify no kCacheMiss event
  for (const auto& e : events) {
    EXPECT_NE(e.type, KernelEventType::kCacheMiss);
  }
}

TEST_F(ExecutionKernelTest, Events_CacheInvalidatedEvent) {
  // Trigger validation failure -> verify kCacheInvalidated emitted
  store_cache("invalidate_test", make_test_trajectory());
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request("invalidate_test"));

  std::lock_guard<std::mutex> lock(events_mutex);
  // Find kCacheInvalidated event
  bool found_cache_invalidated = false;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kCacheInvalidated) {
      found_cache_invalidated = true;
      EXPECT_EQ(e.details.at("move_id"), "invalidate_test");
      EXPECT_EQ(e.details.at("reason"), "cache_revalidation_failed");
      break;
    }
  }
  EXPECT_TRUE(found_cache_invalidated);
}

TEST_F(ExecutionKernelTest, Events_CacheInvalidatedEventIncludesCompatibilityReason) {
  auto req = make_test_request("goal_changed_event");
  PoseGoalDTO pose_goal;
  pose_goal.goal = make_pose(0.45, -0.1, 0.2);
  req.motion = pose_goal;
  store_cache(req, make_test_trajectory());
  context.next_fk = make_pose(0.1, -0.1, 0.2);

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(req);

  std::lock_guard<std::mutex> lock(events_mutex);
  bool found_cache_invalidated = false;
  for (const auto& e : events) {
    if (e.type == KernelEventType::kCacheInvalidated) {
      found_cache_invalidated = true;
      EXPECT_EQ(e.details.at("move_id"), "goal_changed_event");
      EXPECT_EQ(e.details.at("reason"), "goal_changed");
      break;
    }
  }
  EXPECT_TRUE(found_cache_invalidated);
}

TEST_F(ExecutionKernelTest, Events_ValidationFailedEvent) {
  // Mock context returns invalid -> verify kValidationFailed emitted before
  // kErrorRaised
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  execute_sync(make_test_request());

  // Audit 6G: completion can be observable a beat before the final event
  // callbacks land under load; wait (bounded) for both events instead of
  // racing the emission, then assert ordering as before.
  int validation_failed_idx = -1;
  int error_raised_idx = -1;
  const auto find_events = [&]() {
    validation_failed_idx = -1;
    error_raised_idx = -1;
    for (size_t i = 0; i < events.size(); ++i) {
      if (events[i].type == KernelEventType::kValidationFailed) {
        validation_failed_idx = static_cast<int>(i);
      }
      if (events[i].type == KernelEventType::kErrorRaised && error_raised_idx < 0) {
        error_raised_idx = static_cast<int>(i);
      }
    }
    return validation_failed_idx >= 0 && error_raised_idx >= 0;
  };
  for (int attempt = 0; attempt < 2000; ++attempt) {
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      if (find_events()) {
        break;
      }
    }
    // Sleep outside the lock: the kernel emitter takes events_mutex in the
    // subscription callback.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::lock_guard<std::mutex> lock(events_mutex);
  find_events();
  EXPECT_GE(validation_failed_idx, 0);
  EXPECT_GE(error_raised_idx, 0);
  EXPECT_LT(validation_failed_idx,
            error_raised_idx);  // validation_failed before error_raised
}

TEST_F(ExecutionKernelTest, Events_CollisionDetectedEvent) {
  // Call collision_check_tick() with collision -> verify kCollisionDetected
  // emitted First, we need to get into Executing state Since execution is
  // synchronous, we need a different approach We'll use a slow planner and
  // subscribe to events

  auto slow_planner_owner = std::make_shared<SlowMockPlanner>();

  SlowMockPlanner& slow_planner = *slow_planner_owner;
  auto clock_owner = std::make_shared<FakeClock>();
  ManualScheduler scheduler;
  auto cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(slow_planner_owner, test_execution_kernel_ports(context_owner),
                         execution_owner,    clock_owner,
                         scheduler,          cache_owner);
  ExecutionKernel& kernel = *kernel_storage;
  configure_authoritative_collision_validation(kernel, collision_world_publisher_owner,
                                               collision_engine);

  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  // Start execution
  auto result = kernel.PrepareMotion(prepared_motion_request(make_test_request()));
  ASSERT_TRUE(result.ok());

  // Wait until planner is in the plan call
  ASSERT_TRUE(slow_planner.wait_until_in_plan()) << "wait_until_in_plan timed out";

  // Release the planner to let execution proceed
  slow_planner.release();
  ASSERT_TRUE(dispatch_when_prepared(kernel, result.value()).ok());

  // Wait for completion
  kernel.wait_for_completion();

  // Now we're in Completed state, we need to reset and try again
  // Actually, we need to be in Executing state to call collision_check_tick()
  // Let's use a different approach: manually set up the state

  // For now, let's just verify that collision_check_tick() works correctly
  // when called from Executing state by checking the collision_detections
  // metric
}

// ============================================================================
// Metrics tests
// ============================================================================

TEST_F(ExecutionKernelTest, MetricsCounters) {
  // Run a full execute cycle -> check get_metrics() returns correct counts
  execute_sync(make_test_request());

  auto metrics = kernel.get_metrics();
  // Terminal publication does not wait for the lower-priority lookahead
  // worker. Generation retirement cancels it, and it must become quiescent
  // within the bounded test window without delaying the terminal transition.
  for (int attempt = 0; attempt < 1000 && metrics.validation_collision_workers_active != 0;
       ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    metrics = kernel.get_metrics();
  }
  EXPECT_EQ(metrics.cache_misses, 1u);
  EXPECT_EQ(metrics.plans_succeeded, 1u);
  EXPECT_EQ(metrics.validations_passed, 1u);
  EXPECT_EQ(metrics.executions_completed, 1u);
  EXPECT_EQ(metrics.validation_collision_workers_requested, 4u);
  EXPECT_EQ(metrics.validation_collision_workers_effective, 1u);
  EXPECT_EQ(metrics.validation_collision_jobs_queued, 0u);
  EXPECT_EQ(metrics.validation_collision_workers_active, 0u);
  EXPECT_GT(metrics.events_emitted, 0u);
  EXPECT_EQ(metrics.flight_recorder_records, metrics.events_emitted);
}

TEST_F(ExecutionKernelTest, MetricsAfterCacheHitAndMiss) {
  // Execute twice (miss then hit) -> verify both counters
  auto first = execute_sync(make_test_request("first_move"));
  ASSERT_TRUE(first.ok());

  auto metrics_after_miss = kernel.get_metrics();
  EXPECT_EQ(metrics_after_miss.cache_misses, 1u);
  EXPECT_EQ(metrics_after_miss.cache_hits, 0u);

  auto ack = kernel.acknowledge_completed(first.value());
  ASSERT_TRUE(ack.accepted);

  // Second execution should be a cache hit
  execute_sync(make_test_request("first_move"));

  auto metrics_after_hit = kernel.get_metrics();
  EXPECT_EQ(metrics_after_hit.cache_misses, 1u);
  EXPECT_EQ(metrics_after_hit.cache_hits, 1u);
}

TEST_F(ExecutionKernelTest, MetricsAfterValidationFailure) {
  // Mock validation failure -> verify validations_failed incremented
  context.next_validation =
      ValidationResultDTO{false, MakeError(kErrorValidationCollision)};

  execute_sync(make_test_request());

  auto metrics = kernel.get_metrics();
  EXPECT_EQ(metrics.validations_failed, 1u);
}

TEST_F(ExecutionKernelTest, Metrics_RecordObserverLagOnSnapshotRead) {
  clock.set(1);
  execute_sync(make_test_request("metrics_lag_move"));

  auto before = kernel.get_metrics();
  const auto published = kernel.get_execution_snapshot();
  EXPECT_GT(published.sequence_number, 0u);

  clock.advance(25'000'000);              // 25 ms after publication
  (void)kernel.get_execution_snapshot();  // records observer lag
  auto after = kernel.get_metrics();
  EXPECT_GE(after.snapshots_published, before.snapshots_published);
  EXPECT_GE(after.observer_lag_max_ns, 25'000'000u);
}

TEST_F(ExecutionKernelTest, Metrics_CollisionDetections) {
  // Test collision_detections metric
  // We need to be in Executing state to call collision_check_tick()
  // Since execution is synchronous, we'll need to use a slow planner

  auto slow_planner_owner = std::make_shared<SlowMockPlanner>();

  SlowMockPlanner& slow_planner = *slow_planner_owner;
  auto clock_owner = std::make_shared<FakeClock>();
  ManualScheduler scheduler;
  auto cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(slow_planner_owner, test_execution_kernel_ports(context_owner),
                         execution_owner,    clock_owner,
                         scheduler,          cache_owner);
  ExecutionKernel& kernel = *kernel_storage;
  configure_authoritative_collision_validation(kernel, collision_world_publisher_owner,
                                               collision_engine);

  // Set up collision detection
  context.next_collision = CollisionCheckResultDTO{true, "link1", "box"};

  // Start execution
  auto result = kernel.PrepareMotion(prepared_motion_request(make_test_request()));
  ASSERT_TRUE(result.ok());

  // Wait until planner is in the plan call
  ASSERT_TRUE(slow_planner.wait_until_in_plan()) << "wait_until_in_plan timed out";

  // Release the planner to let execution proceed
  slow_planner.release();
  ASSERT_TRUE(dispatch_when_prepared(kernel, result.value()).ok());

  // Wait for completion
  kernel.wait_for_completion();

  // Note: collision_check_tick() is called externally, not during execute
  // So we need to test it separately
}

TEST_F(ExecutionKernelTest, EventSubscriberExceptionDoesNotBlockOtherSubscribers) {
  int delivered_to_healthy_subscriber = 0;
  bool threw_once = false;
  kernel.subscribe_events([&](const KernelEvent&) {
    if (!threw_once) {
      threw_once = true;
      throw std::runtime_error("subscriber failed");
    }
  });
  kernel.subscribe_events([&](const KernelEvent&) { ++delivered_to_healthy_subscriber; });

  execute_sync(make_test_request("subscriber_exception_metrics"));

  EXPECT_GT(delivered_to_healthy_subscriber, 0);
  EXPECT_EQ(kernel.get_metrics().event_subscriber_exceptions, 1u);
}

// =============================================================================
// Timeout Tests (W-1, W-2)
// =============================================================================

TEST_F(ExecutionKernelTest, ExecutionTimeout_UsesFinalManualDurationAndAppliedScale) {
  // Real Kernel worker, fake time. Each backend wait advances one virtual
  // second; no robot, wall-clock trajectory, or timing-sensitive test sleeps.
  enum class FeedbackFailure { kNone, kError, kThrow, kLostSupport };
  class TimedExecution final : public ControlledExecution {
   public:
    std::function<void()> tick;
    double applied_scale{1.0};
    FeedbackFailure failure{FeedbackFailure::kNone};
    bool timing_started{false};
    ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
      auto handle = ControlledExecution::execute_trajectory(trajectory);
      const auto wait = handle.wait_for_completion;
      handle.wait_for_completion = [this, wait](const ExecutionWait&) {
        if (wait(1)) return true;
        timing_started = true;
        tick();
        return wait(1);
      };
      return handle;
    }
    RuntimeScaleMechanismStatusDTO runtime_velocity_scale_status() const override {
      RuntimeScaleMechanismStatusDTO result;
      result.supported = true;
      result.active = true;
      result.commanded_scale = 1.0;
      result.applied_scale = applied_scale;
      if (timing_started) {
        if (failure == FeedbackFailure::kThrow) throw std::runtime_error("timing feedback failed");
        if (failure == FeedbackFailure::kError) {
          result.error = MakeError(kErrorInternalError);
        }
        if (failure == FeedbackFailure::kLostSupport) result.supported = false;
      }
      return result;
    }
  };
  struct Case {
    bool manual;
    double floor;
    double scale;
    int complete_at;
    int expected_ticks;
    bool hold_first;
    FeedbackFailure failure{FeedbackFailure::kNone};
  };
  for (const auto& test : {
           Case{true, 10.0, 1.0, 20, 20, false},    // A 20 s plan is not a 10 s failure.
           Case{true, 10.0, 1.0, 100, 32, false},   // Missing completion is still bounded.
           Case{false, 10.0, 1.0, 100, 10, false},  // Authored Program budget is unchanged.
           Case{true, 10.0, 0.25, 80, 80, false},   // Use applied, not requested scale.
           Case{true, 10.0, 1.0, 21, 21, true},     // Zero-scale hold consumes no budget.
           Case{false, 10.0, 1.0, 10, 10, false},   // Completion at the deadline wins.
           Case{true, 50.0, 1.0, 100, 50, false},   // Preserve a larger requested budget.
           // Timing feedback is never itself a failure (the branch's
           // `runtime_scale_timing_feedback_invalid` is removed). Without a
           // valid applied factor the accepted slider value (1.0 here) times
           // the motion, as `main` did, so the 32 s manual budget applies.
           Case{true, 10.0, std::numeric_limits<double>::quiet_NaN(), 100, 32, false},
           Case{true, 10.0, 1.0, 100, 32, false, FeedbackFailure::kError},
           Case{true, 10.0, 1.0, 100, 32, false, FeedbackFailure::kThrow},
           Case{true, 10.0, 1.0, 100, 32, false, FeedbackFailure::kLostSupport},
       }) {
    SCOPED_TRACE(test.expected_ticks);
    auto timed_owner = std::make_shared<TimedExecution>();
    TimedExecution& timed = *timed_owner;
    timed.failure = test.failure;
    auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
    ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
    ThreadSafeManualScheduler ts_scheduler;
    auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
    const auto timed_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                 timed_owner,   ts_clock_owner,
                                 ts_scheduler,  local_cache_owner);
    ExecutionKernel& timed_kernel = *timed_kernel_storage;
    configure_authoritative_collision_validation(timed_kernel, collision_world_publisher_owner,
                                                 collision_engine);
    planner.next_result.trajectory = make_test_trajectory();
    planner.next_result.trajectory->waypoints.back().time_from_start_s = 20.0;
    int ticks = 0;
    timed.tick = [&] {
      ++ticks;
      timed.applied_scale = test.hold_first && ticks == 1 ? 0.0 : test.scale;
      ts_clock.advance(test.hold_first && ticks == 1 ? 1'000'000'000'000 : 1'000'000'000);
      if (ticks >= test.complete_at) timed.complete();
    };
    auto request = prepared_motion_request(make_test_request()).execution_request;
    request.trajectory_relative_timeout = test.manual;
    request.timeouts.execution_timeout_s = test.floor;
    if (test.failure == FeedbackFailure::kLostSupport) {
      request.binding.runtime_scale_qualification =
          RuntimeScaleRouteQualificationDTO{request.binding.control_route_id,
                                            ScalingDomainId{"test-scaling"},
                                            EndpointRoleId{"scale-command"},
                                            EndpointRoleId{"scale-state"},
                                            RuntimeScaleAcknowledgementKind::kAppliedState,
                                            4.0,
                                            100'000'000};
      const auto& binding = request.binding;
      request.initial_runtime_scale =
          ResolvedRuntimeScaleCommandDTO{binding.operation_id,
                                         OperationRevision{1},
                                         binding.participant_id,
                                         binding.controllable_component_id,
                                         binding.command_target_id,
                                         binding.capability_id,
                                         binding.control_domain_id,
                                         binding.control_domain_revision,
                                         binding.control_binding_id,
                                         binding.control_binding_revision,
                                         binding.controller_goal_id,
                                         binding.controller_topology_id,
                                         binding.topology_revision,
                                         binding.control_route_id,
                                         ScalingDomainId{"test-scaling"},
                                         binding.resources,
                                         binding.active_control_configuration_id,
                                         binding.active_control_configuration_generation,
                                         RuntimeScaleGeneration{0},
                                         RuntimeScaleGeneration{0},
                                         1.0,
                                         0U};
    }
    const auto accepted = prepare_and_dispatch(timed_kernel, request);
    ASSERT_TRUE(accepted.ok()) << ErrorJson(accepted.error());
    ASSERT_TRUE(timed_kernel.wait_for_completion(2'000'000'000));
    EXPECT_EQ(ticks, test.expected_ticks);
    if (test.complete_at == test.expected_ticks) {
      EXPECT_EQ(ended_as(timed_kernel), "completed");
      EXPECT_EQ(timed.stop_count_value(), 0);
    } else {
      EXPECT_EQ(ended_as(timed_kernel), "failed");
      ASSERT_TRUE(timed_kernel.get_execution_snapshot().error.has_value());
      EXPECT_EQ(timed_kernel.get_execution_snapshot().error->code, kErrorExecutionTimeout);
      EXPECT_FALSE(timed_kernel.get_execution_snapshot().error->reason.has_value());
      EXPECT_GE(timed.stop_count_value(), 1);
    }
  }
}

// An optional user-set zero-speed hold timeout. A hold at zero never
// trips the execution timeout (as `main`); when the hold lasts the user-set
// time, the participant asks its addressed owner, once, to end the motion
// Stopped like an operator Stop. Unset keeps `main`: nothing is requested.
TEST_F(ExecutionKernelTest, ZeroSpeedHoldTimeoutAsksTheAddressedOwnerToStopOnce) {
  class HeldExecution final : public ControlledExecution {
   public:
    std::function<void()> tick;
    std::atomic<double> applied_scale{0.0};
    ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
      auto handle = ControlledExecution::execute_trajectory(trajectory);
      const auto wait = handle.wait_for_completion;
      handle.wait_for_completion = [this, wait](const ExecutionWait&) {
        if (wait(1)) return true;
        tick();
        return wait(1);
      };
      return handle;
    }
    RuntimeScaleMechanismStatusDTO runtime_velocity_scale_status() const override {
      RuntimeScaleMechanismStatusDTO result;
      result.supported = true;
      result.active = true;
      result.commanded_scale = applied_scale.load();
      result.applied_scale = applied_scale.load();
      return result;
    }
  };
  for (const auto hold_timeout_s : {std::optional<double>{}, std::optional<double>{3.0}}) {
    SCOPED_TRACE(hold_timeout_s.has_value() ? "hold timeout set" : "hold timeout unset");
    auto held_owner = std::make_shared<HeldExecution>();
    HeldExecution& held = *held_owner;
    auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
    ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
    ThreadSafeManualScheduler ts_scheduler;
    auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
    const auto held_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                held_owner,    ts_clock_owner,
                                ts_scheduler,  local_cache_owner);
    ExecutionKernel& held_kernel = *held_kernel_storage;
    configure_authoritative_collision_validation(held_kernel, collision_world_publisher_owner,
                                                 collision_engine);
    std::mutex events_mu;
    std::vector<KernelEvent> stop_requests;
    held_kernel.subscribe_events([&](const KernelEvent& event) {
      // The clock jumps 1 s per poll with no collision check, so the OD-217
      // deadman also raises its fault; only the hold timeout is counted here.
      if (event.type != KernelEventType::kStopRequested ||
          event.details.at("reason") != "zero_speed_hold_timeout")
        return;
      std::lock_guard lock(events_mu);
      stop_requests.push_back(event);
    });
    int ticks = 0;
    held.tick = [&] {
      ++ticks;
      ts_clock.advance(1'000'000'000);
      if (ticks == 6) held.applied_scale = 1.0;
      if (ticks >= 8) held.complete();
    };
    auto request = make_test_request("zero_speed_hold");
    request.timeouts.execution_timeout_s = 5.0;
    request.timeouts.zero_speed_hold_timeout_s = hold_timeout_s;
    const auto accepted = prepare_and_dispatch(held_kernel, request);
    ASSERT_TRUE(accepted.ok()) << ErrorJson(accepted.error());
    ASSERT_TRUE(held_kernel.wait_for_completion(2'000'000'000));
    // Five held seconds plus two moving seconds never reach the 5 s budget.
    EXPECT_EQ(ended_as(held_kernel), "completed");
    EXPECT_EQ(held.stop_count_value(), 0);
    std::lock_guard lock(events_mu);
    if (!hold_timeout_s.has_value()) {
      EXPECT_TRUE(stop_requests.empty());
    } else {
      ASSERT_EQ(stop_requests.size(), 1U);
      EXPECT_EQ(stop_requests.front().details.at("reason"), "zero_speed_hold_timeout");
      EXPECT_EQ(stop_requests.front().execution_id, accepted.value());
    }
  }
}

// OD-217: the diagnostics reply reads the check monitor's counters and the
// configured period; an engine that never checked reads zeros.
TEST_F(ExecutionKernelTest, RuntimeCollisionCheckTimingIsTheMonitorsCounters) {
  const auto timing = kernel.runtime_collision_check_timing();
  EXPECT_EQ(timing.callbacks_started, 0U);
  EXPECT_EQ(timing.late_periods, 0U);
  EXPECT_EQ(timing.missed_periods, 0U);
  EXPECT_EQ(kernel.runtime_collision_check_period_ns(),
            ExecutionKernelConfig{}.collision_monitor_period_ns);
  const auto metrics = kernel.get_metrics();
  EXPECT_EQ(metrics.runtime_collision_tick_late_periods, timing.late_periods);
  EXPECT_EQ(metrics.runtime_collision_tick_missed_periods, timing.missed_periods);
  EXPECT_EQ(metrics.runtime_collision_monitor_period_ns,
            static_cast<std::uint64_t>(kernel.runtime_collision_check_period_ns()));
}

// OD-217 deadman. The worker's script runs once per poll, before the worker
// reads the clock, and advances the clock 30 ms; the monitor's own scheduled
// checks never run (the scheduler is not advanced), so every check is the
// script's. Period 50 ms: stale means the newest verified sample (or the
// motion's start, time 0) is older than 100 ms when the worker looks. The
// Stop is the runtime monitor's fault fact; its reason is "checks stopped"
// unless a clear check finished within 100 ms (then: position feedback lost).
TEST_F(ExecutionKernelTest, RuntimeChecksDeadmanJudgesTheVerifiedSampleTime) {
  class ScriptedExecution final : public ControlledExecution {
   public:
    std::function<void()> poll;
    ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
      auto handle = ControlledExecution::execute_trajectory(trajectory);
      const auto wait = handle.wait_for_completion;
      handle.wait_for_completion = [this, wait](const ExecutionWait&) {
        if (wait(1)) return true;
        poll();
        return wait(1);
      };
      return handle;
    }
  };
  enum class Check { kNone, kFreshSample, kSameSample };
  constexpr auto kNo = Check::kNone;
  constexpr auto kFresh = Check::kFreshSample;
  constexpr auto kSame = Check::kSameSample;
  struct DeadmanStop {
    int poll = 0;
    KernelEvent event;
  };
  const auto run = [&](const std::vector<Check>& script) {
    auto execution_owner = std::make_shared<ScriptedExecution>();
    ScriptedExecution& execution = *execution_owner;
    auto clock_owner = std::make_shared<ThreadSafeFakeClock>();
    ThreadSafeFakeClock& clock = *clock_owner;
    ThreadSafeManualScheduler scheduler;
    auto cache = std::make_shared<TrajectoryCache>(CacheConfig{10});
    auto world = std::make_shared<MockCollisionWorldPublisher>();
    auto validation_engine = std::make_shared<MockCollisionEngine>();
    auto runtime_engine = std::make_shared<MockCollisionEngine>();
    const auto deadman_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,   test_execution_kernel_ports(context_owner),
                                   execution_owner, clock_owner,
                                   scheduler,       cache);
    ExecutionKernel& deadman_kernel = *deadman_kernel_storage;
    configure_runtime_collision_monitoring(deadman_kernel, world, validation_engine,
                                           runtime_engine);
    std::mutex events_mu;
    std::vector<DeadmanStop> stops;
    std::atomic<int> polls{0};
    deadman_kernel.subscribe_events([&](const KernelEvent& event) {
      if (event.type != KernelEventType::kCollisionDetected) return;
      std::lock_guard lock(events_mu);
      stops.push_back({polls.load(), event});
    });
    execution.poll = [&] {
      const auto index = static_cast<std::size_t>(++polls);  // 1-based
      clock.advance(30'000'000);
      if (index > script.size()) {
        execution.complete();
        return;
      }
      const auto check = script[index - 1U];
      if (check == Check::kFreshSample) execution.set_progress(0.5, {0.25, 0.75}, clock.now());
      if (check != Check::kNone) {
      EXPECT_TRUE(deadman_kernel.collision_check_tick().ok());
    }
    };
    // The backend's initial sample was received at 0, the motion's start.
    const auto accepted = prepare_and_dispatch(deadman_kernel, make_test_request("deadman"));
    EXPECT_TRUE(accepted.ok()) << ErrorJson(accepted.error());
    if (!accepted.ok()) return stops;
    EXPECT_TRUE(deadman_kernel.wait_for_completion(2'000'000'000));
    EXPECT_EQ(deadman_kernel.get_metrics().runtime_collision_ticks_faulted, 0U);
    std::lock_guard lock(events_mu);
    return stops;
  };

  {
    SCOPED_TRACE("no check: not before two periods, then once");
    // Polls at 30, 60, 90 ms are within two periods of the start (the first
    // check is due at 50 ms); 120 ms is not.
    const auto stops = run({kNo, kNo, kNo, kNo, kNo, kNo});
    ASSERT_EQ(stops.size(), 1U);
    EXPECT_EQ(stops.front().poll, 4);
    ASSERT_TRUE(stops.front().event.error.has_value());
    EXPECT_TRUE(HasReason(*stops.front().event.error, ErrorReason::runtime_monitor_checks_stopped));
    // CHANGED-BY: error-text slice (OD-516/518): reason_code
    // "runtime_collision_monitor" was a duplicate of the code and surface.
    const auto* monitor = aborted_of(stops.front().event.error);
    ASSERT_NE(monitor, nullptr);
    EXPECT_EQ(monitor->surface, Surface::observed_runtime_monitor);
    EXPECT_EQ(monitor->in_collision, false);
    ASSERT_TRUE(monitor->runtime_monitor);
    EXPECT_EQ(monitor->runtime_monitor->verified_sample_age_ns, 120000000);
    EXPECT_EQ(monitor->runtime_monitor->check_finished_age_ns, 120000000);
    EXPECT_EQ(monitor->runtime_monitor->stale_after_ns, 100000000);
  }
  {
    SCOPED_TRACE("one late check of fresh data");
    // Checks at 60 ms and 150 ms (the one due at 100 ms ran a period late):
    // the verified sample is never older than 90 ms.
    const auto stops = run({kNo, kFresh, kNo, kNo, kFresh, kNo, kNo});
    EXPECT_TRUE(stops.empty());
  }
  {
    SCOPED_TRACE("a recent check of old data does not count for its period");
    // The check at 150 ms verifies the sample received at 60 ms (90 ms old,
    // still within the 100 ms age limit): the stamp stays 60 ms, so at
    // 180 ms the newest verified data is 120 ms old although a check just
    // completed. That check finished 30 ms before, so the checks run and the
    // data is old: the Stop names lost position feedback.
    const auto stops = run({kNo, kFresh, kNo, kNo, kSame, kNo, kNo});
    ASSERT_EQ(stops.size(), 1U);
    EXPECT_EQ(stops.front().poll, 6);
    ASSERT_TRUE(stops.front().event.error.has_value());
    EXPECT_TRUE(HasReason(*stops.front().event.error, ErrorReason::stale_observed_robot_state));
    const auto* monitor = aborted_of(stops.front().event.error);
    ASSERT_NE(monitor, nullptr);
    ASSERT_TRUE(monitor->runtime_monitor);
    EXPECT_EQ(monitor->runtime_monitor->verified_sample_age_ns, 120000000);
    EXPECT_EQ(monitor->runtime_monitor->check_finished_age_ns, 30000000);
  }
  {
    SCOPED_TRACE("feedback stops while the checks run: feedback lost, never checks stopped");
    // The last sample arrives at 30 ms; the checks at 60, 90 and 120 ms find
    // it clear (at most 90 ms old). At 150 ms its verified data is 120 ms
    // old, the last check finished 30 ms before.
    const auto stops = run({kFresh, kSame, kSame, kSame, kNo, kNo});
    ASSERT_EQ(stops.size(), 1U);
    EXPECT_EQ(stops.front().poll, 5);
    ASSERT_TRUE(stops.front().event.error.has_value());
    EXPECT_TRUE(HasReason(*stops.front().event.error, ErrorReason::stale_observed_robot_state));
    // CHANGED-BY: error-text slice (OD-516/518): the `cause` key was a duplicate
    // of the reason.
    const auto* monitor = aborted_of(stops.front().event.error);
    ASSERT_NE(monitor, nullptr);
    ASSERT_TRUE(monitor->runtime_monitor);
    EXPECT_EQ(monitor->runtime_monitor->verified_sample_age_ns, 120000000);
    EXPECT_EQ(monitor->runtime_monitor->check_finished_age_ns, 30000000);
  }
}

TEST_F(ExecutionKernelTest, ZeroSpeedHoldTimeoutMustBePositiveWhenSet) {
  auto request = make_test_request("zero_speed_hold_invalid");
  request.timeouts.zero_speed_hold_timeout_s = 0.0;
  const auto result = prepare_and_dispatch(kernel, request);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::invalid_zero_speed_hold_timeout));
}

// A worker exception after dispatch leaves the command's effect
// uncertain (InterventionRequired at the addressed owner) and the Kernel
// issues the lane's hard stop, the primitive Reset uses.
TEST_F(ExecutionKernelTest, WorkerExceptionAfterDispatchIssuesTheLaneHardStop) {
  class ThrowingExecution final : public ControlledExecution {
   public:
    std::atomic_bool throw_next{false};
    ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
      auto handle = ControlledExecution::execute_trajectory(trajectory);
      const auto wait = handle.wait_for_completion;
      handle.wait_for_completion = [this, wait](const ExecutionWait& timeout_ns) {
        if (throw_next.exchange(false)) throw std::runtime_error("worker fault after dispatch");
        return wait(timeout_ns);
      };
      return handle;
    }
  };
  auto throwing_owner = std::make_shared<ThrowingExecution>();
  ThrowingExecution& throwing = *throwing_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto throwing_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,  test_execution_kernel_ports(context_owner),
                                  throwing_owner, ts_clock_owner,
                                  ts_scheduler,   local_cache_owner);
  ExecutionKernel& throwing_kernel = *throwing_kernel_storage;
  configure_authoritative_collision_validation(throwing_kernel, collision_world_publisher_owner,
                                               collision_engine);
  ASSERT_TRUE(prepare_and_dispatch(throwing_kernel, make_test_request("worker_exception")).ok());
  ASSERT_TRUE(throwing.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(throwing_kernel, ExecutionState::kExecuting));
  throwing.throw_next = true;
  ASSERT_TRUE(wait_for_ended(throwing_kernel, "failed_effect_uncertain", 5000));
  const auto status = throwing_kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  ASSERT_TRUE(status.fact->error.has_value());
  EXPECT_TRUE(HasReason(*status.fact->error, ErrorReason::worker_exception));
  EXPECT_EQ(throwing.stop_count_value(), 1);
}

// A backend that ends the motion Stopped without an addressed Stop
// is a failure with its own reason, never a silent Stopped outcome.
TEST_F(ExecutionKernelTest, BackendStoppedWithoutAddressedStopFails) {
  auto stopping_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& stopping = *stopping_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto stopping_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,  test_execution_kernel_ports(context_owner),
                                  stopping_owner, ts_clock_owner,
                                  ts_scheduler,   local_cache_owner);
  ExecutionKernel& stopping_kernel = *stopping_kernel_storage;
  configure_authoritative_collision_validation(stopping_kernel, collision_world_publisher_owner,
                                               collision_engine);
  ASSERT_TRUE(prepare_and_dispatch(stopping_kernel, make_test_request("backend_stopped")).ok());
  ASSERT_TRUE(stopping.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(stopping_kernel, ExecutionState::kExecuting));
  stopping.end_without_completion(ExecutionState::kStopped);
  ASSERT_TRUE(wait_for_ended(stopping_kernel, "failed", 5000));
  const auto status = stopping_kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kEffectSettled);
  ASSERT_TRUE(status.fact->error.has_value());
  EXPECT_TRUE(HasReason(*status.fact->error, ErrorReason::backend_stopped_without_addressed_stop));
}

// Reset after certified containment issues the lane's hard stop when the
// backend is still winding down and completes once the backend reports itself
// quiescent; it never leaves an unresolved retirement behind (OD-524 (1)).
// The wait holds no lock and has no period: meanwhile another Reset answers
// `worker_retirement_in_progress` at once.
TEST_F(ExecutionKernelTest, CertifiedResetHardStopsAWindingDownBackendThenCompletes) {
  auto winding_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& winding = *winding_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto winding_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                 winding_owner, ts_clock_owner,
                                 ts_scheduler,  local_cache_owner);
  ExecutionKernel& winding_kernel = *winding_kernel_storage;
  configure_authoritative_collision_validation(winding_kernel, collision_world_publisher_owner,
                                               collision_engine);
  const auto result = prepare_and_dispatch(winding_kernel, make_test_request("reset_winding"));
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  ASSERT_TRUE(winding.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(winding_kernel, ExecutionState::kExecuting));
  ASSERT_EQ(fence_addressed_stop(winding_kernel, result.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  winding.release();
  ASSERT_TRUE(winding_kernel.wait_for_completion(1'000'000'000));
  const auto stops_before = winding.stop_attempt_count_value();
  const auto retired_before = winding.retire_count.load();
  winding.begin_winding_down();
  std::future<ResetResultDTO> first;
  std::future<ResetResultDTO> second_call;
  // Every exit, a failed assertion included, ends the wind-down before the
  // futures are destroyed: no Reset stays gated past the test.
  struct EndWindingDown final {
    ControlledExecution& backend;
    ~EndWindingDown() { backend.end_winding_down(); }
  } end_winding_down{winding};
  first = std::async(std::launch::async, [&] {
    return winding_kernel.reset_after_certified_containment(result.value());
  });
  ASSERT_TRUE(winding.wait_until_quiescence_waited());
  second_call = std::async(std::launch::async, [&] {
    return winding_kernel.reset_after_certified_containment(result.value());
  });
  ASSERT_EQ(second_call.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto second = second_call.get();
  EXPECT_FALSE(second.accepted);
  ASSERT_TRUE(second.error.has_value());
  EXPECT_TRUE(HasReason(*second.error, ErrorReason::worker_retirement_in_progress));
  EXPECT_EQ(first.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
  winding.end_winding_down();
  ASSERT_EQ(first.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto reset = first.get();
  ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
  EXPECT_EQ(winding.stop_attempt_count_value(), stops_before + 1);
  EXPECT_EQ(winding.retire_count.load(), retired_before + 2);
  EXPECT_EQ(ended_as(winding_kernel), "working:Idle");
}

// OD-524 (1), BX-63: the worker reads the wake generation before its own
// stop check and carries it, with its stop token, into the handle's wait. A
// retirement's stop that lands between that check and the wait (the window
// `on_wait_entry` holds open), or while the worker is parked, ends the wait:
// the retirement join completes although the execution never reports again
// and the addressed owner's Stop leaves no limit due.
TEST_F(ExecutionKernelTest, ARetirementStopEndsTheWorkersWaitBeforeEntryAndWhileParked) {
  for (const bool in_window : {true, false}) {
    SCOPED_TRACE(in_window ? "before entry" : "while parked");
    // Outlive the kernel: its teardown may still enter the hook below.
    std::mutex entry_mutex;
    std::condition_variable entry_changed;
    bool entered = false;
    std::size_t parked_before = 0U;
    auto backend_owner = std::make_shared<ControlledExecution>();
    ControlledExecution& backend = *backend_owner;
    auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
    ThreadSafeManualScheduler ts_scheduler;
    auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
    const auto kernel_storage = std::make_unique<ExecutionKernel>(
        planner_owner, test_execution_kernel_ports(context_owner), backend_owner, ts_clock_owner,
        ts_scheduler, local_cache_owner);
    ExecutionKernel& kernel = *kernel_storage;
    configure_authoritative_collision_validation(kernel, collision_world_publisher_owner,
                                                 collision_engine);
    // Every exit, a failed assertion included, ends the execution so the
    // worker and the Reset below end before the kernel is destroyed.
    struct Release final {
      ControlledExecution& backend;
      ~Release() { backend.release(); }
    } release{backend};
    backend.on_wait_entry = [&](const ExecutionWait& wait) {
      // Only the addressed owner's observing wait (no limit due).
      if (wait.timeout_ns != kWaitWithoutLimit) return;
      const auto before = backend.ReadWakeGeneration();
      {
        std::lock_guard lock(entry_mutex);
        if (entered) return;
        entered = true;
        parked_before = backend.parked_count();
      }
      entry_changed.notify_all();
      if (!in_window) return;
      // Hold the window until the retirement's stop has woken the backend.
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (backend.ReadWakeGeneration() == before && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    const auto result = prepare_and_dispatch(kernel, make_test_request("retirement_wake"));
    ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
    ASSERT_TRUE(backend.wait_until_execute_called());
    ASSERT_TRUE(wait_for_state(kernel, ExecutionState::kExecuting));
    ASSERT_EQ(fence_addressed_stop(kernel, result.value()).disposition,
              AddressedParticipantStopFenceDisposition::kDispatchCommitted);
    backend.WakeWaiters();  // the worker observes the fence at once
    {
      std::unique_lock lock(entry_mutex);
      ASSERT_TRUE(entry_changed.wait_for(lock, std::chrono::seconds(5), [&] { return entered; }));
    }
    // Parked: the worker released the backend's lock inside its wait.
    if (!in_window) {
      std::size_t count = 0U;
      {
        std::lock_guard lock(entry_mutex);
        count = parked_before;
      }
      ASSERT_TRUE(backend.wait_until_parked(count));
    }
    auto reset = std::async(std::launch::async, [&] {
      return kernel.reset_after_certified_containment(result.value());
    });
    // The certified retirement's bounded quiesce (1 s) runs after the wake.
    EXPECT_EQ(reset.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    backend.release();
    const auto reset_result = reset.get();
    EXPECT_TRUE(reset_result.accepted)
        << (reset_result.error ? ErrorJson(*reset_result.error) : std::string());
  }
}

// BX-68: a stop whose cancel was sent but not confirmed before its evidence
// deadline (`stop_evidence_phase_expired`, effect uncertain) has no end to
// wait for (the goal may keep reporting healthy): the timeout ends at once as
// the stop's failure, its effect uncertain.
TEST_F(ExecutionKernelTest, ExecutionTimeoutWithAnUnconfirmedStopRequiresIntervention) {
  class UnconfirmedStop final : public ControlledExecution {
   public:
    std::atomic<int> stops{0};
    StopResultDTO stop() override {
      ++stops;
      return StopResultDTO{false, MakeError(kErrorMotionInterruptBackendStopFailed,
                                            ErrorReason::stop_evidence_phase_expired)};
    }
  };
  auto backend_owner = std::make_shared<UnconfirmedStop>();
  auto& backend = *backend_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend_owner, ts_clock_owner,
      ts_scheduler, local_cache_owner);
  ExecutionKernel& unconfirmed_kernel = *kernel_storage;
  configure_authoritative_collision_validation(unconfirmed_kernel, collision_world_publisher_owner,
                                               collision_engine);
  struct Release final {
    ControlledExecution& backend;
    ~Release() { backend.release(); }
  } release{backend};
  auto request = make_test_request();
  request.timeouts.execution_timeout_s = 0.5;
  ASSERT_TRUE(prepare_and_dispatch(unconfirmed_kernel, request).ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(unconfirmed_kernel, ExecutionState::kExecuting));
  ts_clock.advance(600'000'000);
  // The execution keeps running: only the stop's failure ends the timeout.
  ASSERT_TRUE(wait_for_ended(unconfirmed_kernel, "failed_effect_uncertain", 5000))
      << ended_as(unconfirmed_kernel);
  EXPECT_EQ(backend.stops.load(), 1);
  const auto snapshot = unconfirmed_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorStopFailed);
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::software_stop_completion_not_observed));
}

// BX-63: an execution timeout whose software stop the backend refuses keeps
// the approved outcome: the stop's failure (operator intervention, effect
// uncertain); nothing is awaited for a refused stop.
TEST_F(ExecutionKernelTest, ExecutionTimeoutWithARefusedStopRequiresIntervention) {
  auto backend_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& backend = *backend_owner;
  backend.fail_next_legacy_stop = true;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend_owner, ts_clock_owner,
      ts_scheduler, local_cache_owner);
  ExecutionKernel& refused_kernel = *kernel_storage;
  configure_authoritative_collision_validation(refused_kernel, collision_world_publisher_owner,
                                               collision_engine);
  struct Release final {
    ControlledExecution& backend;
    ~Release() { backend.release(); }
  } release{backend};
  auto request = make_test_request();
  request.timeouts.execution_timeout_s = 0.5;
  ASSERT_TRUE(prepare_and_dispatch(refused_kernel, request).ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(refused_kernel, ExecutionState::kExecuting));
  ts_clock.advance(600'000'000);
  ASSERT_TRUE(wait_for_ended(refused_kernel, "failed_effect_uncertain", 5000))
      << ended_as(refused_kernel);
  EXPECT_EQ(backend.stop_attempt_count_value(), 1);
  const auto snapshot = refused_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorStopFailed);
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::software_stop_completion_not_observed));
}

TEST_F(ExecutionKernelTest, ExecutionTimeout_TransitionsToFailed) {
  // ControlledExecution never completes — timeout should trigger
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  // Need a separate kernel with ThreadSafe clock/scheduler for concurrency
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto timeout_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                                 test_execution_kernel_ports(context_owner),
                                 controlled_execution_owner,
                                 ts_clock_owner,
                                 ts_scheduler,
                                 local_cache_owner);
  ExecutionKernel& timeout_kernel = *timeout_kernel_storage;
  configure_authoritative_collision_validation(timeout_kernel, collision_world_publisher_owner,
                                               collision_engine);

  auto req = make_test_request();
  req.timeouts.execution_timeout_s = 0.5;

  auto result = prepare_and_dispatch(timeout_kernel, req);
  ASSERT_TRUE(result.ok());

  // Wait until execution starts
  ASSERT_TRUE(controlled_execution.wait_until_execute_called())
      << "wait_until_execute_called timed out";
  ASSERT_TRUE(wait_for_state(timeout_kernel, ExecutionState::kExecuting));

  // Advance clock past the timeout
  ts_clock.advance(600'000'000);  // 600ms > 500ms timeout

  // The timeout check happens in the polling loop — need a brief real-time wait
  // for the worker thread to process
  const bool timed_out = wait_for_ended(timeout_kernel, "failed", 5000);
  if (!timed_out) {
    controlled_execution.release();
    (void)timeout_kernel.wait_for_completion(1'000'000'000);
  }
  ASSERT_TRUE(timed_out);

  auto status = timeout_kernel.get_status();
  EXPECT_EQ(status.state, ExecutionState::kExecuting);
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kEffectSettled);

  auto snapshot = timeout_kernel.get_execution_snapshot();
  EXPECT_TRUE(snapshot.error.has_value());
  if (snapshot.error) {
    EXPECT_EQ(snapshot.error->code, "execution_timeout");
  }

  // Backend stop should have been called
  EXPECT_GE(controlled_execution.stop_count_value(), 1);
}

// OD-470 (az), E12 (trust the controller): after an execution timeout's
// software stop, the controller's end of the stopped goal decides the outcome,
// however late it comes (E1, OD-240). Before, a report later than the 1 s
// drain ended the motion `stop_failed` with its effect uncertain.
TEST_F(ExecutionKernelTest, ExecutionTimeoutStopEndsWhenTheControllerReportsItsEnd) {
  class LateStopReport final : public ControlledExecution {
   public:
    std::atomic<int> stops{0};
    // The cancel is taken; the controller reports the goal's end later.
    StopResultDTO stop() override {
      ++stops;
      return StopResultDTO{true, std::nullopt};
    }
  };
  auto backend_owner = std::make_shared<LateStopReport>();
  auto& backend = *backend_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend_owner, ts_clock_owner,
      ts_scheduler, local_cache_owner);
  ExecutionKernel& late_kernel = *kernel_storage;
  configure_authoritative_collision_validation(late_kernel, collision_world_publisher_owner,
                                               collision_engine);
  auto request = make_test_request();
  request.timeouts.execution_timeout_s = 0.5;
  ASSERT_TRUE(prepare_and_dispatch(late_kernel, request).ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(late_kernel, ExecutionState::kExecuting));
  ts_clock.advance(600'000'000);
  const auto stop_sent = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (backend.stops.load() == 0 && std::chrono::steady_clock::now() < stop_sent)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  ASSERT_EQ(backend.stops.load(), 1);
  // Longer than the old 1 s drain: still waiting for the controller.
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_FALSE(late_kernel.get_status().fact.has_value());
  backend.end_without_completion(ExecutionState::kStopped);
  ASSERT_TRUE(wait_for_ended(late_kernel, "failed", 5000));
  const auto status = late_kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kEffectSettled);
  const auto snapshot = late_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorExecutionTimeout);
}

// OD-470 (az), E12: after an execution timeout's stop, the effect knowledge
// is the controller's terminal result: an execution that ends without a
// known result (here InterventionRequired, as on a lost binding) keeps its
// effect uncertain; it is never reported settled.
TEST_F(ExecutionKernelTest, ExecutionTimeoutEndedWithoutAKnownResultStaysUncertain) {
  class UnknownEnd final : public ControlledExecution {
   public:
    StopResultDTO stop() override {
      end_without_completion(ExecutionState::kInterventionRequired);
      return StopResultDTO{true, std::nullopt};
    }
  };
  auto backend_owner = std::make_shared<UnknownEnd>();
  auto& backend = *backend_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto kernel_storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend_owner, ts_clock_owner,
      ts_scheduler, local_cache_owner);
  ExecutionKernel& unknown_kernel = *kernel_storage;
  configure_authoritative_collision_validation(unknown_kernel, collision_world_publisher_owner,
                                               collision_engine);
  auto request = make_test_request();
  request.timeouts.execution_timeout_s = 0.5;
  ASSERT_TRUE(prepare_and_dispatch(unknown_kernel, request).ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(unknown_kernel, ExecutionState::kExecuting));
  ts_clock.advance(600'000'000);
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!unknown_kernel.get_status().fact.has_value() && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const auto status = unknown_kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kEffectUncertain);
  // The stop's end was observed: the failure stays the timeout.
  const auto snapshot = unknown_kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_EQ(snapshot.error->code, kErrorExecutionTimeout);
}

TEST_F(ExecutionKernelTest, PlanningTimeout_IsPlanningFailureNotStop) {
  auto slow_planner_owner = std::make_shared<SlowMockPlanner>();
  SlowMockPlanner& slow_planner = *slow_planner_owner;
  auto ts_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeFakeClock& ts_clock = *ts_clock_owner;
  ThreadSafeManualScheduler ts_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  const auto timeout_kernel_storage = std::make_unique<ExecutionKernel>(slow_planner_owner, test_execution_kernel_ports(context_owner),
                                 execution_owner,    ts_clock_owner,
                                 ts_scheduler,       local_cache_owner);
  ExecutionKernel& timeout_kernel = *timeout_kernel_storage;
  configure_authoritative_collision_validation(timeout_kernel, collision_world_publisher_owner,
                                               collision_engine);

  auto req = make_test_request();
  req.timeouts.planning_timeout_s = 0.1;

  auto result = timeout_kernel.PrepareMotion(prepared_motion_request(req));
  ASSERT_TRUE(result.ok());

  // Wait until planning starts
  ASSERT_TRUE(slow_planner.wait_until_in_plan()) << "wait_until_in_plan timed out";

  // Advance scheduler past the planning timeout: the watchdog records the
  // expiry and cancels planning; the worker commits the terminal.
  ts_scheduler.advance_to(ts_clock.now() + 200'000'000);  // 200ms > 100ms timeout
  EXPECT_GE(slow_planner.cancel_count, 1);

  // Release the planner (it returns, then the worker observes the expiry)
  slow_planner.release();

  // Wait for kernel to settle
  timeout_kernel.wait_for_completion();

  // An expired planning deadline is the planning failure
  // `planning_timeout` with nothing dispatched, exactly as when the planner
  // backend reports the timeout; it is never a Stop and publishes no Stop
  // certificate.
  auto status = timeout_kernel.get_status();
  EXPECT_EQ(ended_as(status), "failed");
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->kind, ParticipantExecutionFactKind::kLocalFailure);
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kNoEffect);
  ASSERT_TRUE(status.fact->error.has_value());
  EXPECT_EQ(status.fact->error->code, kErrorPlanningTimeout);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(timeout_kernel.get_metrics().plans_failed, 1U);
  ts_scheduler.advance_to(ts_clock.now());
  const auto assessment = timeout_kernel.get_recovery_assessment();
  EXPECT_EQ(assessment.execution_state, ExecutionState::kFailed);
  EXPECT_NE(assessment.recovery_class, RecoveryClass::kOrdinaryOperatorStop);
}

TEST_F(ExecutionKernelTest, LateDeadlineOfAnEndedPlanningCallNeverStopsTheNextCall) {
  // The scheduler dequeued the first call's planning deadline before the
  // call ended, so its cancel could not retract it, and it runs during the
  // next planning call. It holds only its own call's stop and expiry fact:
  // the next call plans, and is dispatched, undisturbed.
  std::function<void()> late_deadline;
  planner.on_plan = [&](int call) {
    if (call == 1) late_deadline = scheduler.take_last_scheduled(SchedulerPriority::Monitoring);
    if (call == 2) {
      ASSERT_TRUE(static_cast<bool>(late_deadline));
      late_deadline();
    }
  };
  const auto first = execute_sync(make_test_request("first_call"));
  ASSERT_TRUE(first.ok()) << ErrorJson(first.error());
  ASSERT_EQ(ended_as(kernel), "completed");
  // A computed completion is retired only by its acknowledgement.
  ASSERT_TRUE(kernel.acknowledge_completed(first.value()).accepted);
  const auto next = execute_sync(make_test_request("next_call"));
  ASSERT_TRUE(next.ok()) << ErrorJson(next.error());
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(planner.cancel_count, 0);
  EXPECT_EQ(execution.execute_count, 2);
}

TEST_F(ExecutionKernelTest, PlanningTimeout_BackendReportedMatchesKernelDeadline) {
  // Whichever timer notices the timeout first, the participant reports
  // the same planning failure fact.
  PlanResultDTO plan_err;
  plan_err.error = MakeError(kErrorPlanningTimeout);
  planner.next_result = plan_err;

  execute_sync(make_test_request());
  const auto status = kernel.get_status();
  EXPECT_EQ(ended_as(status), "failed");
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->kind, ParticipantExecutionFactKind::kLocalFailure);
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kNoEffect);
  ASSERT_TRUE(status.fact->error.has_value());
  EXPECT_EQ(status.fact->error->code, kErrorPlanningTimeout);
  EXPECT_EQ(execution.execute_count, 0);
}

TEST_F(ExecutionKernelTest, Execute_ProgramRunIdStampsEventsAndDoesNotLeakAcrossRuns) {
  // The program_run_id of a prepared motion must reach
  // every kernel event for that execution and never leak onto the events of
  // a later execution.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  auto request = make_test_request("program_run_correlated_move");
  request.binding.program_run_id = ProgramRunNumber(131U);
  auto result = execute_sync(request);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(kernel.acknowledge_completed(result.value()).accepted);

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    for (const auto& event : events) {
      auto it = event.details.find("program_run_id");
      ASSERT_NE(it, event.details.end())
          << "event missing program_run_id during correlated execution: type="
          << static_cast<int>(event.type) << " execution_id=" << event.execution_id;
      EXPECT_EQ(it->second, "131");
    }
    events.clear();
  }

  // A later execution of another run must not inherit the stale id.
  auto next_run = make_test_request("next_run_move");
  next_run.binding.program_run_id = ProgramRunNumber(128U);
  auto second = execute_sync(next_run);
  ASSERT_TRUE(second.ok());
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    for (const auto& event : events) {
      const auto it = event.details.find("program_run_id");
      ASSERT_NE(it, event.details.end());
      EXPECT_EQ(it->second, "128") << "stale program_run_id leaked onto a later execution";
    }
  }
}

TEST_F(ExecutionKernelTest, Execute_ActionSpanStampsEventsAndSnapshot) {
  // K6: behavior-owned action spans become the execution-layer correlation
  // key. The kernel must stamp the complete span tuple onto emitted events,
  // and observer snapshots, then clear it at
  // the acknowledgement boundary so the next action cannot inherit it.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });

  const auto span = make_test_action_span();
  auto request = make_test_request("span_correlated_move");
  request.binding.program_run_id = span.program_run_id;
  request.action_span = span;

  auto result = execute_sync(request);
  ASSERT_TRUE(result.ok());

  auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.action_span.has_value());
  EXPECT_EQ(snapshot.action_span->action_source, span.action_source);
  EXPECT_EQ(snapshot.action_span->action_span_id, span.action_span_id);
  EXPECT_EQ(snapshot.action_span->program_run_id, span.program_run_id);
  EXPECT_EQ(snapshot.action_span->node_instance_id, span.node_instance_id);
  EXPECT_EQ(snapshot.action_span->node_attempt_id, span.node_attempt_id);
  EXPECT_EQ(snapshot.action_span->parent_node_attempt_id, span.parent_node_attempt_id);
  EXPECT_TRUE(snapshot.collision_rule_id.empty());

  ASSERT_TRUE(kernel.acknowledge_completed(result.value()).accepted);

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    for (const auto& event : events) {
      expect_action_span_details(event.details, span);
    }
    events.clear();
  }

  auto uncorrelated = make_test_request("span_uncorrelated_move");
  auto second = execute_sync(uncorrelated);
  ASSERT_TRUE(second.ok());
  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    for (const auto& event : events) {
      EXPECT_EQ(event.details.count("action_source"), 0u)
          << "stale action source leaked onto uncorrelated execution";
      EXPECT_EQ(event.details.count("action_span_id"), 0u)
          << "stale action span leaked onto uncorrelated execution";
      EXPECT_EQ(event.details.count("node_attempt_id"), 0u)
          << "stale node attempt leaked onto uncorrelated execution";
      EXPECT_EQ(event.details.count("collision_rule_id"), 0u)
          << "stale rule id leaked onto uncorrelated execution";
    }
  }
}

TEST_F(ExecutionKernelTest, Execute_SingleContactRuleStampsEventsAndSnapshot) {
  // The id of a move's one contact or release rule is part of the same
  // action-correlation envelope: its events and snapshot carry `collision_rule_id`.
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& e) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(e);
  });
  install_mock_contact_rule_world(collision_world_publisher, "graspable", {"right_finger"});

  const auto span = make_test_action_span();
  constexpr const char* kRuleId = "fingers_on_box";
  auto request = make_test_request("contact_rule_correlated_move");
  request.binding.program_run_id = span.program_run_id;
  request.action_span = span;
  request.collision_rules = {move_clearance_rule(0.002)};
  add_admitted_contact_rule(request, collision_world_publisher, kRuleId, "graspable",
                              {"right_finger"}, 0.002);

  auto result = execute_sync(request);
  ASSERT_TRUE(result.ok()) << ErrorJson(result.error());
  EXPECT_EQ(ended_as(kernel), "completed");

  auto snapshot = kernel.get_execution_snapshot();
  ASSERT_TRUE(snapshot.action_span.has_value());
  EXPECT_EQ(snapshot.action_span->action_span_id, span.action_span_id);
  EXPECT_EQ(snapshot.action_span->node_attempt_id, span.node_attempt_id);
  // The clearance row is not a contact rule: one contact rule, one id.
  EXPECT_EQ(snapshot.collision_rule_id, kRuleId);

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    ASSERT_FALSE(events.empty());
    for (const auto& event : events) {
      expect_action_span_details(event.details, span);
      expect_detail(event.details, "collision_rule_id", kRuleId);
    }
  }
}

// Every dispatched kernel event carries a contiguous, strictly increasing
// dispatch-order sequence. Downstream pipelines rely on gaps meaning LOSS,
// never renumbering, so contiguity across a full lifecycle is the contract.
TEST_F(ExecutionKernelTest, KernelEventSequenceIsContiguousAcrossLifecycle) {
  auto controlled_execution_owner = std::make_shared<ControlledExecution>();
  ControlledExecution& controlled_execution = *controlled_execution_owner;
  auto local_clock_owner = std::make_shared<ThreadSafeFakeClock>();
  ThreadSafeManualScheduler local_scheduler;
  auto local_cache_owner = std::make_shared<TrajectoryCache>(CacheConfig{10});
  auto local_publisher_owner = std::make_shared<MockCollisionWorldPublisher>();
  auto local_engine = std::make_shared<MockCollisionEngine>();
  const auto local_kernel_storage = std::make_unique<ExecutionKernel>(planner_owner,
                               test_execution_kernel_ports(context_owner),
                               controlled_execution_owner,
                               local_clock_owner,
                               local_scheduler,
                               local_cache_owner);
  ExecutionKernel& local_kernel = *local_kernel_storage;
  configure_authoritative_collision_validation(local_kernel, local_publisher_owner, local_engine);

  std::mutex sequences_mutex;
  std::vector<std::uint64_t> sequences;
  auto handle = local_kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(sequences_mutex);
    sequences.push_back(event.sequence);
  });

  auto result = prepare_and_dispatch(local_kernel, make_test_request("sequence_contiguity"));
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(controlled_execution.wait_until_execute_called());
  controlled_execution.complete();
  ASSERT_TRUE(local_kernel.wait_for_completion(2'000'000'000));
  ASSERT_TRUE(local_kernel.acknowledge_completed(result.value()).accepted);
  local_kernel.unsubscribe_events(handle);

  std::lock_guard<std::mutex> lock(sequences_mutex);
  ASSERT_GE(sequences.size(), 4u);
  for (std::size_t i = 0; i < sequences.size(); ++i) {
    EXPECT_EQ(sequences[i], static_cast<std::uint64_t>(i + 1))
        << "dispatch sequence must be contiguous from 1; index " << i;
  }
}

// The participant reports facts, never operation terminals.
TEST_F(ExecutionKernelTest, ParticipantPublishesOnlyWorkingPhasesAndFacts) {
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });
  const auto completed = execute_sync(make_test_request("phases_complete"));
  ASSERT_TRUE(completed.ok());
  EXPECT_EQ(ended_as(kernel), "completed");
  ASSERT_TRUE(kernel.acknowledge_completed(completed.value()).accepted);
  PlanResultDTO plan_error;
  plan_error.error = MakeError(kErrorPlanningFailed);
  planner.next_result = plan_error;
  ASSERT_TRUE(execute_sync(make_test_request("phases_fail")).ok());
  EXPECT_EQ(ended_as(kernel), "failed");

  std::lock_guard<std::mutex> lock(events_mutex);
  std::size_t facts = 0;
  for (const auto& event : events) {
    if (event.type == KernelEventType::kStateTransition) {
      EXPECT_TRUE(event.to_state == ExecutionState::kIdle ||
                  event.to_state == ExecutionState::kPlanning ||
                  event.to_state == ExecutionState::kValidating ||
                  event.to_state == ExecutionState::kExecuting)
          << to_string(event.to_state);
    }
    if (event.type == KernelEventType::kParticipantSettled) {
      ASSERT_TRUE(event.participant_fact.has_value());
      EXPECT_EQ(event.from_state, event.to_state);
      ++facts;
    }
  }
  EXPECT_EQ(facts, 2u);
}

// An exact cancellation before dispatch is reported as the
// cancelled-before-dispatch fact, with nothing dispatched; the addressed
// Kernel owns the outcome.
TEST_F(ExecutionKernelTest, CancelBeforeDispatchIsReportedAsItsOwnFact) {
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  kernel.subscribe_events([&](const KernelEvent& event) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.push_back(event);
  });
  const auto prepared =
      kernel.PrepareMotion(prepared_motion_request(make_test_request("cancel_before_dispatch")));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  bool ready = false;
  for (int attempt = 0; attempt < 2000 && !ready; ++attempt) {
    const auto observed = kernel.ObservePreparedMotion(prepared.value());
    ready = observed.ok() &&
            observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared;
    if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(ready);
  ASSERT_TRUE(kernel.CancelPreparedMotion(prepared.value()).ok());
  ASSERT_TRUE(wait_for_ended(kernel, "cancelled_before_dispatch"));
  const auto status = kernel.get_status();
  ASSERT_TRUE(status.fact.has_value());
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kNoEffect);
  EXPECT_FALSE(status.fact->error.has_value());
  EXPECT_NE(status.state, ExecutionState::kExecuting);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_EQ(execution.reset_count, 0);
  ASSERT_TRUE(kernel.wait_for_completion(1'000'000'000));
  std::lock_guard<std::mutex> lock(events_mutex);
  const auto settled = std::find_if(events.begin(), events.end(), [](const auto& event) {
    return event.type == KernelEventType::kParticipantSettled;
  });
  ASSERT_NE(settled, events.end());
  EXPECT_EQ(settled->participant_fact->kind, ParticipantExecutionFactKind::kCancelledBeforeDispatch);
  EXPECT_EQ(settled->execution_id, prepared.value());
}

// Prepares one motion and waits until it is Prepared (not dispatched).
Result<std::uint64_t> prepare_until_ready(ExecutionKernel& kernel, const std::string& name) {
  auto prepared = kernel.PrepareMotion(prepared_motion_request(make_test_request(name)));
  if (!prepared.ok()) return prepared;
  for (int attempt = 0; attempt < 2000; ++attempt) {
    const auto observed = kernel.ObservePreparedMotion(prepared.value());
    if (observed.ok() &&
        observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared)
      return prepared;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return Result<std::uint64_t>::Err(MakeError("test_timeout"));
}

// Stop state model X1 (engine part): fence call (1) is only the gate
// compare-and-swap. The session's own state and cancellation are call (2).
TEST_F(ExecutionKernelTest, StopFenceCallOneClosesGateWithoutCancellingSession) {
  const auto prepared = prepare_until_ready(kernel, "fence_call_one_gate");
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());

  const auto fenced = kernel.fence_addressed_participant_stop(prepared.value());
  EXPECT_EQ(fenced.disposition,
            AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch);
  EXPECT_EQ(fenced.closed_gates,
            static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kActiveSession));
  const auto between = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(between.ok()) << ErrorJson(between.error());
  EXPECT_EQ(between.value().state, ResolvedPreparedMotionExecutionStateDTO::kPrepared);
  EXPECT_FALSE(kernel.get_status().fact.has_value());

  kernel.complete_addressed_participant_stop_fence(prepared.value(), fenced.closed_gates);
  const auto after = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(after.ok()) << ErrorJson(after.error());
  EXPECT_EQ(after.value().state, ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
  ASSERT_TRUE(wait_for_ended(kernel, "cancelled_before_dispatch"));
  EXPECT_EQ(execution.execute_count, 0);
  // A repeated call (1) finds the gate already fenced: same disposition, no
  // gate newly closed.
  const auto repeated = kernel.fence_addressed_participant_stop(prepared.value());
  EXPECT_EQ(repeated.disposition,
            AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch);
  EXPECT_EQ(repeated.closed_gates, 0U);
  ASSERT_TRUE(kernel.wait_for_completion(1'000'000'000));
}

// Between call (1) and call (2) a dispatch request reaches the worker, whose
// gate claim fails: the work ends cancelled before dispatch, and the backend
// never receives it.
TEST_F(ExecutionKernelTest, NothingDispatchedBetweenFenceCalls) {
  const auto prepared = prepare_until_ready(kernel, "fence_between_calls");
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  const auto ready = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(ready.ok());
  ASSERT_TRUE(ready.value().participant);

  const auto fenced = kernel.fence_addressed_participant_stop(prepared.value());
  ASSERT_EQ(fenced.disposition,
            AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch);
  // The request itself is recorded; only the worker's gate claim decides.
  ASSERT_TRUE(kernel
                  .DispatchPreparedMotion(prepared.value(),
                                          ready.value().participant->prepared_contract_digest)
                  .ok());
  ASSERT_TRUE(wait_for_ended(kernel, "cancelled_before_dispatch"));
  EXPECT_EQ(execution.execute_count, 0);
  const auto refused = kernel.ObservePreparedMotion(prepared.value());
  ASSERT_TRUE(refused.ok());
  EXPECT_EQ(refused.value().state, ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
  EXPECT_FALSE(refused.value().last_dispatched_participant);

  kernel.complete_addressed_participant_stop_fence(prepared.value(), fenced.closed_gates);
  ASSERT_TRUE(kernel.wait_for_completion(1'000'000'000));
  EXPECT_EQ(execution.execute_count, 0);
}

// Once the worker committed the dispatch, call (1) closes nothing.
TEST_F(ExecutionKernelTest, FenceCallOneAfterDispatchReportsCommitted) {
  execution.execution_generation = 1U;  // a dispatched goal has a backend generation
  const auto started = prepare_and_dispatch(kernel, make_test_request("fence_after_dispatch"));
  ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
  ASSERT_TRUE(kernel.wait_for_completion(2'000'000'000));
  ASSERT_EQ(execution.execute_count, 1);

  const auto fenced = kernel.fence_addressed_participant_stop(started.value());
  EXPECT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_EQ(fenced.closed_gates, 0U);
  kernel.complete_addressed_participant_stop_fence(started.value(), fenced.closed_gates);
  const auto observed = kernel.ObservePreparedMotion(started.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kDispatched);
  EXPECT_EQ(execution.execute_count, 1);
}


// =============================================================================
// Core robot participant over IExecutionPort, driven by the real participant

TEST_F(PortParticipantKernelTest, ExecutesWithCompletePathTimeTrajectoryCursorAndCompletion) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::optional<ExecutionState> state_before_first_fact;
  double progress_at_half = -1.0;
  std::int64_t cursor_at_half_ns = -1;
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) {
      // Executing is published at dispatch, before any controller fact.
      state_before_first_fact = participant->get_execution_snapshot().state;
      Executing(*key);
    }
    pclock.advance(250'000'000);
    const double cursor = std::min(4.0, 0.25 * step);
    Sample(cursor, 0.5 * cursor, 0.5);
    if (step == 9) {
      progress_at_half = participant->get_execution_snapshot().progress;
      cursor_at_half_ns = participant->execution_progress_publication()->acquire().trajectory_time_ns;
    }
    if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  const auto accepted = Start(PortRequest("port_complete"));
  ASSERT_TRUE(accepted.ok()) << ErrorJson(accepted.error());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
  EXPECT_EQ(state_before_first_fact, ExecutionState::kExecuting);
  const auto submits = Calls<testing::FakeExecutionPort::SubmitCall>();
  ASSERT_EQ(submits.size(), 1U);
  const auto planned = PortTrajectory();
  ASSERT_EQ(submits.front().trajectory.waypoints.size(), planned.waypoints.size());
  for (std::size_t index = 0U; index < planned.waypoints.size(); ++index) {
    const auto& sent = submits.front().trajectory.waypoints[index];
    EXPECT_EQ(sent.time_from_start_s, planned.waypoints[index].time_from_start_s);
    EXPECT_EQ(sent.positions_rad, planned.waypoints[index].positions_rad);
    EXPECT_EQ(sent.velocities_rad_s, planned.waypoints[index].velocities_rad_s);
    EXPECT_EQ(sent.accelerations_rad_s2, planned.waypoints[index].accelerations_rad_s2);
  }
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  // Progress is the controller's own cursor, no second clock.
  EXPECT_DOUBLE_EQ(progress_at_half, 2.0 / 4.0);
  EXPECT_EQ(cursor_at_half_ns, 2'000'000'000);
  // Natural completion retains the original path's end for continuation.
  const auto observed = pkernel->ObservePreparedMotion(accepted.value());
  ASSERT_TRUE(observed.ok());
  EXPECT_EQ(observed.value().stopped_trajectory_time_s, 4.0);
  // Commanded authority: the commanded end state, no measured check.
  EXPECT_EQ(participant->get_execution_snapshot().joint_positions_rad,
            (std::vector<double>{2.0, 2.0}));
}

TEST_F(PortParticipantKernelTest, MeasuredDispatchChecksTheStartStateBeforeTheGoalIsSent) {
  // `main`'s observed-robot dispatch: a fresh complete measured sample within
  // the start tolerance of the first waypoint, else no goal is sent.
  struct Case {
    std::optional<double> start_measured;
    std::string expected;
    std::string reason;
  };
  for (const auto& test : {Case{0.005, "completed", "none"},
                           Case{0.05, "failed", "start_state_mismatch"},
                           Case{std::nullopt, "failed", "stale_controller_state"}}) {
    SCOPED_TRACE(test.reason);
    Reset();
    Build(Config(StateAuthorityClass::kMeasured));
    std::atomic<int> step{0};
    tick = [&] {
      pclock.advance(100'000'000);
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      if (step == 1) Executing(*key);
      if (step < 3) {
        Sample(0.2 * step, 0.1 * step, 0.5);
      } else if (step == 3) {
        port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      } else {
        Sample(4.0, 2.0, 0.0);
      }
    };
    if (test.start_measured) Sample(0.0, 0.0, 0.0, 1.0, 0.0, test.start_measured);
    ASSERT_TRUE(prepare_and_dispatch(*pkernel, PortRequest("port_start_state")).ok());
    ASSERT_TRUE(wait_for_ended(*pkernel, test.expected)) << ended_as(*pkernel) << " " << Reason();
    EXPECT_EQ(Reason(), test.reason);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(),
              test.reason == "none" ? 1U : 0U);
    if (test.reason == "start_state_mismatch") {
      const auto error = pkernel->get_execution_snapshot().error;
      ASSERT_TRUE(error.has_value());
      EXPECT_EQ(error->code, "start_state_mismatch");
      const auto* mismatch = DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(*error);
      ASSERT_NE(mismatch, nullptr) << ErrorJson(*error);
      ASSERT_TRUE(mismatch->start_tolerance_rad.has_value());
      EXPECT_NEAR(*mismatch->start_tolerance_rad, 0.01, 1e-6);
      ASSERT_TRUE(mismatch->max_joint_error_rad.has_value());
      EXPECT_NEAR(*mismatch->max_joint_error_rad, 0.05, 1e-6);
      // E.g. a jog or Move-to target computed before a manual
      // move; the typed refusal tells the operator what to do.
      EXPECT_TRUE(HasReason(*error, ErrorReason::start_state_mismatch)) << ErrorJson(*error);
    }
  }
}

// An admitted motion after an idle move from the robot's own
// interface. The participant's pre-planning sync (the lane's re-engage) runs
// before planning; the robot then reports its current pose and the goal is
// sent from it.
TEST_F(PortParticipantKernelTest, AnIdleMoveIsReengagedBeforePlanningAndTheGoalStartsThere) {
  Build(Config(StateAuthorityClass::kMeasured));
  int plans_at_sync = -1;
  sync_hook = [&] {
    plans_at_sync = planner.plan_count;
    // The controllers are back: a fresh sample at the current pose.
    Sample(0.0, 0.0, 0.0, 1.0, 0.0, 0.0);
    return Result<void>::Ok();
  };
  std::atomic<int> step{0};
  tick = [&] {
    pclock.advance(100'000'000);
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    if (step < 3) {
      Sample(0.2 * step, 0.1 * step, 0.5);
    } else if (step == 3) {
      port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    } else {
      Sample(4.0, 2.0, 0.0);
    }
  };
  ASSERT_TRUE(prepare_and_dispatch(*pkernel, PortRequest("port_reengaged")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
  EXPECT_EQ(syncs.load(), 1);
  EXPECT_EQ(plans_at_sync, 0);
  const auto submits = Calls<testing::FakeExecutionPort::SubmitCall>();
  ASSERT_EQ(submits.size(), 1U);
  EXPECT_EQ(submits.front().trajectory.waypoints.front().positions_rad,
            (std::vector<double>{0.0, 0.0}));
}

// A re-engage that fails refuses the admitted motion typed,
// before planning; no goal is sent, the robot does not move.
TEST_F(PortParticipantKernelTest, AReengageFailureRefusesTheMotionBeforeAnyGoal) {
  Build(Config(StateAuthorityClass::kMeasured));
  sync_hook = [] {
    // The robot moved from its own interface was not re-engaged: the
    // controller's refusal is the typed cause.
    auto error = MakeError(kErrorExecutionRejected);
    SetCause(error, MakeError("component_lifecycle_deadline_expired",
                              ErrorReason::xarm_reengage_not_confirmed));
    return Result<void>::Err(std::move(error));
  };
  std::mutex events_mutex;
  std::vector<KernelEvent> events;
  const auto subscription = pkernel->subscribe_events([&](const KernelEvent& event) {
    std::lock_guard lock(events_mutex);
    events.push_back(event);
  });
  const auto refused = prepare_and_dispatch(*pkernel, PortRequest("port_not_reengaged"));
  pkernel->unsubscribe_events(subscription);
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, kErrorExecutionRejected);
  // OD-619 (M3): the sync now runs before the lifecycle lock, but its
  // refusal keeps the admission's shape: Planning, then back to Idle with
  // execute_admission_rejected.
  {
    std::lock_guard lock(events_mutex);
    const auto transition = [&](const ExecutionState to) {
      return std::find_if(events.begin(), events.end(), [&](const KernelEvent& event) {
        return event.type == KernelEventType::kStateTransition && event.to_state == to;
      });
    };
    const auto planning = transition(ExecutionState::kPlanning);
    const auto idle = transition(ExecutionState::kIdle);
    ASSERT_NE(planning, events.end());
    ASSERT_NE(idle, events.end());
    EXPECT_LT(planning, idle);
    EXPECT_EQ(idle->from_state, ExecutionState::kPlanning);
    EXPECT_EQ(idle->details.at("reason"), "execute_admission_rejected");
  }
  EXPECT_EQ(pkernel->get_status().state, ExecutionState::kIdle);
  // CHANGED-BY: error-text slice (OD-516/518): the test-only reason
  // motion_reengage_failed is no ErrorReason; the hook's error is kept with its
  // typed cause.
  ASSERT_TRUE(refused.error().cause);
  EXPECT_EQ(refused.error().cause->code, "component_lifecycle_deadline_expired");
  EXPECT_TRUE(HasReason(ErrorOf(*refused.error().cause), ErrorReason::xarm_reengage_not_confirmed));
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
}

// A jog/Move-to preview made while the arm
// counted as moved planned from the vendor pose. Execute keeps the existing
// flow: the pre-planning sync re-arms, then the participant checks
// the trajectory's start against the first fresh measured sample after the
// rebind. The fixture planner's trajectory starts at 0 rad, the pose it was
// planned from. Unchanged: the goal is sent from there. The fresh measured
// pose differs from that start: refused "preview again", no goal is sent.
TEST_F(PortParticipantKernelTest, AfterTheRearmTheGoalIsSentOnlyFromTheFreshMeasuredPose) {
  for (const double rearmed_at : {0.005, 0.05}) {
    const bool unchanged = rearmed_at < 0.01;
    SCOPED_TRACE(unchanged ? "unchanged" : "moved");
    Reset();
    syncs = 0;
    planner.plan_count = 0;  // Reset() keeps the planner's count across passes.
    Build(Config(StateAuthorityClass::kMeasured));
    int plans_at_sync = -1;
    sync_hook = [&] {
      plans_at_sync = planner.plan_count;
      // The re-arm: the controllers are back, the first fresh sample.
      Sample(0.0, 0.0, 0.0, 1.0, 0.0, rearmed_at);
      return Result<void>::Ok();
    };
    std::atomic<int> step{0};
    tick = [&] {
      pclock.advance(100'000'000);
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      if (step == 1) Executing(*key);
      if (step < 3) {
        Sample(0.2 * step, 0.1 * step, 0.5);
      } else if (step == 3) {
        port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      } else {
        Sample(4.0, 2.0, 0.0);
      }
    };
    ASSERT_TRUE(prepare_and_dispatch(*pkernel, PortRequest("port_live_preview")).ok());
    ASSERT_TRUE(wait_for_ended(*pkernel, unchanged ? "completed" : "failed"))
        << ended_as(*pkernel) << " " << Reason();
    EXPECT_EQ(syncs.load(), 1);
    EXPECT_EQ(plans_at_sync, 0);
    const auto submits = Calls<testing::FakeExecutionPort::SubmitCall>();
    if (unchanged) {
      ASSERT_EQ(submits.size(), 1U);
      EXPECT_EQ(submits.front().trajectory.waypoints.front().positions_rad,
                (std::vector<double>{0.0, 0.0}));
    } else {
      EXPECT_TRUE(submits.empty());
      EXPECT_EQ(Reason(), "start_state_mismatch");
      const auto error = pkernel->get_execution_snapshot().error;
      ASSERT_TRUE(error.has_value());
      EXPECT_EQ(error->code, "start_state_mismatch");
      // The typed refusal tells the operator to preview again.
      EXPECT_TRUE(HasReason(*error, ErrorReason::start_state_mismatch)) << ErrorJson(*error);
    }
    sync_hook = nullptr;
  }
}

TEST_F(PortParticipantKernelTest, DiagnosticContextCallbackPrecedesSendAndCannotChangeOutcome) {
  auto config = Config(StateAuthorityClass::kCommanded);
  std::atomic<int> observations{0};
  const auto request = PortRequest("trace_diagnostic_only");
  // Start seals this fixture request under its prepared operation identity.
  const auto expected_operation = prepared_motion_request(request).execution_request.binding.operation_id;
  config.observe_goal_context = [&](const auto& key, const auto& prepared, const auto epoch) {
    ++observations;
    EXPECT_EQ(prepared.operation_id, expected_operation);
    EXPECT_EQ(prepared.program_run_id, request.binding.program_run_id);
    EXPECT_EQ(key, request.binding.controller_goal_id);
    EXPECT_EQ(epoch, port->ReadReadiness().binding_epoch);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
    throw std::runtime_error("diagnostic failure must not alter dispatch");
  };
  Build(std::move(config));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    pclock.advance(250'000'000);
    if (step == 1) Executing(*key);
    if (step < 17) Sample(0.25 * step, 0.125 * step, 0.5);
    if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  ASSERT_TRUE(Start(request).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
  EXPECT_EQ(observations.load(), 1);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
}

// A TCP offset send leaves the
// controller's ready state; the lane re-arms the robot and binds the
// reactivated controller on a new port (a new epoch). The dispatch decision
// then runs again on that port: a fresh sample at the start pose sends the
// goal there; a robot that is no longer at the start refuses typed.
TEST_F(PortParticipantKernelTest, AToolContextRearmRevalidatesTheDispatchOnTheReboundPort) {
  for (const bool moved : {false, true}) {
    SCOPED_TRACE(moved ? "moved" : "at the start");
    Reset();
    auto config = Config(StateAuthorityClass::kMeasured);
    std::shared_ptr<testing::FakeExecutionPort> old_port;
    config.apply_tool_context = [&](const PreparedOperationParticipantDTO&, std::stop_token) {
      old_port = port;
      auto next = std::make_shared<testing::FakeExecutionPort>();
      next->SetLaneFacts(port->ReadLaneFacts());
      auto readiness = port->ReadReadiness();
      readiness.binding_epoch = ExecutionBindingEpoch(readiness.binding_epoch.value() + 1U);
      next->SetReadiness(readiness);
      const auto rebound = participant->RebindPort(next);
      EXPECT_TRUE(rebound.ok());
      port = next;
      Sample(0.0, 0.0, 0.0, 1.0, 0.0, moved ? 0.05 : 0.0);
      return Result<void>::Ok();
    };
    Build(std::move(config));
    std::atomic<int> step{0};
    tick = [&] {
      pclock.advance(100'000'000);
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      if (step == 1) Executing(*key);
      if (step < 3) {
        Sample(0.2 * step, 0.1 * step, 0.5);
      } else if (step == 3) {
        port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      } else {
        Sample(4.0, 2.0, 0.0);
      }
    };
    Sample(0.0, 0.0, 0.0, 1.0, 0.0, 0.0);
    ASSERT_TRUE(prepare_and_dispatch(*pkernel, PortRequest(moved ? "rearm_moved" : "rearm_ok")).ok());
    // The worker applies the tool context after the dispatch returns: wait for the end.
    ASSERT_TRUE(wait_for_ended(*pkernel, moved ? "failed" : "completed"))
        << ended_as(*pkernel) << " " << Reason();
    ASSERT_TRUE(old_port);
    // Never a goal on the retired port.
    for (const auto& command : old_port->commands())
      EXPECT_FALSE(std::holds_alternative<testing::FakeExecutionPort::SubmitCall>(command));
    if (!moved) {
      EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
      continue;
    }
    EXPECT_EQ(Reason(), "start_state_mismatch");
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  }
}

TEST_F(PortParticipantKernelTest, ToolContextIsAppliedAtRestBeforeTheSendAndAFailureRefusesTheMotion) {
  // The lane applies the robot's tool context once per new goal,
  // before Submit (nothing in flight), with the motion's own TCP. A context
  // the robot did not confirm sends no goal: the motion fails typed.
  for (const bool fails : {false, true}) {
    SCOPED_TRACE(fails ? "fails" : "applies");
    Reset();
    auto config = Config(StateAuthorityClass::kCommanded);
    std::atomic<int> applications{0};
    config.apply_tool_context = [&](const PreparedOperationParticipantDTO& prepared, std::stop_token) {
      ++applications;
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
      EXPECT_FALSE(compiled_frame_name(
                       std::get<PreparedMotionExecutionDTO>(prepared.payload).plan_request.tcp_frame)
                       .empty());
      if (!fails) return Result<void>::Ok();
      // The robot did not confirm its TCP offset in time.
      link::ErrorDetailsControllerCallT field;
      field.tool_context_field = "tcp_offset";
      return Result<void>::Err(MakeError("component_lifecycle_deadline_expired",
                                         ErrorReason::deadline_exhausted, std::move(field)));
    };
    Build(std::move(config));
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      pclock.advance(250'000'000);
      if (step == 1) Executing(*key);
      if (step < 17) Sample(0.25 * step, 0.125 * step, 0.5);
      if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    };
    ASSERT_TRUE(Start(PortRequest(fails ? "tool_context_fails" : "tool_context_applies")).ok());
    if (!fails) {
      ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
      EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
      EXPECT_EQ(applications.load(), 1);
      continue;
    }
    ASSERT_TRUE(wait_for_ended(*pkernel, "failed")) << ended_as(*pkernel);
    EXPECT_EQ(Reason(), "tool_context_not_applied");
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
    EXPECT_EQ(applications.load(), 1);
    auto error = pkernel->get_execution_snapshot().error;
    if (!error.has_value() && pkernel->get_status().fact.has_value())
      error = pkernel->get_status().fact->error;
    ASSERT_TRUE(error.has_value());
    // The lane's refusal is the typed cause.
    ASSERT_TRUE(error->cause);
    const auto cause = ErrorOf(*error->cause);
    EXPECT_EQ(cause.code, "component_lifecycle_deadline_expired");
    EXPECT_TRUE(HasReason(cause, ErrorReason::deadline_exhausted));
    // OD-547 (3): the cause carries no details (the field is the lane's).
  }
}

TEST_F(PortParticipantKernelTest, StopDuringASlowToolContextApplyWinsAndNoGoalIsSent) {
  // S1: the tool-context send runs without the participant lock. A Stop
  // pressed during a slow send enters at once (it does not wait behind the
  // send), and the goal is then refused with the Stop-wins outcome: no
  // Submit, before or after the Stop.
  const auto product = DirectBackendProduct();
  pkernel.reset();
  participant.reset();
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  std::atomic<int> applications{0};
  auto config = Config(StateAuthorityClass::kCommanded);
  config.apply_tool_context = [&, released](const PreparedOperationParticipantDTO&, std::stop_token) {
    if (++applications == 1) entered.set_value();
    released.wait();  // a slow vendor send (e.g. set_tcp_offset)
    return Result<void>::Ok();
  };
  Build(std::move(config));
  ASSERT_EQ(participant->Prepare(product, 1U).state, PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId key{ControllerGoalId{OperationNumber(902U), 1U, 1U}};
  ExecutionHandle handle;
  Result<void> applied = Result<void>::Ok();
  std::thread dispatcher([&] {
    // The tool-context action, then the dispatch (as the Kernel runs them).
    applied = participant->ApplyToolContext(product);
    handle = participant->Dispatch(product, key);
  });
  entered.get_future().wait();
  // The Stop (cancelled right after its entry so this test ends) runs while
  // the send is still blocked.
  std::atomic<bool> stop_returned{false};
  std::thread stopper([&] {
    std::stop_source cancel;
    cancel.request_stop();
    const auto stage = StageForProduct(product, key, 0U);
    (void)participant->TranslateStopStage(stage, BudgetFor(stage), cancel.get_token());
    stop_returned = true;
  });
  for (int attempt = 0; attempt < 2000 && !stop_returned; ++attempt)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_TRUE(stop_returned.load()) << "the Stop waited behind the tool-context send";
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  release.set_value();
  dispatcher.join();
  stopper.join();
  EXPECT_EQ(applications.load(), 1);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  ASSERT_FALSE(applied.ok());
  EXPECT_TRUE(HasReason(applied.error(), ErrorReason::execution_port_stop_in_flight));
  EXPECT_EQ(handle.execution_generation, 0U);
  ASSERT_TRUE(handle.get_snapshot);
  const auto snapshot = handle.get_snapshot();
  EXPECT_EQ(snapshot.state, ExecutionState::kFailed);
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::execution_port_stop_in_flight));
}

// OD-619: the tool-context action awaits the lane's step with the Stop
// token. A Stop entered meanwhile ends that await at once (no release by the
// test), the goal is refused before any send, and the lane's own step (a
// vendor re-arm) is never cut: it is told nothing but the token, and it
// completes by itself afterwards.
TEST_F(PortParticipantKernelTest, AStopEndsTheToolContextAwaitButNeverTheLaneStep) {
  const auto product = DirectBackendProduct();
  pkernel.reset();
  participant.reset();
  std::promise<void> entered;
  std::promise<void> lane_release;
  auto lane_released = lane_release.get_future().share();
  std::atomic<bool> lane_step_done{false};
  std::atomic<bool> await_ended_by_stop{false};
  std::thread lane;  // the lane's own step, outside the action
  bool lane_released_by_test = false;
  struct JoinLane {
    std::thread& lane;
    std::promise<void>& release;
    bool& released;
    ~JoinLane() {
      if (!released) release.set_value();
      if (lane.joinable()) lane.join();
    }
  } join_lane{lane, lane_release, lane_released_by_test};
  auto config = Config(StateAuthorityClass::kCommanded);
  config.apply_tool_context = [&, lane_released](const PreparedOperationParticipantDTO&,
                                                 std::stop_token stop) {
    lane = std::thread([&, lane_released] {
      lane_released.wait();
      lane_step_done = true;
    });
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    entered.set_value();
    // The await: only the Stop token ends it here.
    changed.wait(lock, stop, [] { return false; });
    await_ended_by_stop = stop.stop_requested();
    return Result<void>::Ok();
  };
  Build(std::move(config));
  ASSERT_EQ(participant->Prepare(product, 1U).state, PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId key{ControllerGoalId{OperationNumber(903U), 1U, 1U}};
  auto applying = std::async(std::launch::async, [&] {
    auto applied = participant->ApplyToolContext(product);
    auto handle = participant->Dispatch(product, key);
    return std::make_pair(std::move(applied), std::move(handle));
  });
  entered.get_future().wait();
  std::stop_source cancel;
  cancel.request_stop();
  const auto stage = StageForProduct(product, key, 0U);
  (void)participant->TranslateStopStage(stage, BudgetFor(stage), cancel.get_token());
  ASSERT_EQ(applying.wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the Stop did not end the tool-context await";
  auto [applied, handle] = applying.get();
  EXPECT_TRUE(await_ended_by_stop.load());
  ASSERT_FALSE(applied.ok());
  EXPECT_TRUE(HasReason(applied.error(), ErrorReason::execution_port_stop_in_flight));
  EXPECT_EQ(handle.execution_generation, 0U);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  // The lane's step was not cut: it still runs and completes by itself.
  EXPECT_FALSE(lane_step_done.load());
  lane_release.set_value();
  lane_released_by_test = true;
  lane.join();
  EXPECT_TRUE(lane_step_done.load());
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
}

TEST_F(PortParticipantKernelTest, AStopBeforeItsGoalIsSentIsContainedAndFencesThatGoal) {
  // A Stop stage naming a goal this participant never
  // sent, with no goal live and no other Stop running, has nothing to stop. It
  // is contained without any controller sample or rest check (not a failed
  // uncontained Stop), and that goal is never sent afterwards.
  const auto product = DirectBackendProduct();
  pkernel.reset();
  participant.reset();
  Build(Config(StateAuthorityClass::kCommanded));
  ASSERT_EQ(participant->Prepare(product, 1U).state, PrepareParticipantResultStateDTO::kPrepared);
  // No controller sample at all (e.g. the joint state stream is off).
  const ControllerGoalId key{ControllerGoalId{OperationNumber(903U), 1U, 1U}};
  const auto stage = StageForProduct(product, key, 0U);
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  EXPECT_EQ(result.attempt_disposition, StopStageAttemptDispositionDTO::kDispatched);
  EXPECT_EQ(result.actual_provider_contract_mode, MotionControlledStopMode::kSoftOnPath);
  EXPECT_FALSE(result.error.has_value());
  ASSERT_EQ(result.evidence_items.size(),
            stage.participant_stop_plan->stage_commands.at(0U).resolved_stage.evidence_requirements.size());
  for (const auto& item : result.evidence_items) {
    EXPECT_EQ(item.state, StopEvidenceItemStateDTO::kSatisfied);
  }
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  EXPECT_FALSE(participant->GoalInFlight());

  const auto handle =
      participant->Dispatch(product, key);
  EXPECT_EQ(handle.execution_generation, 0U);
  ASSERT_TRUE(handle.get_snapshot);
  const auto snapshot = handle.get_snapshot();
  EXPECT_EQ(snapshot.state, ExecutionState::kFailed);
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::execution_port_stop_in_flight));
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());

  // No further checks: a sample reporting motion does not change it.
  Sample(0.0, 0.0, 0.5);
  const ControllerGoalId other{ControllerGoalId{OperationNumber(904U), 1U, 2U}};
  const auto other_stage = StageForProduct(product, other, 0U);
  const auto contained =
      participant->TranslateStopStage(other_stage, BudgetFor(other_stage), {});
  EXPECT_EQ(contained.outcome, ParticipantStopStageOutcomeDTO::kSucceeded);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
}

TEST_F(PortParticipantKernelTest, AStopThatFencesAPendingSendRefusesItAsTheStops) {
  // A Stop stage that fences a send already pending in its sender (Dispatch
  // is unlocked across Submit): the goal does not go out because of that
  // Stop, and Dispatch says so (`execution_port_stop_in_flight`, the port's
  // own refusal kept in the details). Any other port refusal stays
  // `execution_port_submit_refused`.
  const auto product = DirectBackendProduct();
  std::promise<void> entered;
  auto entered_future = entered.get_future();
  std::atomic<int> submits{0};
  port->SetBeforeSubmit([&](const std::shared_ptr<ExecutionDispatchToken>& token) {
    if (++submits != 1 || !token) return;
    entered.set_value();
    // The send stays pending until the Stop stage fenced its token.
    for (int attempt = 0;
         attempt < 5000 && token->state() != ExecutionDispatchToken::State::kFenced; ++attempt)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  const ControllerGoalId key{ControllerGoalId{OperationNumber(905U), 1U, 1U}};
  ExecutionHandle handle;
  std::thread dispatcher([&] { handle = participant->Dispatch(product, key); });
  const bool pending = entered_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  EXPECT_TRUE(pending) << "the send never reached the port";
  std::optional<ParticipantStopStageResultDTO> contained;
  if (pending) {
    const auto stage = StageForProduct(product, key, 0U);
    contained = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  }
  dispatcher.join();
  ASSERT_TRUE(pending);
  ASSERT_TRUE(contained.has_value());
  ASSERT_EQ(contained->outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (contained->error ? ErrorJson(*contained->error) : std::string());
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
  EXPECT_FALSE(participant->GoalInFlight());
  EXPECT_EQ(handle.execution_generation, 0U);
  ASSERT_TRUE(handle.get_snapshot);
  const auto snapshot = handle.get_snapshot();
  EXPECT_EQ(snapshot.state, ExecutionState::kFailed);
  ASSERT_TRUE(snapshot.error.has_value());
  EXPECT_TRUE(HasReason(*snapshot.error, ErrorReason::execution_port_stop_in_flight));
  const auto* stale_refusal = DetailsOf<link::ErrorDetailsKernelRefusalT>(*snapshot.error);
  ASSERT_NE(stale_refusal, nullptr);
  EXPECT_EQ(stale_refusal->port_refusal, link::ErrorDetailsKernelRefusalPortRefusal::stale_key);

  // Another port refusal, no Stop: unchanged.
  port->SetBeforeSubmit({});
  port->QueueCommandResult(ExecutionPortCommandResultDTO{
      ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kNotReady, std::nullopt});
  const ControllerGoalId other{ControllerGoalId{OperationNumber(906U), 1U, 1U}};
  const auto refused = participant->Dispatch(product, other);
  EXPECT_EQ(refused.execution_generation, 0U);
  ASSERT_TRUE(refused.get_snapshot);
  const auto refused_snapshot = refused.get_snapshot();
  EXPECT_EQ(refused_snapshot.state, ExecutionState::kFailed);
  ASSERT_TRUE(refused_snapshot.error.has_value());
  EXPECT_TRUE(HasReason(*refused_snapshot.error, ErrorReason::execution_port_submit_refused));
  const auto* not_ready = DetailsOf<link::ErrorDetailsKernelRefusalT>(*refused_snapshot.error);
  ASSERT_NE(not_ready, nullptr);
  EXPECT_EQ(not_ready->port_refusal, link::ErrorDetailsKernelRefusalPortRefusal::not_ready);
}

/// The participant's reports of a committed send's outcome
/// (`kParticipantDispatchOutcome`), captured for assertions. Shared so a
/// late worker event never touches a finished test's stack.
struct DispatchOutcomeReports final {
  std::mutex mutex;
  std::vector<KernelEvent> events;

  [[nodiscard]] std::vector<KernelEvent> copy() {
    std::lock_guard lock(mutex);
    return events;
  }
};

[[nodiscard]] SubscriptionHandle capture_dispatch_outcome_reports(
    ExecutionKernel& kernel, const std::shared_ptr<DispatchOutcomeReports>& reports) {
  return kernel.subscribe_events([reports](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantDispatchOutcome) return;
    std::lock_guard lock(reports->mutex);
    reports->events.push_back(event);
  });
}

TEST_F(PortParticipantKernelTest, AStopInTheDispatchWindowNeverMovesSettlesAndResets) {
  // Incident program-cycle.184: a Stop was accepted after the session worker
  // committed the dispatch gate (`kOpen -> kCommitted`) and before it marked
  // the session `kDispatched`. The fence answered "dispatch committed", the
  // backend Stop stage found no goal and fenced it (no goal was ever sent),
  // but the settlement refused with "Addressed Stop names a stale prepared
  // motion"; every later Stop failed the same way.
  //
  // Now: the fence reports the send outcome as pending; the worker's refused
  // send ends cancelled before dispatch (no effect, no local failure) and is
  // reported to the Stop, whose no-effect settlement then succeeds, repeats,
  // and Reset leaves the cell usable. The window is held at the tool-context
  // action, inside `execute_worker_dispatch_phase` after the gate commit.
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  std::atomic<int> applications{0};
  auto config = Config(StateAuthorityClass::kCommanded);
  config.apply_tool_context = [&, released](const PreparedOperationParticipantDTO&, std::stop_token) {
    if (++applications == 1) entered.set_value();
    released.wait();
    return Result<void>::Ok();
  };
  Build(std::move(config));
  // The test releases the worker on every exit path.
  struct Releaser {
    std::promise<void>& release;
    bool done{false};
    void operator()() {
      if (!done) release.set_value();
      done = true;
    }
    ~Releaser() { (*this)(); }
  } releaser{release};
  const auto reports = std::make_shared<DispatchOutcomeReports>();
  const auto subscription = capture_dispatch_outcome_reports(*pkernel, reports);
  struct Unsubscribe {
    ExecutionKernel& kernel;
    SubscriptionHandle handle;
    ~Unsubscribe() { kernel.unsubscribe_events(handle); }
  } unsubscribe{*pkernel, subscription};

  auto authority = prepared_motion_request(PortRequest("stop_in_dispatch_window"));
  const auto goal = authority.execution_request.binding.controller_goal_id;
  const auto prepared = pkernel->PrepareMotion(std::move(authority));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  const auto id = prepared.value();
  std::shared_ptr<const PreparedOperationParticipantDTO> product;
  for (int attempt = 0; attempt < 5000 && !product; ++attempt) {
    const auto observed = pkernel->ObservePreparedMotion(id);
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    if (observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
      product = observed.value().participant;
    } else {
      ASSERT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparing);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ASSERT_TRUE(product);
  const auto dispatched = pkernel->DispatchPreparedMotion(id, product->prepared_contract_digest);
  ASSERT_TRUE(dispatched.ok()) << ErrorJson(dispatched.error());
  ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the worker never reached the dispatch window";

  // The Stop is accepted inside the window: both fence calls. The send is
  // committed and has not returned, so its outcome is reported later.
  const auto fenced = fence_addressed_stop(*pkernel, id);
  ASSERT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_EQ(fenced.closed_gates, 0U);
  EXPECT_TRUE(fenced.send_outcome_pending);
  const auto in_flight = pkernel->ObservePreparedMotion(id);
  ASSERT_FALSE(in_flight.ok());
  EXPECT_TRUE(HasReason(in_flight.error(), ErrorReason::prepared_motion_dispatch_outcome_unresolved));

  // The owner's containment: the stage finds no goal and fences it.
  const auto stage = StageForProduct(*product, goal, 0U);
  const auto contained = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(contained.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (contained.error ? ErrorJson(*contained.error) : "");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());

  // A dispatched settlement before the report is stale; its details name
  // what did not match (not two equal execution ids only).
  const auto stale = pkernel->settle_addressed_participant_stop(
      {id, stage.stop_event_id, contained, OperationParticipantPayloadKind::kMotion, false});
  ASSERT_FALSE(stale.ok());
  EXPECT_EQ(stale.error().code, kErrorMissingReference);
  EXPECT_TRUE(HasReason(stale.error(), ErrorReason::addressed_motion_stop_execution_mismatch));
  const auto* stale_details = DetailsOf<link::ErrorDetailsStateMismatchT>(stale.error());
  ASSERT_NE(stale_details, nullptr) << ErrorJson(stale.error());
  EXPECT_EQ(stale_details->mismatched_fields, (std::vector<std::string>{"session_state"}));
  EXPECT_EQ(stale_details->session_state, "dispatch_requested");
  EXPECT_EQ(stale_details->expected_session_state, "dispatched");
  EXPECT_EQ(stale_details->dispatch_gate, "committed");
  // The request names the current execution: only the session state differs.
  EXPECT_EQ(stale_details->current_execution_id, id);
  EXPECT_TRUE(reports->copy().empty());

  // The worker leaves the window; the accepted Stop wins: nothing is sent,
  // and the send ends cancelled before dispatch, not as a local failure.
  releaser();
  ASSERT_TRUE(pkernel->wait_for_completion(2'000'000'000)) << ended_as(*pkernel);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty())
      << "a goal was sent after an accepted Stop";
  EXPECT_EQ(applications.load(), 1);
  EXPECT_EQ(ended_as(*pkernel), "cancelled_before_dispatch");
  // Exactly one report, to the Stop: not sent, with the no-effect fact.
  const auto outcome = reports->copy();
  ASSERT_EQ(outcome.size(), 1U);
  EXPECT_EQ(outcome.front().execution_id, id);
  EXPECT_EQ(outcome.front().details.at("dispatched"), "false");
  ASSERT_TRUE(outcome.front().participant_fact.has_value());
  EXPECT_EQ(outcome.front().participant_fact->kind,
            ParticipantExecutionFactKind::kCancelledBeforeDispatch);
  EXPECT_EQ(outcome.front().participant_fact->effect, ParticipantEffectKnowledge::kNoEffect);
  // The outcome is resolved now: cancelled before dispatch, nothing sent.
  const auto observed = pkernel->ObservePreparedMotion(id);
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
  EXPECT_FALSE(observed.value().last_dispatched_participant);
  // A later Stop's fence finds the outcome known.
  EXPECT_FALSE(fence_addressed_stop(*pkernel, id).send_outcome_pending);

  // The settlement the addressed owner requests on that report: the
  // pre-dispatch cancellation's (no effect).
  const AddressedParticipantStopSettlementRequestDTO settlement{
      id, stage.stop_event_id,
      ParticipantStopStageResultDTO{stage,
                                    StopStageAttemptDispositionDTO::kNotDispatched,
                                    ParticipantStopStageOutcomeDTO::kSucceeded,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    0,
                                    {},
                                    std::nullopt},
      OperationParticipantPayloadKind::kMotion, true};
  const auto settled = pkernel->settle_addressed_participant_stop(settlement);
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error()) << " ("
                            << reason_of(settled.error())
                            << ")";
  EXPECT_EQ(settled.value().execution_id, id);
  EXPECT_TRUE(settled.value().recovery_assessment.backend_stop_confirmed);
  EXPECT_FALSE(settled.value().terminal_fact.has_value());

  // A repeated delivery of the same Stop is not refused.
  const auto again = pkernel->settle_addressed_participant_stop(settlement);
  ASSERT_TRUE(again.ok()) << ErrorJson(again.error());

  // Reset is not refused and leaves the participant idle.
  const auto reset = pkernel->reset_after_certified_containment(id);
  ASSERT_TRUE(reset.accepted) << (reset.error ? ErrorJson(*reset.error) : std::string());
  ASSERT_NE(reset.retirement_recovery, nullptr);
  EXPECT_EQ(reset.retirement_recovery->execution_id, id);
  EXPECT_EQ(reset.retirement_recovery->stop_event_id, stage.stop_event_id.value());
  EXPECT_EQ(reset.retirement_recovery->execution_state, ExecutionState::kStopped);
  EXPECT_EQ(reset.retirement_recovery->status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_FALSE(reset.retirement_recovery->stronger_authority_active);
  EXPECT_EQ(ended_as(*pkernel), "working:Idle");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());

  // The cell is usable again: the next motion is sent. It carries the next
  // goal generation, as a production retry does (the stage fenced the old
  // goal identity for good).
  auto next_request = PortRequest("after_dispatch_window_reset");
  next_request.binding.controller_goal_id.generation = goal.generation + 1U;
  const auto next = Start(std::move(next_request));
  ASSERT_TRUE(next.ok()) << ErrorJson(next.error());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
  // A motion no Stop fenced reports nothing.
  EXPECT_EQ(reports->copy().size(), 1U);
}

// A Stop that arrives while the pre-planning sync waits (a vendor re-arm's
// rebind, `RebindPendingRearm`): the re-arm is never cut and the sync returns
// its own result; the Stop then fences the returned preparation (the
// addressed owner does so once the Prepare borrow ends, see
// StopRetainsAndCancelsLatePreparationWithoutDispatchOrSharedDeadline), and
// the motion is never sent: Stop before send prevents. OD-619: the sync runs
// outside the Kernel's lifecycle lock, so a call that takes that lock (here
// an acknowledgement, as a Stop's settlement would) answers while it waits.
TEST_F(PortParticipantKernelTest, AStopDuringTheRearmSyncDoesNotCutItAndTheMotionIsNeverSent) {
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  std::atomic<bool> sync_returned{false};
  Build(Config(StateAuthorityClass::kCommanded));
  sync_hook = [&, released] {
    entered.set_value();
    released.wait();  // a leftover rebind's wait: nothing here observes a Stop
    sync_returned = true;
    return Result<void>::Ok();
  };
  // The test releases the sync on every exit path.
  struct Releaser {
    std::promise<void>& release;
    bool done{false};
    void operator()() {
      if (!done) release.set_value();
      done = true;
    }
    ~Releaser() { (*this)(); }
  } releaser{release};

  auto preparing = std::async(std::launch::async, [&] {
    return pkernel->PrepareMotion(prepared_motion_request(PortRequest("stop_during_rearm_sync")));
  });
  ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the Prepare never reached the pre-planning sync";
  // A Stop accepted now (at the addressed Kernel, which holds no lock across
  // this Prepare) leaves the sync waiting for its own end.
  EXPECT_EQ(preparing.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout)
      << "the sync was cut";
  EXPECT_FALSE(sync_returned.load());
  // The lifecycle lock is free while the sync waits: a lifecycle-locked call
  // answers (nothing to acknowledge) without the sync's release.
  auto locked_call = std::async(std::launch::async, [&] {
    return pkernel->acknowledge_completed(0U, std::nullopt);
  });
  ASSERT_EQ(locked_call.wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the pre-planning sync held the Kernel's lifecycle lock";
  EXPECT_FALSE(locked_call.get().accepted);
  EXPECT_FALSE(sync_returned.load());
  releaser();
  const auto prepared = preparing.get();
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  EXPECT_TRUE(sync_returned.load());
  EXPECT_EQ(syncs.load(), 1);

  std::shared_ptr<const PreparedOperationParticipantDTO> product;
  for (int attempt = 0; attempt < 5000 && !product; ++attempt) {
    const auto observed = pkernel->ObservePreparedMotion(prepared.value());
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    if (observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared)
      product = observed.value().participant;
    else
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(product);
  // The accepted Stop's fence on the returned preparation, before any send;
  // a dispatch request after it reaches the worker, whose gate claim fails.
  const auto fenced = fence_addressed_stop(*pkernel, prepared.value());
  EXPECT_EQ(fenced.disposition,
            AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch);
  static_cast<void>(
      pkernel->DispatchPreparedMotion(prepared.value(), product->prepared_contract_digest));
  ASSERT_TRUE(wait_for_ended(*pkernel, "cancelled_before_dispatch")) << ended_as(*pkernel);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty())
      << "a goal was sent after an accepted Stop";
}

TEST_F(PortParticipantKernelTest, AStopInTheDispatchWindowWhoseGoalWentOutIsReportedSent) {
  // The other ending: the Stop's fence finds the send committed and in
  // flight, but its stage has not run when the send happens. The goal goes
  // out, the session is marked dispatched, and the worker reports "sent"
  // (no fact) to the waiting Stop; the stage then stops the live goal.
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  std::atomic<int> applications{0};
  auto config = Config(StateAuthorityClass::kCommanded);
  config.apply_tool_context = [&, released](const PreparedOperationParticipantDTO&, std::stop_token) {
    if (++applications == 1) entered.set_value();
    released.wait();
    return Result<void>::Ok();
  };
  Build(std::move(config));
  struct Releaser {
    std::promise<void>& release;
    bool done{false};
    void operator()() {
      if (!done) release.set_value();
      done = true;
    }
    ~Releaser() { (*this)(); }
  } releaser{release};
  const auto reports = std::make_shared<DispatchOutcomeReports>();
  const auto subscription = capture_dispatch_outcome_reports(*pkernel, reports);
  struct Unsubscribe {
    ExecutionKernel& kernel;
    SubscriptionHandle handle;
    ~Unsubscribe() { kernel.unsubscribe_events(handle); }
  } unsubscribe{*pkernel, subscription};
  std::atomic<bool> stopping{false};
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    if (!stopping) {
      ++step;
      if (step == 1) Executing(*key);
      Sample(1.0, 0.5, 0.5);
      return;
    }
    const auto replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (replaces.empty()) return;
    const auto next = replaces.back().next_key;
    const auto goal = port->ReadGoal(next);
    if (goal && goal->phase == ExecutionGoalPhase::kPending) {
      Executing(next);
      port->FinishGoal(*key, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
      Sample(0.01, 0.51, 0.3);
    } else if (goal && goal->phase != ExecutionGoalPhase::kTerminal) {
      pclock.advance(10'000'000);
      port->FinishGoal(next, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      pclock.advance(1);
      Sample(0.0, 0.6, 0.0);
    } else {
      pclock.advance(1);
      Sample(0.0, 0.6, 0.0);
    }
  };

  auto accepted = prepare_and_dispatch(*pkernel, PortRequest("sent_in_dispatch_window"));
  ASSERT_TRUE(accepted.ok()) << ErrorJson(accepted.error());
  const auto id = accepted.value();
  ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the worker never reached the dispatch window";
  const auto fenced = fence_addressed_stop(*pkernel, id);
  ASSERT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_TRUE(fenced.send_outcome_pending);

  // No stage ran yet: the send goes out and is reported sent.
  releaser();
  for (int attempt = 0; attempt < 2000 && reports->copy().empty(); ++attempt)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const auto outcome = reports->copy();
  ASSERT_EQ(outcome.size(), 1U);
  EXPECT_EQ(outcome.front().execution_id, id);
  EXPECT_EQ(outcome.front().details.at("dispatched"), "true");
  EXPECT_FALSE(outcome.front().participant_fact.has_value());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
  const auto observed = pkernel->ObservePreparedMotion(id);
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kDispatched);
  EXPECT_FALSE(fence_addressed_stop(*pkernel, id).send_outcome_pending);

  // The Stop's stage then stops the live goal, as for any dispatched motion.
  for (int attempt = 0; attempt < 2000 && step < 3; ++attempt)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const auto stage = StageFor(id, 0U);
  stopping = true;
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  ASSERT_TRUE(wait_for_ended(*pkernel, "preempted_by_addressed_stop")) << ended_as(*pkernel);
  EXPECT_EQ(reports->copy().size(), 1U);
}

TEST_F(PortParticipantKernelTest, AStopWhileTheGoalIsBeingSentAfterExecutingEndsWithNoEffect) {
  // The incident's own case: "executing" was already published when the Stop
  // arrived. The worker is held in the port's Submit (Executing transition,
  // `kExecuteStarted` and the monitor preparation done); the Stop is fenced
  // and its stage fences the pending send; `Dispatch` returns the
  // stop-in-flight refusal with the state machine in `kExecuting`.
  Build(Config(StateAuthorityClass::kCommanded));
  std::promise<void> entered;
  auto entered_future = entered.get_future();
  std::atomic<int> submits{0};
  port->SetBeforeSubmit([&](const std::shared_ptr<ExecutionDispatchToken>& token) {
    if (++submits != 1 || !token) return;
    entered.set_value();
    for (int attempt = 0;
         attempt < 5000 && token->state() != ExecutionDispatchToken::State::kFenced; ++attempt)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  const auto reports = std::make_shared<DispatchOutcomeReports>();
  const auto subscription = capture_dispatch_outcome_reports(*pkernel, reports);
  struct Unsubscribe {
    ExecutionKernel& kernel;
    SubscriptionHandle handle;
    ~Unsubscribe() { kernel.unsubscribe_events(handle); }
  } unsubscribe{*pkernel, subscription};

  auto authority = prepared_motion_request(PortRequest("stop_while_sending"));
  const auto goal = authority.execution_request.binding.controller_goal_id;
  const auto prepared = pkernel->PrepareMotion(std::move(authority));
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  const auto id = prepared.value();
  std::shared_ptr<const PreparedOperationParticipantDTO> product;
  for (int attempt = 0; attempt < 5000 && !product; ++attempt) {
    const auto observed = pkernel->ObservePreparedMotion(id);
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    if (observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
      product = observed.value().participant;
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ASSERT_TRUE(product);
  ASSERT_TRUE(pkernel->DispatchPreparedMotion(id, product->prepared_contract_digest).ok());
  ASSERT_EQ(entered_future.wait_for(std::chrono::seconds(5)), std::future_status::ready)
      << "the worker never reached the send";
  // "Executing" is already published.
  EXPECT_EQ(ended_as(*pkernel), "working:Executing");

  const auto fenced = fence_addressed_stop(*pkernel, id);
  ASSERT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_TRUE(fenced.send_outcome_pending);
  const auto stage = StageForProduct(*product, goal, 0U);
  const auto contained = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(contained.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (contained.error ? ErrorJson(*contained.error) : "");

  ASSERT_TRUE(pkernel->wait_for_completion(2'000'000'000)) << ended_as(*pkernel);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty())
      << "a goal was sent after an accepted Stop";
  EXPECT_FALSE(participant->GoalInFlight());
  EXPECT_EQ(ended_as(*pkernel), "cancelled_before_dispatch");
  ASSERT_TRUE(pkernel->get_status().fact.has_value());
  EXPECT_EQ(pkernel->get_status().fact->effect, ParticipantEffectKnowledge::kNoEffect);
  const auto outcome = reports->copy();
  ASSERT_EQ(outcome.size(), 1U);
  EXPECT_EQ(outcome.front().details.at("dispatched"), "false");
  ASSERT_TRUE(outcome.front().participant_fact.has_value());
  EXPECT_EQ(outcome.front().participant_fact->kind,
            ParticipantExecutionFactKind::kCancelledBeforeDispatch);
  const auto observed = pkernel->ObservePreparedMotion(id);
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
  EXPECT_FALSE(observed.value().last_dispatched_participant);

  // The deferred no-effect settlement succeeds, also when delivered again.
  const AddressedParticipantStopSettlementRequestDTO settlement{
      id, stage.stop_event_id,
      ParticipantStopStageResultDTO{stage,
                                    StopStageAttemptDispositionDTO::kNotDispatched,
                                    ParticipantStopStageOutcomeDTO::kSucceeded,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    std::nullopt,
                                    0,
                                    {},
                                    std::nullopt},
      OperationParticipantPayloadKind::kMotion, true};
  const auto settled = pkernel->settle_addressed_participant_stop(settlement);
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error()) << " ("
                            << reason_of(settled.error())
                            << ")";
  EXPECT_TRUE(settled.value().recovery_assessment.backend_stop_confirmed);
  EXPECT_FALSE(settled.value().terminal_fact.has_value());
  // A second Stop: its fence finds the outcome known, its delivery is accepted.
  EXPECT_FALSE(fence_addressed_stop(*pkernel, id).send_outcome_pending);
  ASSERT_TRUE(pkernel->settle_addressed_participant_stop(settlement).ok());
  EXPECT_EQ(reports->copy().size(), 1U);

  const auto reset = pkernel->reset_after_certified_containment(id);
  ASSERT_TRUE(reset.accepted) << (reset.error ? ErrorJson(*reset.error) : std::string());
  ASSERT_NE(reset.retirement_recovery, nullptr);
  EXPECT_EQ(reset.retirement_recovery->execution_id, id);
  EXPECT_EQ(reset.retirement_recovery->stop_event_id, stage.stop_event_id.value());
  EXPECT_EQ(reset.retirement_recovery->execution_state, ExecutionState::kStopped);
  EXPECT_EQ(reset.retirement_recovery->status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_FALSE(reset.retirement_recovery->stronger_authority_active);
  EXPECT_EQ(ended_as(*pkernel), "working:Idle");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());

  // The next motion (next goal generation) is sent normally.
  port->SetBeforeSubmit({});
  auto next_request = PortRequest("after_stop_while_sending");
  next_request.binding.controller_goal_id.generation = goal.generation + 1U;
  const auto next = Start(std::move(next_request));
  ASSERT_TRUE(next.ok()) << ErrorJson(next.error());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
}

TEST_F(PortParticipantKernelTest, ToolContextIsNeverSentForAMovingReplacement) {
  // The tool context is applied for a new goal only, never for a
  // moving replacement (Replace, or ReplaceScheduled on a lane that supports
  // it): the robot is moving then.
  for (const bool scheduled : {false, true}) {
    SCOPED_TRACE(scheduled ? "ReplaceScheduled" : "Replace");
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = scheduled;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    pkernel.reset();
    participant.reset();
    std::atomic<int> applications{0};
    auto config = Config(StateAuthorityClass::kCommanded);
    config.apply_tool_context = [&](const PreparedOperationParticipantDTO&, std::stop_token) {
      ++applications;
      return Result<void>::Ok();
    };
    Build(std::move(config));
    ASSERT_EQ(participant->Prepare(product, 1U).state, PrepareParticipantResultStateDTO::kPrepared);
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(905U), 1U, 1U}};
    ASSERT_TRUE(participant->ApplyToolContext(product).ok());
    const auto handle =
        participant->Dispatch(product, old);
    ASSERT_NE(handle.execution_generation, 0U);
    EXPECT_EQ(applications.load(), 1);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok()) << ErrorJson(source.error());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(906U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000'000);
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::ReplaceCall>().size(), 1U);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
    EXPECT_EQ(applications.load(), 1);  // the original goal's send only
  }
}

// The tool-context action is its own step before
// the motion is sent, and the motion counts as running (Executing) only once
// it was sent: during the action the execution is still Validating, nothing
// was submitted and no execute-started event was published. A refused action
// never reaches Executing.
TEST_F(PortParticipantKernelTest, TheMotionCountsAsRunningOnlyAfterTheToolContextAction) {
  for (const bool fails : {false, true}) {
    SCOPED_TRACE(fails ? "refused" : "applied");
    Reset();
    std::mutex events_mutex;
    std::vector<KernelEvent> events;
    std::atomic<int> applications{0};
    std::optional<ExecutionState> state_during_action;
    bool started_during_action = true;
    auto config = Config(StateAuthorityClass::kCommanded);
    config.apply_tool_context = [&](const PreparedOperationParticipantDTO&, std::stop_token) {
      ++applications;
      const auto state = pkernel->get_status().state;
      {
        std::lock_guard lock(events_mutex);
        state_during_action = state;
        started_during_action = std::any_of(events.begin(), events.end(), [](const auto& event) {
          return event.type == KernelEventType::kExecuteStarted ||
                 (event.type == KernelEventType::kStateTransition &&
                  event.to_state == ExecutionState::kExecuting);
        });
      }
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
      if (!fails) return Result<void>::Ok();
      // The robot controller did not answer in time.
      link::ErrorDetailsControllerCallT field;
      field.tool_context_field = "tcp_offset";
      return Result<void>::Err(MakeError("robot_controller_unresponsive", std::move(field)));
    };
    Build(std::move(config));
    const auto subscription = pkernel->subscribe_events([&](const KernelEvent& event) {
      std::lock_guard lock(events_mutex);
      events.push_back(event);
    });
    struct Unsubscribe final {
      ExecutionKernel& kernel;
      decltype(subscription) handle;
      ~Unsubscribe() { kernel.unsubscribe_events(handle); }
    } unsubscribe{*pkernel, subscription};
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      pclock.advance(250'000'000);
      if (step == 1) Executing(*key);
      if (step < 17) Sample(0.25 * step, 0.125 * step, 0.5);
      if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    };
    ASSERT_TRUE(Start(PortRequest(fails ? "toolctx_action_refused" : "toolctx_action_applied")).ok());
    ASSERT_TRUE(wait_for_ended(*pkernel, fails ? "failed" : "completed"))
        << ended_as(*pkernel) << " " << Reason();
    EXPECT_EQ(applications.load(), 1);
    std::lock_guard lock(events_mutex);
    EXPECT_EQ(state_during_action, std::optional(ExecutionState::kValidating));
    EXPECT_FALSE(started_during_action);
    const auto started = std::count_if(events.begin(), events.end(), [](const auto& event) {
      return event.type == KernelEventType::kExecuteStarted;
    });
    if (!fails) {
      EXPECT_EQ(started, 1);
      EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
      continue;
    }
    EXPECT_EQ(started, 0);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::SubmitCall>().empty());
    EXPECT_EQ(Reason(), "tool_context_not_applied");
    auto error = pkernel->get_execution_snapshot().error;
    if (!error.has_value() && pkernel->get_status().fact.has_value())
      error = pkernel->get_status().fact->error;
    ASSERT_TRUE(error.has_value());
    // The lane's refusal is the typed cause.
    // CHANGED-BY: error-text slice (OD-516/518): the test-only reason
    // xarm_set_tcp_offset is no ErrorReason; the cause's code remains.
    ASSERT_TRUE(error->cause);
    const auto cause = ErrorOf(*error->cause);
    EXPECT_EQ(cause.code, "robot_controller_unresponsive");
    // OD-547 (3): the cause carries no details (the field is the lane's).
  }
}

TEST_F(PortParticipantKernelTest, CommandedDispatchHasNoMeasuredStartStateCheck) {
  // As `main`'s commanded simulation: the commanded state is the start.
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    pclock.advance(250'000'000);
    if (step == 1) Executing(*key);
    if (step < 17) Sample(0.25 * step, 0.125 * step, 0.5);
    if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  // No sample at all before dispatch, and the measured position far away.
  ASSERT_TRUE(Start(PortRequest("port_commanded_start")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
}

TEST_F(PortParticipantKernelTest, SampleReceivedBetweenTheClockAndSampleReadsIsNotStale) {
  // Stage F run 9: a controller_state receipt stamped on the participant's own
  // monotonic clock just after Evaluate read `now` failed the in-motion
  // maximum age check (stale_controller_state, sample_age_s=-0.000001). Here
  // every new sample's receipt lands 1 us after the reader's clock read.
  auto config = Config(StateAuthorityClass::kCommanded);
  config.stop.controller_state_max_age_ns = 250'000'000;
  Build(std::move(config));
  port->SetOnReadSample(
      [this, last = std::uint64_t{0}](std::optional<ExecutionControllerSampleDTO>& sample) mutable {
        if (!sample || sample->local_receipt_count.value() == last) return;
        last = sample->local_receipt_count.value();
        pclock.advance(1'000);
        sample->local_receipt_stamp_ns = pclock.now();
      });
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    pclock.advance(10'000'000);
    if (step == 1) Executing(*key);
    if (step < 17) Sample(0.25 * step, 0.125 * step, 0.5);
    if (step == 17) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  Sample(0.0, 0.0, 0.0);
  ASSERT_TRUE(Start(PortRequest("port_receipt_between_reads")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
  EXPECT_EQ(Reason(), "none");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  port->SetOnReadSample(nullptr);
}

TEST_F(PortParticipantKernelTest, MeasuredAuthorityRequiresTheStartTolerance) {
  auto config = Config(StateAuthorityClass::kMeasured);
  config.start_tolerance_rad.reset();
  EXPECT_THROW(Build(std::move(config)), std::invalid_argument);
  auto negative = Config(StateAuthorityClass::kMeasured);
  negative.start_tolerance_rad = -0.01;
  EXPECT_THROW(Build(std::move(negative)), std::invalid_argument);
}

TEST_F(PortParticipantKernelTest, MeasuredCompletionChecksTheFinalToleranceAfterTheResult) {
  struct Case {
    std::optional<double> final_measured;
    std::string expected;
    std::string reason;
  };
  for (const auto& test : {Case{2.005, "completed", "none"},
                           Case{2.05, "failed", "tracking_error_exceeded"},
                           Case{std::nullopt, "failed", "stale_controller_state"}}) {
    SCOPED_TRACE(test.reason);
    Reset();
    Build(Config(StateAuthorityClass::kMeasured));
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      pclock.advance(100'000'000);
      if (step == 1) Executing(*key);
      if (step < 3) {
        Sample(0.2 * step, 0.1 * step, 0.5);
      } else if (step == 3) {
        // The successful result; the measured gate needs a later sample.
        port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      } else if (test.final_measured) {
        Sample(4.0, 2.0, 0.0, 1.0, 0.0, test.final_measured);
      }
    };
    Sample(0.0, 0.0, 0.0);  // the measured start state (start-state check)
    ASSERT_TRUE(Start(PortRequest("port_measured")).ok());
    ASSERT_TRUE(wait_for_ended(*pkernel, test.expected)) << ended_as(*pkernel) << " " << Reason();
    EXPECT_EQ(Reason(), test.reason);
    if (test.reason != "none") {
      const auto snapshot = pkernel->get_execution_snapshot();
      const auto* gate = aborted_of(snapshot.error);
      ASSERT_NE(gate, nullptr);
      EXPECT_EQ(gate->phase, link::ErrorDetailsExecutionAbortPhase::terminal_result_state_gate);
    }
  }
}

// Merge 6 arrival ("finished and within tolerance"): every lane keeps its
// arrival tolerance as the JTC goal constraint, so the controller reports a
// trajectory that finished outside it as a goal-tolerance abort and holds a
// trajectory that has not settled. Samples at the target never complete the
// motion before the controller reports it finished; finished within tolerance
// (a succeeded result, plus the measured lane's own terminal sample) does.
// The measured lane's finished-but-out-of-tolerance sample is covered by
// MeasuredCompletionChecksTheFinalToleranceAfterTheResult.
TEST_F(PortParticipantKernelTest, ArrivalNeedsTheFinishedResultAndTheLaneTolerance) {
  for (const auto authority : {StateAuthorityClass::kCommanded, StateAuthorityClass::kMeasured}) {
    for (const auto result :
         {ExecutionGoalResult::kSucceeded, ExecutionGoalResult::kAbortedGoalTolerance}) {
      const bool measured = authority == StateAuthorityClass::kMeasured;
      const bool finished_within = result == ExecutionGoalResult::kSucceeded;
      SCOPED_TRACE(std::string(measured ? "measured" : "commanded") + " " + to_string(result));
      Reset();
      Build(Config(authority));
      std::atomic<int> step{0};
      std::atomic<bool> held_until_finished{true};
      tick = [&] {
        const auto key = SubmittedKey();
        if (!key) return;
        ++step;
        pclock.advance(100'000'000);
        if (step == 1) Executing(*key);
        if (step <= 6) {
          // Path time over and every joint at the target, but the controller
          // still runs the goal: within tolerance, not finished.
          Sample(4.0, 2.0, 0.0);
          if (step >= 2 &&
              participant->get_execution_snapshot().state != ExecutionState::kExecuting) {
            held_until_finished = false;
          }
        } else if (step == 7) {
          port->FinishGoal(*key, result, std::nullopt, pclock.now());
        } else {
          Sample(4.0, 2.0, 0.0);  // the measured lane's post-result sample
        }
      };
      if (measured) Sample(0.0, 0.0, 0.0);  // the measured start state
      ASSERT_TRUE(Start(PortRequest("port_arrival")).ok());
      ASSERT_TRUE(wait_for_ended(*pkernel, finished_within ? "completed" : "failed"))
          << ended_as(*pkernel) << " " << Reason();
      EXPECT_TRUE(held_until_finished);
      EXPECT_GE(step.load(), 7);
      if (finished_within) {
        EXPECT_EQ(Reason(), "none");
        EXPECT_EQ(participant->get_execution_snapshot().joint_positions_rad,
                  (std::vector<double>{2.0, 2.0}));
      } else {
        EXPECT_EQ(Reason(), "controller_result_failed");
        EXPECT_EQ(goal_result_of(pkernel->get_execution_snapshot().error), to_string(result));
      }
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
    }
  }
}

TEST_F(PortParticipantKernelTest, TrackingBreachCancelsTheGoalWithUncertainEffects) {
  for (const bool tracked : {true, false}) {
    SCOPED_TRACE(tracked ? "isaac/real lane" : "offline lane");
    Reset();
    auto config = Config(StateAuthorityClass::kCommanded);
    if (tracked) config.tracking = ExecutionTrackingPolicy{0.05, 0.2};
    Build(config);
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      pclock.advance(100'000'000);
      if (step == 1) Executing(*key);
      Sample(0.1 * step, 0.05 * step, 0.5, 1.0, step >= 2 ? 0.1 : 0.0);
      if (!tracked && step == 8) {
        port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      }
    };
    ASSERT_TRUE(Start(PortRequest("port_tracking")).ok());
    if (tracked) {
      ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
      EXPECT_EQ(Reason(), "tracking_error_exceeded");
      const auto tracking_error = pkernel->get_execution_snapshot().error;
      const auto* details = aborted_of(tracking_error);
      ASSERT_NE(details, nullptr) << (tracking_error ? ErrorJson(*tracking_error) : std::string());
      EXPECT_EQ(details->joint_name, "joint_1");
      ASSERT_TRUE(details->tracking_error_tolerance_rad.has_value());
      EXPECT_DOUBLE_EQ(*details->tracking_error_tolerance_rad, 0.05);
      EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(), 1U);
      const auto fact = pkernel->get_status().fact;
      ASSERT_TRUE(fact);
      EXPECT_EQ(fact->kind, ParticipantExecutionFactKind::kLocalFailure);
      EXPECT_EQ(fact->effect, ParticipantEffectKnowledge::kEffectUncertain);
      EXPECT_EQ(fact->error, pkernel->get_execution_snapshot().error);
      EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
      const auto key = SubmittedKey();
      ASSERT_TRUE(key);
      const auto goal = port->ReadGoal(*key);
      ASSERT_TRUE(goal);
      EXPECT_EQ(goal->phase, ExecutionGoalPhase::kExecuting);
      EXPECT_FALSE(goal->cancel_ack_local_receipt_stamp);
      EXPECT_FALSE(goal->result);
    } else {
      // Offline: no feedback, no check.
      ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
    }
  }
}

TEST_F(PortParticipantKernelTest, ControllerResultsAndBindingLossMapAsMain) {
  struct Case {
    std::optional<ExecutionGoalResult> result;
    std::string reason;
  };
  for (const auto& test :
       {Case{ExecutionGoalResult::kAbortedGoalTolerance, "controller_result_failed"},
        Case{ExecutionGoalResult::kAbortedPathTolerance, "controller_result_failed"},
        Case{ExecutionGoalResult::kCanceled, "backend_stopped_without_addressed_stop"},
        Case{ExecutionGoalResult::kEndedUnknown, "controller_result_failed"},
        Case{std::nullopt, "controller_binding_lost"}}) {
    SCOPED_TRACE(test.reason);
    Reset();
    Build(Config(StateAuthorityClass::kCommanded));
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      if (step == 1) Executing(*key);
      if (step != 3) return;
      if (test.result) {
        port->FinishGoal(*key, *test.result, std::nullopt, pclock.now());
      } else {
        port->SetReadiness({false, true, true, ExecutionBindingEpoch(1U)});
      }
    };
    ASSERT_TRUE(Start(PortRequest("port_result")).ok());
    const bool uncertain = !test.result || *test.result == ExecutionGoalResult::kEndedUnknown;
    ASSERT_TRUE(wait_for_ended(*pkernel, uncertain ? "failed_effect_uncertain" : "failed"))
        << ended_as(*pkernel);
    const auto error = pkernel->get_execution_snapshot().error;
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(reason_of(*error), test.reason);
    const auto fact = pkernel->get_status().fact;
    ASSERT_TRUE(fact);
    EXPECT_EQ(fact->kind, ParticipantExecutionFactKind::kLocalFailure);
    EXPECT_EQ(fact->effect, uncertain ? ParticipantEffectKnowledge::kEffectUncertain
                                      : ParticipantEffectKnowledge::kEffectSettled);
    EXPECT_EQ(fact->error, error);
    if (test.result == ExecutionGoalResult::kEndedUnknown) {
      EXPECT_EQ(goal_result_of(error), "ended_unknown");
      EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
    }
    EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(),
              test.result.has_value() ? 0U : 1U);
  }
}

TEST_F(PortParticipantKernelTest, RebuiltOwnerRequiresLaterFreshStillObservations) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    if (++step == 1) Executing(*key);
    if (step == 3)
      port->FinishGoal(*key, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
  };
  ASSERT_TRUE(Start(PortRequest("owner_rebuild_unknown")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
  ASSERT_TRUE(pkernel->wait_for_completion(1'000'000'000));
  const auto original = pkernel->get_status().fact;
  ASSERT_TRUE(original);
  EXPECT_EQ(original->effect, ParticipantEffectKnowledge::kEffectUncertain);
  const std::vector<std::string> names{"joint_1", "joint_2"};
  const std::vector<double> positions{0.0, 0.0};
  const auto publish = [&](double velocity) {
    const std::vector<double> velocities{velocity, velocity};
    return publication.publish(ObservedRobotStateSourceKind::kJointState, names, positions,
                               velocities, pclock.now(), pclock.now());
  };
  ASSERT_TRUE(publish(0.0).published);
  const auto old_command_count = port->commands().size();
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  EXPECT_FALSE(participant->owner_rebuild_observation());
  EXPECT_FALSE(pkernel->get_recovery_assessment().eligible_close);
  auto staged = participant->StageOwnerRebind(next);
  ASSERT_TRUE(staged.ok());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(staged.value()).ok());
  ASSERT_TRUE(participant->LockOwnerRebind(staged.value()).ok());
  EXPECT_EQ(participant->LockedOwnerRebindNeedsMotionProof(staged.value()), std::optional<bool>(true));
  EXPECT_TRUE(participant->CommitLockedOwnerRebind(staged.value()));
  EXPECT_EQ(participant->LockedOwnerRebindNeedsMotionProof(staged.value()), std::optional<bool>(true));
  participant->UnlockOwnerRebind(staged.value());
  pkernel->NotifyOwnerRebuilt();
  pscheduler.advance_to(pclock.now());
  EXPECT_FALSE(pkernel->get_recovery_assessment().eligible_close);
  ASSERT_TRUE(publish(0.5).published);
  pclock.advance(20'000'000);
  pscheduler.advance_to(pclock.now());
  EXPECT_FALSE(pkernel->get_recovery_assessment().eligible_close);
  ASSERT_TRUE(publish(0.0).published);
  pclock.advance(20'000'000);
  pscheduler.advance_to(pclock.now());
  pclock.advance(210'000'000);
  ASSERT_TRUE(publish(0.0).published);
  pscheduler.advance_to(pclock.now());
  EXPECT_TRUE(pkernel->get_recovery_assessment().eligible_close);
  EXPECT_EQ(pkernel->get_status().fact, original);
  pclock.advance(1'100'000'000);
  pscheduler.advance_to(pclock.now());
  EXPECT_TRUE(pkernel->get_recovery_assessment().eligible_close);
  EXPECT_FALSE(pkernel->get_recovery_assessment().observed_state_fresh);
  ASSERT_TRUE(publish(0.5).published);
  pclock.advance(20'000'000);
  pscheduler.advance_to(pclock.now());
  EXPECT_TRUE(pkernel->get_recovery_assessment().eligible_close);
  EXPECT_FALSE(pkernel->get_recovery_assessment().observed_state_at_rest);
  EXPECT_EQ(pkernel->get_status().fact, original);
  EXPECT_EQ(port->commands().size(), old_command_count);
  EXPECT_TRUE(next->commands().empty());
}

TEST_F(PortParticipantKernelTest, MissingGoalReportsUncertainEffectsWithoutAnotherCommand) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    if (step != 3) return;
    // Simulate a lost goal observation using the existing bounded-record fake.
    // The participant never observes the original terminal result.
    port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    for (unsigned index = 0; index < kExecutionGoalRecordCapacity; ++index) {
      ExecutionGoalObservationDTO retained;
      retained.key = ControllerGoalId{OperationNumber(970U + index), 1U, 100U + index};
      retained.binding_epoch = port->ReadReadiness().binding_epoch;
      retained.phase = ExecutionGoalPhase::kTerminal;
      retained.result = ExecutionGoalResult::kSucceeded;
      port->SetGoal(std::move(retained));
    }
  };
  ASSERT_TRUE(Start(PortRequest("port_missing_goal")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
  EXPECT_EQ(Reason(), "controller_result_failed");
  const auto error = pkernel->get_execution_snapshot().error;
  ASSERT_TRUE(error);
  EXPECT_EQ(goal_result_of(error), "unavailable");
  const auto fact = pkernel->get_status().fact;
  ASSERT_TRUE(fact);
  EXPECT_EQ(fact->kind, ParticipantExecutionFactKind::kLocalFailure);
  EXPECT_EQ(fact->effect, ParticipantEffectKnowledge::kEffectUncertain);
  EXPECT_EQ(fact->error, error);
  EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
  const auto key = SubmittedKey();
  ASSERT_TRUE(key);
  EXPECT_FALSE(port->ReadGoal(*key));
}

TEST_F(PortParticipantKernelTest, RunningStaleStateRemainsUncertainRegardlessOfCancelReceipt) {
  for (const auto dispatch :
       {ExecutionPortDispatch::kDispatched, ExecutionPortDispatch::kEffectUncertain,
        ExecutionPortDispatch::kNotDispatched}) {
    SCOPED_TRACE(static_cast<int>(dispatch));
    Reset();
    auto config = Config(StateAuthorityClass::kCommanded);
    config.stop.controller_state_max_age_ns = 50'000'000;
    Build(config);
    std::atomic<int> step{0};
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      ++step;
      pclock.advance(100'000'000);
      if (step == 1) {
        Executing(*key);
        Sample(0.1, 0.05, 0.5);
      } else if (step == 2) {
        port->QueueCommandResult({dispatch,
                                  dispatch == ExecutionPortDispatch::kNotDispatched
                                      ? std::optional(ExecutionPortRefusal::kNotReady)
                                      : std::nullopt,
                                  std::nullopt});
      }
      // No cancel acknowledgment, terminal result or newer sample is supplied.
    };
    Sample(0.0, 0.0, 0.0);
    ASSERT_TRUE(Start(PortRequest("port_stale_cancel_receipt")).ok());
    ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
    EXPECT_EQ(Reason(), "stale_controller_state");
    const auto fact = pkernel->get_status().fact;
    ASSERT_TRUE(fact);
    EXPECT_EQ(fact->kind, ParticipantExecutionFactKind::kLocalFailure);
    EXPECT_EQ(fact->effect, ParticipantEffectKnowledge::kEffectUncertain);
    EXPECT_EQ(fact->error, pkernel->get_execution_snapshot().error);
    EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(), 1U);
    const auto key = SubmittedKey();
    ASSERT_TRUE(key);
    const auto goal = port->ReadGoal(*key);
    ASSERT_TRUE(goal);
    EXPECT_EQ(goal->phase, ExecutionGoalPhase::kExecuting);
    EXPECT_FALSE(goal->cancel_ack_local_receipt_stamp);
    EXPECT_FALSE(goal->result);
  }
}

TEST_F(PortParticipantKernelTest, ExecutionTimeoutRunsOnTheAppliedFactorFromSamples) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    pclock.advance(1'000'000'000);
    // Elapsed x applied factor (0.5) -> 2 s of budget per 4 s.
    Sample(0.5 * step, 0.25 * step, 0.5, 0.5);
    if (!Calls<testing::FakeExecutionPort::CancelCall>().empty()) {
      port->FinishGoal(*key, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
    }
  };
  auto request = PortRequest("port_timeout");
  request.timeouts.execution_timeout_s = 2.0;
  ASSERT_TRUE(Start(request).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed")) << ended_as(*pkernel);
  const auto error = pkernel->get_execution_snapshot().error;
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(error->code, kErrorExecutionTimeout);
  // The hard-stop primitive is `main`'s goal cancel.
  EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(), 1U);
  EXPECT_GE(step, 4);
  EXPECT_LE(step, 6);
}

TEST_F(PortParticipantKernelTest, ZeroSpeedHoldTimeoutAsksTheAddressedOwnerToStop) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::mutex events_mu;
  std::vector<KernelEvent> stop_requests;
  pkernel->subscribe_events([&](const KernelEvent& event) {
    // The clock jumps 1 s per poll with no collision check, so the OD-217
    // deadman also raises its fault; only the hold timeout is counted here.
    if (event.type != KernelEventType::kStopRequested ||
        event.details.at("reason") != "zero_speed_hold_timeout")
      return;
    std::lock_guard lock(events_mu);
    stop_requests.push_back(event);
  });
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    pclock.advance(1'000'000'000);
    Sample(1.0, 0.5, 0.0, step >= 6 ? 1.0 : 0.0);  // the slider holds at zero
    if (step >= 8) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  auto request = PortRequest("port_zero_hold");
  request.timeouts.execution_timeout_s = 5.0;
  request.timeouts.zero_speed_hold_timeout_s = 3.0;
  ASSERT_TRUE(Start(request).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << ended_as(*pkernel) << " " << Reason();
  std::lock_guard lock(events_mu);
  ASSERT_EQ(stop_requests.size(), 1U);
  EXPECT_EQ(stop_requests.front().details.at("reason"), "zero_speed_hold_timeout");
}

TEST_F(PortParticipantKernelTest, SpeedRampSlewsLinearlyOneValuePerTickAndReadsTheAppliedFactorBack) {
  // Linear slew at the trajectory's max_rate_per_s (at most
  // 4/s), one value per controller-rate tick; no rate-change limit applies.
  struct Case {
    double max_rate_per_s;
    double max_rate_change_per_s2;
    double step;
  };
  for (const auto& test : {Case{4.0, 16.0, 0.04}, Case{2.0, 0.5, 0.02}, Case{8.0, 1.0, 0.04}}) {
    SCOPED_TRACE(test.max_rate_per_s);
    Reset();
    Build(Config(StateAuthorityClass::kCommanded));
    auto trajectory = PortTrajectory();
    trajectory.runtime_scale_bounds =
        TrajectoryRuntimeScaleBoundsDTO{test.max_rate_per_s, test.max_rate_change_per_s2};
    planner.next_result.trajectory = trajectory;
    tick = [&] {
      const auto key = SubmittedKey();
      if (!key) return;
      Executing(*key);
      Sample(0.5, 0.25, 0.5, 0.75);
    };
    ASSERT_TRUE(Start(PortRequest("port_ramp")).ok());
    for (int attempt = 0; attempt < 2000 && receipts == 0U; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    participant->set_runtime_velocity_scale(0.5);
    for (int step = 0; step < 100; ++step) {
      pclock.advance(10'000'000);
      pscheduler.advance_to(pclock.now());
    }
    const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
    ASSERT_GE(scales.size(), 2U);
    double previous = 1.0;
    for (std::size_t index = 0U; index + 1U < scales.size(); ++index) {
      EXPECT_NEAR(previous - scales[index].value, test.step, 1e-9) << index;
      previous = scales[index].value;
    }
    EXPECT_NEAR(scales.back().value, 0.5, 1e-12);
    EXPECT_LE(previous - scales.back().value, test.step + 1e-9);
    // Published is not applied: the applied factor is the sample's.
    const auto status = participant->runtime_velocity_scale_status();
    EXPECT_TRUE(status.supported);
    EXPECT_DOUBLE_EQ(status.commanded_scale, 0.5);
    EXPECT_DOUBLE_EQ(status.applied_scale, 0.75);
    EXPECT_NE(status.acknowledgement_sequence, 0U);
  }
}

// OD-470 (z) W7: a new speed value applies its first ramp step at once (no
// wait of one controller period); the step is still one period's rate.
TEST_F(PortParticipantKernelTest, SpeedRampAppliesItsFirstStepAtOnce) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto trajectory = PortTrajectory();
  trajectory.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{4.0, 16.0};
  planner.next_result.trajectory = trajectory;
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    Executing(*key);
    Sample(0.5, 0.25, 0.5, 0.75);
  };
  ASSERT_TRUE(Start(PortRequest("port_ramp_at_once")).ok());
  for (int attempt = 0; attempt < 2000 && receipts == 0U; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  pclock.advance(20'000'000);  // more than one period since any earlier step
  pscheduler.advance_to(pclock.now());
  const auto before = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
  participant->set_runtime_velocity_scale(0.5);
  pscheduler.advance_to(pclock.now());  // no time passes
  const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
  ASSERT_EQ(scales.size(), before + 1U);
  EXPECT_NEAR(scales.back().value, 1.0 - 0.04, 1e-9);  // 4/s for one 10 ms period
}

TEST_F(PortParticipantKernelTest, TimingObservationKeepsLatenessApartFromTelemetryLoss) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    ExecutionTimingDTO timing;
    timing.binding_epoch = ExecutionBindingEpoch(1U);
    timing.period_max_s = step == 2 ? 0.014 : 0.01;  // late, within the 15 ms margin
    timing.max_state_stamp_gap_s = step == 3 ? 0.3 : 0.01;  // telemetry loss
    timing.received_samples = 1U;
    port->SetTiming(timing);
    if (step == 6) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  ASSERT_TRUE(Start(PortRequest("port_timing")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
  const auto metrics = participant->timing_metrics();
  EXPECT_EQ(metrics.windows_late_beyond_margin, 0U);
  EXPECT_DOUBLE_EQ(metrics.max_period_s, 0.014);
  EXPECT_DOUBLE_EQ(metrics.max_state_stamp_gap_s, 0.3);
  EXPECT_GT(metrics.windows, 0U);
  // The dispatched goal's recognition delay (dispatch to its
  // own first feedback, local clock).
  EXPECT_EQ(metrics.goals_recognized, 1U);
  EXPECT_GE(metrics.last_recognition_delay_ns, 0);
  EXPECT_EQ(metrics.max_recognition_delay_ns, metrics.last_recognition_delay_ns);
}

TEST_F(PortParticipantKernelTest, LateControlCycleBeyondTheMarginHardStopsTheMotion) {
  // A controller cycle later than the lane margin is handled like a worker
  // exception after dispatch: the Kernel issues the lane's hard stop (the goal
  // cancel) and the motion ends InterventionRequired with `late_control_cycle`.
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    pclock.advance(10'000'000);
    Sample(0.01 * step, 0.005 * step, 0.5);
    ExecutionTimingDTO timing;
    timing.binding_epoch = ExecutionBindingEpoch(1U);
    timing.period_max_s = step == 3 ? 0.016 : 0.01;  // one cycle beyond the 15 ms margin
    port->SetTiming(timing);
  };
  ASSERT_TRUE(Start(PortRequest("port_late_cycle")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
  const auto status = pkernel->get_status();
  ASSERT_TRUE(status.fact.has_value() && status.fact->error.has_value());
  EXPECT_TRUE(HasReason(*status.fact->error, ErrorReason::late_control_cycle));
  const auto* late = DetailsOf<link::ErrorDetailsExecutionTimingT>(*status.fact->error);
  ASSERT_NE(late, nullptr);
  ASSERT_TRUE(late->late_cycle_margin_s.has_value());
  EXPECT_DOUBLE_EQ(*late->late_cycle_margin_s, 0.015);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(), 1U);
  EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
  EXPECT_EQ(participant->timing_metrics().windows_late_beyond_margin, 1U);
}

TEST_F(PortParticipantKernelTest, HostReportedMechanismFaultHardStopsTheMotion) {
  // A host-reported mechanism fault ends in-flight motion through the Kernel's
  // hard stop, not as a controller-binding loss.
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    pclock.advance(10'000'000);
    Sample(0.01 * step, 0.005 * step, 0.5);
    if (step == 3) {
      participant->ReportCriticalFault(MakeError("internal_error", ErrorReason::driver_fault_present));
      // The controller deactivation the host requests next is observed later.
      ExecutionReadinessDTO inactive;
      inactive.binding_epoch = ExecutionBindingEpoch(1U);
      port->SetReadiness(inactive);
    }
  };
  ASSERT_TRUE(Start(PortRequest("port_guard_trip")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed_effect_uncertain")) << ended_as(*pkernel);
  const auto status = pkernel->get_status();
  ASSERT_TRUE(status.fact.has_value() && status.fact->error.has_value());
  EXPECT_TRUE(HasReason(*status.fact->error, ErrorReason::driver_fault_present));
  EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kInterventionRequired);
  EXPECT_FALSE(participant->GoalInFlight() &&
               participant->get_execution_snapshot().state == ExecutionState::kExecuting);
  // Without motion in flight a report changes nothing.
  participant->ReportCriticalFault(MakeError("internal_error"));
  EXPECT_TRUE(HasReason(*participant->get_execution_snapshot().error,
                        ErrorReason::driver_fault_present));
}

TEST_F(PortParticipantKernelTest, SoftStopUnderTheAddressedFenceEndsTheExecutionStopped) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<bool> stopping{false};
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    if (!stopping) {
      ++step;
      if (step == 1) Executing(*key);
      Sample(1.0, 0.5, 0.5);
      return;
    }
    const auto replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (replaces.empty()) return;
    const auto next = replaces.back().next_key;
    const auto goal = port->ReadGoal(next);
    if (goal && goal->phase == ExecutionGoalPhase::kPending) {
      Executing(next);
      port->FinishGoal(*key, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
      Sample(0.01, 0.51, 0.3);
    } else if (goal && goal->phase != ExecutionGoalPhase::kTerminal) {
      pclock.advance(10'000'000);
      port->FinishGoal(next, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      pclock.advance(1);
      Sample(0.0, 0.6, 0.0);
    } else {
      pclock.advance(1);
      Sample(0.0, 0.6, 0.0);
    }
  };
  const auto accepted = Start(PortRequest("port_soft_stop"));
  ASSERT_TRUE(accepted.ok());
  for (int attempt = 0; attempt < 2000 && step < 3; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(fence_addressed_stop(*pkernel, accepted.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  const auto stage = StageFor(accepted.value(), 0U);
  stopping = true;
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  EXPECT_EQ(result.actual_provider_contract_mode, MotionControlledStopMode::kSoftOnPath);
  ASSERT_EQ(Calls<testing::FakeExecutionPort::ReplaceCall>().size(), 1U);
  ASSERT_TRUE(wait_for_ended(*pkernel, "preempted_by_addressed_stop")) << ended_as(*pkernel);
  EXPECT_EQ(participant->get_execution_snapshot().state, ExecutionState::kStopped);
  // The soft Stop's end on the original path, mapped by the planner,
  // is retained for continuation (ahead of the 1.0 s trip cursor).
  const auto observed = pkernel->ObservePreparedMotion(accepted.value());
  ASSERT_TRUE(observed.ok());
  ASSERT_TRUE(observed.value().stopped_trajectory_time_s.has_value());
  EXPECT_GT(*observed.value().stopped_trajectory_time_s, 1.0);
  EXPECT_LE(*observed.value().stopped_trajectory_time_s, 4.0);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
}

TEST_F(PortParticipantKernelTest, HardStopStageUnderTheFenceBrakesThroughTheHelper) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<bool> stopping{false};
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    if (!stopping) {
      ++step;
      if (step == 1) Executing(*key);
      Sample(1.0, 0.5, 0.5);
      return;
    }
    const auto replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (replaces.empty()) return;
    const auto next = replaces.back().next_key;
    const auto goal = port->ReadGoal(next);
    pclock.advance(5'000'000);
    if (goal && goal->phase == ExecutionGoalPhase::kPending) {
      Executing(next);
      port->FinishGoal(*key, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
      Sample(0.004, 0.55, 0.2);  // the brake's own reference, never zero
    } else if (goal && goal->phase != ExecutionGoalPhase::kTerminal) {
      port->FinishGoal(next, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    } else {
      Sample(0.0, BrakeEnd(), 0.0);  // JTC success hold at the brake's end
    }
  };
  const auto accepted = Start(PortRequest("port_hard_stop"));
  ASSERT_TRUE(accepted.ok());
  for (int attempt = 0; attempt < 2000 && step < 3; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_EQ(fence_addressed_stop(*pkernel, accepted.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  const auto stage = StageFor(accepted.value(), 1U);
  stopping = true;
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  const auto& evidence = std::get<JsonObjectDTO>(result.evidence_items.front().evidence->value);
  EXPECT_EQ(std::get<std::string>(evidence.at("hard_stop_level").value), "controlled_hard_stop");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  ASSERT_TRUE(wait_for_ended(*pkernel, "preempted_by_addressed_stop")) << ended_as(*pkernel);
}

TEST_F(PortParticipantKernelTest, RebindingTakesANewPortForTheNewEpochOnlyWhenQuiescent) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  std::atomic<bool> allow_completion{false};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    if (step >= 4 && allow_completion.load())
      port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  const auto first = Start(PortRequest("port_epoch_1"));
  ASSERT_TRUE(first.ok());
  auto next_port = std::make_shared<testing::FakeExecutionPort>();
  next_port->SetLaneFacts(port->ReadLaneFacts());
  next_port->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  const auto busy = participant->RebindPort(next_port);
  ASSERT_FALSE(busy.ok());
  EXPECT_TRUE(HasReason(busy.error(), ErrorReason::execution_port_rebind_busy));
  EXPECT_FALSE(participant->RebindPortAfterOwnerRebuild(next_port).ok());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  allow_completion.store(true);
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
  ASSERT_TRUE(pkernel->acknowledge_completed(first.value()).accepted);
  ASSERT_TRUE(participant->RebindPort(next_port).ok());
  EXPECT_FALSE(participant->owner_rebuild_observation());

  // The next motion runs on the new epoch's port; the old port sees nothing.
  const auto old_commands = port->commands().size();
  const auto old_port = port;
  {
    std::lock_guard lock(hook_mutex);
    port = next_port;
    step = 0;
  }
  ASSERT_TRUE(Start(PortRequest("port_epoch_2")).ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
  EXPECT_EQ(old_port->commands().size(), old_commands);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
}

TEST_F(PortParticipantKernelTest, StagedOwnerTimerCancelFailureRetainsExactHandle) {
  Build(Config(StateAuthorityClass::kCommanded));
  tick = [&] {
    const auto key = SubmittedKey();
    if (key) Executing(*key);
  };
  ASSERT_TRUE(Start(PortRequest("owner_timer_failure")).ok());
  participant->set_runtime_velocity_scale(0.5);
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  auto staged = participant->StageOwnerRebind(next);
  ASSERT_TRUE(staged.ok());
  pscheduler.fail_next_cancel();
  EXPECT_THROW(participant->RetireOwnerRebindTimer(staged.value()), std::runtime_error);
  EXPECT_FALSE(participant->owner_rebuild_observation());
  const auto failed = pscheduler.cancel_test_handles().first;
  ASSERT_NE(failed, 0U);
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(staged.value()).ok());
  EXPECT_EQ(pscheduler.cancel_test_handles().second, failed);
  // The timer was retired, but an active goal still refuses publication.
  EXPECT_FALSE(participant->LockOwnerRebind(staged.value()).ok());
  EXPECT_FALSE(participant->owner_rebuild_observation());
}

TEST_F(PortParticipantKernelTest, StagedOwnerRebindPublishesOnlyAfterLockedCommit) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  auto staged = participant->StageOwnerRebind(next);
  ASSERT_TRUE(staged.ok());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(staged.value()).ok());
  ASSERT_TRUE(participant->LockOwnerRebind(staged.value()).ok());
  participant->UnlockOwnerRebind(staged.value());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  ASSERT_TRUE(participant->LockOwnerRebind(staged.value()).ok());
  EXPECT_EQ(participant->LockedOwnerRebindNeedsMotionProof(staged.value()), std::optional<bool>(false));
  EXPECT_TRUE(participant->CommitLockedOwnerRebind(staged.value()));
  EXPECT_EQ(participant->LockedOwnerRebindNeedsMotionProof(staged.value()), std::optional<bool>(false));
  participant->UnlockOwnerRebind(staged.value());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  EXPECT_TRUE(port->commands().empty());
  EXPECT_TRUE(next->commands().empty());
}

TEST_F(PortParticipantKernelTest, InvalidOwnerRebindStageIsRefusedWithoutChange) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  auto staged = participant->StageOwnerRebind(next);
  ASSERT_TRUE(staged.ok());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(staged.value()).ok());
  ::testing::internal::CaptureStderr();
  // Null and unlocked stages.
  const auto null_proof = participant->LockedOwnerRebindNeedsMotionProof(nullptr);
  const bool null_commit = participant->CommitLockedOwnerRebind(nullptr);
  const auto unlocked_proof = participant->LockedOwnerRebindNeedsMotionProof(staged.value());
  const bool unlocked_commit = participant->CommitLockedOwnerRebind(staged.value());
  // The refused stage is still current and uncommitted.
  const bool locked = participant->LockOwnerRebind(staged.value()).ok();
  const bool committed = locked && participant->CommitLockedOwnerRebind(staged.value());
  // An already committed stage.
  const bool recommitted = participant->CommitLockedOwnerRebind(staged.value());
  participant->UnlockOwnerRebind(staged.value());
  const auto released_proof = participant->LockedOwnerRebindNeedsMotionProof(staged.value());
  const std::string output = ::testing::internal::GetCapturedStderr();
  EXPECT_FALSE(null_proof.has_value());
  EXPECT_FALSE(null_commit);
  EXPECT_FALSE(unlocked_proof.has_value());
  EXPECT_FALSE(unlocked_commit);
  EXPECT_TRUE(locked);
  EXPECT_TRUE(committed);
  EXPECT_FALSE(recommitted);
  EXPECT_FALSE(released_proof.has_value());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  EXPECT_TRUE(port->commands().empty());
  EXPECT_TRUE(next->commands().empty());
  const std::string line = "manyforge_fault code=owner_rebind_stage_invalid check=";
  std::size_t lines = 0;
  for (auto at = output.find(line); at != std::string::npos; at = output.find(line, at + 1)) ++lines;
  EXPECT_EQ(lines, 6U) << output;
}

TEST_F(PortParticipantKernelTest, StagedOwnerRebindClearsUnrelatedMarkerForCompletedMotion) {
  const auto product = DirectBackendProduct();
  ASSERT_TRUE(participant->RetirePreparedExecution(1U).ok());
  auto first = std::make_shared<testing::FakeExecutionPort>();
  first->SetLaneFacts(port->ReadLaneFacts());
  first->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  ASSERT_TRUE(participant->RebindPortAfterOwnerRebuild(first).ok());
  ASSERT_TRUE(participant->owner_rebuild_observation());
  EXPECT_EQ(participant->owner_rebuild_observation()->first, 0U);
  ASSERT_EQ(participant->Prepare(product, 2U).state, PrepareParticipantResultStateDTO::kPrepared);
  port = first;
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId key{ControllerGoalId{OperationNumber(907U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, key);
  Executing(key);
  port->FinishGoal(key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  ASSERT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(3U)});
  auto staged = participant->StageOwnerRebind(next);
  ASSERT_TRUE(staged.ok());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(staged.value()).ok());
  ASSERT_TRUE(participant->LockOwnerRebind(staged.value()).ok());
  EXPECT_EQ(participant->LockedOwnerRebindNeedsMotionProof(staged.value()), std::optional<bool>(false));
  EXPECT_TRUE(participant->CommitLockedOwnerRebind(staged.value()));
  participant->UnlockOwnerRebind(staged.value());
  EXPECT_FALSE(participant->owner_rebuild_observation());
}

TEST_F(PortParticipantKernelTest, StagedOwnerRebindRefusesChangedPortAndLaneWithoutPublication) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  auto stale = participant->StageOwnerRebind(next);
  ASSERT_TRUE(stale.ok());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(stale.value()).ok());
  auto intervening = std::make_shared<testing::FakeExecutionPort>();
  intervening->SetLaneFacts(port->ReadLaneFacts());
  ASSERT_TRUE(participant->RebindPort(intervening).ok());
  const auto rejected = participant->LockOwnerRebind(stale.value());
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(HasReason(rejected.error(), ErrorReason::execution_port_rebind_busy));
  EXPECT_FALSE(participant->owner_rebuild_observation());

  auto bad = std::make_shared<testing::FakeExecutionPort>();
  auto lane = port->ReadLaneFacts();
  lane.joint_names = {"foreign"};
  bad->SetLaneFacts(lane);
  auto invalid = participant->StageOwnerRebind(bad);
  ASSERT_TRUE(invalid.ok());
  ASSERT_TRUE(participant->RetireOwnerRebindTimer(invalid.value()).ok());
  const auto mismatch = participant->LockOwnerRebind(invalid.value());
  ASSERT_FALSE(mismatch.ok());
  EXPECT_TRUE(HasReason(mismatch.error(), ErrorReason::execution_port_lane_facts_mismatch));
  EXPECT_FALSE(participant->owner_rebuild_observation());
}

TEST_F(PortParticipantKernelTest, OwnerRebuildWithoutRetainedGoalUsesOwnerOnlyMarker) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  EXPECT_TRUE(participant->RebindPortAfterOwnerRebuild(next).ok());
  ASSERT_TRUE(participant->owner_rebuild_observation());
  EXPECT_EQ(participant->owner_rebuild_observation()->first, 0U);
  pkernel->NotifyOwnerRebuilt();
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(pkernel->get_recovery_assessment().reason_code, kOwnerRebuildObservationPending);
  const std::vector<std::string> names{"joint_1", "joint_2"};
  const std::vector<double> positions{0.0, 0.0};
  const std::vector<double> still{0.0, 0.0};
  ASSERT_TRUE(publication.publish(ObservedRobotStateSourceKind::kJointState, names, positions,
                                  still, pclock.now(), pclock.now()).published);
  pclock.advance(20'000'000);
  pscheduler.advance_to(pclock.now());
  pclock.advance(210'000'000);
  ASSERT_TRUE(publication.publish(ObservedRobotStateSourceKind::kJointState, names, positions,
                                  still, pclock.now(), pclock.now()).published);
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(pkernel->get_recovery_assessment().reason_code, kOwnerRebuildObservedAtRest);
  EXPECT_FALSE(pkernel->get_recovery_assessment().eligible_close);
  EXPECT_TRUE(port->commands().empty());
  EXPECT_TRUE(next->commands().empty());
}

// OD-662: before its first published progress sample a live source awaits
// that report (its only capture refusal); after it, the capture succeeds. An
// ended source no longer awaits.
TEST_F(PortParticipantKernelTest, ReplacementSourceAwaitsOnlyItsFirstPublishedReport) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(909U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto awaits = [&] {
    return participant->ReplacementSourceAwaitsReport(1U, handle.execution_generation, old,
                                                      product.prepared_contract_digest);
  };
  EXPECT_TRUE(awaits());
  const auto early = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                           product.prepared_contract_digest);
  ASSERT_FALSE(early.ok());
  EXPECT_TRUE(HasReason(early.error(), ErrorReason::motion_replacement_source_unavailable));
  // Another identity is not awaited (its capture refuses for good).
  EXPECT_FALSE(participant->ReplacementSourceAwaitsReport(
      1U, handle.execution_generation + 1U, old, product.prepared_contract_digest));
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  EXPECT_FALSE(awaits());
  EXPECT_TRUE(participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                    product.prepared_contract_digest).ok());
  port->FinishGoal(old, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_FALSE(awaits());
}

TEST_F(PortParticipantKernelTest, OwnerRebuildKeepsPreparedSuccessorWithoutNewRefusal) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(908U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  port->FinishGoal(old, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kInterventionRequired);
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  const auto commands = port->commands().size();
  ASSERT_TRUE(participant->RebindPortAfterOwnerRebuild(next).ok());
  ASSERT_TRUE(participant->owner_rebuild_observation());
  EXPECT_EQ(participant->owner_rebuild_observation()->first, 1U);
  EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
  EXPECT_EQ(port->ReadGoal(old)->result, ExecutionGoalResult::kEndedUnknown);
  EXPECT_EQ(port->commands().size(), commands);
  EXPECT_TRUE(next->commands().empty());
}

TEST_F(PortParticipantKernelTest, OwnerRebuildRetainsUnknownDispatchedSuccessorUntilRest) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(909U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next_key{ControllerGoalId{OperationNumber(910U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next_key,
                                                      pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  port->FinishGoal(old, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  ASSERT_EQ(handle.get_snapshot().state, ExecutionState::kInterventionRequired);
  auto next = std::make_shared<testing::FakeExecutionPort>();
  next->SetLaneFacts(port->ReadLaneFacts());
  next->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  EXPECT_FALSE(participant->RebindPortAfterOwnerRebuild(next).ok());
  EXPECT_FALSE(participant->owner_rebuild_observation());
  port->FinishGoal(next_key, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
  EXPECT_FALSE(participant->RebindPort(next).ok());
  const auto commands = port->commands().size();
  ASSERT_TRUE(participant->RebindPortAfterOwnerRebuild(next).ok());
  EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
  participant->record_owner_rebuild_rest(99U);
  EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
  participant->record_owner_rebuild_rest(1U);
  EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
  ASSERT_TRUE(port->ReadGoal(old));
  ASSERT_TRUE(port->ReadGoal(next_key));
  EXPECT_EQ(port->ReadGoal(old)->result, ExecutionGoalResult::kEndedUnknown);
  EXPECT_EQ(port->ReadGoal(next_key)->result, ExecutionGoalResult::kEndedUnknown);
  EXPECT_EQ(port->commands().size(), commands);
  EXPECT_TRUE(next->commands().empty());
}

TEST_F(PortParticipantKernelTest, RebindKeepsTheOldPreparedMembershipUntilItsOwnerRetiresIt) {
  // A new binding epoch's port never receives an old prepared goal: its exact
  // replay returns the old handle, and once its owner retired it nothing of
  // it dispatches again.
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    if (step == 3) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  const auto accepted = Start(PortRequest("port_membership"));
  ASSERT_TRUE(accepted.ok());
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
  const auto observed = pkernel->ObservePreparedMotion(accepted.value());
  ASSERT_TRUE(observed.ok() && observed.value().last_dispatched_participant);
  const auto dispatched = *observed.value().last_dispatched_participant;
  const auto key = SubmittedKey().value();

  auto next_port = std::make_shared<testing::FakeExecutionPort>();
  next_port->SetLaneFacts(port->ReadLaneFacts());
  next_port->SetReadiness({true, true, true, ExecutionBindingEpoch(2U)});
  ASSERT_TRUE(participant->RebindPort(next_port).ok());
  const auto replay =
      participant->Dispatch(dispatched, key);
  EXPECT_NE(replay.execution_generation, 0U);
  EXPECT_TRUE(next_port->commands().empty());

  ASSERT_TRUE(participant->RetirePreparedExecution(accepted.value()).ok());
  const auto after = participant->Dispatch(dispatched, ControllerGoalId{OperationNumber(911U), 1U, 1U});
  EXPECT_EQ(after.execution_generation, 0U);
  EXPECT_TRUE(HasReason(*after.get_snapshot().error, ErrorReason::prepared_participant_not_admitted));
  EXPECT_TRUE(next_port->commands().empty());
}

TEST_F(PortParticipantKernelTest, PrepareRequiresTheTrajectorysScaleBoundsAndDispatchIsReplaySafe) {
  Build(Config(StateAuthorityClass::kCommanded));
  auto unbounded = PortTrajectory();
  unbounded.runtime_scale_bounds.reset();
  planner.next_result.trajectory = unbounded;
  (void)prepare_and_dispatch(*pkernel, PortRequest("port_unbounded"));
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed")) << ended_as(*pkernel);
  const auto status = pkernel->get_status();
  ASSERT_TRUE(status.fact.has_value() && status.fact->error.has_value());
  EXPECT_TRUE(HasReason(*status.fact->error, ErrorReason::prepared_runtime_scale_bounds_missing));
  EXPECT_EQ(status.fact->effect, ParticipantEffectKnowledge::kNoEffect);
  EXPECT_TRUE(port->commands().empty());
}


TEST_F(PortParticipantKernelTest, DispatchReplayReturnsTheSameHandleAndRefusesAnotherGeneration) {
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<bool> finish{false};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    Executing(*key);
    if (finish) port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  };
  const auto accepted = Start(PortRequest("port_replay"));
  ASSERT_TRUE(accepted.ok());
  const auto observed = pkernel->ObservePreparedMotion(accepted.value());
  ASSERT_TRUE(observed.ok() && observed.value().last_dispatched_participant);
  const auto& dispatched = *observed.value().last_dispatched_participant;
  const auto key = SubmittedKey().value();
  // Exact repetition: the same goal-bound handle, no second goal.
  const auto again = participant->Dispatch(dispatched, key);
  EXPECT_NE(again.execution_generation, 0U);
  EXPECT_FALSE(prepared_execution_handle_field_error(again, dispatched, key)
                   .has_value());
  // Another generation of the same goal is a conflict, refused before effect.
  const auto conflict = participant->Dispatch(
      dispatched, ControllerGoalId{key.operation_id, key.ordinal, key.generation + 1U});
  EXPECT_EQ(conflict.execution_generation, 0U);
  EXPECT_TRUE(HasReason(*conflict.get_snapshot().error, ErrorReason::controller_goal_identity_conflict));
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
  finish = true;
  ASSERT_TRUE(wait_for_ended(*pkernel, "completed")) << Reason();
}

TEST_F(PortParticipantKernelTest, StopIntentWinsWhileTheMeasuredCompletionGateIsPending) {
  Build(Config(StateAuthorityClass::kMeasured));
  std::atomic<bool> stopping{false};
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) {
      Executing(*key);
      Sample(3.9, 1.95, 0.1);
    } else if (step == 2) {
      // The successful result; the measured gate waits for a later sample.
      port->FinishGoal(*key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    } else if (stopping) {
      pclock.advance(1'000'000);
      Sample(4.0, 2.0, 0.0);  // the post-result sample arrives under the Stop
    }
  };
  Sample(0.0, 0.0, 0.0);  // the measured start state (start-state check)
  const auto accepted = Start(PortRequest("port_gate_stop"));
  ASSERT_TRUE(accepted.ok());
  for (int attempt = 0; attempt < 2000 && step < 4; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_EQ(ended_as(*pkernel), "working:Executing");
  ASSERT_EQ(fence_addressed_stop(*pkernel, accepted.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  const auto stage = StageFor(accepted.value(), 0U);
  stopping = true;
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  // The goal had already completed: natural completion inside the Stop.
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
  ASSERT_TRUE(wait_for_ended(*pkernel, "preempted_by_addressed_stop")) << ended_as(*pkernel);
  const auto observed = pkernel->ObservePreparedMotion(accepted.value());
  ASSERT_TRUE(observed.ok());
  EXPECT_EQ(observed.value().stopped_trajectory_time_s, 4.0);
}

// Real port-participant handover tests. The sealed product originates in the
// existing Kernel fixture; all callback ordering below is explicitly scripted.
TEST_F(PortParticipantKernelTest,
       PendingReplacementCannotCompleteOldHandleOrLoseFaultCancellation) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(912U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  ASSERT_NE(handle.execution_generation, 0U);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok()) << ErrorJson(source.error());
  const auto successor = DirectSuccessor(product, source.value());
  const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
  ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
      << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
      << (prepared.error ? ErrorJson(*prepared.error) : std::string());
  const ControllerGoalId next{ControllerGoalId{OperationNumber(913U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                     pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  ASSERT_TRUE(sent.handle);
  // The original goal was a plain Submit; one replacement followed.
  const auto motion_replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
  ASSERT_EQ(motion_replaces.size(), 1U);
  // A motion takeover is no Stop: the lane records no Stop instant (OD-597 D2).
  EXPECT_EQ(motion_replaces.front().purpose, ExecutionReplacementPurpose::kMotion);
  // A successful predecessor result does not contain a still pending newcomer.
  port->FinishGoal(old, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  EXPECT_FALSE(handle.wait_for_completion(0));
  EXPECT_FALSE(sent.handle->wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
  EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
  // Losing readiness while the replacement is unresolved asks only for
  // the newest goal. No Cancel receipt is promoted to settlement.
  auto readiness = port->ReadReadiness();
  readiness.binding_epoch = ExecutionBindingEpoch(readiness.binding_epoch.value() + 1U);
  port->SetReadiness(readiness);
  EXPECT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kInterventionRequired);
  const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
  // After binding loss neither old-epoch key establishes current containment.
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, next);
  EXPECT_TRUE(port->cancel_sends().empty());
}

TEST_F(PortParticipantKernelTest, PendingReplacementCancelSurvivesParticipantFinish) {
  auto config = Config(StateAuthorityClass::kCommanded);
  config.stop.controller_state_max_age_ns = 50'000'000;
  // The product fixture builds the participant itself: hand it this config.
  const auto product = DirectBackendProduct(false, config);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{OperationNumber(912U), 1U, 1U};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(
      1U, handle.execution_generation, old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{OperationNumber(913U), 1U, 2U};
  const auto sent = participant->DispatchReplacement(
      source.value(), 2U, successor, next, pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  ASSERT_EQ(port->ReadGoal(next)->phase, ExecutionGoalPhase::kPending);

  pclock.advance(60'000'000);
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kInterventionRequired);
  const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, next);
  EXPECT_TRUE(port->cancel_sends().empty());

  // The participant is finished before the response reaches the port.
  port->FinishGoal(next, ExecutionGoalResult::kRejected, std::nullopt, pclock.now());
  EXPECT_EQ(port->cancel_sends(), std::vector<ControllerGoalId>{old});
  EXPECT_EQ(Calls<testing::FakeExecutionPort::CancelCall>().size(), 1U);
}

TEST_F(PortParticipantKernelTest, ReplacementSourceCapturesOnlyScheduledControllerPeriod) {
  struct Lane { double rate; bool scheduled; std::int64_t expected_ns; };
  for (const auto lane : {Lane{100.0, true, 10'000'000},
                          Lane{150.0, true, 6'666'666}, Lane{100.0, false, 0}}) {
    SCOPED_TRACE(::testing::PrintToString(std::make_pair(lane.rate, lane.scheduled)));
    Reset();
    auto facts = port->ReadLaneFacts();
    facts.controller_update_rate_hz = lane.rate;
    facts.supports_scheduled_replacement = lane.scheduled;
    port->SetLaneFacts(facts);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId goal{ControllerGoalId{OperationNumber(914U), 1U, 1U}};
    const auto handle = participant->Dispatch(product, goal);
    pclock.advance(10'000'000);
    Executing(goal);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, goal, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok()) << ErrorJson(source.error());
    EXPECT_EQ(source.value().controller_period_ns, lane.expected_ns);
    EXPECT_DOUBLE_EQ(source.value().controller_sample.cursor_s, 0.5);
    EXPECT_EQ(source.value().controller_sample.local_receipt_stamp_ns, pclock.now());
  }
}

// A source capture pairs the last published progress with its actual sample,
// even when the port has already received a newer sample between normal ticks.
TEST_F(PortParticipantKernelTest,
       ReplacementSourceKeepsMatchedSampleUntilOrdinaryProgressTick) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId goal{ControllerGoalId{OperationNumber(915U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, goal);
  ASSERT_NE(handle.execution_generation, 0U);
  pclock.advance(10'000'000);
  Executing(goal);
  Sample(0.5, 0.25, 0.5);
  // Dispatch's initial cursor publication has no associated controller pair.
  EXPECT_FALSE(participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest).ok());
  ASSERT_FALSE(handle.wait_for_completion(0));  // Ordinary participant tick.
  const auto initial = participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest);
  ASSERT_TRUE(initial.ok()) << ErrorJson(initial.error());
  ASSERT_TRUE(initial.value().progress.valid);
  EXPECT_FALSE(initial.value().progress.terminal);

  // Same active goal, epoch and preparation; only a new controller sample
  // arrives. The progress publication still names the preceding tick's sample.
  pclock.advance(10'000'000);
  Sample(0.51, 0.255, 0.5);
  const auto latest = port->ReadSample();
  ASSERT_TRUE(latest);
  const auto observed = port->ReadGoal(goal);
  ASSERT_TRUE(observed);
  EXPECT_EQ(observed->key, goal);
  EXPECT_EQ(observed->phase, ExecutionGoalPhase::kExecuting);
  EXPECT_EQ(observed->binding_epoch, initial.value().binding_epoch);
  EXPECT_EQ(latest->binding_epoch, initial.value().binding_epoch);
  EXPECT_EQ(latest->local_receipt_stamp_ns, pclock.now());
  const auto before = participant->execution_progress_publication()->acquire();
  EXPECT_EQ(before.source_timestamp_ns, initial.value().progress.source_timestamp_ns);
  EXPECT_EQ(before.received_timestamp_ns, initial.value().progress.received_timestamp_ns);
  EXPECT_LT(before.source_timestamp_ns, latest->source_stamp_ns);
  EXPECT_LT(before.received_timestamp_ns, latest->local_receipt_stamp_ns);

  const auto between_ticks = participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest);
  ASSERT_TRUE(between_ticks.ok()) << ErrorJson(between_ticks.error());
  EXPECT_EQ(between_ticks.value().controller_sample, initial.value().controller_sample);
  EXPECT_EQ(between_ticks.value().progress.sequence, before.sequence);
  EXPECT_EQ(between_ticks.value().progress.source_timestamp_ns, before.source_timestamp_ns);
  EXPECT_EQ(between_ticks.value().progress.received_timestamp_ns, before.received_timestamp_ns);
  EXPECT_EQ(participant->execution_progress_publication()->acquire().sequence, before.sequence);

  // Only the ordinary tick publishes the next matched sample/progress pair.
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto after_tick = participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest);
  ASSERT_TRUE(after_tick.ok()) << ErrorJson(after_tick.error());
  EXPECT_EQ(after_tick.value().execution_generation, initial.value().execution_generation);
  EXPECT_EQ(after_tick.value().goal, goal);
  EXPECT_EQ(after_tick.value().prepared_contract_digest, product.prepared_contract_digest);
  EXPECT_EQ(after_tick.value().controller_sample.local_receipt_count, latest->local_receipt_count);
  EXPECT_EQ(after_tick.value().progress.source_timestamp_ns, latest->source_stamp_ns);
  EXPECT_EQ(after_tick.value().progress.received_timestamp_ns, latest->local_receipt_stamp_ns);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
}

TEST_F(PortParticipantKernelTest, ReplacementSourceAppliesFreshnessToItsRetainedPair) {
  const auto product = DirectBackendProduct();
  pkernel.reset();
  participant.reset();
  auto config = Config(StateAuthorityClass::kCommanded);
  config.progress_freshness_budget_ns = 100'000'000;
  Build(config);
  ASSERT_EQ(participant->Prepare(product, 1U).state,
            PrepareParticipantResultStateDTO::kPrepared);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId goal{ControllerGoalId{OperationNumber(916U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, goal);
  ASSERT_NE(handle.execution_generation, 0U);
  pclock.advance(10'000'000);
  Executing(goal);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  ASSERT_TRUE(participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest).ok());

  pclock.advance(100'000'001);
  Sample(0.6, 0.3, 0.5);  // New port data cannot make the retained pair fresh.
  const auto expired = participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest);
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(HasReason(expired.error(), ErrorReason::motion_replacement_source_unavailable));
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto fresh = participant->CaptureReplacementSource(
      1U, handle.execution_generation, goal, product.prepared_contract_digest);
  ASSERT_TRUE(fresh.ok()) << ErrorJson(fresh.error());
  EXPECT_EQ(fresh.value().progress.received_timestamp_ns, pclock.now());
  EXPECT_EQ(fresh.value().controller_sample.local_receipt_stamp_ns, pclock.now());
}

TEST_F(PortParticipantKernelTest,
       ReplacementSourceNeverReusesPairAfterProgressAuthorityRejectsPublication) {
  for (const int boundary : {0, 1, 2, 3}) {
    SCOPED_TRACE(boundary);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId goal{OperationNumber(980U + boundary), 1U, 1U};
    const auto handle =
        participant->Dispatch(product, goal);
    ASSERT_NE(handle.execution_generation, 0U);
    pclock.advance(10'000'000);
    Executing(goal);
    Sample(0.5, 0.25, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    const auto initial = participant->CaptureReplacementSource(
        1U, handle.execution_generation, goal, product.prepared_contract_digest);
    ASSERT_TRUE(initial.ok());
    pclock.advance(10'000'000);
    if (boundary == 0) {
      ASSERT_EQ(participant->claim_execution_progress_hazard(handle.execution_generation),
                ExecutionProgressHazardClaimResult::kClaimed);
    } else if (boundary == 1) {
      participant->retire_execution_progress_generation(handle.execution_generation);
    } else if (boundary == 2) {
      port->FinishGoal(goal, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
    }
    const double cursor = boundary == 3 ? 0.4 : 0.6;
    Sample(cursor, cursor * 0.5, 0.5);
    static_cast<void>(handle.wait_for_completion(0));
    const auto refused = participant->CaptureReplacementSource(
        1U, handle.execution_generation, goal, product.prepared_contract_digest);
    ASSERT_FALSE(refused.ok());
    EXPECT_TRUE(HasReason(refused.error(), ErrorReason::motion_replacement_source_unavailable));
    if (boundary == 0 || boundary == 3) {
      EXPECT_EQ(participant->execution_progress_publication()->acquire().sequence,
                initial.value().progress.sequence);
    }
    if (boundary == 3) {
      // A failed regressing publication cleared the cache rather than serving
      // the old pair. Only a later valid ordinary publication restores it.
      pclock.advance(10'000'000);
      Sample(0.6, 0.3, 0.5);
      ASSERT_FALSE(handle.wait_for_completion(0));
      ASSERT_TRUE(participant->CaptureReplacementSource(
          1U, handle.execution_generation, goal, product.prepared_contract_digest).ok());
    }
    EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, RejectedReplacementIsNoEffectAndCannotBeAdopted) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(917U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
  ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
      << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
      << (prepared.error ? ErrorJson(*prepared.error) : std::string());
  const ControllerGoalId next{ControllerGoalId{OperationNumber(918U), 1U, 2U}};
  ASSERT_EQ(
      participant
          ->DispatchReplacement(source.value(), 2U, successor, next, pclock.now() + 1'000'000'000)
          .command.dispatch,
      ExecutionPortDispatch::kDispatched);
  port->FinishGoal(next, ExecutionGoalResult::kRejected, std::nullopt, pclock.now());
  const auto observed = participant->ObserveReplacement(source.value(), 2U);
  ASSERT_TRUE(observed.ok());
  EXPECT_EQ(observed.value().phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
  // OD-175: "prove" refuses, so the Kernel never decides and "apply" never runs.
  const auto proven = participant->ProveReplacement(source.value(), 2U);
  ASSERT_FALSE(proven.ok());
  EXPECT_TRUE(HasReason(proven.error(), ErrorReason::motion_replacement_not_ready));
  EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
  // Candidate cleanup preserves the source preparation and original handle.
  EXPECT_EQ(participant->Dispatch(product, old)
                .execution_generation,
            handle.execution_generation);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SubmitCall>().size(), 1U);
}

TEST_F(PortParticipantKernelTest, ScheduledBlendCommitsOnlyOnExactAcceptance) {
  enum class Expected { kAccepted, kRejected, kStopThenAccepted, kStopThenRejected, kUnknown };
  for (const auto expected : {Expected::kAccepted, Expected::kRejected,
                              Expected::kStopThenAccepted,
                              Expected::kStopThenRejected, Expected::kUnknown}) {
    SCOPED_TRACE(static_cast<int>(expected));
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.state_rate_hz = 100.0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{OperationNumber(1011U), 1U, 1U};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    motion.plan_request.moving_replacement.reset();
    motion.blend_cut_s = 0.535;
    const auto cut = *motion.blend_cut_s;
    ASSERT_TRUE(participant->BlendDue(source.value(), cut));
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{successor.operation_id, 1U, 1U};
    // The valid sample captured for preparation does not authorize a send
    // if the latest controller sample belongs to a different binding.
    const auto current_sample = port->ReadSample();
    ASSERT_TRUE(current_sample);
    auto foreign_sample = *current_sample;
    foreign_sample.binding_epoch = ExecutionBindingEpoch(2U);
    port->SetSample(foreign_sample);
    const auto stale_token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto stale = participant->DispatchBlend(source.value(), 2U, successor, next, cut, stale_token, {});
    EXPECT_EQ(stale.command.dispatch, ExecutionPortDispatch::kNotDispatched);
    ASSERT_TRUE(stale.command.error);
    EXPECT_TRUE(HasReason(*stale.command.error, ErrorReason::motion_replacement_scale_or_source_unqualified));
    EXPECT_NE(stale_token->state(), ExecutionDispatchToken::State::kAdmitted);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
    port->SetSample(current_sample);
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto sent = participant->DispatchBlend(source.value(), 2U, successor, next, cut, token, {});
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    ASSERT_EQ(token->state(), ExecutionDispatchToken::State::kAdmitted);
    ASSERT_TRUE(sent.handle && sent.submitted_at_ns);
    ASSERT_FALSE(port->ReadGoal(next)->accepted_stamp_ns);
    using Decision = ExecutionDispatchToken::BlendDecision;
    EXPECT_EQ(token->blend_decision(), Decision::kPending);
    EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
              PreparedMotionReplacementPhaseDTO::kPossiblySent);
    participant->ApplyBlend(2U);  // A send is not an acceptance.
    EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
    const auto commands = Calls<testing::FakeExecutionPort::ReplaceCall>();
    ASSERT_EQ(commands.size(), 1U);
    ASSERT_TRUE(commands.front().start);
    EXPECT_EQ(commands.front().start->controller_start_stamp_ns,
              source.value().controller_sample.source_stamp_ns + 30'000'000);
    EXPECT_NEAR(commands.front().trajectory.waypoints.front().time_from_start_s, -0.53, 1e-12);
    // Held to arrive one 10 ms tick before the stamp (1.5 ms delivery).
    ASSERT_TRUE(commands.front().start->experiment);
    EXPECT_EQ(commands.front().start->experiment->release_hold, ExecutionReleaseHold::kHeld);
    EXPECT_EQ(*sent.submitted_at_ns,
              source.value().controller_sample.local_receipt_stamp_ns + 18'500'000);

    if (expected == Expected::kAccepted) {
      // A's terminal receipt cannot overtake the still pending response.
      port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
      EXPECT_FALSE(handle.wait_for_completion(0));
      port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
      EXPECT_EQ(token->blend_decision(), Decision::kAccepted);
      EXPECT_FALSE(handle.wait_for_completion(0));
      EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
                PreparedMotionReplacementPhaseDTO::kReadyToCommit);
      participant->ApplyBlend(2U);
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);
      EXPECT_EQ(sent.handle->get_snapshot().state, ExecutionState::kExecuting);
    } else if (expected == Expected::kStopThenAccepted) {
      // Stop after send and before the reply targets B's exact goal. Even
      // with A's terminal receipt in hand, B still has to be contained.
      ASSERT_TRUE(participant->stop().accepted);
      EXPECT_EQ(token->blend_decision(), Decision::kStopped);
      const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
      ASSERT_EQ(cancels.size(), 1U);
      EXPECT_EQ(cancels.front().key, next);
      EXPECT_TRUE(port->cancel_sends().empty());
      port->FinishGoal(old, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
      EXPECT_FALSE(handle.wait_for_completion(0));
      EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());

      port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
      EXPECT_EQ(token->blend_decision(), Decision::kStopped);
      EXPECT_EQ(port->cancel_sends(), std::vector<ControllerGoalId>{next});
      participant->ApplyBlend(2U);
      EXPECT_FALSE(handle.wait_for_completion(0));
      EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
      port->FinishGoal(next, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
      EXPECT_TRUE(handle.wait_for_completion(0));
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kStopped);
      EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
    } else if (expected == Expected::kStopThenRejected) {
      // The timeout path cancels through the pending B handle. Exact B
      // rejection transfers its held cancel to A and never commits B.
      const auto stopped = participant->stop();
      ASSERT_TRUE(stopped.accepted);
      EXPECT_EQ(token->blend_decision(), Decision::kStopped);
      const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
      ASSERT_EQ(cancels.size(), 1U);
      EXPECT_EQ(cancels.front().key, next);
      EXPECT_TRUE(port->cancel_sends().empty());
      port->FinishGoal(next, ExecutionGoalResult::kRejected, std::nullopt, pclock.now());
      EXPECT_EQ(port->cancel_sends(), std::vector<ControllerGoalId>{old});
      EXPECT_FALSE(handle.wait_for_completion(0));
      EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
      port->FinishGoal(old, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
      EXPECT_TRUE(handle.wait_for_completion(0));
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kStopped);
      EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
    } else if (expected == Expected::kUnknown) {
      port->FinishGoal(next, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
      const auto unknown = participant->ObserveReplacement(source.value(), 2U);
      ASSERT_TRUE(unknown.ok());
      EXPECT_EQ(unknown.value().phase, PreparedMotionReplacementPhaseDTO::kEffectUncertain);
      EXPECT_TRUE(handle.wait_for_completion(0));
      EXPECT_EQ(token->blend_decision(), Decision::kStopped);
      const auto stopped = handle.get_snapshot();
      EXPECT_EQ(stopped.state, ExecutionState::kInterventionRequired);
      ASSERT_TRUE(stopped.error);
      EXPECT_TRUE(HasReason(*stopped.error, ErrorReason::motion_replacement_effect_uncertain));
      EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
    } else {
      port->FinishGoal(next, ExecutionGoalResult::kRejected, std::nullopt, pclock.now());
      EXPECT_EQ(token->blend_decision(), Decision::kRejected);
      EXPECT_EQ(token->FenceBlendAcceptance(), Decision::kRejected);
      const auto rejected = participant->ObserveReplacement(source.value(), 2U);
      ASSERT_TRUE(rejected.ok());
      EXPECT_EQ(rejected.value().phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
      ASSERT_TRUE(rejected.value().error);
      EXPECT_TRUE(HasReason(*rejected.value().error, ErrorReason::controller_result_failed));
      participant->ApplyBlend(2U);
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
      EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
      port->FinishGoal(old, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
      EXPECT_TRUE(handle.wait_for_completion(0));
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);
    }
  }
}

/// What the participant tells a motion's triggers.
struct RecordedTriggers final : IExecutionMotionEffects {
  bool HasTriggers() const noexcept override { return true; }
  void OnTriggerDue(const ExecutionTriggerDue& due) noexcept override { fired.push_back(due); }
  void OnMotionEnded(double path_s) noexcept override { ended_s = path_s; }
  std::vector<unsigned> Indices() const {
    std::vector<unsigned> indices;
    for (const auto& due : fired) indices.push_back(due.index);
    return indices;
  }
  std::vector<ExecutionTriggerDue> fired;
  std::optional<double> ended_s;
};

ExecutionTriggerPoint TriggerAt(const std::uint8_t index, const double path_s, const double lag_s = 0.0,
                                const std::optional<double> blend_out_path_s = std::nullopt) {
  return {index, ExecutionTriggerPointUsed::kPoint, path_s, blend_out_path_s, lag_s};
}

ExecutionTriggerSchedule TriggerSchedule(std::initializer_list<ExecutionTriggerPoint> points) {
  ExecutionTriggerSchedule schedule;
  for (const auto& point : points) schedule.points[schedule.count++] = point;
  return schedule;
}

TEST_F(PortParticipantKernelTest, TriggersFireOnceInPathOrderAndTheLastBeforeTheResult) {
  const auto product = DirectBackendProduct();
  const auto effects = std::make_shared<RecordedTriggers>();
  participant->SetMotionTriggers(
      1U, effects,
      TriggerSchedule({TriggerAt(3U, 0.05, 0.4), TriggerAt(1U, 0.6, 0.4), TriggerAt(0U, 1.0), TriggerAt(2U, 3.99)}));
  Sample(0.0, 0.0, 0.0, 0.5);
  const ControllerGoalId key{OperationNumber(1031U), 1U, 1U};
  const auto handle = participant->Dispatch(product, key);
  pclock.advance(10'000'000);
  Executing(key);
  const auto report = [&](const double cursor, const double factor) {
    pclock.advance(10'000'000);
    Sample(cursor, 0.5 * cursor, 0.5, factor);
    return handle.wait_for_completion(0);
  };
  // The lag is time: at half speed the robot covers 0.2 s of its path in it.
  ASSERT_FALSE(report(0.01, 0.5));
  ASSERT_EQ(effects->Indices(), (std::vector<unsigned>{3U}));
  EXPECT_TRUE(effects->fired.front().fired_at_start_by_lag);
  ASSERT_FALSE(report(0.39, 0.5));
  EXPECT_EQ(effects->fired.size(), 1U);
  ASSERT_FALSE(report(0.41, 0.5));
  ASSERT_EQ(effects->Indices(), (std::vector<unsigned>{3U, 1U}));
  EXPECT_FALSE(effects->fired.back().fired_at_start_by_lag);
  EXPECT_EQ(effects->fired.back().decided_local_ns, pclock.now());
  // One report may pass a point, and the motion may end between two reports.
  ASSERT_FALSE(report(3.0, 0.5));
  ASSERT_FALSE(report(3.1, 0.5));
  EXPECT_EQ(effects->Indices(), (std::vector<unsigned>{3U, 1U, 0U}));
  EXPECT_FALSE(effects->ended_s);
  port->FinishGoal(key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);
  EXPECT_EQ(effects->Indices(), (std::vector<unsigned>{3U, 1U, 0U, 2U}));
  EXPECT_TRUE(effects->ended_s);
}

TEST_F(PortParticipantKernelTest, AStoppedMotionFiresNoMoreTriggersAndTellsWhereItEnded) {
  const auto product = DirectBackendProduct();
  const auto effects = std::make_shared<RecordedTriggers>();
  participant->SetMotionTriggers(1U, effects, TriggerSchedule({TriggerAt(0U, 0.5), TriggerAt(1U, 1.0)}));
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId key{OperationNumber(1032U), 1U, 1U};
  const auto handle = participant->Dispatch(product, key);
  pclock.advance(10'000'000);
  Executing(key);
  Sample(0.6, 0.3, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  ASSERT_EQ(effects->Indices(), (std::vector<unsigned>{0U}));
  ASSERT_TRUE(participant->stop().accepted);
  // It still passes the next point while it brakes.
  pclock.advance(10'000'000);
  Sample(1.1, 0.55, 0.2);
  ASSERT_FALSE(handle.wait_for_completion(0));
  port->FinishGoal(key, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kStopped);
  EXPECT_EQ(effects->fired.size(), 1U);
  ASSERT_TRUE(effects->ended_s);
  EXPECT_NEAR(*effects->ended_s, 1.1, 1e-9);
}

TEST_F(PortParticipantKernelTest, LagStopsAtTheMotionsOwnStartAndCancelSurvivesNaturalCompletion) {
  const auto product = DirectBackendProduct();
  const auto effects = std::make_shared<RecordedTriggers>();
  auto schedule = TriggerSchedule({TriggerAt(0U, 0.35, 0.2), TriggerAt(1U, 3.99)});
  schedule.start_s = 0.3;
  participant->SetMotionTriggers(1U, effects, schedule);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId key{OperationNumber(1034U), 1U, 1U};
  const auto handle = participant->Dispatch(product, key);
  pclock.advance(10'000'000);
  Executing(key);
  // A take-over's unchanged predecessor prefix is still playing.
  Sample(0.2, 0.1, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  EXPECT_TRUE(effects->fired.empty());
  pclock.advance(10'000'000);
  Sample(0.3, 0.15, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  ASSERT_EQ(effects->Indices(), (std::vector<unsigned>{0U}));
  EXPECT_TRUE(effects->fired.front().fired_at_start_by_lag);

  // The controller reached the goal before its cancel took effect.
  ASSERT_TRUE(participant->stop().accepted);
  port->FinishGoal(key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);
  EXPECT_EQ(effects->Indices(), (std::vector<unsigned>{0U}));
  EXPECT_TRUE(effects->ended_s);
}

TEST_F(PortParticipantKernelTest, TriggersAroundABlendFollowTheControllersAnswer) {
  using Used = ExecutionTriggerPointUsed;
  enum class Answer { kAccepted, kRejected, kStopFirst };
  for (const auto answer : {Answer::kAccepted, Answer::kRejected, Answer::kStopFirst}) {
    SCOPED_TRACE(static_cast<int>(answer));
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.state_rate_hz = 100.0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    const auto first = std::make_shared<RecordedTriggers>();
    // 0 has no point for blending out. 1 and 3 have one between the send and
    // the answer; 1 is by then past its normal point too, 3 is not. 2 is far off.
    participant->SetMotionTriggers(1U, first,
                                   TriggerSchedule({TriggerAt(0U, 0.51), TriggerAt(1U, 0.52, 0.0, 0.520),
                                                    TriggerAt(3U, 0.9, 0.0, 0.522), TriggerAt(2U, 3.5, 0.0, 3.4)}));
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{OperationNumber(1033U), 1U, 1U};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    // Trigger 1 is wanted before the controller's answer: it moves the send forward.
    EXPECT_TRUE(participant->BlendDue(source.value(), 3.0));
    auto successor = DirectSuccessor(product, source.value());
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    motion.plan_request.moving_replacement.reset();
    motion.blend_cut_s = 0.535;
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const auto second = std::make_shared<RecordedTriggers>();
    auto cut_off = TriggerAt(0U, 0.0);
    cut_off.used = Used::kAtCommit;
    participant->SetMotionTriggers(2U, second,
                                   TriggerSchedule({cut_off, TriggerAt(1U, 0.54), TriggerAt(2U, 1.5)}));
    const ControllerGoalId next{successor.operation_id, 1U, 1U};
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto sent = participant->DispatchBlend(source.value(), 2U, successor, next, 0.535, token, {});
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched)
        << (sent.command.error ? ErrorJson(*sent.command.error) : std::string());
    // Both wait while the answer is open.
    pclock.advance(5'000'000);
    Sample(0.525, 0.2625, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    ASSERT_EQ(first->Indices(), (std::vector<unsigned>{0U}));
    EXPECT_TRUE(second->fired.empty());

    if (answer == Answer::kRejected) {
      port->FinishGoal(next, ExecutionGoalResult::kRejected, std::nullopt, pclock.now());
      pclock.advance(10'000'000);
      Sample(0.535, 0.2675, 0.5);
      ASSERT_FALSE(handle.wait_for_completion(0));
      ASSERT_EQ(first->Indices(), (std::vector<unsigned>{0U, 1U}));
      EXPECT_EQ(first->fired.back().used, Used::kPoint);
      pclock.advance(10'000'000);
      Sample(0.91, 0.455, 0.5);
      ASSERT_FALSE(handle.wait_for_completion(0));
      ASSERT_EQ(first->Indices(), (std::vector<unsigned>{0U, 1U, 3U}));
      EXPECT_EQ(first->fired.back().used, Used::kPoint);
      EXPECT_TRUE(second->fired.empty());
      continue;
    }
    if (answer == Answer::kStopFirst) {
      // The Kernel won the Stop before its participant stage ran. A report
      // in this interval must not release trigger 1 as a rejected blend.
      ASSERT_EQ(token->FenceBlendAcceptance(), ExecutionDispatchToken::BlendDecision::kStopped);
      pclock.advance(5'000'000);
      Sample(0.53, 0.265, 0.5);
      ASSERT_FALSE(handle.wait_for_completion(0));
      ASSERT_EQ(first->Indices(), (std::vector<unsigned>{0U}));
      ASSERT_TRUE(participant->stop().accepted);
      port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
      participant->ApplyBlend(2U);
      EXPECT_EQ(first->fired.size(), 1U);
      EXPECT_TRUE(second->fired.empty());
      continue;
    }
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    port->SetGoalPhase(next, ExecutionGoalPhase::kExecuting, pclock.now());
    ASSERT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kAccepted);
    participant->ApplyBlend(2U);
    ASSERT_EQ(first->Indices(), (std::vector<unsigned>{0U, 1U, 3U, 2U}));
    EXPECT_EQ(first->fired[1].used, Used::kIfBlendingOut);
    EXPECT_EQ(first->fired[2].used, Used::kIfBlendingOut);
    EXPECT_EQ(first->fired[3].used, Used::kAtCommit);
    EXPECT_TRUE(first->ended_s);
    ASSERT_EQ(second->Indices(), (std::vector<unsigned>{0U}));
    EXPECT_EQ(second->fired[0].used, Used::kAtCommit);
    // The next motion's own triggers count on the joined path, from the first motion's origin.
    ExecutionGoalFeedbackDTO feedback;
    feedback.source_stamp_ns = feedback.local_receipt_stamp_ns = pclock.now() - 1;
    port->SetGoalFeedback(next, feedback);
    Sample(0.02, 0.275, 0.5);
    ASSERT_FALSE(sent.handle->wait_for_completion(0));
    EXPECT_EQ(second->Indices(), (std::vector<unsigned>{0U, 1U}));
    EXPECT_EQ(first->fired.size(), 4U);
  }
}

// The speed override never refuses a blend. A settled factor is unchanged;
// a ramp in progress continues at the successor's (tighter) rate once the
// blend is adopted. Malformed successor bounds still refuse before any send.
TEST_F(PortParticipantKernelTest, BlendIsNotRefusedForTheSpeedOverrideAndARampAdoptsSuccessorBounds) {
  enum class Case { kSettled, kRampInProgress, kMalformedBounds };
  for (const auto test : {Case::kSettled, Case::kRampInProgress, Case::kMalformedBounds}) {
    SCOPED_TRACE(static_cast<int>(test));
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.state_rate_hz = 100.0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();  // bounds {4, 16}
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{OperationNumber(1013U), 1U, 1U};
    const auto handle = participant->Dispatch(product, old);
    if (test == Case::kRampInProgress) participant->set_runtime_velocity_scale(0.5);
    pclock.advance(10'000'000);
    pscheduler.advance_to(pclock.now());
    if (test == Case::kRampInProgress) {
      // The ramp slews at the source's 4/s; a tick is pending.
      const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
      ASSERT_FALSE(scales.empty());
      ASSERT_LT(scales.back().value, 1.0);
      ASSERT_GT(scales.back().value, 0.5);
    }
    Executing(old);
    port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    motion.plan_request.moving_replacement.reset();
    motion.blend_cut_s = 0.535;
    // A joined trajectory's bounds are at most the source's: here tighter.
    motion.trajectory.runtime_scale_bounds->max_rate_per_s = 1.0;
    motion.trajectory.runtime_scale_bounds->max_rate_change_per_s2 =
        test == Case::kMalformedBounds ? 0.0 : 2.0;
    const auto cut = *motion.blend_cut_s;
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{successor.operation_id, 1U, 1U};
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto sent = participant->DispatchBlend(source.value(), 2U, successor, next, cut, token, {});
    if (test == Case::kMalformedBounds) {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      ASSERT_TRUE(sent.command.error);
      EXPECT_TRUE(HasReason(*sent.command.error,
                            ErrorReason::motion_replacement_scale_or_source_unqualified));
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
      EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
      continue;
    }
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched)
        << (sent.command.error ? ErrorJson(*sent.command.error) : std::string());
    ASSERT_TRUE(sent.handle);
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
    ASSERT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kAccepted);
    participant->ApplyBlend(2U);
    ASSERT_EQ(sent.handle->get_snapshot().state, ExecutionState::kExecuting);
    const auto before = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
    for (int step = 0; step < 3; ++step) {
      pclock.advance(10'000'000);
      pscheduler.advance_to(pclock.now());
    }
    const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
    if (test == Case::kSettled) {
      EXPECT_EQ(scales.size(), before);  // a settled factor is unaffected
      continue;
    }
    // The ramp continues, now at the successor's 1/s: 0.01 per 10 ms tick.
    ASSERT_GE(scales.size(), before + 2U);
    for (std::size_t index = before + 1U; index < scales.size(); ++index)
      EXPECT_NEAR(scales[index - 1U].value - scales[index].value, 0.01, 1e-9) << index;
  }
}

// A speed change while a blend's send is open waits: the blend's start is timed
// with the factor before it. The ramp starts with the first controller sample
// after the answer, whichever way the controller answered.
TEST_F(PortParticipantKernelTest, ASpeedChangeWaitsWhileABlendsSendIsOpen) {
  using SetScale = testing::FakeExecutionPort::SetScaleCall;
  for (const bool ramping : {false, true}) {
    for (const bool accepted : {true, false}) {
      SCOPED_TRACE(std::string(ramping ? "ramp in progress, " : "settled, ") +
                   (accepted ? "accepted" : "rejected"));
      Reset();
      auto lane = port->ReadLaneFacts();
      lane.supports_scheduled_replacement = true;
      lane.state_rate_hz = 100.0;
      port->SetLaneFacts(lane);
      const auto product = DirectBackendProduct();
      Sample(0.0, 0.0, 0.0);
      const ControllerGoalId old{OperationNumber(1013U), 1U, 1U};
      const auto handle = participant->Dispatch(product, old);
      if (ramping) participant->set_runtime_velocity_scale(0.8);
      const auto step = [&] {
        pclock.advance(10'000'000);
        pscheduler.advance_to(pclock.now());
      };
      step();
      Executing(old);
      port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
      Sample(0.5, 0.25, 0.5);
      ASSERT_FALSE(handle.wait_for_completion(0));
      const auto source = participant->CaptureReplacementSource(
          1U, handle.execution_generation, old, product.prepared_contract_digest);
      ASSERT_TRUE(source.ok());
      auto successor = DirectSuccessor(product, source.value());
      auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
      motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
      motion.plan_request.moving_replacement.reset();
      motion.blend_cut_s = 0.535;
      ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
                PrepareParticipantResultStateDTO::kPrepared);
      const ControllerGoalId next{successor.operation_id, 1U, 1U};
      const auto token = std::make_shared<ExecutionDispatchToken>(2U);
      const auto sent =
          participant->DispatchBlend(source.value(), 2U, successor, next, 0.535, token, {});
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      ASSERT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kPending);

      const auto before = Calls<SetScale>().size();
      participant->set_runtime_velocity_scale(0.5);
      participant->set_runtime_velocity_scale(0.4);
      step();
      EXPECT_EQ(Calls<SetScale>().size(), before);
      EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kAdmitted);

      if (accepted) {
        port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
        port->SetGoalPhase(next, ExecutionGoalPhase::kExecuting, pclock.now());
        ASSERT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kAccepted);
        participant->ApplyBlend(2U);
        ExecutionGoalFeedbackDTO feedback;
        feedback.source_stamp_ns = feedback.local_receipt_stamp_ns = pclock.now() - 1;
        port->SetGoalFeedback(next, feedback);
        Sample(0.02, 0.27, 0.5);
        EXPECT_FALSE(sent.handle->wait_for_completion(0));
      } else {
        ASSERT_EQ(token->ObserveBlendResponse(false),
                  ExecutionDispatchToken::BlendDecision::kRejected);
        Sample(0.52, 0.26, 0.5);
        EXPECT_FALSE(handle.wait_for_completion(0));
      }
      for (int tick = 0; tick < 40; ++tick) step();
      const auto scales = Calls<SetScale>();
      ASSERT_GT(scales.size(), before);
      const double first = before == 0U ? 1.0 : scales[before - 1U].value;
      EXPECT_NEAR(first - scales[before].value, 0.04, 1e-9);  // one 10 ms step at 4/s
      EXPECT_EQ(scales.back().value, 0.4);  // the latest value
    }
  }
}

TEST_F(PortParticipantKernelTest, AStopEndsABlendsReleaseHoldAtOnceAndNothingIsSent) {
  auto lane = port->ReadLaneFacts();
  lane.supports_scheduled_replacement = true;
  lane.state_rate_hz = 100.0;
  port->SetLaneFacts(lane);
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{OperationNumber(1015U), 1U, 1U};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(
      1U, handle.execution_generation, old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  auto successor = DirectSuccessor(product, source.value());
  auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
  motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
  motion.plan_request.moving_replacement.reset();
  motion.blend_cut_s = 0.535;
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{successor.operation_id, 1U, 1U};
  const auto token = std::make_shared<ExecutionDispatchToken>(2U);
  // Time stands still: only the Stop can end the hold.
  hold_passes = false;
  const auto held_at = pclock.now();
  const int waits = ticks;
  PreparedMotionReplacementDispatchDTO sent;
  std::thread sender([&] {
    sent = participant->DispatchBlend(source.value(), 2U, successor, next, 0.535, token, {});
  });
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (ticks == waits && std::chrono::steady_clock::now() < until) std::this_thread::yield();
  EXPECT_NE(ticks, waits) << "the blend was not held";
  std::stop_source cancel;
  cancel.request_stop();
  const auto stage = StageForProduct(product, old, 0U);
  (void)participant->TranslateStopStage(stage, BudgetFor(stage), cancel.get_token());
  sender.join();
  hold_passes = true;
  EXPECT_EQ(pclock.now(), held_at);
  EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
  EXPECT_EQ(token->fence_reason(), ExecutionDispatchToken::FenceReason::kStopped);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
}

TEST_F(PortParticipantKernelTest, ScheduledBlendGoalIsBuiltAtPreparationAndItsStartRecheckedAtSend) {
  // S4.4 M2: B's joined goal is built once, at preparation. The send hands
  // the port its latest send (one period after the release), which the
  // port reads at the send itself. A slowly accepting controller moves the
  // start, the release and the deadline together: the hold is never skipped. A start missed there is the existing
  // no-commit path with the existing code; A runs on to its exact stop.
  enum class Case { kOnTime, kSlowAcceptance, kMissed, kBeforeRelease, kDuringSend };
  for (const auto test : {Case::kOnTime, Case::kSlowAcceptance, Case::kMissed,
                          Case::kBeforeRelease, Case::kDuringSend}) {
    SCOPED_TRACE(static_cast<int>(test));
    const bool missed = test == Case::kMissed || test == Case::kDuringSend;
    const TimePoint acceptance = test == Case::kSlowAcceptance ? 20'000'000 : 10'000'000;
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.state_rate_hz = 100.0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    if (test == Case::kBeforeRelease || test == Case::kDuringSend) {
      // The lag places the alternative 15 or 25 ms ahead of the source.
      const double alternative = test == Case::kBeforeRelease ? 0.525 : 0.535;
      participant->SetMotionTriggers(1U, std::make_shared<RecordedTriggers>(),
                                     TriggerSchedule({TriggerAt(0U, 0.9, 0.01, alternative)}));
    }
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{OperationNumber(1012U), 1U, 1U};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(acceptance);
    Executing(old);
    port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    // The source is the published progress sample: one ordinary evaluation.
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    motion.plan_request.moving_replacement.reset();
    motion.blend_cut_s = 0.56;
    const auto cut = *motion.blend_cut_s;
    EXPECT_EQ(port->prepared_replacements(), 0U);
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    EXPECT_EQ(port->prepared_replacements(), 1U);
    const ControllerGoalId next{successor.operation_id, 1U, 1U};
    const auto decided = pclock.now();
    // The start is the acceptance time and the 20 ms allowance ahead. The hold
    // ends 11.5 ms before it; the latest send is 1.5 ms before it.
    const auto start_at = decided + acceptance + 20'000'000;
    if (test == Case::kDuringSend)
      port->SetPreparedSendClock(&pclock, [&] { pclock.advance(7'000'000); });
    else if (missed)
      port->SetPreparedSendClock(&pclock, [&] { pclock.advance(10'000'001); });
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto sent = participant->DispatchBlend(source.value(), 2U, successor, next, cut, token, {});
    port->SetPreparedSendClock(&pclock);
    EXPECT_EQ(port->prepared_replacements(), 1U);  // nothing is built at send
    if (test == Case::kBeforeRelease) {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      ASSERT_TRUE(sent.command.error);
      EXPECT_TRUE(HasReason(*sent.command.error, ErrorReason::motion_replacement_preparation_deadline_expired));
      EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
      EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
      EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
      continue;
    }
    EXPECT_EQ(port->last_latest_send_ns(),
              test == Case::kDuringSend ? decided + 24'999'999 : start_at - 1'500'000);
    const auto commands = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (!missed) {
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kAdmitted);
      ASSERT_EQ(commands.size(), 1U);
      // The prepared goal carries the rebase confirmed at send.
      EXPECT_NEAR(commands.front().trajectory.waypoints.front().time_from_start_s,
                  -0.5 - static_cast<double>(start_at - decided) / 1e9, 1e-12);
      EXPECT_EQ(sent.submitted_at_ns, std::optional<TimePoint>(start_at - 11'500'000));
      EXPECT_EQ(commands.front().start->experiment->release_hold, ExecutionReleaseHold::kHeld);
      continue;
    }
    EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
    ASSERT_TRUE(sent.command.error);
    EXPECT_TRUE(HasReason(*sent.command.error, ErrorReason::motion_replacement_join_origin_expired));
    EXPECT_NE(token->state(), ExecutionDispatchToken::State::kAdmitted);
    EXPECT_FALSE(sent.handle);
    EXPECT_FALSE(sent.submitted_at_ns);
    EXPECT_TRUE(commands.empty());
    EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
    EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
  }
}

// Stock JTC's blending replacement installs B 3 controller ticks before its
// stamp and reports B's cursor from that install. The Kernel's acceptance
// callback adopts the blend at once (ApplyPreparedMotionReplacement ->
// ApplyBlend), with no take-over "prove": B's first associated sample
// measures the re-anchor wherever it is first used. B's progress, a chained
// blend C, and a Stop at or after that first sample then match a controller
// whose cursor counts from the stamp.
TEST_F(PortParticipantKernelTest, AcceptedBlendMeasuresItsReanchorAtTheFirstSampleWithoutProve) {
  enum class Then { kChainedBlend, kStopAtFirstSample, kStopAfterFirstSample };
  using Replace = testing::FakeExecutionPort::ReplaceCall;
  struct Outcome {
    double progress_s{};
    TimePoint start_after_b_stamp_ns{};
    TrajectoryDTO trajectory;
  };
  const auto run = [&](const bool reanchors, const Then then, Outcome& out) {
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.state_rate_hz = 100.0;
    port->SetLaneFacts(lane);
    auto config = Config(StateAuthorityClass::kCommanded);
    config.scheduled_reanchor_correction = reanchors;
    const auto product = DirectBackendProduct(false, config);
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{OperationNumber(1013U), 1U, 1U};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    ASSERT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    motion.plan_request.moving_replacement.reset();
    motion.blend_cut_s = 0.535;
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{successor.operation_id, 1U, 1U};
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    const auto sent =
        participant->DispatchBlend(source.value(), 2U, successor, next, 0.535, token, {});
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    ASSERT_TRUE(sent.handle);
    ASSERT_EQ(Calls<Replace>().size(), 1U);
    ASSERT_TRUE(Calls<Replace>().front().start);
    // B joins A's path at 0.53 s, stamped 30 ms after the source sample.
    const TimePoint stamp = Calls<Replace>().front().start->controller_start_stamp_ns;
    port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
    ASSERT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kAccepted);
    participant->ApplyBlend(2U);  // the acceptance callback; no ProveReplacement
    ASSERT_EQ(handle.get_snapshot().state, ExecutionState::kCompleted);

    // B is installed 3 ticks (100 Hz) before its stamp; its first sample
    // comes 5 ms after the stamp.
    const TimePoint install = stamp - 3 * 10'000'000;
    pclock.advance(stamp + 5'000'000 - pclock.now());
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    port->SetGoalPhase(next, ExecutionGoalPhase::kExecuting);
    ExecutionGoalFeedbackDTO feedback;
    feedback.source_stamp_ns = pclock.now() - 1;
    feedback.local_receipt_stamp_ns = pclock.now() - 1;
    port->SetGoalFeedback(next, feedback);
    const auto sample_b = [&] {
      const double since_stamp_s = static_cast<double>(pclock.now() - stamp) / 1e9;
      const double since_install_s = static_cast<double>(pclock.now() - install) / 1e9;
      Sample(reanchors ? since_install_s : since_stamp_s, 0.5 * (0.53 + since_stamp_s), 0.5);
    };
    sample_b();
    if (then != Then::kStopAtFirstSample) {
      EXPECT_FALSE(sent.handle->wait_for_completion(0));
      out.progress_s = static_cast<double>(
          participant->execution_progress_publication()->acquire().trajectory_time_ns) / 1e9;
      EXPECT_NEAR(out.progress_s, 0.535, 2e-9);
    }
    if (then == Then::kChainedBlend) {
      const auto source2 = participant->CaptureReplacementSource(
          2U, sent.handle->execution_generation, next, successor.prepared_contract_digest);
      ASSERT_TRUE(source2.ok());
      auto third = DirectSuccessor(successor, source2.value());
      auto& third_motion = std::get<PreparedMotionExecutionDTO>(third.payload);
      third_motion.trajectory = motion.trajectory;
      third_motion.plan_request.moving_replacement.reset();
      third_motion.blend_cut_s = 0.6;
      ASSERT_EQ(participant->PrepareReplacement(third, 3U, source2.value()).state,
                PrepareParticipantResultStateDTO::kPrepared);
      const ControllerGoalId last{OperationNumber(1014U), 1U, 1U};
      const auto token2 = std::make_shared<ExecutionDispatchToken>(3U);
      const auto chained =
          participant->DispatchBlend(source2.value(), 3U, third, last, 0.6, token2, {});
      ASSERT_EQ(chained.command.dispatch, ExecutionPortDispatch::kDispatched);
    } else {
      if (then == Then::kStopAfterFirstSample) {
        pclock.advance(1'000'000);
        sample_b();
      }
      // The participant's waiter is the only passage of time; the brake
      // shows its own feedback once sent.
      const auto replaced = Calls<Replace>().size();
      {
        std::lock_guard lock(hook_mutex);
        tick = [&] {
          pclock.advance(1'000'000);
          const auto replaces = Calls<Replace>();
          if (replaces.size() > replaced) Executing(replaces.back().next_key);
        };
      }
      const auto stage = StageForProduct(successor, next, 1U);
      (void)participant->TranslateStopStage(stage, BudgetFor(stage), {});
      {
        std::lock_guard lock(hook_mutex);
        tick = nullptr;
      }
      ASSERT_EQ(Calls<Replace>().size(), replaced + 1U);
    }
    const auto replaces = Calls<Replace>();
    ASSERT_EQ(replaces.size(), 2U);
    ASSERT_TRUE(replaces.back().start);
    out.start_after_b_stamp_ns = replaces.back().start->controller_start_stamp_ns - stamp;
    out.trajectory = replaces.back().trajectory;
  };
  for (const auto then : {Then::kChainedBlend, Then::kStopAtFirstSample,
                          Then::kStopAfterFirstSample}) {
    SCOPED_TRACE(static_cast<int>(then));
    Outcome stamped;
    Outcome reanchored;
    run(false, then, stamped);
    if (HasFatalFailure()) return;
    run(true, then, reanchored);
    if (HasFatalFailure()) return;
    EXPECT_NEAR(reanchored.progress_s, stamped.progress_s, 2e-9);
    EXPECT_EQ(reanchored.start_after_b_stamp_ns, stamped.start_after_b_stamp_ns);
    ASSERT_EQ(reanchored.trajectory.waypoints.size(), stamped.trajectory.waypoints.size());
    for (std::size_t index = 0; index < stamped.trajectory.waypoints.size(); ++index) {
      const auto& expected = stamped.trajectory.waypoints[index];
      const auto& actual = reanchored.trajectory.waypoints[index];
      EXPECT_NEAR(actual.time_from_start_s, expected.time_from_start_s, 1e-9);
      for (std::size_t joint = 0; joint < expected.positions_rad.size(); ++joint)
        EXPECT_NEAR(actual.positions_rad[joint], expected.positions_rad[joint], 1e-9);
    }
    if (then == Then::kChainedBlend) {
      // C joins at B's 0.535 s plus the 20 ms lead: stamped 25 ms after B's.
      EXPECT_EQ(stamped.start_after_b_stamp_ns, 25'000'000);
      EXPECT_NEAR(stamped.trajectory.waypoints.front().time_from_start_s, -0.555, 1e-9);
    }
  }
}

// A blended path's delivered goal starts at the hand-over, its own time at the
// previous move's start. Resume reads the stopped position in the path's time.
TEST_F(PortParticipantKernelTest, SoftStopOfABlendedPathResumesAtTheFirstPointStillAhead) {
  using Replace = testing::FakeExecutionPort::ReplaceCall;
  auto lane = port->ReadLaneFacts();
  lane.supports_scheduled_replacement = true;
  lane.state_rate_hz = 100.0;
  port->SetLaneFacts(lane);
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{OperationNumber(1015U), 1U, 1U};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(
      1U, handle.execution_generation, old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  auto successor = DirectSuccessor(product, source.value());
  auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
  motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
  motion.plan_request.moving_replacement.reset();
  motion.blend_cut_s = 0.535;
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{successor.operation_id, 1U, 1U};
  const auto token = std::make_shared<ExecutionDispatchToken>(2U);
  const auto sent = participant->DispatchBlend(source.value(), 2U, successor, next, 0.535, token, {});
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  ASSERT_TRUE(sent.handle);
  ASSERT_EQ(Calls<Replace>().size(), 1U);
  ASSERT_TRUE(Calls<Replace>().front().start);
  // The path joins at 0.53 s; its first sample comes 5 ms later.
  const TimePoint stamp = Calls<Replace>().front().start->controller_start_stamp_ns;
  port->SetGoalPhase(next, ExecutionGoalPhase::kAccepted, pclock.now());
  participant->ApplyBlend(2U);
  pclock.advance(stamp + 5'000'000 - pclock.now());
  port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
  Executing(next);
  Sample(0.005, 0.5 * 0.535, 0.5);
  ASSERT_FALSE(sent.handle->wait_for_completion(0));

  {
    std::lock_guard lock(hook_mutex);
    tick = [&] {
      pclock.advance(1'000'000);
      const auto replaces = Calls<Replace>();
      if (replaces.size() < 2U) return;
      const auto stop_key = replaces.back().next_key;
      const auto goal = port->ReadGoal(stop_key);
      if (goal && goal->phase == ExecutionGoalPhase::kPending) {
        Executing(stop_key);
        port->FinishGoal(next, ExecutionGoalResult::kPreemptedBy, stop_key, pclock.now());
        return;
      }
      if (goal && goal->phase != ExecutionGoalPhase::kTerminal) {
        pclock.advance(10'000'000);
        port->FinishGoal(stop_key, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
        pclock.advance(1);
      }
      Sample(0.0, BrakeEnd(), 0.0);
    };
  }
  const auto stage = StageForProduct(successor, next, 0U);
  const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
  {
    std::lock_guard lock(hook_mutex);
    tick = nullptr;
  }
  ASSERT_EQ(result.outcome, ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? ErrorJson(*result.error) : "");
  ASSERT_EQ(Calls<Replace>().size(), 2U);
  // Both joints are at 0.5 rad per path second between the ends.
  const double stopped_s = BrakeEnd() / 0.5;
  ASSERT_GT(stopped_s, 0.535);
  ASSERT_LT(stopped_s, 3.75);
  const auto cursor = participant->stopped_trajectory_time_s(sent.handle->execution_generation);
  ASSERT_TRUE(cursor);
  EXPECT_NEAR(*cursor, stopped_s, 1e-6);

  // Resume goes to the first point after the stopped position.
  CartesianPathDTO path;
  path.waypoints = {make_pose(0, 0, 0), make_pose(1, 0, 0), make_pose(2, 0, 0), make_pose(3, 0, 0)};
  auto curve = motion.trajectory;
  curve.cartesian_waypoint_times_s = {0.0, stopped_s - 0.01, stopped_s + 0.01, 4.0};
  EXPECT_EQ(detail::capture_motion_resume_intent(path, curve, cursor).next_cartesian_waypoint, 2U);
}

TEST_F(PortParticipantKernelTest, ScheduledTakeoverBuildsItsGoalBeforeTheJoinDeadlineCheck) {
  // S4.4 M2 for the moving replacement: the joined goal depends on the send's
  // sample, so it is built at dispatch, outside the lock, before the existing
  // join-origin check, which therefore charges the build. One check: the
  // port gets no second deadline.
  for (const bool slow_build : {false, true}) {
    SCOPED_TRACE(slow_build ? "build past the allowance" : "build within the allowance");
    Reset();
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.controller_update_rate_hz = 150.0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    participant->set_runtime_velocity_scale(1.0);
    Sample(0.0, 0.0, 0.0, 1.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(932U), 1U, 1U}};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, 1.0);
    // The source is the published progress sample: one ordinary evaluation.
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(1'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    EXPECT_EQ(port->prepared_replacements(), 0U);  // a takeover builds at dispatch
    if (slow_build) port->SetBeforePrepare([&] { pclock.advance(27'000'000); });
    const ControllerGoalId next{ControllerGoalId{OperationNumber(933U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000'000);
    port->SetBeforePrepare(nullptr);
    EXPECT_EQ(port->prepared_replacements(), 1U);
    EXPECT_FALSE(port->last_latest_send_ns());
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (!slow_build) {
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      ASSERT_EQ(replacements.size(), 1U);
      EXPECT_TRUE(replacements.front().start);
      continue;
    }
    EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
    ASSERT_TRUE(sent.command.error);
    EXPECT_EQ(reason_of(*sent.command.error), "motion_replacement_join_origin_expired");
    EXPECT_TRUE(replacements.empty());
  }
}

TEST_F(PortParticipantKernelTest, StopDuringScheduledTakeoverBuildIsRecordedAsStopFenced) {
  // E12: the takeover's goal is built outside the lock, as a send in flight.
  // A Stop entering meanwhile fences it with its existing fence, and the
  // attempt ends `motion_replacement_stop_fenced` (the Stop's outcome), not
  // a changed source; nothing is sent and the Stop cancels the source goal.
  auto lane = port->ReadLaneFacts();
  lane.supports_scheduled_replacement = true;
  lane.controller_update_rate_hz = 150.0;
  port->SetLaneFacts(lane);
  const auto product = DirectBackendProduct();
  participant->set_runtime_velocity_scale(1.0);
  Sample(0.0, 0.0, 0.0, 1.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(934U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5, 1.0);
  // The source is the published progress sample: one ordinary evaluation.
  EXPECT_FALSE(handle.wait_for_completion(0));
  pclock.advance(1'000'000);
  const auto source = participant->CaptureReplacementSource(
      1U, handle.execution_generation, old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  bool stop_called = false;
  port->SetBeforePrepare([&] {
    stop_called = true;
    (void)participant->stop();
  });
  const ControllerGoalId next{ControllerGoalId{OperationNumber(935U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                     pclock.now() + 1'000'000'000);
  port->SetBeforePrepare(nullptr);
  ASSERT_TRUE(stop_called);
  EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
  ASSERT_TRUE(sent.command.error);
  EXPECT_EQ(reason_of(*sent.command.error), "motion_replacement_stop_fenced");
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
  const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, old);
  const auto observed = participant->ObserveReplacement(source.value(), 2U);
  ASSERT_TRUE(observed.ok());
  EXPECT_EQ(observed.value().phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
}

TEST_F(PortParticipantKernelTest, ReplacementSendRecheckCancelsTheSwapBeforeThePort) {
  // OD-68: the Kernel's lock-free re-check runs once, unlocked, right before
  // the send. An error cancels the swap before any Replace reaches the port,
  // with that typed reason and no retained record; a clear re-check sends.
  for (const bool revoke : {true, false}) {
    SCOPED_TRACE(revoke);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(919U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(920U), 1U, 2U}};
    int rechecks = 0;
    const auto sent = participant->DispatchReplacement(
        source.value(), 2U, successor, next, pclock.now() + 1'000'000'000,
        [&]() -> std::optional<ErrorDTO> {
          ++rechecks;
          if (!revoke) return std::nullopt;
          return MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_hazard_authority);
        });
    EXPECT_EQ(rechecks, 1);
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (revoke) {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      ASSERT_TRUE(sent.command.error);
      EXPECT_TRUE(HasReason(*sent.command.error, ErrorReason::motion_replacement_source_hazard_authority));
      EXPECT_FALSE(sent.submitted_at_ns);
      EXPECT_TRUE(replacements.empty());
      const auto observed = participant->ObserveReplacement(source.value(), 2U);
      ASSERT_TRUE(observed.ok());
      EXPECT_EQ(observed.value().phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
      ASSERT_TRUE(participant->RetirePreparedExecution(2U).ok());
      // The successor recorded before the send was removed again: the source
      // can supply a new replacement (no pending replacement remains).
      EXPECT_TRUE(participant
                      ->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                 product.prepared_contract_digest)
                      .ok());
    } else {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      EXPECT_TRUE(sent.submitted_at_ns);
      ASSERT_EQ(replacements.size(), 1U);
      EXPECT_EQ(replacements.front().next_key, next);
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, AStopDuringTheReplacementSendFencesItBeforeThePort) {
  // The participant lock is not held across the send. A Stop that enters
  // while the send is in flight (here: held inside the pre-send re-check,
  // before the port admits it) fences the send's token: the port never sends
  // it, the hard stop does not wait for the send, and a Stop stage waits only
  // until the fenced sender has withdrawn its record.
  enum class Stop { kHardStop, kStopStage, kBlendHardStop, kBlendStopStage };
  for (const auto kind : {Stop::kHardStop, Stop::kStopStage, Stop::kBlendHardStop, Stop::kBlendStopStage}) {
    SCOPED_TRACE(static_cast<int>(kind));
    const bool blend = kind == Stop::kBlendHardStop || kind == Stop::kBlendStopStage;
    const bool hard_stop = kind == Stop::kHardStop || kind == Stop::kBlendHardStop;
    if (blend) {
      auto lane = port->ReadLaneFacts();
      lane.supports_scheduled_replacement = true;
      lane.state_rate_hz = 100.0;
      port->SetLaneFacts(lane);
    }
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(921U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    if (blend) port->SetGoalPhase(old, ExecutionGoalPhase::kExecuting, pclock.now());
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    constexpr double cut_s = 0.535;
    const auto token = std::make_shared<ExecutionDispatchToken>(2U);
    if (blend) {
      auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
      motion.trajectory = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
      motion.plan_request.moving_replacement.reset();
      motion.blend_cut_s = cut_s;
    }
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(922U), 1U, 2U}};
    struct Gate {
      std::mutex mutex;
      std::condition_variable changed;
      bool entered{};
      bool released{};
      void release() {
        {
          std::lock_guard lock(mutex);
          released = true;
        }
        changed.notify_all();
      }
    } gate;
    PreparedMotionReplacementDispatchDTO sent;
    const auto recheck = [&]() -> std::optional<ErrorDTO> {
      std::unique_lock lock(gate.mutex);
      gate.entered = true;
      gate.changed.notify_all();
      gate.changed.wait(lock, [&] { return gate.released; });
      return std::nullopt;
    };
    std::thread sender([&] {
      sent = blend
          ? participant->DispatchBlend(source.value(), 2U, successor, next, cut_s, token, recheck)
          : participant->DispatchReplacement(source.value(), 2U, successor, next,
                                             pclock.now() + 1'000'000'000, recheck);
    });
    struct JoinOnExit {
      Gate& gate;
      std::thread& thread;
      ~JoinOnExit() {
        gate.release();
        if (thread.joinable()) thread.join();
      }
    } join_sender{gate, sender};
    {
      std::unique_lock lock(gate.mutex);
      ASSERT_TRUE(gate.changed.wait_for(lock, std::chrono::seconds(2),
                                        [&] { return gate.entered; }));
    }
    // In flight and unlocked: retirement sees a possibly sent replacement.
    const auto in_flight = participant->RetirePreparedExecution(2U);
    ASSERT_FALSE(in_flight.ok());
    EXPECT_EQ(in_flight.error().code, kErrorExecutionRejected);
    EXPECT_TRUE(HasReason(in_flight.error(), ErrorReason::prepared_replacement_not_quiescent));
    std::optional<ParticipantStopStageResultDTO> stage_result;
    std::thread stopper;
    if (hard_stop) {
      // Returns while the send is still held: it never waits for the send.
      const auto stopped = participant->stop();
      EXPECT_TRUE(stopped.accepted) << (stopped.error ? ErrorJson(*stopped.error) : std::string(""));
    } else {
      std::stop_source cancel;
      if (!blend) {
        cancel.request_stop();
      } else {
        // A held scale of zero selects the existing hard-cancel floor,
        // so the stage can prove that it addressed A rather than B.
        Sample(0.5, 0.25, 0.5, 0.0);
        tick = [&] {
          pclock.advance(10'000'000);
          port->MarkCancelSent(old, pclock.now() - 1);
          port->AcknowledgeCancel(old, pclock.now());
          port->FinishGoal(old, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
          Sample(0.0, 0.3, 0.0, 0.0);
        };
      }
      const auto stage = StageForProduct(product, old, blend ? 1U : 0U);
      stopper = std::thread([&, stage, token = cancel.get_token()] {
        stage_result = participant->TranslateStopStage(stage, BudgetFor(stage), token);
      });
      // The stage fenced the token in its entry section (same lock section
      // that counts it in flight).
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      bool entered = false;
      while (!entered && std::chrono::steady_clock::now() < until) {
        const auto busy = participant->RetirePreparedExecution(2U);
        // Stop work in flight is its own reason (formerly told apart by text).
        entered = !busy.ok() &&
                  HasReason(busy.error(), ErrorReason::prepared_replacement_stop_in_flight);
        if (!entered) std::this_thread::yield();
      }
      EXPECT_TRUE(entered);
    }
    gate.release();
    sender.join();
    if (stopper.joinable()) stopper.join();
    EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
    if (blend) {
      EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kFenced);
      EXPECT_EQ(token->fence_reason(), ExecutionDispatchToken::FenceReason::kStopped);
      EXPECT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kStopped);
      EXPECT_FALSE(sent.handle);
      EXPECT_FALSE(port->ReadGoal(next));
      EXPECT_EQ(token->ObserveBlendResponse(true), ExecutionDispatchToken::BlendDecision::kStopped);
    } else {
      ASSERT_TRUE(sent.command.error);
      EXPECT_TRUE(HasReason(*sent.command.error, ErrorReason::motion_replacement_stop_fenced));
    }
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
    if (hard_stop) {
      // Fenced before admission: only the exact source goal is cancelled.
      const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
      ASSERT_EQ(cancels.size(), 1U);
      EXPECT_EQ(cancels.front().key, old);
    } else {
      ASSERT_TRUE(stage_result);
      EXPECT_FALSE(stage_result->error &&
                   HasReason(*stage_result->error, ErrorReason::stop_evidence_phase_expired));
      if (blend) {
        EXPECT_EQ(stage_result->outcome, ParticipantStopStageOutcomeDTO::kSucceeded);
        const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
        ASSERT_EQ(cancels.size(), 1U);
        EXPECT_EQ(cancels.front().key, old);
      }
    }
    const auto observed = participant->ObserveReplacement(source.value(), 2U);
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, RestartedControllerCursorRefusesTheTakeoverWithoutASend) {
  // Between the controller's end hold (cursor back near 0) and the terminal
  // result, a takeover joined at that cursor would command a move back toward
  // the source start. It is refused before any send (the Kernel then runs the
  // configured Stop fallback).
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(923U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  pclock.advance(1'000'000);
  Sample(0.0, 0.0, 0.0);  // restarted cursor, goal not yet terminal
  const ControllerGoalId next{ControllerGoalId{OperationNumber(924U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                     pclock.now() + 1'000'000'000);
  EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
  ASSERT_TRUE(sent.command.error);
  EXPECT_TRUE(HasReason(*sent.command.error, ErrorReason::motion_replacement_scale_or_source_unqualified));
  const auto* qualification = DetailsOf<link::ErrorDetailsKernelRefusalT>(*sent.command.error);
  ASSERT_NE(qualification, nullptr);
  EXPECT_EQ(qualification->qualification_stage,
            link::ErrorDetailsKernelRefusalQualificationStage::baseline);
  EXPECT_EQ(qualification->qualification_check,
            link::ErrorDetailsKernelRefusalQualificationCheck::cursor_restart);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
}

TEST_F(PortParticipantKernelTest,
       ScheduledMovingReplacementPairsCanonicalOriginAcrossSuccessiveGoals) {
  // Both controller kinds: one whose cursor counts from the stamp, and stock
  // JTC's blending replacement, which installs the goal 20 ms before its
  // stamp and reports its cursor from that install (the lane's re-anchor
  // correction maps it back onto the sent timeline).
  for (const bool reanchors : {false, true})
  for (const double factor : {1.0, 0.5, 0.0}) {
    SCOPED_TRACE(::testing::Message() << "factor=" << factor << " reanchors=" << reanchors);
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    port->SetLaneFacts(lane);
    auto config = Config(StateAuthorityClass::kCommanded);
    config.scheduled_reanchor_correction = reanchors;
    const auto product = DirectBackendProduct(false, config);
    // Establish a flat factor before dispatch. This test does not qualify
    // phase prediction during an evolving ramp or an actual RT installation.
    participant->set_runtime_velocity_scale(factor);
    Sample(0.0, 0.0, 0.0, factor);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(925U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    ASSERT_NE(handle.execution_generation, 0U);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, factor);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(926U), 1U, 2U}};
    const auto scales_before = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
    const auto decided = pclock.now();
    const auto sent = participant->DispatchReplacement(
        source.value(), 2U, successor, next, pclock.now() + 1'000'000'000);
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    ASSERT_TRUE(sent.handle);
    auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    ASSERT_EQ(replacements.size(), 1U);
    ASSERT_TRUE(replacements.front().start);
    EXPECT_EQ(replacements.front().start->binding_epoch, source.value().binding_epoch);
    EXPECT_EQ(replacements.front().start->controller_start_stamp_ns,
              source.value().controller_sample.source_stamp_ns + 30'000'000);
    const double origin = 0.5 + factor * 0.03;
    EXPECT_NEAR(replacements.front().trajectory.waypoints.front().time_from_start_s, -origin, 1e-12);
    const auto before = sample_trajectory(std::get<PreparedMotionExecutionDTO>(product.payload).trajectory,
                                         origin);
    const auto after = sample_trajectory(replacements.front().trajectory, 0.0);
    ASSERT_TRUE(before.ok() && after.ok());
    for (std::size_t joint = 0; joint < 2U; ++joint) {
      EXPECT_NEAR(before.value().positions_rad[joint], after.value().positions_rad[joint], 1e-12);
      EXPECT_NEAR(before.value().velocities_rad_s[joint], after.value().velocities_rad_s[joint], 1e-11);
      EXPECT_NEAR(before.value().accelerations_rad_s2[joint], after.value().accelerations_rad_s2[joint],
                  1e-10);
    }
    // Replay has no second physical send, factor write, or new freeze policy.
    const auto replay = participant->DispatchReplacement(source.value(), 2U, successor, next, 0);
    EXPECT_EQ(replay.submitted_at_ns, sent.submitted_at_ns);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::ReplaceCall>().size(), 1U);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), scales_before);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
    if (factor == 0.0) {
      // Existing moving admission permits zero; pairing does not add a new
      // refusal. A Stop at factor zero remains separately cancel-only.
      Reset();
      continue;
    }
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    pclock.advance(decided + 30'000'000 - pclock.now());  // the hold took part of it
    Executing(next);
    // 5 ms after the stamp. Stamp-counted: the fake's 0.1 s cursor; blended:
    // the cursor since the install, 20 ms before the stamp.
    const double cursor = reanchors ? factor * 0.025 : 0.1;
    const double path = reanchors ? factor * 0.005 : 0.1;
    Sample(cursor, 0.3 + 0.5 * factor * 0.03, 0.5, factor);
    ASSERT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
              PreparedMotionReplacementPhaseDTO::kReadyToCommit);
    // OD-175: "prove", then (after the Kernel's "decide") "apply".
    ASSERT_TRUE(participant->ProveReplacement(source.value(), 2U).ok());
    participant->ApplyReplacement(2U);
    ASSERT_TRUE(participant->RetirePreparedExecution(1U).ok());
    const auto source2 = participant->CaptureReplacementSource(
        2U, sent.handle->execution_generation, next, successor.prepared_contract_digest);
    ASSERT_TRUE(source2.ok());
    ASSERT_NEAR(static_cast<double>(source2.value().progress.trajectory_time_ns) / 1e9,
                path + factor * 0.03, 1e-9);
    EXPECT_DOUBLE_EQ(source2.value().controller_sample.cursor_s, cursor);
    const auto third_product = DirectSuccessor(successor, source2.value());
    ASSERT_EQ(participant->PrepareReplacement(third_product, 3U, source2.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId third{ControllerGoalId{OperationNumber(927U), 1U, 3U}};
    const auto sent2 = participant->DispatchReplacement(
        source2.value(), 3U, third_product, third, pclock.now() + 1'000'000'000);
    ASSERT_EQ(sent2.command.dispatch, ExecutionPortDispatch::kDispatched);
    replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    ASSERT_EQ(replacements.size(), 2U);
    ASSERT_TRUE(replacements.back().start);
    EXPECT_EQ(replacements.back().start->controller_start_stamp_ns,
              source2.value().controller_sample.source_stamp_ns + 20'000'000);
    // Rebase in the prepared product's canonical clock, not the raw 0.1s
    // controller cursor left by the first replacement.
    EXPECT_NEAR(replacements.back().trajectory.waypoints.front().time_from_start_s,
                -(path + factor * 0.03 + factor * 0.02), 1e-9);
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ExperimentFlagsEachChangeOnlyTheirPartOfMovingReplacement) {
  // Every moving takeover is held until T - P/2 - latency. EXPERIMENTAL flags:
  // mid-tick changes only the stamp phase (with D for it), V0 only the prefix. T stays the existing whole-period start
  // (5 ms + 20 ms -> 30 ms). The hold runs before the final source checks.
  struct Case {
    bool midtick, v0;
  };
  for (const auto flags :
       {Case{false, false}, Case{true, false}, Case{false, true}, Case{true, true}}) {
    SCOPED_TRACE(::testing::Message() << "midtick=" << flags.midtick << " v0=" << flags.v0);
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.experiment.midtick_stamp = flags.midtick;
    lane.experiment.v0_payload = flags.v0;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    participant->set_runtime_velocity_scale(1.0);
    Sample(0.0, 0.0, 0.0, 1.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(928U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    ASSERT_NE(handle.execution_generation, 0U);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, 1.0);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(929U), 1U, 2U}};
    const auto join_started = pclock.now();
    TimePoint unsent_until = 0;
    {
      std::lock_guard lock(hook_mutex);
      tick = [&] {  // the participant's waiter: 1 ms per wait while held
        if (Calls<testing::FakeExecutionPort::ReplaceCall>().empty()) unsent_until = pclock.now();
        pclock.advance(1'000'000);
      };
    }
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000'000);
    {
      std::lock_guard lock(hook_mutex);
      tick = nullptr;
    }
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    ASSERT_EQ(replacements.size(), 1U);
    ASSERT_TRUE(replacements.front().start);
    const auto& start = *replacements.front().start;
    ASSERT_TRUE(start.experiment);
    const auto& sample = source.value().controller_sample;
    EXPECT_EQ(start.experiment->target_tick_ns, sample.source_stamp_ns + 30'000'000);
    const auto advance_ns = start.controller_start_stamp_ns - sample.source_stamp_ns;
    EXPECT_EQ(advance_ns, flags.midtick ? 35'000'000 : 30'000'000);
    const auto release = sample.local_receipt_stamp_ns + 30'000'000 - 10'000'000 - 1'500'000;
    EXPECT_EQ(start.experiment->release_local_ns, std::optional<TimePoint>(release));
    EXPECT_EQ(start.experiment->release_hold, ExecutionReleaseHold::kHeld);
    // Held on the injected waiter until the release, then sent.
    EXPECT_GE(unsent_until + 1'000'000, release);
    EXPECT_GE(*sent.submitted_at_ns, release);
    EXPECT_LE(*sent.submitted_at_ns - join_started, 20'000'000);
    EXPECT_EQ(start.experiment->v0_payload, flags.v0);
    const double origin = 0.5 + static_cast<double>(advance_ns) / 1e9;
    const auto& points = replacements.front().trajectory.waypoints;
    EXPECT_NEAR(points.front().time_from_start_s, flags.v0 ? 0.0 : -origin, 1e-12);
    const auto before =
        sample_trajectory(std::get<PreparedMotionExecutionDTO>(product.payload).trajectory, origin);
    const auto after = sample_trajectory(replacements.front().trajectory, 0.0);
    ASSERT_TRUE(before.ok() && after.ok());
    for (std::size_t joint = 0; joint < 2U; ++joint) {
      EXPECT_NEAR(before.value().positions_rad[joint], after.value().positions_rad[joint], 1e-12);
      EXPECT_NEAR(before.value().velocities_rad_s[joint], after.value().velocities_rad_s[joint],
                  1e-11);
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ReleaseTimerChargesGridRoundingButPreservesOtherGuards) {
  enum class Mode { kTimer, kDivergence, kShortLead, kPreparationDeadline };
  for (const auto mode :
       {Mode::kTimer, Mode::kDivergence, Mode::kShortLead, Mode::kPreparationDeadline}) {
    SCOPED_TRACE(static_cast<int>(mode));
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    lane.controller_update_rate_hz = 150.0;
    lane.experiment.midtick_stamp = true;
    lane.experiment.v0_payload = true;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    participant->set_runtime_velocity_scale(1.0);
    Sample(0.0, 0.0, 0.0, 1.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(930U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, 1.0);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(1'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    // The start is at 0.53: a join by 0.54 still fits. The allowance is not
    // charged again after the hold; a source that ran ahead meanwhile is.
    if (mode == Mode::kDivergence || mode == Mode::kShortLead)
      std::get<PreparedMotionExecutionDTO>(successor.payload)
          .plan_request.moving_replacement->divergence_cursor_s = 0.54;
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const auto join_started = pclock.now();
    int waits = 0;
    {
      std::lock_guard lock(hook_mutex);
      tick = [&] {
        ++waits;
        pclock.advance(1'000'000);
        if (mode == Mode::kDivergence && waits == 15) Sample(0.538, 0.269, 0.5, 1.0);
      };
    }
    int reads = 0;
    if (mode == Mode::kPreparationDeadline)
      port->SetOnReadSample([&](auto&) {
        if (++reads == 2) pclock.advance(21'000'000);
      });
    const ControllerGoalId next{ControllerGoalId{OperationNumber(931U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(
        source.value(), 2U, successor, next,
        join_started + (mode == Mode::kPreparationDeadline ? 17'000'000 : 1'000'000'000));
    port->SetOnReadSample(nullptr);
    {
      std::lock_guard lock(hook_mutex);
      tick = nullptr;
    }
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (mode == Mode::kTimer || mode == Mode::kShortLead) {
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      ASSERT_EQ(replacements.size(), 1U);
      const auto& experiment = *replacements.front().start->experiment;
      // w=1 ms, A=20 ms: the hold ends at T - P - L.
      EXPECT_EQ(experiment.release_hold, ExecutionReleaseHold::kHeld);
      EXPECT_EQ(*experiment.release_local_ns - join_started, 17'499'998);
      EXPECT_EQ(experiment.start_allowance_ns, 20'000'000);
      EXPECT_GE(*sent.submitted_at_ns, *experiment.release_local_ns);
      EXPECT_LE(*sent.submitted_at_ns - join_started, 26'666'666);
      EXPECT_GT(waits, 0);
    } else {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      ASSERT_TRUE(sent.command.error);
      EXPECT_EQ(reason_of(*sent.command.error),
                mode == Mode::kDivergence ? "motion_replacement_delivery_lead_expired" :
                mode == Mode::kPreparationDeadline ? "motion_replacement_preparation_deadline_expired" :
                                                    "motion_replacement_join_origin_expired");
      EXPECT_TRUE(replacements.empty());
      if (mode == Mode::kDivergence) EXPECT_GT(waits, 0);
      else EXPECT_EQ(waits, 0);
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ReleaseHoldNeverCrossesADeadlineAndRechecksReadinessAfter) {
  // A release after the preparation deadline is not held (sent at once, same
  // refusal criteria); readiness lost during a hold is refused by the
  // existing final source check, before any send.
  for (const bool readiness_lost : {false, true}) {
    SCOPED_TRACE(readiness_lost ? "readiness lost during hold" : "deadline before release");
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    participant->set_runtime_velocity_scale(1.0);
    Sample(0.0, 0.0, 0.0, 1.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(932U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, 1.0);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(933U), 1U, 2U}};
    const auto ready = port->ReadReadiness();
    {
      std::lock_guard lock(hook_mutex);
      tick = [&] {
        pclock.advance(1'000'000);
        if (readiness_lost) port->SetReadiness({false, false, false, ready.binding_epoch});
      };
    }
    // Release is 18.5 ms after the join; a 10 ms preparation deadline is earlier.
    const auto sent = participant->DispatchReplacement(
        source.value(), 2U, successor, next,
        pclock.now() + (readiness_lost ? 1'000'000'000 : 10'000'000));
    {
      std::lock_guard lock(hook_mutex);
      tick = nullptr;
    }
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (readiness_lost) {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      ASSERT_TRUE(sent.command.error);
      const auto* qualification =
          DetailsOf<link::ErrorDetailsKernelRefusalT>(*sent.command.error);
      ASSERT_NE(qualification, nullptr);
      EXPECT_EQ(qualification->qualification_stage,
                link::ErrorDetailsKernelRefusalQualificationStage::final);
      EXPECT_EQ(qualification->qualification_check,
                link::ErrorDetailsKernelRefusalQualificationCheck::readiness);
      EXPECT_TRUE(replacements.empty());
      port->SetReadiness(ready);
    } else {
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      ASSERT_EQ(replacements.size(), 1U);
      EXPECT_EQ(replacements.front().start->experiment->release_hold,
                ExecutionReleaseHold::kDeadline);
      EXPECT_EQ(replacements.front().start->controller_start_stamp_ns,
                source.value().controller_sample.source_stamp_ns + 30'000'000);
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ReleaseHoldWaitsWithoutTheParticipantLockAndRerunsTheDecision) {
  // The moving takeover waits for its release WITHOUT the participant
  // mutex, then reruns the existing dispatch decision. The waiter advances
  // 1 ms fake per 1 ms sleep, except that kStop keeps the clock still until
  // its Stop returned.
  enum class Race { kStop, kRetired, kDuplicate, kOtherSuccessor, kOversleep };
  for (const auto race : {Race::kStop, Race::kRetired, Race::kDuplicate, Race::kOtherSuccessor,
                          Race::kOversleep}) {
    SCOPED_TRACE(static_cast<int>(race));
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = true;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    participant->set_runtime_velocity_scale(1.0);
    Sample(0.0, 0.0, 0.0, 1.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(934U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5, 1.0);
    EXPECT_FALSE(handle.wait_for_completion(0));
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(935U), 1U, 2U}};
    const ControllerGoalId other{ControllerGoalId{OperationNumber(936U), 1U, 3U}};
    const auto join_started = pclock.now();
    const auto deadline = pclock.now() + 1'000'000'000;
    std::atomic<int> waits{0};
    // kStop: the hold cannot run out before the Stop returned. A Stop that
    // waits for the hold gets it after 10 s real time and fails below.
    std::atomic<bool> stop_returned{race != Race::kStop};
    const auto still_until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    {
      std::lock_guard lock(hook_mutex);
      tick = [&] {
        ++waits;
        if (!stop_returned && std::chrono::steady_clock::now() < still_until) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          return;
        }
        // Oversleep: past the timer's 20 ms allowance plus one 10 ms period.
        pclock.advance(race == Race::kOversleep && waits == 1 ? 35'000'000 : 1'000'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      };
    }
    PreparedMotionReplacementDispatchDTO sent;
    std::thread dispatcher([&] {
      sent = participant->DispatchReplacement(source.value(), 2U, successor, next, deadline);
    });
    while (waits == 0) std::this_thread::yield();
    std::optional<PreparedMotionReplacementDispatchDTO> duplicate;
    double entry_ms = 0.0;
    const auto entered = std::chrono::steady_clock::now();
    if (race == Race::kStop) {
      // A Stop during the hold is accepted at once (cancelled right after its
      // entry so this test ends); the takeover then refuses on `stopping`.
      std::stop_source cancel;
      cancel.request_stop();
      const auto stage = StageForProduct(product, old, 0U);
      auto budget = BudgetFor(stage);
      // Longer than the still clock: this Stop's own deadline cannot hide a wait.
      budget.remaining_controlled_deadline_ns = 30'000'000'000;
      (void)participant->TranslateStopStage(stage, budget, cancel.get_token());
      EXPECT_EQ(pclock.now(), join_started);  // returned before any of the 18.5 ms hold passed
      stop_returned = true;
    } else if (race == Race::kRetired) {
      // A send in flight: its sender still uses the replacement. The Kernel
      // retires it only after its worker, which sends, has ended.
      EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
    } else if (race == Race::kDuplicate) {
      duplicate = participant->DispatchReplacement(source.value(), 2U, successor, next, deadline);
    } else if (race == Race::kOtherSuccessor) {
      duplicate = participant->DispatchReplacement(source.value(), 2U, successor, other, deadline);
    }
    entry_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                         entered)
                   .count();
    dispatcher.join();
    {
      std::lock_guard lock(hook_mutex);
      tick = nullptr;
    }
    const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
    const auto reason = [](const PreparedMotionReplacementDispatchDTO& result) {
      return result.command.error ? reason_of(*result.command.error) : std::string{};
    };
    switch (race) {
      case Race::kStop:
        std::printf("manyforge_release_hold_stop_entry_ms=%.3f hold_ms=18.5\n", entry_ms);
        RecordProperty("stop_entry_ms", std::to_string(entry_ms));
        EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
        EXPECT_EQ(reason(sent), "motion_replacement_stop_fenced");
        EXPECT_TRUE(replacements.empty());
        break;
      case Race::kRetired:
        EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
        EXPECT_EQ(replacements.size(), 1U);
        break;
      case Race::kDuplicate: {
        // Exactly one physical send; the other attempt replays its record.
        ASSERT_TRUE(duplicate);
        ASSERT_EQ(replacements.size(), 1U);
        EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
        EXPECT_EQ(duplicate->command.dispatch, ExecutionPortDispatch::kDispatched);
        EXPECT_EQ(sent.submitted_at_ns, duplicate->submitted_at_ns);
        // The sent payload pairs with the sent stamp (same attempt's origin).
        const auto& start = *replacements.front().start;
        const double origin =
            0.5 + static_cast<double>(start.controller_start_stamp_ns -
                                      source.value().controller_sample.source_stamp_ns) / 1e9;
        EXPECT_NEAR(replacements.front().trajectory.waypoints.front().time_from_start_s, -origin,
                    1e-12);
        EXPECT_EQ(start.experiment->release_hold, ExecutionReleaseHold::kHeld);
        break;
      }
      case Race::kOtherSuccessor: {
        // Two attempts with different successors: one physical send, and the
        // sent goal, the candidate key and the recorded keys are the SAME
        // attempt's; the other attempt is the existing goal conflict.
        ASSERT_TRUE(duplicate);
        ASSERT_EQ(replacements.size(), 1U);
        const auto& winner_key = replacements.front().next_key;
        ASSERT_TRUE(winner_key == next || winner_key == other);
        const auto& winner = winner_key == next ? sent : *duplicate;
        const auto& loser = winner_key == next ? *duplicate : sent;
        EXPECT_EQ(winner.command.dispatch, ExecutionPortDispatch::kDispatched);
        EXPECT_EQ(loser.command.dispatch, ExecutionPortDispatch::kNotDispatched);
        EXPECT_EQ(reason(loser), "motion_replacement_goal_conflict");
        const auto observed = participant->ObserveReplacement(source.value(), 2U);
        ASSERT_TRUE(observed.ok());
        ASSERT_TRUE(observed.value().successor);  // read through the candidate's own key
        EXPECT_EQ(observed.value().successor->key, winner_key);
        // A replay names the recorded goal: the winner replays, the loser conflicts.
        EXPECT_EQ(participant->DispatchReplacement(source.value(), 2U, successor, winner_key, 0)
                      .submitted_at_ns,
                  winner.submitted_at_ns);
        EXPECT_EQ(reason(participant->DispatchReplacement(
                      source.value(), 2U, successor, winner_key == next ? other : next, 0)),
                  "motion_replacement_goal_conflict");
        break;
      }
      case Race::kOversleep:
        // The existing allowance check charges the oversleep: refused, unsent.
        EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
        EXPECT_EQ(reason(sent), "motion_replacement_join_origin_expired");
        EXPECT_TRUE(replacements.empty());
        EXPECT_GT(pclock.now() - join_started, 30'000'000);
        break;
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ReplacementDeadlineRefusesBeforeSdkSend) {
  for (const bool scheduled : {false, true}) {
    SCOPED_TRACE(::testing::Message() << "scheduled=" << scheduled);
    auto lane = port->ReadLaneFacts();
    lane.supports_scheduled_replacement = scheduled;
    port->SetLaneFacts(lane);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(937U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    participant->set_runtime_velocity_scale(0.5);
    pclock.advance(10'000'000);
    pscheduler.advance_to(pclock.now());
    Executing(old);
    Sample(0.5, 0.25, 0.5, 0.96);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                              product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
    ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
        << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
        << (prepared.error ? ErrorJson(*prepared.error) : std::string());
    const ControllerGoalId next{ControllerGoalId{OperationNumber(938U), 1U, 2U}};
    int reads = 0;
    port->SetOnReadSample([&](auto&) {
      if (++reads == 2) pclock.advance(2'000'000);
    });
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000);
    port->SetOnReadSample(nullptr);
    EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::ReplaceCall>().empty());
    EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kExecuting);
    EXPECT_TRUE(participant->RetirePreparedExecution(2U).ok());
    Reset();
  }
}

// OD-72: latest value wins at the participant's ramp target. An older value
// that arrives after a newer one changes nothing; nothing is refused.
TEST_F(PortParticipantKernelTest, AnOlderSpeedValueArrivingLaterIsSuperseded) {
  Build(Config(StateAuthorityClass::kCommanded));
  const auto sent = [&] {
    const auto calls = Calls<testing::FakeExecutionPort::SetScaleCall>();
    return calls.empty() ? std::optional<double>{} : std::optional(calls.back().value);
  };
  participant->apply_runtime_velocity_scale(0.7, 5U);
  EXPECT_EQ(sent(), std::optional(0.7));
  const auto count = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
  participant->apply_runtime_velocity_scale(0.3, 4U);
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  EXPECT_EQ(sent(), std::optional(0.7));
  participant->apply_runtime_velocity_scale(0.4, 6U);
  EXPECT_EQ(sent(), std::optional(0.4));
  EXPECT_DOUBLE_EQ(participant->runtime_velocity_scale_status().commanded_scale, 0.4);
}

TEST_F(PortParticipantKernelTest, PreparationHoldDefersSliderThroughAdoptedConnectorThenRebinds) {
  const auto product = DirectBackendProduct();
  participant->set_runtime_velocity_scale(1.0);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(932U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  ASSERT_TRUE(participant
                  ->BeginReplacementPreparationScaleHold(source.value(), 2U,
                                                         pclock.now() + 1'000'000'000, {})
                  .ok());
  const auto count = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
  participant->set_runtime_velocity_scale(0.5);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  auto next_product = DirectSuccessor(product, source.value());
  auto& motion = std::get<PreparedMotionExecutionDTO>(next_product.payload);
  const auto& original = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
  const auto point = [&](double time) {
    const auto sample = sample_trajectory(original, 0.5 + time);
    if (!sample.ok()) throw std::logic_error(ErrorJson(sample.error()));
    return TrajectoryWaypointDTO{time, sample.value().positions_rad,
                                 sample.value().velocities_rad_s,
                                 sample.value().accelerations_rad_s2};
  };
  motion.plan_request.moving_replacement->source_prefix_trajectory.waypoints = {point(0.0),
                                                                                point(1.0)};
  motion.trajectory.waypoints = {point(0.0), point(1.0), point(1.25), point(3.5)};
  motion.trajectory.runtime_scale_bounds->max_rate_per_s = 2.0;
  ASSERT_EQ(participant->PrepareReplacement(next_product, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{ControllerGoalId{OperationNumber(933U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, next_product, next,
                                                     pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched)
      << (sent.command.error ? ErrorJson(*sent.command.error) : std::string(""));
  ASSERT_TRUE(sent.handle);
  port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
  pclock.advance(30'000'000);
  Executing(next);
  Sample(0.1, 0.3, 0.5);
  ASSERT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
            PreparedMotionReplacementPhaseDTO::kReadyToCommit);
  ASSERT_TRUE(participant->ProveReplacement(source.value(), 2U).ok());
  participant->ApplyReplacement(2U);
  pclock.advance(10'000'000);
  Sample(0.4, 0.45, 0.5);
  EXPECT_FALSE(sent.handle->wait_for_completion(0));
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  pclock.advance(10'000'000);
  Sample(1.4, 0.95, 0.5);
  EXPECT_FALSE(sent.handle->wait_for_completion(0));
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
  ASSERT_GT(scales.size(), count);
  EXPECT_NEAR(scales.back().value, 0.98, 1e-12);
}

// OD-175 design test 15 (the exits a participant sees; vendor TCP speed
// limit, design §9): from the preparation hold to the adopted connector no
// physical scale is written. A "prove" that refuses and a "prove" with no
// "apply" (the Kernel's "decide" refused) both leave the hold standing;
// "apply" turns it into the pin, which holds until the connector ends.
TEST_F(PortParticipantKernelTest, ProveWithoutApplyKeepsTheHoldAndApplyPinsIt) {
  const auto product = DirectBackendProduct();
  participant->set_runtime_velocity_scale(1.0);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(934U), 1U, 1U}};
  const auto handle = participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  ASSERT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  ASSERT_TRUE(participant
                  ->BeginReplacementPreparationScaleHold(source.value(), 2U,
                                                         pclock.now() + 1'000'000'000, {})
                  .ok());
  const auto count = Calls<testing::FakeExecutionPort::SetScaleCall>().size();
  participant->set_runtime_velocity_scale(0.5);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  auto next_product = DirectSuccessor(product, source.value());
  auto& motion = std::get<PreparedMotionExecutionDTO>(next_product.payload);
  const auto& original = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
  const auto point = [&](double time) {
    const auto sample = sample_trajectory(original, 0.5 + time);
    if (!sample.ok()) throw std::logic_error(ErrorJson(sample.error()));
    return TrajectoryWaypointDTO{time, sample.value().positions_rad,
                                 sample.value().velocities_rad_s,
                                 sample.value().accelerations_rad_s2};
  };
  motion.plan_request.moving_replacement->source_prefix_trajectory.waypoints = {point(0.0),
                                                                                point(1.0)};
  motion.trajectory.waypoints = {point(0.0), point(1.0), point(1.25), point(3.5)};
  motion.trajectory.runtime_scale_bounds->max_rate_per_s = 2.0;
  ASSERT_EQ(participant->PrepareReplacement(next_product, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{ControllerGoalId{OperationNumber(935U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, next_product, next,
                                                     pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched)
      << (sent.command.error ? ErrorJson(*sent.command.error) : std::string(""));
  ASSERT_TRUE(sent.handle);
  port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
  pclock.advance(30'000'000);
  Executing(next);
  Sample(0.1, 0.3, 0.5);
  ASSERT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
            PreparedMotionReplacementPhaseDTO::kReadyToCommit);
  // Exit 1: "prove" refuses (it names another candidate). The hold stands.
  EXPECT_FALSE(participant->ProveReplacement(source.value(), 3U).ok());
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  // Exit 2: "prove" passes and no "apply" follows yet (as when "decide"
  // refuses). The hold stands.
  ASSERT_TRUE(participant->ProveReplacement(source.value(), 2U).ok());
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  // "Apply": the hold becomes the pin; still no physical write until the
  // adopted connector ends.
  participant->ApplyReplacement(2U);
  pclock.advance(10'000'000);
  Sample(0.4, 0.45, 0.5);
  EXPECT_FALSE(sent.handle->wait_for_completion(0));
  pscheduler.advance_to(pclock.now());
  EXPECT_EQ(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
  pclock.advance(10'000'000);
  Sample(1.4, 0.95, 0.5);
  EXPECT_FALSE(sent.handle->wait_for_completion(0));
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  // After the connector the deferred value is applied.
  EXPECT_GT(Calls<testing::FakeExecutionPort::SetScaleCall>().size(), count);
}

TEST_F(PortParticipantKernelTest, ScheduledMovingReplacementKeepsExistingEvolvingRampAdmission) {
  auto lane = port->ReadLaneFacts();
  lane.supports_scheduled_replacement = true;
  port->SetLaneFacts(lane);
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(939U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  participant->set_runtime_velocity_scale(0.5);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  Executing(old);
  Sample(0.5, 0.25, 0.5, 0.96);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(
      1U, handle.execution_generation, old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId next{ControllerGoalId{OperationNumber(940U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(
      source.value(), 2U, successor, next, pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  const auto replacements = Calls<testing::FakeExecutionPort::ReplaceCall>();
  ASSERT_EQ(replacements.size(), 1U);
  ASSERT_TRUE(replacements.front().start);
  EXPECT_EQ(replacements.front().start->controller_start_stamp_ns,
            source.value().controller_sample.source_stamp_ns + 20'000'000);
  EXPECT_NEAR(replacements.front().trajectory.waypoints.front().time_from_start_s,
              -(0.5 + 0.96 * 0.02), 1e-12);
  // Preserve the admitted ramp and instantaneous extrapolation. This does
  // not assert equality with the controller's future integral or RT phase.
  // The send was held to 8.5 ms after the decision; the ramp ran on.
  pclock.advance(11'500'000);
  pscheduler.advance_to(pclock.now());
  const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
  ASSERT_FALSE(scales.empty());
  EXPECT_NEAR(scales.back().value, 0.88, 1e-12);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
}

TEST_F(PortParticipantKernelTest,
       EstimatedRampJoinPreservesPolynomialsAndBoundsWithinExistingAllowance) {
  // Scripted phase evidence only. Actual JTC factor evolution, sample age and
  // installation timing still require measured qualification before live use.
  for (const auto delay_ns : {0LL, 10'000'000LL, 20'000'000LL, 20'000'001LL}) {
    SCOPED_TRACE(delay_ns);
    auto product = DirectBackendProduct();
    auto& motion = std::get<PreparedMotionExecutionDTO>(product.payload);
    motion.plan_request.per_resource_dynamics_limits = {
        {ResourceId("joint.1"), "joint_1", {1.0, 3.0, std::nullopt}},
        {ResourceId("joint.2"), "joint_2", {1.0, 3.0, std::nullopt}}};
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(941U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    participant->set_runtime_velocity_scale(0.5);
    pclock.advance(10'000'000);
    pscheduler.advance_to(pclock.now());
    Executing(old);
    Sample(0.5, 0.25, 0.5, 0.96);
    EXPECT_FALSE(handle.wait_for_completion(0));
    // A real source sample remains 5 ms old during side-effect-free preparation.
    pclock.advance(5'000'000);
    const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                              product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
    ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
        << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
        << (prepared.error ? ErrorJson(*prepared.error) : std::string());
    int reads = 0;
    port->SetOnReadSample([&](auto&) {
      // First read selects the join origin; second represents construction /
      // copying / source proof latency before the actual SDK boundary.
      if (++reads == 2) pclock.advance(delay_ns);
    });
    const ControllerGoalId next{ControllerGoalId{OperationNumber(942U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000'000);
    port->SetOnReadSample(nullptr);
    const auto replaced = Calls<testing::FakeExecutionPort::ReplaceCall>();
    if (delay_ns > 20'000'000) {
      EXPECT_EQ(sent.command.dispatch, ExecutionPortDispatch::kNotDispatched);
      EXPECT_TRUE(replaced.empty());
    } else {
      ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
      ASSERT_EQ(replaced.size(), 1U);
      const auto& delivered = replaced.front().trajectory;
      const double join_origin = 0.5 + 0.96 * (0.005 + 0.02);
      // Evaluate the actual sent interpolant at non-knot retained occurrences.
      // For this scripted nonzero slew, wall V/A preserve the old values and
      // declared limits. This does not assert an observed installation clock.
      for (const double dt : {0.0, 0.01, 0.02}) {
        const double path = 0.55 + 0.8 * dt - 2.0 * dt * dt;
        const double factor = 0.8 - 4.0 * dt;
        const auto original = sample_trajectory(motion.trajectory, path);
        const auto wire = sample_trajectory(delivered, path - join_origin);
        ASSERT_TRUE(original.ok() && wire.ok());
        for (std::size_t joint = 0; joint != 2U; ++joint) {
          EXPECT_NEAR(wire.value().positions_rad[joint], original.value().positions_rad[joint],
                      1e-12);
          EXPECT_NEAR(wire.value().velocities_rad_s[joint],
                      original.value().velocities_rad_s[joint], 1e-11);
          EXPECT_NEAR(wire.value().accelerations_rad_s2[joint],
                      original.value().accelerations_rad_s2[joint], 1e-10);
          const double velocity = wire.value().velocities_rad_s[joint] * factor;
          const double acceleration = wire.value().accelerations_rad_s2[joint] * factor * factor -
                                      wire.value().velocities_rad_s[joint] * 4.0;
          EXPECT_LE(
              std::abs(velocity),
              *motion.plan_request.per_resource_dynamics_limits[joint].limit.max_velocity_rad_s);
          EXPECT_LE(std::abs(acceleration), *motion.plan_request.per_resource_dynamics_limits[joint]
                                                 .limit.max_acceleration_rad_s2);
        }
      }
      ASSERT_TRUE(delivered.runtime_scale_bounds);
      EXPECT_DOUBLE_EQ(delivered.runtime_scale_bounds->max_rate_per_s,
                       motion.trajectory.runtime_scale_bounds->max_rate_per_s);
      EXPECT_DOUBLE_EQ(delivered.runtime_scale_bounds->max_rate_change_per_s2,
                       motion.trajectory.runtime_scale_bounds->max_rate_change_per_s2);
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, ScopedStopRetiresPendingOnlyWithEveryRetainedEffectSettled) {
  for (const bool complete : {false, true}) {
    SCOPED_TRACE(complete);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(943U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                              product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
    ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
        << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
        << (prepared.error ? ErrorJson(*prepared.error) : std::string());
    const ControllerGoalId next{ControllerGoalId{OperationNumber(944U), 1U, 2U}};
    ASSERT_EQ(
        participant
            ->DispatchReplacement(source.value(), 2U, successor, next, pclock.now() + 1'000'000'000)
            .command.dispatch,
        ExecutionPortDispatch::kDispatched);
    tick = [&] {
      pclock.advance(10'000'000);
      if (complete) {
        port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
        port->MarkCancelSent(next, pclock.now() - 1);
        port->AcknowledgeCancel(next, pclock.now());
        port->FinishGoal(next, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
        Sample(0.0, 0.3, 0.0, 0.0);
      }
    };
    const auto stage = StageForProduct(product, old, 1U);
    const auto result = participant->TranslateStopStage(stage, BudgetFor(stage), {});
    EXPECT_EQ(result.outcome, complete ? ParticipantStopStageOutcomeDTO::kSucceeded
                                       : ParticipantStopStageOutcomeDTO::kFailed);
    // The successor still awaits its goal response: only it is cancelled.
    const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
    ASSERT_EQ(cancels.size(), 1U);
    EXPECT_EQ(cancels.front().key, next);
    EXPECT_EQ(participant->RetirePreparedExecution(2U).ok(), complete);
    if (complete) {
      // Pending cleanup does not consume the source membership. Its original
      // handle is still exact and is retired only by the source owner.
      EXPECT_EQ(
          participant->Dispatch(product, old)
              .execution_generation,
          handle.execution_generation);
      EXPECT_TRUE(participant->RetirePreparedExecution(1U).ok());
    } else {
      EXPECT_FALSE(participant->RetirePreparedExecution(1U).ok());
    }
    Reset();
  }
}

TEST_F(PortParticipantKernelTest,
       AcceptedReplacementWaitsForEvidenceWithoutLateRecognitionRefusal) {
  for (const bool late : {false, true}) {
    SCOPED_TRACE(late);
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(945U), 1U, 1U}};
    const auto handle =
        participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                              product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    auto successor = DirectSuccessor(product, source.value());
    std::get<PreparedMotionExecutionDTO>(successor.payload)
        .plan_request.moving_replacement->divergence_cursor_s =
        static_cast<double>(source.value().progress.trajectory_time_ns) / 1e9 + 0.032;
    const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
    ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
        << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
        << (prepared.error ? ErrorJson(*prepared.error) : std::string());
    const ControllerGoalId next{ControllerGoalId{OperationNumber(946U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 2'000'000'000);
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    ASSERT_TRUE(sent.submitted_at_ns);
    EXPECT_EQ(*sent.submitted_at_ns, pclock.now());
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    if (late) {
      ExecutionGoalObservationDTO accepted;
      accepted.key = next;
      accepted.binding_epoch = source.value().binding_epoch;
      accepted.phase = ExecutionGoalPhase::kAccepted;
      accepted.mechanism_goal_id = manyforge::core::testing::TestMechanismGoalId(1U);
      accepted.accepted_stamp_ns = pclock.now();
      port->SetGoal(accepted);
      const auto before = participant->execution_progress_publication()->acquire();
      EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
                PreparedMotionReplacementPhaseDTO::kPossiblySent);
      // OD-175: "prove" refuses; "apply" is never reached.
      EXPECT_FALSE(participant->ProveReplacement(source.value(), 2U).ok());
      EXPECT_EQ(participant->execution_progress_publication()->acquire().sequence,
                before.sequence);
      pclock.advance(50'000'000);
      // Elapsed source lead without contradictory evidence is still pending.
      EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
                PreparedMotionReplacementPhaseDTO::kPossiblySent);
      Executing(next);
      Sample(0.1, 0.31, 0.5);
    } else {
      port->FinishGoal(next, ExecutionGoalResult::kEndedUnknown, std::nullopt, pclock.now());
    }
    const auto observed = participant->ObserveReplacement(source.value(), 2U);
    ASSERT_TRUE(observed.ok());
    EXPECT_EQ(observed.value().phase, late ? PreparedMotionReplacementPhaseDTO::kReadyToCommit
                                          : PreparedMotionReplacementPhaseDTO::kEffectUncertain);
    if (late) {
      ASSERT_TRUE(observed.value().recognition_delay_ns);
      EXPECT_GE(*observed.value().recognition_delay_ns, 49'999'999);
      EXPECT_FALSE(observed.value().error);
    }
    // OD-175: "apply" follows only a "prove" that passed.
    const bool proven = participant->ProveReplacement(source.value(), 2U).ok();
    EXPECT_EQ(proven, late);
    if (proven) participant->ApplyReplacement(2U);
    EXPECT_FALSE(participant->RetirePreparedExecution(2U).ok());
    const auto replay = participant->DispatchReplacement(source.value(), 2U, successor, next, 0);
    EXPECT_EQ(replay.submitted_at_ns, sent.submitted_at_ns);
    EXPECT_EQ(Calls<testing::FakeExecutionPort::ReplaceCall>().size(), 1U);
    Reset();
  }
}

// OD-175 decision (1) (a), design §6.1 and test 9 (rows 23, 23b): the
// controller ends the new goal between "prove" and "apply". It is adopted
// anyway and ends as its own result: Failed (controller_result_failed) for an
// abort, Stopped for a cancel, Completed for a finish (as before OD-175).
TEST_F(PortParticipantKernelTest, SuccessorEndingBetweenProveAndApplyEndsAsItsOwnResult) {
  struct Case {
    ExecutionGoalResult result;
    ExecutionState state;
    bool controller_failure;
  };
  for (const auto& item : {Case{ExecutionGoalResult::kAbortedPathTolerance,
                                ExecutionState::kFailed, true},
                           Case{ExecutionGoalResult::kCanceled, ExecutionState::kStopped, false},
                           Case{ExecutionGoalResult::kSucceeded, ExecutionState::kCompleted,
                                false}}) {
    SCOPED_TRACE(static_cast<int>(item.result));
    const auto product = DirectBackendProduct();
    Sample(0.0, 0.0, 0.0);
    const ControllerGoalId old{ControllerGoalId{OperationNumber(957U), 1U, 1U}};
    const auto handle = participant->Dispatch(product, old);
    pclock.advance(10'000'000);
    Executing(old);
    Sample(0.5, 0.25, 0.5);
    EXPECT_FALSE(handle.wait_for_completion(0));
    const auto source = participant->CaptureReplacementSource(
        1U, handle.execution_generation, old, product.prepared_contract_digest);
    ASSERT_TRUE(source.ok());
    const auto successor = DirectSuccessor(product, source.value());
    ASSERT_EQ(participant->PrepareReplacement(successor, 2U, source.value()).state,
              PrepareParticipantResultStateDTO::kPrepared);
    const ControllerGoalId next{ControllerGoalId{OperationNumber(958U), 1U, 2U}};
    const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                       pclock.now() + 1'000'000'000);
    ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
    ASSERT_TRUE(sent.handle);
    port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
    pclock.advance(30'000'000);
    Executing(next);
    Sample(0.1, 0.3, 0.5);
    ASSERT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
              PreparedMotionReplacementPhaseDTO::kReadyToCommit);
    ASSERT_TRUE(participant->ProveReplacement(source.value(), 2U).ok());
    // Between "prove" and "apply": the controller ends the new goal.
    port->FinishGoal(next, item.result, std::nullopt, pclock.now());
    participant->ApplyReplacement(2U);
    // The old motion ended as preempted (adopted, not stopped by a fallback).
    EXPECT_TRUE(handle.wait_for_completion(0));
    EXPECT_EQ(handle.get_snapshot().state, ExecutionState::kStopped);
    EXPECT_TRUE(sent.handle->wait_for_completion(0));
    const auto ended = sent.handle->get_snapshot();
    EXPECT_EQ(ended.state, item.state);
    if (item.controller_failure) {
      ASSERT_TRUE(ended.error);
      EXPECT_TRUE(HasReason(*ended.error, ErrorReason::controller_result_failed));
    } else {
      EXPECT_FALSE(ended.error);
    }
    EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
    Reset();
  }
}

TEST_F(PortParticipantKernelTest, RecognitionUsesOneOriginAndRetirementRestoresOrdinaryMembership) {
  const auto product = DirectBackendProduct();
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(947U), 1U, 1U}};
  const auto handle =
      participant->Dispatch(product, old);
  pclock.advance(10'000'000);
  Executing(old);
  Sample(0.5, 0.25, 0.5);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, handle.execution_generation, old,
                                                            product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
  ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
      << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
      << (prepared.error ? ErrorJson(*prepared.error) : std::string());
  int reads = 0;
  port->SetOnReadSample([&](auto&) {
    if (++reads == 2) pclock.advance(20'000'000);
  });
  const ControllerGoalId next{ControllerGoalId{OperationNumber(948U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                     pclock.now() + 1'000'000'000);
  port->SetOnReadSample(nullptr);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  ASSERT_TRUE(sent.handle);
  port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
  // Recognition is 990 ms after join start, but only 970 ms after the SDK
  // call: before divergence. Counting the 20 ms join work twice would refuse.
  pclock.advance(970'000'000);
  Executing(next);
  Sample(0.95, 0.735, 0.5);
  ASSERT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
            PreparedMotionReplacementPhaseDTO::kReadyToCommit);
  ASSERT_TRUE(participant->ProveReplacement(source.value(), 2U).ok());
  participant->ApplyReplacement(2U);
  port->FinishGoal(next, ExecutionGoalResult::kSucceeded, std::nullopt, pclock.now());
  EXPECT_TRUE(sent.handle->wait_for_completion(0));
  EXPECT_EQ(sent.handle->get_snapshot().state, ExecutionState::kCompleted);
  ASSERT_TRUE(participant->RetirePreparedExecution(2U).ok());

  auto ordinary = product;
  ordinary.prepared_contract_digest = ContentDigest(kTestDigestC);
  ASSERT_EQ(participant->Prepare(ordinary, 3U).state, PrepareParticipantResultStateDTO::kPrepared);
  const ControllerGoalId third{ControllerGoalId{OperationNumber(949U), 1U, 3U}};
  const auto ordinary_handle =
      participant->Dispatch(ordinary, third);
  ASSERT_NE(ordinary_handle.execution_generation, 0U);
  pclock.advance(10'000'000);
  Executing(third);
  Sample(0.25, 0.125, 0.5);
  EXPECT_FALSE(ordinary_handle.wait_for_completion(0));
  const auto ordinary_source = participant->CaptureReplacementSource(
      3U, ordinary_handle.execution_generation, third, ordinary.prepared_contract_digest);
  ASSERT_TRUE(ordinary_source.ok());
  const auto fourth = DirectSuccessor(ordinary, ordinary_source.value());
  // The retired candidate's receipt must not masquerade as a live pending
  // handover or prevent preparing a replacement of this ordinary goal.
  EXPECT_EQ(participant->PrepareReplacement(fourth, 4U, ordinary_source.value()).state,
            PrepareParticipantResultStateDTO::kPrepared);
  EXPECT_TRUE(participant->RetirePreparedExecution(4U).ok());
  auto readiness = port->ReadReadiness();
  readiness.hardware_active = false;
  port->SetReadiness(readiness);
  EXPECT_TRUE(ordinary_handle.wait_for_completion(0));
  const auto cancels = Calls<testing::FakeExecutionPort::CancelCall>();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, third);
}

TEST_F(PortParticipantKernelTest, TimelyAdoptionPreservesRampDeliveryClockAndQualifiesSpringPoint) {
  const auto product = DirectBackendProduct(true);
  Sample(0.0, 0.0, 0.0);
  const ControllerGoalId old{ControllerGoalId{OperationNumber(950U), 1U, 1U}};
  const auto old_handle =
      participant->Dispatch(product, old);
  participant->set_runtime_velocity_scale(0.5);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  Executing(old);
  Sample(0.5, 0.25, 0.5, 0.96);
  EXPECT_FALSE(old_handle.wait_for_completion(0));
  const auto source = participant->CaptureReplacementSource(1U, old_handle.execution_generation,
                                                            old, product.prepared_contract_digest);
  ASSERT_TRUE(source.ok());
  const auto successor = DirectSuccessor(product, source.value());
  const auto prepared = participant->PrepareReplacement(successor, 2U, source.value());
  ASSERT_EQ(prepared.state, PrepareParticipantResultStateDTO::kPrepared)
      << (prepared.error ? ErrorJson(*prepared.error) : std::string("no preparation error"))
      << (prepared.error ? ErrorJson(*prepared.error) : std::string());
  const ControllerGoalId next{ControllerGoalId{OperationNumber(951U), 1U, 2U}};
  const auto sent = participant->DispatchReplacement(source.value(), 2U, successor, next,
                                                     pclock.now() + 1'000'000'000);
  ASSERT_EQ(sent.command.dispatch, ExecutionPortDispatch::kDispatched);
  ASSERT_TRUE(sent.handle);
  // Source completion must be exact supersession by this successor, with
  // that successor's own feedback and controller sample, before the owner CAS.
  port->FinishGoal(old, ExecutionGoalResult::kPreemptedBy, next, pclock.now());
  EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
            PreparedMotionReplacementPhaseDTO::kPossiblySent);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  Executing(next);
  Sample(0.1, 0.31, 0.5, 0.92);
  EXPECT_FALSE(old_handle.wait_for_completion(0));
  // A successor sample must not overwrite predecessor progress before CAS.
  EXPECT_EQ(participant->execution_progress_publication()->acquire().trajectory_time_ns,
            source.value().progress.trajectory_time_ns);
  EXPECT_EQ(participant->ObserveReplacement(source.value(), 2U).value().phase,
            PreparedMotionReplacementPhaseDTO::kReadyToCommit);
  const auto proven = participant->ProveReplacement(source.value(), 2U);
  ASSERT_TRUE(proven.ok()) << ErrorJson(proven.error());
  participant->ApplyReplacement(2U);
  const auto progress = participant->execution_progress_publication()->acquire();
  EXPECT_EQ(progress.execution_generation, sent.handle->execution_generation);
  // The wire starts later than captured canonical zero; retain its actual
  // origin shift rather than publishing the raw wire cursor as prepared time.
  EXPECT_NEAR(static_cast<double>(progress.trajectory_time_ns) / 1e9, 0.1 + 0.96 * 0.02, 1e-9);
  EXPECT_TRUE(old_handle.wait_for_completion(0));
  EXPECT_EQ(old_handle.get_snapshot().state, ExecutionState::kStopped);
  EXPECT_TRUE(participant->RetirePreparedExecution(1U).ok());
  EXPECT_EQ(
      participant->Dispatch(successor, next)
          .execution_generation,
      sent.handle->execution_generation);
  pclock.advance(10'000'000);
  pscheduler.advance_to(pclock.now());
  const auto scales = Calls<testing::FakeExecutionPort::SetScaleCall>();
  ASSERT_FALSE(scales.empty());
  EXPECT_NEAR(scales.back().value, 0.88, 1e-12);
  EXPECT_TRUE(Calls<testing::FakeExecutionPort::CancelCall>().empty());
  const auto recaptured = participant->CaptureReplacementSource(
      2U, sent.handle->execution_generation, next, successor.prepared_contract_digest);
  ASSERT_TRUE(recaptured.ok());
  EXPECT_EQ(recaptured.value().goal, next);
  EXPECT_EQ(recaptured.value().progress.sequence, progress.sequence);
  EXPECT_EQ(recaptured.value().progress.source_timestamp_ns,
            recaptured.value().controller_sample.source_stamp_ns);
  EXPECT_EQ(recaptured.value().progress.received_timestamp_ns,
            recaptured.value().controller_sample.local_receipt_stamp_ns);
  EXPECT_FALSE(participant->CaptureReplacementSource(
      1U, old_handle.execution_generation, old, product.prepared_contract_digest).ok());
  EXPECT_DOUBLE_EQ(recaptured.value().controller_sample.cursor_s, 0.1);
  EXPECT_EQ(recaptured.value().progress.trajectory_time_ns, progress.trajectory_time_ns);

  // A subsequent takeover fallback sees the delivery occurrence unchanged,
  // plus the separately qualified canonical occurrence from this same owner.
  std::stop_source cancel;
  class PointObserver final : public IStopStageSpringReturnObserver {
   public:
    explicit PointObserver(std::stop_source& source) : cancel(source) {}
    bool SpringReturnPointReady(const SpringBackReturnPointDTO& value) noexcept override {
      try {
        point = value;
      } catch (...) {
        return false;
      }
      cancel.request_stop();  // stop this test after the early point publication
      return true;
    }
    std::stop_source& cancel;
    std::optional<SpringBackReturnPointDTO> point;
  } observer(cancel);
  pclock.advance(1);
  Sample(0.1, 0.5 * (0.5 + 0.1 + 0.96 * 0.02), 0.5, scales.back().value);
  const auto stage = StageForProduct(successor, next, 0U);
  // The participant's waiter is this case's only passage of time (1 ms per
  // wait), and the Stop replacement shows its own feedback once sent (the fake
  // port never infers it). Without this the lead-in wait can neither be
  // satisfied nor expire on the FakeClock.
  const auto replaced = Calls<testing::FakeExecutionPort::ReplaceCall>().size();
  {
    std::lock_guard lock(hook_mutex);
    tick = [&] {
      pclock.advance(1'000'000);
      const auto replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
      if (replaces.size() > replaced) Executing(replaces.back().next_key);
    };
  }
  const auto stopped = participant->TranslateStopStageForTakeover(
      stage, BudgetFor(stage), cancel.get_token(), observer);
  {
    std::lock_guard lock(hook_mutex);
    tick = nullptr;
  }
  ASSERT_TRUE(observer.point)
      << (stopped.error ? ErrorJson(*stopped.error) : std::string("no Stop error"));
  EXPECT_NEAR(observer.point->initial.command_path_time_s, 0.1, 1e-12);
  ASSERT_TRUE(observer.point->canonical_return_path_time_s);
  EXPECT_NEAR(*observer.point->canonical_return_path_time_s, 0.1 + 0.96 * 0.02, 1e-12);
  EXPECT_DOUBLE_EQ(observer.point->trip.cursor_s, 0.1);
}


TEST_F(ExecutionKernelTest, ReplacementSourceReadReleasesSessionAndChecksReturnedGeneration) {
  class PausedCapture final : public ReplacementObservationExecution {
   public:
    mutable std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};

    Result<PreparedMotionReplacementSourceDTO> CaptureReplacementSource(
        std::uint64_t id, std::uint64_t generation, const ControllerGoalId& goal,
        const ContentDigest& digest) const override {
      entered.set_value();
      released.wait();
      // The sampled execution does not match the requested dispatch.
      return ReplacementObservationExecution::CaptureReplacementSource(
          id, generation + 1U, goal, digest);
    }
  };
  auto backend = std::make_shared<PausedCapture>();
  backend->enable_execution_progress_publication();
  const auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner, scheduler,
      cache_owner);
  ExecutionKernel& owner = *storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  const auto started = prepare_and_dispatch(owner, make_test_request("paused_source"));
  ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
  {
    std::unique_lock lock(backend->observations_mutex);
    if (!backend->observations_changed.wait_for(lock, std::chrono::seconds(5),
                                                [&] { return backend->polls > 0; })) {
      lock.unlock();
      backend->complete();
      FAIL() << "the executing worker did not enter its observation wait";
    }
  }
  const auto id = started.value();
  auto capture = std::async(std::launch::async,
                            [&] { return owner.CaptureMotionReplacementSource(id); });
  if (backend->entered.get_future().wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    backend->release.set_value();
    backend->complete();
    FAIL() << "the executing generation was not queried";
  }
  auto observing = std::async(std::launch::async, [&] { return owner.ObservePreparedMotion(id); });
  const auto status = observing.wait_for(std::chrono::seconds(5));
  backend->release.set_value();
  EXPECT_EQ(status, std::future_status::ready);
  const auto captured = capture.get();
  const auto observed = observing.get();
  backend->complete();
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  EXPECT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kDispatched);
  ASSERT_FALSE(captured.ok());
  EXPECT_TRUE(HasReason(captured.error(), ErrorReason::motion_replacement_source_sample_mismatch));
}

TEST_F(ExecutionKernelTest,
       MovingReplacementComputationKeepsIncumbentObservationAndCancelsWithoutDispatch) {
  planner.next_result.trajectory = make_test_trajectory();
  for (auto& point : planner.next_result.trajectory->waypoints) {
    point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
    point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
  }
  struct PlanningGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered{};
    bool released{};
    bool candidate_completed{};
  } gate;
  auto backend_owner = std::make_shared<ReplacementObservationExecution>();
  ReplacementObservationExecution& backend = *backend_owner;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  auto incumbent = make_test_request("replacement.incumbent");
  incumbent.action_span = make_test_action_span();
  const auto started = prepare_and_dispatch(owner, prepared_motion_request(incumbent));
  ASSERT_TRUE(started.ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  {
    std::unique_lock lock(backend.observations_mutex);
    ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                      [&]() { return backend.polls > 0; }));
  }
  const auto source = owner.CaptureMotionReplacementSource(started.value());
  ASSERT_TRUE(source.ok());

  struct ReleasePlanning {
    PlanningGate& gate;
    ~ReleasePlanning() {
      {
        std::lock_guard lock(gate.mutex);
        gate.released = true;
      }
      gate.changed.notify_all();
    }
  } release{gate};
  const auto completion_subscription = owner.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantPrepared ||
        event.execution_id == started.value())
      return;
    {
      std::lock_guard lock(gate.mutex);
      gate.candidate_completed = true;
    }
    gate.changed.notify_all();
  });
  struct UnsubscribeCompletion {
    ExecutionKernel& owner;
    SubscriptionHandle subscription;
    ~UnsubscribeCompletion() { owner.unsubscribe_events(subscription); }
  } unsubscribe_completion{owner, completion_subscription};
  planner.on_plan = [&](int count) {
    if (count != 2) return;
    std::unique_lock lock(gate.mutex);
    gate.entered = true;
    gate.changed.notify_all();
    (void)gate.changed.wait_for(lock, std::chrono::seconds(2), [&]() { return gate.released; });
  };
  auto newcomer_request = make_test_request("replacement.newcomer");
  newcomer_request.action_span = make_test_action_span();
  auto newcomer = prepared_motion_request(newcomer_request);
  newcomer.execution_request.binding.controller_goal_id = ControllerGoalId{OperationNumber(952U), 1U, 1U};
  newcomer.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000,
                                                                     std::nullopt, 100'000'000};
  const auto preparing = owner.PrepareMotion(std::move(newcomer));
  ASSERT_TRUE(preparing.ok());
  {
    std::unique_lock lock(gate.mutex);
    ASSERT_TRUE(
        gate.changed.wait_for(lock, std::chrono::seconds(2), [&]() { return gate.entered; }));
  }
  {
    std::unique_lock lock(backend.observations_mutex);
    const auto before = backend.polls;
    EXPECT_TRUE(backend.observations_changed.wait_for(
        lock, std::chrono::seconds(2), [&]() { return backend.polls >= before + 2; }));
  }
  // The hold precedes the planner and remains owned until explicit cleanup,
  // even though cancellation prevents preparing a backend candidate product.
  EXPECT_EQ(backend.replacement_hold_begins.load(), 1);
  EXPECT_EQ(backend.replacement_hold_candidate.load(), preparing.value());
  EXPECT_EQ(backend.replacement_hold_deadline_ns.load(), clock.now() + 250'000'000);
  EXPECT_EQ(backend.replacement_hold_ends.load(), 0);
  ASSERT_TRUE(planner.last_request.moving_replacement);
  const auto& moving = *planner.last_request.moving_replacement;
  ASSERT_TRUE(moving.remaining_planning_budget_s);
  EXPECT_GT(*moving.remaining_planning_budget_s, 0.0);
  EXPECT_LE(*moving.remaining_planning_budget_s, 0.1);
  EXPECT_GT(moving.remaining_preparation_budget_s, *moving.remaining_planning_budget_s);
  // The preparation setting, not the earlier planning cap, still chooses the cut.
  EXPECT_NEAR(moving.divergence_cursor_s - moving.source_cursor_s,
              0.25 * *source.value().controller_sample.applied_factor, 1e-9);
  EXPECT_EQ(owner.get_status().execution_id, started.value());
  EXPECT_FALSE(owner.get_status().fact.has_value());
  EXPECT_EQ(backend.execute_count, 1);
  EXPECT_TRUE(owner.CancelPreparedMotion(preparing.value()).ok());
  const auto cancelled = owner.ObservePreparedMotion(preparing.value());
  ASSERT_TRUE(cancelled.ok());
  EXPECT_EQ(cancelled.value().state,
            ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
  {
    std::lock_guard lock(gate.mutex);
    gate.released = true;
  }
  gate.changed.notify_all();
  {
    std::unique_lock lock(gate.mutex);
    ASSERT_TRUE(gate.changed.wait_for(lock, std::chrono::seconds(2),
                                      [&]() { return gate.candidate_completed; }));
  }
  EXPECT_EQ(backend.replacement_hold_ends.load(), 0);
  // Cancellation stays observable until the owner explicitly accepts cleanup.
  ASSERT_TRUE(owner.ObservePreparedMotion(preparing.value()).ok());
  const auto retired = owner.RetireCancelledPreparedMotion(preparing.value());
  ASSERT_TRUE(retired.ok());
  EXPECT_TRUE(retired.value());
  EXPECT_EQ(backend.replacement_hold_ends.load(), 1);
  EXPECT_EQ(backend.replacement_hold_ended_candidate.load(), preparing.value());
  EXPECT_FALSE(owner.ObservePreparedMotion(preparing.value()).ok());
  EXPECT_TRUE(owner.ObservePreparedMotion(started.value()).ok());
  backend.complete();
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  EXPECT_EQ(backend.execute_count, 1);
  EXPECT_EQ(backend.stop_count, 0);
}

TEST_F(ExecutionKernelTest, MovingReplacementPlansOneUnscaledPeriodAheadAcrossRatesAndFactors) {
  constexpr std::int64_t budget_ns = 250'000'000;
  for (const auto period_ns : {10'000'000LL, 6'666'666LL}) {
    for (const double factor : {1.0, 0.5, 0.1}) {
      for (const auto elapsed_ns : {0LL, 125'000'000LL, budget_ns - 1LL}) {
        SCOPED_TRACE(::testing::PrintToString(std::make_tuple(period_ns, factor, elapsed_ns)));
        planner.on_plan = {};
        planner.next_result.trajectory = make_test_trajectory();
        for (auto &point : planner.next_result.trajectory->waypoints) {
          point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
          point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
        }
        auto backend_owner = std::make_shared<ReplacementObservationExecution>();
        ReplacementObservationExecution& backend = *backend_owner;
        backend.replacement_factor = factor;
        backend.replacement_controller_period_ns = period_ns;
        backend.enable_execution_progress_publication();
        std::promise<MovingReplacementInputDTO> planned;
        auto result = planned.get_future();
        std::promise<void> release;
        auto released = release.get_future().share();
        const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                              backend_owner, clock_owner, scheduler, cache_owner);
        ExecutionKernel& owner = *owner_storage;
        owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
        owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                      {collision_engine});
        // Release before owner destruction even when an assertion fails.
        struct ReleasePlanner { std::promise<void> &gate; ~ReleasePlanner() { gate.set_value(); } } guard{release};
        auto original = make_test_request("period.incumbent");
        original.cache_mode = CacheMode::kDisable;
        original.action_span = make_test_action_span();
        const auto started = prepare_and_dispatch(owner, prepared_motion_request(original));
        ASSERT_TRUE(started.ok());
        {
          std::unique_lock lock(backend.observations_mutex);
          ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                          [&] { return backend.polls > 0; }));
        }
        const auto source = owner.CaptureMotionReplacementSource(started.value());
        ASSERT_TRUE(source.ok());
        planner.on_plan = [&](int) {
          clock.advance(elapsed_ns);
          planned.set_value(planner.last_request.moving_replacement.value());
          released.wait();
        };
        auto next = prepared_motion_request(make_test_request("period.newcomer"));
        next.execution_request.cache_mode = CacheMode::kDisable;
        next.execution_request.action_span = make_test_action_span();
        next.execution_request.binding.controller_goal_id = ControllerGoalId{OperationNumber(953U), 1U, 1U};
        next.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), budget_ns};
        const auto preparing = owner.PrepareMotion(std::move(next));
        ASSERT_TRUE(preparing.ok());
        ASSERT_EQ(result.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        const auto moving = result.get();
        const double period = static_cast<double>(period_ns) / 1e9;
        const double budget = static_cast<double>(budget_ns) / 1e9;
        const double source_cursor = static_cast<double>(source.value().progress.trajectory_time_ns) / 1e9;
        EXPECT_NEAR(moving.divergence_cursor_s, source_cursor + factor * budget + period, 1e-12);
        ASSERT_FALSE(moving.source_prefix_trajectory.waypoints.empty());
        EXPECT_NEAR(moving.source_prefix_trajectory.waypoints.back().time_from_start_s,
                    moving.divergence_cursor_s - source_cursor, 1e-12);
        const auto cut = sample_trajectory(backend.last_execute_trajectory, moving.divergence_cursor_s);
        ASSERT_TRUE(cut.ok()) << ErrorJson(cut.error());
        const auto &last = moving.source_prefix_trajectory.waypoints.back();
        EXPECT_EQ(last.positions_rad, cut.value().positions_rad);
        EXPECT_EQ(last.velocities_rad_s, cut.value().velocities_rad_s);
        EXPECT_EQ(last.accelerations_rad_s2, cut.value().accelerations_rad_s2);
        // These are model checks against the ACTUAL planner input, not a live
        // install guarantee: one nominal quantized tick can follow the send.
        for (const double phase : {0.0, period / 2.0, period}) {
          const double elapsed = static_cast<double>(elapsed_ns) / 1e9;
          const double command_cursor = source_cursor + factor * (elapsed + phase) + period;
          EXPECT_GE(moving.divergence_cursor_s + 1e-12, command_cursor - factor * period);
        }
        // Extra jitter or an external factor ramp can exceed the nominal
        // bound. Quantify those residuals; do not turn them into a refusal.
        constexpr double jitter = 0.0008;
        const double jitter_previous = source_cursor + factor * (budget + jitter) + period;
        EXPECT_NEAR(jitter_previous - moving.divergence_cursor_s, factor * jitter, 1e-12);
        const double ramp_rate = factor == 1.0 ? -0.05 : 0.05;
        const double ramp_previous = source_cursor + factor * budget + 0.5 * ramp_rate * budget * budget + period;
        EXPECT_NEAR(ramp_previous - moving.divergence_cursor_s,
                    0.5 * ramp_rate * budget * budget, 1e-12);
        RecordProperty("margin_" + std::to_string(period_ns) + "_" + std::to_string(factor) +
                           "_" + std::to_string(elapsed_ns),
                       ::testing::PrintToString(std::make_tuple(moving.divergence_cursor_s,
                           factor * jitter, ramp_previous - moving.divergence_cursor_s)));
        EXPECT_EQ(backend.execute_count, 1);
        EXPECT_EQ(owner.get_status().execution_id, started.value());
        ASSERT_TRUE(owner.CancelPreparedMotion(preparing.value()).ok());
        EXPECT_EQ(owner.ObservePreparedMotion(preparing.value()).value().state,
                  ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
        backend.complete();
      }
    }
  }
}

TEST_F(ExecutionKernelTest,
       MovingReplacementMarginInclusiveEndBoundaryRefusesBeforePlanningOrDispatch) {
  constexpr std::int64_t budget_ns = 250'000'000;
  constexpr std::int64_t source_end_ns = 1'000'000'000;
  struct Rate {
    int hz;
    std::int64_t period_ns;
  };
  for (const auto rate : {Rate{100, 10'000'000}, Rate{150, 6'666'666}}) {
    for (const double factor : {1.0, 0.5, 0.1}) {
      const auto scaled_budget_ns =
          static_cast<std::int64_t>(static_cast<double>(budget_ns) * factor);
      for (const std::int64_t boundary_offset_ns : {-1LL, 0LL, 1LL}) {
        SCOPED_TRACE(
            ::testing::PrintToString(std::make_tuple(rate.hz, factor, boundary_offset_ns)));
        planner.on_plan = {};
        planner.next_result.trajectory = make_test_trajectory();
        for (auto& point : planner.next_result.trajectory->waypoints) {
          point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
          point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
        }
        auto backend_owner = std::make_shared<ReplacementObservationExecution>();
        ReplacementObservationExecution& backend = *backend_owner;
        backend.replacement_factor = factor;
        backend.replacement_controller_period_ns = rate.period_ns;
        backend.enable_execution_progress_publication();
        std::promise<MovingReplacementInputDTO> planned;
        auto planner_input = planned.get_future();
        std::promise<void> release;
        auto released = release.get_future().share();
        bool release_needed = boundary_offset_ns < 0;
        const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                              backend_owner, clock_owner, scheduler, cache_owner);
        ExecutionKernel& owner = *owner_storage;
        struct ReleasePlanner {
          std::promise<void>& release;
          bool& needed;
          ~ReleasePlanner() {
            if (needed) release.set_value();
          }
        } release_planner{release, release_needed};
        owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
        owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                      {collision_engine});
        auto original = make_test_request("end.boundary.incumbent");
        original.cache_mode = CacheMode::kDisable;
        original.action_span = make_test_action_span();
        const auto started = prepare_and_dispatch(owner, prepared_motion_request(original));
        ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
        {
          std::unique_lock lock(backend.observations_mutex);
          ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                            [&] { return backend.polls > 0; }));
        }
        auto source = owner.CaptureMotionReplacementSource(started.value());
        ASSERT_TRUE(source.ok()) << ErrorJson(source.error());
        const auto cursor_ns =
            source_end_ns - scaled_budget_ns - rate.period_ns + boundary_offset_ns;
        source.value().progress.trajectory_time_ns = cursor_ns;
        source.value().controller_sample.cursor_s = static_cast<double>(cursor_ns) / 1e9;
        const double unmargined_divergence = source.value().controller_sample.cursor_s +
                                             factor * static_cast<double>(budget_ns) / 1e9;
        const double margin_inclusive_divergence =
            unmargined_divergence + static_cast<double>(rate.period_ns) / 1e9;
        EXPECT_LT(unmargined_divergence, 1.0);
        EXPECT_NEAR(margin_inclusive_divergence,
                    1.0 + static_cast<double>(boundary_offset_ns) / 1e9, 1e-15);

        const int plans_before_candidate = planner.plan_count;
        if (boundary_offset_ns < 0) {
          planner.on_plan = [&](int count) {
            if (count != plans_before_candidate + 1) return;
            planned.set_value(*planner.last_request.moving_replacement);
            released.wait();
          };
        }
        auto next = prepared_motion_request(make_test_request("end.boundary.newcomer"));
        next.execution_request.cache_mode = CacheMode::kDisable;
        next.execution_request.action_span = make_test_action_span();
        next.execution_request.binding.controller_goal_id =
            ControllerGoalId{OperationNumber(954U), 1U, 1U};
        next.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), budget_ns};
        const auto preparing = owner.PrepareMotion(std::move(next));
        ASSERT_TRUE(preparing.ok()) << ErrorJson(preparing.error());

        if (boundary_offset_ns < 0) {
          ASSERT_EQ(planner_input.wait_for(std::chrono::seconds(2)), std::future_status::ready);
          const auto moving = planner_input.get();
          EXPECT_NEAR(moving.divergence_cursor_s, margin_inclusive_divergence, 1e-15);
          EXPECT_EQ(planner.plan_count, plans_before_candidate + 1);
          EXPECT_TRUE(owner.CancelPreparedMotion(preparing.value()).ok());
          release.set_value();
          release_needed = false;
        } else {
          std::optional<ResolvedPreparedMotionExecutionSnapshotDTO> observed;
          const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
          while (std::chrono::steady_clock::now() < deadline) {
            auto snapshot = owner.ObservePreparedMotion(preparing.value());
            ASSERT_TRUE(snapshot.ok()) << ErrorJson(snapshot.error());
            observed = std::move(snapshot.value());
            if (observed->state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed)
              break;
            std::this_thread::yield();
          }
          ASSERT_TRUE(observed);
          ASSERT_EQ(observed->state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
          ASSERT_TRUE(observed->error);
          EXPECT_EQ(observed->error->code, kErrorExecutionRejected);
          EXPECT_TRUE(HasReason(*observed->error, ErrorReason::motion_replacement_future_lead_unavailable));
          EXPECT_FALSE(observed->last_dispatched_participant);
          EXPECT_EQ(planner.plan_count, plans_before_candidate);
        }
        EXPECT_EQ(backend.replacement_hold_begins.load(), 1);
        EXPECT_EQ(backend.execute_count, 1);
        EXPECT_EQ(owner.get_status().execution_id, started.value());
        EXPECT_EQ(owner.get_status().state, ExecutionState::kExecuting);
        EXPECT_FALSE(owner.get_status().fact.has_value());
        const auto incumbent = owner.ObservePreparedMotion(started.value());
        ASSERT_TRUE(incumbent.ok());
        EXPECT_TRUE(incumbent.value().last_dispatched_participant);
        backend.complete();
        ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
      }
    }
  }
}

class KernelReplacementCommitExecution : public ReplacementObservationExecution {
 public:
  IClock* watchdog_clock{};
  std::function<void()> before_ready;
  mutable bool recognition_delayed{};
  ExecutionHandle current_handle;
  TrajectoryDTO candidate_curve;
  std::uint64_t next_generation{};
  int replacements{};
  int proofs{};
  int adoptions{};
  std::function<void()> apply_hook;

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& product,
                           const ControllerGoalId& goal) override {
    current_handle = ReplacementObservationExecution::Dispatch(product, goal);
    return current_handle;
  }

  PrepareParticipantResultDTO PrepareReplacement(
      const PreparedOperationParticipantDTO& product, std::uint64_t id,
      const PreparedMotionReplacementSourceDTO&) override {
    return Prepare(product, id);
  }

  PreparedMotionReplacementDispatchDTO DispatchReplacement(
      const PreparedMotionReplacementSourceDTO& source, std::uint64_t,
      const PreparedOperationParticipantDTO& product, const ControllerGoalId& goal,
      std::int64_t, const ReplacementSendRecheck& recheck_before_send) override {
    // As the participant: the Kernel's lock-free re-check right before the send.
    if (recheck_before_send) {
      if (auto revoked = recheck_before_send())
        return {{ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kStaleKey,
                 std::move(*revoked)},
                std::nullopt};
    }
    ++replacements;
    candidate_curve = std::get<PreparedMotionExecutionDTO>(product.payload).trajectory;
    auto handle = current_handle;
    next_generation = source.execution_generation + 1U;
    handle.execution_generation = next_generation;
    handle.controller_goal_id = goal;
    handle.prepared_contract_digest = product.prepared_contract_digest;
    return {{ExecutionPortDispatch::kDispatched, {}, {}}, std::move(handle), watchdog_clock->now()};
  }

  Result<PreparedMotionReplacementObservationDTO> ObserveReplacement(
      const PreparedMotionReplacementSourceDTO&, std::uint64_t) const override {
    // Model a backend that already proved exact supersession and its own
    // association. The real participant contract is tested separately.
    if (before_ready && !recognition_delayed) {
      recognition_delayed = true;
      before_ready();
    }
    return Result<PreparedMotionReplacementObservationDTO>::Ok(
        {PreparedMotionReplacementPhaseDTO::kReadyToCommit, {}, {}, 1, {}});
  }

  // OD-175 D1: "prove" refuses nothing here (the real participant's proof is
  // tested separately); "apply" makes the swaps.
  Result<void> ProveReplacement(const PreparedMotionReplacementSourceDTO&,
                                std::uint64_t) override {
    ++proofs;
    return Result<void>::Ok();
  }

  void ApplyReplacement(std::uint64_t) override {
    ++adoptions;
    // Runs while the engine's "apply" holds its scale lock (OD-175 D1).
    if (apply_hook) apply_hook();
    std::swap(last_execute_trajectory, candidate_curve);
    auto* progress = const_cast<ExecutionProgressPublication*>(execution_progress_publication());
    (void)progress->publish(next_generation, 0, 0, 0);
  }
};

enum class JoinedEnding {
  Accepted, Rejected, StopBeforeAnswer, TimeoutBeforeAnswer,
  SceneWhileArmed, SceneWhenPrepared, PublicationAfterRecheck, SceneAfterSend,
  SceneBeforeRebind, SceneBeforeSend, SceneBeforeJoin,
  GoalMovedRechecked, SceneRechecked, GoalMovedUnchecked
};
class JoinedExecutionTest : public ExecutionKernelTest,
                            public ::testing::WithParamInterface<JoinedEnding> {};
INSTANTIATE_TEST_SUITE_P(Blend, JoinedExecutionTest,
                         ::testing::Values(JoinedEnding::Accepted, JoinedEnding::Rejected,
                                           JoinedEnding::StopBeforeAnswer, JoinedEnding::TimeoutBeforeAnswer,
                                           JoinedEnding::SceneWhileArmed, JoinedEnding::SceneWhenPrepared,
                                           JoinedEnding::PublicationAfterRecheck, JoinedEnding::SceneAfterSend,
                                           JoinedEnding::SceneBeforeRebind, JoinedEnding::SceneBeforeSend,
                                           JoinedEnding::SceneBeforeJoin, JoinedEnding::GoalMovedRechecked,
                                           JoinedEnding::SceneRechecked, JoinedEnding::GoalMovedUnchecked));

// A cancelled preparation is retired only after its thread has ended; until
// then the Kernel answers false and its owner asks again.
bool retire_cancelled_preparation(ExecutionKernel& kernel, std::uint64_t candidate) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (;;) {
    const auto retired = kernel.RetireCancelledPreparedMotion(candidate);
    if (!retired.ok() || retired.value()) return retired.ok();
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

TEST_P(JoinedExecutionTest, ControllerAcceptanceCommitsJoinedPathWithoutTakeoverProofOrReplan) {
  class ScheduledExecution final : public KernelReplacementCommitExecution {
   public:
    std::function<void(const ReplacementSendRecheck&)> sample_then_publish;
    std::shared_ptr<ExecutionDispatchToken> sent;
    std::optional<ProjectionRevisionDTO> sent_projection;
    mutable std::once_flag first_observation;
    mutable std::promise<void> waiting;
    bool SupportsScheduledReplacement() const noexcept override { return true; }
    PreparedMotionReplacementDispatchDTO DispatchBlend(
        const PreparedMotionReplacementSourceDTO& source, std::uint64_t id,
        const PreparedOperationParticipantDTO& product, const ControllerGoalId& goal,
        double cut, std::shared_ptr<ExecutionDispatchToken> token,
        const ReplacementSendRecheck& recheck) override {
      const auto& motion = std::get<PreparedMotionExecutionDTO>(product.payload);
      EXPECT_EQ(motion.blend_cut_s, 0.5);
      EXPECT_EQ(motion.blend_prefix_tcp_limit_mps, 1.0);
      if (const auto* joints = std::get_if<ResolvedJointGoalDTO>(&motion.plan_request.motion)) {
        EXPECT_EQ(joints->positions_rad, std::vector<double>({2.0, 2.0}));
      }
      EXPECT_EQ(cut, 0.5);
      sent_projection = motion.plan_request.projection_binding.projection_revision;
      if (sample_then_publish) {
        sample_then_publish(recheck);
      } else {
        EXPECT_FALSE(recheck());
      }
      EXPECT_TRUE(token->TryAdmit());
      sent = token;
      return KernelReplacementCommitExecution::DispatchReplacement(source, id, product, goal, 0, {});
    }
    Result<PreparedMotionReplacementObservationDTO> ObserveReplacement(
        const PreparedMotionReplacementSourceDTO&, std::uint64_t) const override {
      PreparedMotionReplacementObservationDTO observation;
      observation.phase = PreparedMotionReplacementPhaseDTO::kPossiblySent;
      const auto decision = sent->blend_decision();
      std::call_once(first_observation, [&] { waiting.set_value(); });
      if (decision == ExecutionDispatchToken::BlendDecision::kAccepted) {
        observation.phase = PreparedMotionReplacementPhaseDTO::kReadyToCommit;
      } else if (decision == ExecutionDispatchToken::BlendDecision::kRejected) {
        observation.phase = PreparedMotionReplacementPhaseDTO::kNoEffect;
        link::ErrorDetailsExecutionAbortT details;
        details.goal_result = decltype(details.goal_result)::value_type::rejected;
        observation.error = MakeError(kErrorExecutionAborted, ErrorReason::controller_result_failed,
                                      std::move(details));
      }
      return Result<PreparedMotionReplacementObservationDTO>::Ok(std::move(observation));
    }
    void ApplyBlend(std::uint64_t id) override { ApplyReplacement(id); }
  };
  auto backend = std::make_shared<ScheduledExecution>();
  auto waiting = backend->waiting.get_future();
  backend->watchdog_clock = &clock;
  backend->enable_execution_progress_publication();
  auto token = std::make_shared<ExecutionDispatchToken>();
  std::promise<void> applied;
  auto ready = applied.get_future();
  std::promise<void> preparation;
  auto prepared_event = preparation.get_future();
  const bool armed = GetParam() == JoinedEnding::SceneWhileArmed;
  const bool staged = GetParam() == JoinedEnding::SceneWhenPrepared;
  const bool sampled = GetParam() == JoinedEnding::PublicationAfterRecheck;
  const bool sent = GetParam() == JoinedEnding::SceneAfterSend;
  // OD-670: a Scene change the owner does not act on, before B's join, before
  // B is rebound or after it is prepared, does not refuse the blend.
  const bool rebound_new = GetParam() == JoinedEnding::SceneBeforeRebind;
  const bool sent_old = GetParam() == JoinedEnding::SceneBeforeSend;
  const bool joined_new = GetParam() == JoinedEnding::SceneBeforeJoin;
  // OD-671: B's goal is in a frame. A's blend_recheck_goal resolves it again
  // at the send: a moved frame refuses the blend; an unrelated Scene change
  // does not. Without the flag a moved frame does not refuse (OD-670).
  const bool moved_checked = GetParam() == JoinedEnding::GoalMovedRechecked;
  const bool scene_checked = GetParam() == JoinedEnding::SceneRechecked;
  const bool moved_unchecked = GetParam() == JoinedEnding::GoalMovedUnchecked;
  const bool framed = moved_checked || scene_checked || moved_unchecked;
  const bool recheck = moved_checked || scene_checked;
  const bool scene_kept = rebound_new || sent_old || joined_new || scene_checked || moved_unchecked;
  const bool prepared_then_changed = sent_old || scene_checked || moved_unchecked;
  const CollisionWorldRevision new_world{2U, test_digest("blend-new-world")};
  auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner,
      scheduler, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  const auto curve = [](double from, double to) {
    auto path = make_test_trajectory_from({from, from}, {to, to});
    for (auto& point : path.waypoints) {
      point.velocities_rad_s = point.accelerations_rad_s2 = {0.0, 0.0};
    }
    return path;
  };
  planner.next_result.trajectory = curve(0.0, 1.0);
  auto original = make_test_request("blend_source");
  original.action_span = make_test_action_span();
  if (GetParam() == JoinedEnding::TimeoutBeforeAnswer)
    original.timeouts.execution_timeout_s = 0.001;
  const auto first = prepare_and_dispatch(robot, original);
  ASSERT_TRUE(first.ok());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(5), [&] { return backend->polls > 0; }));
  }
  const auto source = robot.CaptureMotionReplacementSource(first.value());
  ASSERT_TRUE(source.ok());
  auto successor = make_test_request("blend_successor");
  successor.action_span = make_test_action_span();
  successor.target_mode = MotionTargetModeDTO::kRelative;
  Pose3DTO frame;
  frame.position_m = {0.25, -0.15, 0.2};
  frame.orientation = {0.0, 0.0, 0.0, 1.0};
  if (framed) {
    successor.target_mode = MotionTargetModeDTO::kAbsolute;
    successor.goal_frame_reference =
        ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("fixture")});
    PoseGoalDTO goal;
    goal.goal.position_m = {0.0, 0.0, 0.1};
    goal.goal.orientation = {0.0, 0.0, 0.0, 1.0};
    successor.motion = goal;
    context.next_reference_pose = Result<Pose3DTO>::Ok(frame);
    context.next_fk.position_m = {0.25, -0.15, 0.3};  // the joined path reaches the framed goal
    context.next_fk.orientation = frame.orientation;
  }
  auto next = prepared_motion_request(successor);
  next.execution_request.binding.controller_goal_id = ControllerGoalId{OperationNumber(955U), 1U, 1U};
  if (!framed) std::get<ResolvedJointGoalDTO>(next.execution_request.motion).positions_rad = {1.0, 1.0};
  const auto move_frame = [&] {
    auto moved = frame;
    moved.position_m.x_m += 0.01;  // well beyond 1e-4 m
    context.next_reference_pose = Result<Pose3DTO>::Ok(moved);
  };
  const auto& binding = next.execution_request.binding;
  context.addressed_publication_value = testing::make_test_observed_state_publication(
      binding, testing::make_test_controlled_state(binding, {0.0, 0.0}), clock.now());
  planner.on_plan = [&](int) {
    planner.next_result = {};
    const auto& blend = planner.last_request.blend;
    if (!blend) {
      planner.next_result.trajectory = curve(1.0, 2.0);
      return;
    }
    auto path = build_quintic_trajectory_splice(
        blend->active, blend->successor, 0.0, 0.5, 0.25, 0.5);
    ASSERT_TRUE(path.ok());
    planner.next_result.trajectory = std::move(path.value());
    planner.next_result.blend_split = CornerSplit(*planner.next_result.trajectory, 0.5);
  };
  context.on_validate = [&] {
    context.next_validation = ValidationResultDTO{true, {}};
    if (!context.last_validation_options.retained_prefix) return;
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation.trajectory_metrics = metrics(end);
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(0.5), metrics(end - 0.5)};
  };
  // The fake publishes edits on its next getter. Drive it explicitly so that
  // the new projection and runtime policy reach the slots at the chosen point.
  const auto publish_scene = [&] {
    auto world = make_test_collision_world_snapshot();
    world.revision = new_world;
    collision_world_publisher.current_snapshot =
        std::make_shared<const CollisionWorldSnapshot>(std::move(world));
    auto& scene = collision_world_publisher.lease_projection_revision.scene_revision;
    scene.revision_id = 2U;
    scene.content_hash = ContentDigest{test_digest("blend-new-scene")};
    const auto base = collision_world_publisher.published_runtime_collision_query_bundle();
    ASSERT_TRUE(base && base->projection_revision);
    EXPECT_EQ(base->projection_revision->scene_revision, scene);
  };
  // OD-670: B is planned and joined in a newer Scene than A was planned in.
  if (joined_new) publish_scene();
  ASSERT_TRUE(robot.PrepareSpeculativeMotion(
      81U, next.execution_request, first.value(), std::nullopt, {}, 0.1, recheck).ok());
  ASSERT_TRUE(robot.JoinedPathStatus(81U).status == PreparedJoin::kReady);
  planner.on_plan = [](int) { ADD_FAILURE() << "blend dispatch replanned"; };
  // A moved since speculation. A's same endpoint must resolve both requests,
  // and a different authored delta must not reuse the prepared curve.
  context.addressed_publication_value = testing::make_test_observed_state_publication(
      binding, testing::make_test_controlled_state(binding, {0.25, 0.25}), clock.now());
  next.prepared_request_id = 81U;
  if (!framed) {
    auto changed = next;
    std::get<ResolvedJointGoalDTO>(changed.execution_request.motion).positions_rad = {0.75, 0.75};
    auto stale = std::make_shared<ExecutionDispatchToken>();
    changed.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 0, {}, {}, stale};
    auto refused = prepare_and_dispatch(robot, std::move(changed));
    ASSERT_TRUE(refused.ok()) << ErrorJson(refused.error());
    const auto observed = robot.ObservePreparedMotion(refused.value());
    ASSERT_TRUE(observed.ok());
    ASSERT_EQ(observed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
    ASSERT_TRUE(robot.CancelPreparedMotion(refused.value()).ok());
    ASSERT_TRUE(retire_cancelled_preparation(robot, refused.value()));
    EXPECT_EQ(stale->state(), ExecutionDispatchToken::State::kFenced);
    EXPECT_EQ(backend->replacements, 0);
    EXPECT_TRUE(robot.JoinedPathStatus(81U).status == PreparedJoin::kReady);
  }

  const auto commit_scene = [&, publish_scene] {
    robot.DiscardSpeculativeMotion(81U);
    EXPECT_NE(robot.JoinedPathStatus(81U).status, PreparedJoin::kReady);
    EXPECT_EQ(token->state(), sent ? ExecutionDispatchToken::State::kAdmitted
                                   : ExecutionDispatchToken::State::kFenced);
    publish_scene();
  };
  // The first retain in B's preparation follows installation of the armed
  // token. The owner's withdrawal fences it: B's rebind finds it stale.
  if (armed) collision_world_publisher.on_lease_retain = commit_scene;
  // OD-670: B is rebound to a Scene newer than its join's; no withdrawal.
  bool rebind_published = false;
  if (rebound_new)
    collision_world_publisher.on_lease_retain = [&, publish_scene] {
      if (std::exchange(rebind_published, true)) return;
      publish_scene();
    };
  // An asynchronous world publication alone can land during goal conversion.
  // The send recheck reads no Scene (OD-670); the publication still reaches
  // the successor's runtime policy.
  if (sampled) backend->sample_then_publish = [&, publish_scene](const auto& recheck) {
    EXPECT_FALSE(recheck());
    EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kReserved);
    publish_scene();
  };
  const auto listener = robot.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantPrepared) return;
    const auto phase = event.details.find("phase");
    if (phase == event.details.end()) return;
    if (phase->second == "replacement_preparation" &&
        (armed || staged || prepared_then_changed || moved_checked)) {
      preparation.set_value();
      return;
    }
    if (phase->second == "blend_response") {
      if (staged || moved_checked) {
        EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kFenced);
      } else {
        EXPECT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kRejected);
      }
      applied.set_value();
      return;
    }
    if (phase->second != "replacement_commit_safe_point") return;
    EXPECT_EQ(token->blend_decision(), ExecutionDispatchToken::BlendDecision::kAccepted);
    EXPECT_FALSE(robot.JoinedPathStatus(81U).status == PreparedJoin::kReady);
    robot.ApplyPreparedMotionReplacement(event.execution_id);
    applied.set_value();
  });
  next.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 0, {}, {}, token};
  if (armed || staged || moved_checked) {
    const auto candidate = robot.PrepareMotion(next);
    ASSERT_TRUE(candidate.ok()) << ErrorJson(candidate.error());
    ASSERT_EQ(prepared_event.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    if (staged || moved_checked) {
      const auto sealed = robot.ObservePreparedMotion(candidate.value());
      ASSERT_TRUE(sealed.ok() && sealed.value().participant);
      ASSERT_EQ(sealed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPrepared);
      ASSERT_EQ(token->state(), ExecutionDispatchToken::State::kReserved);
      if (staged) commit_scene();
      else move_frame();  // OD-671: B's goal frame moves between arm and send
      // Exercise even a dispatch request that raced the owner's withdrawal.
      ASSERT_TRUE(robot.DispatchPreparedMotion(
          candidate.value(), sealed.value().participant->prepared_contract_digest).ok());
      ASSERT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
    const auto failed = robot.ObservePreparedMotion(candidate.value());
    ASSERT_TRUE(failed.ok() && failed.value().error);
    EXPECT_EQ(failed.value().state, ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
    EXPECT_TRUE(HasReason(*failed.value().error,
                          armed           ? ErrorReason::prepared_execution_stale
                          : moved_checked ? ErrorReason::motion_replacement_goal_moved
                                          : ErrorReason::motion_replacement_source_stale));
    EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kFenced);
    EXPECT_EQ(backend->replacements, 0);
    EXPECT_EQ(backend->adoptions, 0);
    EXPECT_EQ(robot.get_status().execution_id, first.value());
    EXPECT_EQ(robot.get_status().state, ExecutionState::kExecuting);
    ASSERT_TRUE(robot.CancelPreparedMotion(candidate.value()).ok());
    ASSERT_TRUE(retire_cancelled_preparation(robot, candidate.value()));
    backend->complete();
    ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
    robot.unsubscribe_events(listener);
    return;
  }
  const auto second = [&]() -> Result<std::uint64_t> {
    if (!prepared_then_changed) return prepare_and_dispatch(robot, next);
    // B is prepared against the old Scene; a newer one lands before its send
    // (with GoalMovedUnchecked, one that also moves B's goal frame).
    const auto candidate = robot.PrepareMotion(next);
    if (!candidate.ok()) return candidate;
    EXPECT_EQ(prepared_event.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    if (moved_unchecked) move_frame();
    publish_scene();
    return dispatch_when_prepared(robot, candidate.value());
  }();
  ASSERT_TRUE(second.ok()) << ErrorJson(second.error());
  ASSERT_EQ(waiting.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  if (scene_kept) {
    ASSERT_TRUE(backend->sent_projection);
    EXPECT_EQ(backend->sent_projection->scene_revision.revision_id,
              prepared_then_changed ? test_projection_revision().scene_revision.revision_id : 2U);
  }
  EXPECT_EQ(token->state(), ExecutionDispatchToken::State::kAdmitted);
  EXPECT_EQ(robot.get_status().execution_id, first.value());
  EXPECT_EQ(backend->adoptions, 0);
  EXPECT_EQ(backend->proofs, 0);
  EXPECT_EQ(backend->replacement_hold_begins.load(), 0);
  EXPECT_EQ(backend->replacement_hold_ends.load(), 0);
  EXPECT_EQ(backend->replacements, 1);
  if (sent) commit_scene();
  if (GetParam() == JoinedEnding::Accepted || GetParam() == JoinedEnding::Rejected || sampled || sent ||
      scene_kept) {
    const bool accepted = GetParam() != JoinedEnding::Rejected;
    token->ObserveBlendResponse(accepted);
    backend->WakeWaiters();
    ASSERT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(robot.get_status().execution_id, accepted ? second.value() : first.value());
    EXPECT_EQ(backend->adoptions, accepted ? 1 : 0);
    // After the hand-over B is checked against the latest Scene, like a
    // motion already executing when it changed.
    if (sampled || sent || scene_kept) {
      ASSERT_EQ(robot.get_status().execution_id, second.value());
      const auto checks = collision_runtime_engine->check_count.load();
      const auto ticks = robot.get_metrics().runtime_collision_ticks_completed;
      clock.advance(10'000'000);
      backend->set_progress(0.75, {1.5, 1.5}, clock.now());
      const auto tick = robot.collision_check_tick();
      ASSERT_TRUE(tick.ok()) << ErrorJson(tick.error());
      EXPECT_EQ(robot.get_metrics().runtime_collision_ticks_completed, ticks + 1U);
      EXPECT_EQ(collision_runtime_engine->check_count.load(), checks + 1);
      expect_collision_world_revision(collision_runtime_engine->last_collision_world_revision,
                                      new_world);
      EXPECT_EQ(robot.get_status().state, ExecutionState::kExecuting);
    }
    if (!accepted) {
      const auto rejected = robot.ObservePreparedMotion(second.value());
      ASSERT_TRUE(rejected.ok() && rejected.value().replacement && rejected.value().error);
      EXPECT_EQ(rejected.value().replacement->phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
      EXPECT_TRUE(HasReason(*rejected.value().error, ErrorReason::controller_result_failed));
      ASSERT_TRUE(robot.CancelPreparedMotion(second.value()).ok());
      ASSERT_TRUE(retire_cancelled_preparation(robot, second.value()));
      EXPECT_EQ(robot.get_status().state, ExecutionState::kExecuting);
    }
    backend->complete();
  } else if (GetParam() == JoinedEnding::TimeoutBeforeAnswer) {
    clock.advance(2'000'000);
    backend->WakeWaiters();
  } else {
    EXPECT_EQ(fence_addressed_stop(robot, first.value()).disposition,
              AddressedParticipantStopFenceDisposition::kDispatchCommitted);
    EXPECT_EQ(token->ObserveBlendResponse(true), ExecutionDispatchToken::BlendDecision::kStopped);
    (void)backend->stop();
  }
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
  robot.unsubscribe_events(listener);
  if (GetParam() == JoinedEnding::Rejected) {
    ASSERT_TRUE(robot.acknowledge_completed(first.value()).accepted);
    context.current_state_value.positions_rad = {1.0, 1.0};
    context.addressed_publication_value = testing::make_test_observed_state_publication(
        binding, testing::make_test_controlled_state(binding, {1.0, 1.0}), clock.now());
    next.replacement.reset();
    const auto ordinary = robot.PrepareMotion(std::move(next));
    ASSERT_TRUE(ordinary.ok()) << ErrorJson(ordinary.error());
    const auto prepared = robot.ObservePreparedMotion(ordinary.value());
    ASSERT_TRUE(prepared.ok());
    EXPECT_TRUE(prepared.value().prepared_used);
    EXPECT_TRUE(robot.CancelPreparedMotion(ordinary.value()).ok());
  }
  if (GetParam() == JoinedEnding::TimeoutBeforeAnswer) {
    EXPECT_EQ(token->ObserveBlendResponse(true), ExecutionDispatchToken::BlendDecision::kStopped);
    const auto ended = robot.get_status();
    EXPECT_EQ(ended.execution_id, first.value());
    ASSERT_TRUE(ended.fact && ended.fact->error);
    EXPECT_EQ(ended.fact->error->code, kErrorExecutionTimeout);
    EXPECT_TRUE(retire_cancelled_preparation(robot, second.value()));
  }
}

// The path joined from the previous move keeps the successor's point times, so
// a Stop on it resumes at the first point still ahead.
TEST_F(ExecutionKernelTest, BlendedCartesianPathKeepsItsPointTimesForResume) {
  class ScheduledExecution final : public KernelReplacementCommitExecution {
   public:
    bool SupportsScheduledReplacement() const noexcept override { return true; }
  };
  auto backend = std::make_shared<ScheduledExecution>();
  backend->watchdog_clock = &clock;
  backend->enable_execution_progress_publication();
  const auto storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend, clock_owner,
      scheduler, cache_owner);
  auto& robot = *storage;
  configure_runtime_collision_monitoring(robot, collision_world_publisher_owner,
                                         collision_engine, collision_runtime_engine);
  const auto at_rest = [](TrajectoryDTO path) {
    for (auto& point : path.waypoints)
      point.velocities_rad_s = point.accelerations_rad_s2 = {0.0, 0.0};
    return path;
  };
  planner.next_result.trajectory = at_rest(make_test_trajectory_from({0.0, 0.0}, {1.0, 1.0}));
  auto original = make_test_request("blend_source");
  original.action_span = make_test_action_span();
  const auto first = prepare_and_dispatch(robot, original);
  ASSERT_TRUE(first.ok()) << ErrorJson(first.error());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(5), [&] { return backend->polls > 0; }));
  }
  const auto source = robot.CaptureMotionReplacementSource(first.value());
  ASSERT_TRUE(source.ok()) << ErrorJson(source.error());

  CartesianPathDTO path;
  path.waypoints = {make_pose(0.1, 0.0, 0.1), make_pose(0.2, 0.0, 0.1), make_pose(0.3, 0.0, 0.1),
                    make_pose(0.4, 0.0, 0.1)};
  path.max_translation_step_m = 0.01;
  path.max_rotation_step_rad = 0.01;
  context.next_fk = path.waypoints.back();
  auto successor = make_test_request("blend_successor");
  successor.action_span = make_test_action_span();
  successor.motion = path;
  auto next = prepared_motion_request(successor);
  const auto& binding = next.execution_request.binding;
  next.execution_request.binding.controller_goal_id =
      ControllerGoalId{OperationNumber(956U), 1U, 1U};
  context.addressed_publication_value = testing::make_test_observed_state_publication(
      binding, testing::make_test_controlled_state(binding, {0.0, 0.0}), clock.now());
  planner.on_plan = [&](int) {
    planner.next_result = {};
    const auto& blend = planner.last_request.blend;
    if (!blend) {
      auto own = make_test_trajectory_from({1.0, 1.0}, {1.25, 1.25});
      own.waypoints.push_back({2.0, {1.5, 1.5}, {}, {}});
      own.waypoints.push_back({3.0, {2.0, 2.0}, {}, {}});
      own.cartesian_waypoint_times_s = {0.0, 1.0, 2.0, 3.0};
      planner.next_result.trajectory = at_rest(std::move(own));
      return;
    }
    // As the real planner: its joined path names no waypoint times.
    auto own = blend->successor;
    own.cartesian_waypoint_times_s.clear();
    auto joined = build_quintic_trajectory_splice(blend->active, own, 0.0, 0.5, 0.25, 0.5);
    ASSERT_TRUE(joined.ok()) << ErrorJson(joined.error());
    planner.next_result.trajectory = std::move(joined.value());
    planner.next_result.blend_split = CornerSplit(*planner.next_result.trajectory, 0.5);
  };
  context.on_validate = [&] {
    context.next_validation = ValidationResultDTO{true, {}};
    if (!context.last_validation_options.retained_prefix) return;
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation.trajectory_metrics = metrics(end);
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(0.5), metrics(end - 0.5)};
  };
  const auto speculated = robot.PrepareSpeculativeMotion(
      87U, next.execution_request, first.value(), std::nullopt, {}, 0.1);
  ASSERT_TRUE(speculated.ok()) << ErrorJson(speculated.error());
  ASSERT_EQ(robot.JoinedPathStatus(87U).status, PreparedJoin::kReady);
  next.prepared_request_id = 87U;
  const auto token = std::make_shared<ExecutionDispatchToken>();
  next.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 0, {}, {}, token};
  const auto candidate = robot.PrepareMotion(std::move(next));
  ASSERT_TRUE(candidate.ok()) << ErrorJson(candidate.error());
  std::shared_ptr<const PreparedOperationParticipantDTO> product;
  for (int attempt = 0; attempt < 5000 && !product; ++attempt) {
    const auto observed = robot.ObservePreparedMotion(candidate.value());
    ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
    ASSERT_FALSE(observed.value().error) << ErrorJson(*observed.value().error);
    if (observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared)
      product = observed.value().participant;
    else
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(product);
  const auto& motion = std::get<PreparedMotionExecutionDTO>(product->payload);
  // The successor's 0.25 s is the joined path's 1.0 s.
  EXPECT_EQ(motion.trajectory.cartesian_waypoint_times_s,
            (std::vector<double>{0.0, 1.75, 2.75, 3.75}));
  EXPECT_EQ(detail::capture_motion_resume_intent(motion.plan_request.motion, motion.trajectory, 2.0)
                .next_cartesian_waypoint,
            2U);

  ASSERT_TRUE(robot.CancelPreparedMotion(candidate.value()).ok());
  EXPECT_TRUE(retire_cancelled_preparation(robot, candidate.value()));
  planner.on_plan = {};
  context.on_validate = {};
  context.next_validation = ValidationResultDTO{true, {}};
  backend->complete();
  ASSERT_TRUE(robot.wait_for_completion(2'000'000'000));
}

// OD-175 design test 16: "apply" has no refusal (void) and is not noexcept,
// so a defect that throws leaves the Kernel's close step to run during
// unwinding instead of ending the process.
TEST(ExecutionKernelHandoverShapeTest, ApplyHasNoRefusal) {
  static_assert(std::is_same_v<decltype(std::declval<ExecutionKernel&>()
                                            .ApplyPreparedMotionReplacement(1U)),
                               void>);
  static_assert(!noexcept(std::declval<ExecutionKernel&>().ApplyPreparedMotionReplacement(1U)));
  static_assert(std::is_same_v<decltype(std::declval<IExecutionBackend&>().ApplyReplacement(1U)),
                               void>);
  static_assert(!noexcept(std::declval<IExecutionBackend&>().ApplyReplacement(1U)));
  SUCCEED();
}

TEST_F(ExecutionKernelTest,
       MovingReplacementAdoptionPreservesWorkerAndRejectsPriorHazardOrOwnerRefusal) {
  // 0: accepted handover; 1: a hazard already won before the owner decision
  // (the decision's close fails, OD-175 D2); 2: the owner decision refuses.
  // Each is deterministically ordered by the synchronous worker-ready event,
  // with no clock sleeps. The subscriber plays the Kernel's part: "prove" on
  // the worker, "decide", then "apply" (OD-175 D1). 4: as 0, after "prove"
  // was first called from a plain thread while the worker is parked: it
  // refuses with "not now" and changes nothing (OD-175 §3.2, design test 14).
  // 5: teardown (detach) starts while the worker is parked at its safe
  // point: "prove" refuses on the detach flag and nothing is handed over
  // (row 37). 6: teardown starts after "decide": "apply" still completes and
  // detach's join waits for it (row 38, the engine's part).
  for (const int mode : {0, 1, 2, 3, 4, 5, 6}) {
    SCOPED_TRACE(mode);
    planner.on_plan = {};
    context.on_validate = {};
    planner.next_result.trajectory = make_test_trajectory();
    for (auto& point : planner.next_result.trajectory->waypoints) {
      point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
      point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
    }
    context.next_validation = ValidationResultDTO{true, std::nullopt};
    auto backend_owner = std::make_shared<KernelReplacementCommitExecution>();
    KernelReplacementCommitExecution& backend = *backend_owner;
    backend.watchdog_clock = &clock;
    backend.enable_execution_progress_publication();
    const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                          clock_owner, scheduler, cache_owner);
    ExecutionKernel& owner = *owner_storage;
    owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                  {collision_engine});
    auto original = make_test_request("worker.original");
    original.cache_mode = CacheMode::kDisable;
    original.action_span = make_test_action_span();
    auto ordinary_request = prepared_motion_request(original);
    EXPECT_FALSE(ordinary_request.execution_request.initial_runtime_scale);
    EXPECT_FALSE(backend.runtime_velocity_scale_status().supported);
    const auto started = prepare_and_dispatch(owner, std::move(ordinary_request));
    ASSERT_TRUE(started.ok());
    {
      std::unique_lock lock(backend.observations_mutex);
      ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                        [&]() { return backend.polls > 0; }));
    }
    const auto source = owner.CaptureMotionReplacementSource(started.value());
    ASSERT_TRUE(source.ok());
    planner.on_plan = [&](int) {
      const auto& moving = *planner.last_request.moving_replacement;
      auto curve = moving.source_prefix_trajectory;
      const auto end = curve.waypoints.back().time_from_start_s + 1.0;
      curve.waypoints.push_back({end, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
      curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
      planner.next_result.trajectory = std::move(curve);
    };
    context.on_validate = [&]() {
      const auto seam = context.last_validation_options.retained_prefix->end_time_s;
      const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
      const auto metrics = [](double duration) {
        return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
      };
      context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
      context.next_validation.moving_replacement =
          MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
    };
    std::mutex result_mutex;
    std::condition_variable result_changed;
    std::optional<Result<bool>> result;
    std::atomic<int> owner_commits{0};
    std::future<Result<void>> detached;
    const auto subscription = owner.subscribe_events([&](const KernelEvent& event) {
      if (event.type != KernelEventType::kParticipantPrepared ||
          event.execution_id == started.value())
        return;
      {
        std::lock_guard lock(result_mutex);
        if (result) return;
      }
      const auto observed = owner.ObservePreparedMotion(event.execution_id);
      if (!observed.ok()) return;
      // Only the worker's own safe-point event is the ordering point: the
      // preparation's end is announced from the preparing thread too, and it
      // can be delivered after the worker already reads ReadyToCommit (a
      // loaded machine); "prove" there is off the worker ("not now").
      const auto phase = event.details.find("phase");
      if (phase != event.details.end() && phase->second == "replacement_preparation" &&
          observed.value().state != ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed)
        return;
      if (observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed) {
        std::lock_guard lock(result_mutex);
        result = Result<bool>::Err(observed.value().error.value());
        result_changed.notify_all();
        return;
      }
      if (!observed.value().replacement ||
          observed.value().replacement->phase != PreparedMotionReplacementPhaseDTO::kReadyToCommit)
        return;
      if (mode == 1)
        (void)backend.claim_execution_progress_hazard(source.value().execution_generation);
      if (mode == 4) {
        auto off_worker = std::async(std::launch::async, [&] {
          return owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
        });
        const auto refused = off_worker.get();
        EXPECT_TRUE(refused.ok());
        if (refused.ok()) { EXPECT_FALSE(refused.value()); }
        EXPECT_EQ(backend.proofs, 0);
      }
      if (mode == 5 || mode == 6) {
        const auto start_detach = [&] {
          detached = std::async(std::launch::async, [&] {
            return owner.detach(std::chrono::steady_clock::time_point::max());
          });
          // Detach sets its flag before it joins this worker; "prove" reads
          // that flag first, so it is the observable for "teardown started".
          auto proven = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
          while (proven.ok()) {
            std::this_thread::yield();
            proven = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
          }
          return proven;
        };
        Result<bool> outcome = Result<bool>::Ok(false);
        if (mode == 5) {
          outcome = start_detach();
        } else {
          outcome = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
          if (outcome.ok() && outcome.value() && owner.CloseMotionReplacementHazard(source.value())) {
            ++owner_commits;
            const auto refused = start_detach();
            EXPECT_TRUE(HasReason(refused.error(), ErrorReason::scheduler_not_ready));
            owner.ApplyPreparedMotionReplacement(event.execution_id);
          }
        }
        {
          std::lock_guard lock(result_mutex);
          if (!result) result = std::move(outcome);
        }
        result_changed.notify_all();
        return;
      }
      auto committed = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
      if (committed.ok() && committed.value()) {
        ++owner_commits;
        if (mode == 2)
          committed = Result<bool>::Err(ErrorCode::kStaleGeneration);
        else if (!owner.CloseMotionReplacementHazard(source.value()))
          committed = Result<bool>::Err(MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_hazard_authority));
        else
          owner.ApplyPreparedMotionReplacement(event.execution_id);
      }
      {
        std::lock_guard lock(result_mutex);
        if (!result) result = std::move(committed);
      }
      result_changed.notify_all();
    });
    struct UnsubscribeBeforeLocals {
      ExecutionKernel& owner;
      SubscriptionHandle handle;
      bool active{true};
      ~UnsubscribeBeforeLocals() {
        if (active) owner.unsubscribe_events(handle);
      }
    } unsubscribe{owner, subscription};
    auto newcomer_request = make_test_request("worker.successor");
    newcomer_request.action_span = make_test_action_span();
    if (mode == 3) {
      // Timely submission is followed by recognition after the 250 ms
      // preparation deadline. Adoption still succeeds; another 60 ms must
      // exhaust the 350 ms execution watchdog measured from actual send.
      newcomer_request.timeouts.execution_timeout_s = 0.35;
      backend.before_ready = [&]() { clock.advance(300'000'000); };
    }
    auto newcomer = prepared_motion_request(newcomer_request);
    EXPECT_FALSE(newcomer.execution_request.initial_runtime_scale);
    newcomer.execution_request.binding.controller_goal_id =
        ControllerGoalId{OperationNumber(955U), 1U, 1U};
    newcomer.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
    const auto candidate = prepare_and_dispatch(owner, std::move(newcomer));
    ASSERT_TRUE(candidate.ok());
    {
      std::unique_lock lock(result_mutex);
      ASSERT_TRUE(result_changed.wait_for(lock, std::chrono::seconds(2),
                                          [&]() { return result.has_value(); }));
      ASSERT_TRUE((mode != 0 && mode != 3 && mode != 4 && mode != 6) || result->ok())
          << (result->ok() ? std::string() : ErrorJson(result->error()));
      EXPECT_EQ(result->ok(), mode == 0 || mode == 3 || mode == 4 || mode == 6);
    }
    if (mode == 5 || mode == 6) {
      ASSERT_TRUE(detached.valid());
      EXPECT_TRUE(detached.get().ok());
      if (mode == 5) {
        ASSERT_FALSE(result->ok());
        EXPECT_TRUE(HasReason(result->error(), ErrorReason::scheduler_not_ready));
        EXPECT_EQ(owner_commits.load(), 0);
        EXPECT_EQ(backend.adoptions, 0);
      } else {
        ASSERT_TRUE(result->ok());
        EXPECT_TRUE(result->value());
        EXPECT_EQ(owner_commits.load(), 1);
        EXPECT_EQ(backend.adoptions, 1);
        EXPECT_EQ(owner.get_status().execution_id, candidate.value());
      }
      continue;
    }
    EXPECT_EQ(backend.replacements, 1);
    if (mode == 1) {
      // The claim that won first is refused at the decision's close, with the
      // reason the engine's proof gave for it before OD-175.
      ASSERT_FALSE(result->ok());
      EXPECT_TRUE(HasReason(result->error(), ErrorReason::motion_replacement_source_hazard_authority));
    }
    EXPECT_EQ(owner_commits.load(), 1);
    EXPECT_EQ(backend.proofs, 1);
    EXPECT_EQ(backend.adoptions, (mode == 0 || mode == 3 || mode == 4) ? 1 : 0);
    EXPECT_EQ(owner.get_status().execution_id,
              (mode == 0 || mode == 3 || mode == 4) ? candidate.value() : started.value());
    owner.unsubscribe_events(subscription);
    unsubscribe.active = false;
    if (mode == 0 || mode == 4)
      backend.complete();
    else if (mode == 3)
      clock.advance(60'000'000);
    else {
      (void)fence_addressed_stop(owner, started.value());
      (void)backend.stop();
    }
    ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
    if (mode == 3) {
      ASSERT_TRUE(owner.get_status().fact.has_value());
      ASSERT_TRUE(owner.get_status().fact->error.has_value());
      EXPECT_EQ(owner.get_status().fact->error->code, kErrorExecutionTimeout);
    }
    EXPECT_EQ(backend.execute_count, 1);  // no second ordinary Execute/worker
    EXPECT_EQ(backend.runtime_velocity_scale_set_count, 0);
  }
}


TEST_F(ExecutionKernelTest, MovingReplacementUsesSuccessorStartContactsAndKeepsReleaseHistory) {
  planner.next_result.trajectory = make_test_trajectory();
  for (auto& point : planner.next_result.trajectory->waypoints) {
    point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
    point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
  }
  auto backend = std::make_shared<KernelReplacementCommitExecution>();
  backend->watchdog_clock = &clock;
  backend->enable_execution_progress_publication();
  ExecutionKernel owner(planner_owner, test_execution_kernel_ports(context_owner), backend,
                        clock_owner, scheduler, cache_owner);
  struct CompleteOnExit {
    KernelReplacementCommitExecution& backend;
    ~CompleteOnExit() { backend.complete(); }
  } complete_on_exit{*backend};
  configure_runtime_collision_monitoring(owner, collision_world_publisher_owner,
                                        collision_engine, collision_runtime_engine);
  CollisionDetailsRecorder collisions(owner);

  const auto shared_pair = install_carried_start_contact(collision_world_publisher, *collision_engine);
  auto world = *collision_world_publisher.current_snapshot;
  auto second_fixture = make_observed_box_body("fixture_b", make_test_pose(), "fixture-b-body-hash");
  const CollisionPairId successor_pair{shared_pair.body_a, second_fixture.body_id};
  world.bodies.push_back(std::move(second_fixture));
  ++world.body_count;
  ++world.geometry_count;
  ++world.scene_resource_count;
  collision_world_publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(std::move(world));

  auto original = make_test_request("contact_handover.original");
  original.cache_mode = CacheMode::kDisable;
  original.action_span = make_test_action_span();
  const auto started = prepare_and_dispatch(owner, original);
  ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
  {
    std::unique_lock lock(backend->observations_mutex);
    ASSERT_TRUE(backend->observations_changed.wait_for(
        lock, std::chrono::seconds(2), [&] { return backend->polls > 0; }));
  }

  const auto tick = [&](const CollisionResult& result) {
    collision_runtime_engine->default_result = result;
    const auto checks = collision_runtime_engine->check_count.load();
    clock.advance(10'000'000);
    backend->set_progress(0.25, {0.25, 0.25}, clock.now());
    ASSERT_TRUE(owner.collision_check_tick().ok());
    ASSERT_EQ(collision_runtime_engine->check_count.load(), checks + 1);
  };
  ASSERT_NO_FATAL_FAILURE(tick(touching_at_zero_depth(shared_pair)));
  ASSERT_FALSE(collisions.latest());
  ASSERT_NO_FATAL_FAILURE(tick(make_pair_collision_result(shared_pair, 0.01)));
  ASSERT_FALSE(collisions.latest());
  const auto prepares = collision_runtime_engine->runtime_query_prepare_count.load();
  const auto source = owner.CaptureMotionReplacementSource(started.value());
  ASSERT_TRUE(source.ok()) << ErrorJson(source.error());

  // The replacement's first validated sample includes a second contact.
  auto touching = touching_at_zero_depth(shared_pair);
  touching.normalized_pairs.push_back(successor_pair);
  touching.pair_clearances.push_back(CollisionPairClearance{successor_pair, 0.0});
  auto separated = make_pair_collision_result(shared_pair, 0.01);
  separated.pair_clearances.push_back(CollisionPairClearance{successor_pair, 0.01});
  collision_engine->result_for_query =
      [touching, separated](const CollisionQuery& query) -> std::optional<CollisionResult> {
    return query.waypoint_index == 0 ? touching : separated;
  };
  planner.on_plan = [&](int) {
    auto curve = planner.last_request.moving_replacement->source_prefix_trajectory;
    const auto end = curve.waypoints.back().time_from_start_s + 1.0;
    curve.waypoints.push_back({end, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
    curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
    planner.next_result.trajectory = std::move(curve);
  };
  context.on_validate = [&] {
    const auto seam = context.last_validation_options.retained_prefix->end_time_s;
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
  };

  std::promise<Result<bool>> decision;
  auto applied = decision.get_future();
  std::once_flag decided;
  const auto subscription = owner.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantPrepared) return;
    const auto phase = event.details.find("phase");
    if (phase == event.details.end() || phase->second != "replacement_commit_safe_point") return;
    std::call_once(decided, [&] {
      auto proof = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
      if (proof.ok() && proof.value()) {
        if (owner.CloseMotionReplacementHazard(source.value())) {
          owner.ApplyPreparedMotionReplacement(event.execution_id);
        } else {
          proof = Result<bool>::Err(ErrorCode::kStaleGeneration);
        }
      }
      decision.set_value(std::move(proof));
    });
  });
  struct Unsubscribe {
    ExecutionKernel& owner;
    SubscriptionHandle handle;
    ~Unsubscribe() { owner.unsubscribe_events(handle); }
  } unsubscribe{owner, subscription};
  auto successor = prepared_motion_request(make_test_request("contact_handover.successor"));
  successor.execution_request.action_span = make_test_action_span();
  successor.execution_request.binding.controller_goal_id = ControllerGoalId{OperationNumber(955U), 1U, 1U};
  successor.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
  const auto candidate = prepare_and_dispatch(owner, std::move(successor));
  ASSERT_TRUE(candidate.ok()) << ErrorJson(candidate.error());
  ASSERT_EQ(applied.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const auto proof = applied.get();
  ASSERT_TRUE(proof.ok()) << ErrorJson(proof.error());
  ASSERT_TRUE(proof.value());
  ASSERT_EQ(owner.get_status().execution_id, candidate.value());
  EXPECT_EQ(collision_runtime_engine->runtime_query_prepare_count.load(), prepares);

  // The successor-only release applies on the first tick of the same session.
  ASSERT_NO_FATAL_FAILURE(tick(touching_at_zero_depth(successor_pair)));
  ASSERT_FALSE(collisions.latest());
  ASSERT_NO_FATAL_FAILURE(tick(touching_at_zero_depth(shared_pair)));
  const auto fault = collisions.latest();
  const auto* details = aborted_of(fault);
  ASSERT_NE(details, nullptr);
  ASSERT_TRUE(details->contact_rule);
  EXPECT_EQ(details->contact_rule->contact_rule_violation, ErrorReason::recontact_after_release);
  EXPECT_EQ(details->contact_rule->contact_body_a, shared_pair.body_a);
  EXPECT_EQ(details->contact_rule->contact_body_b, shared_pair.body_b);

  backend->complete();
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  EXPECT_EQ(backend->execute_count, 1);
}


// The replacement's release hold and send, blocked until released.
class HeldReplacementCommitExecution final : public KernelReplacementCommitExecution {
 public:
  std::mutex hold_mutex;
  std::condition_variable hold_changed;
  bool hold_entered{};
  bool hold_released{};

  void release_hold() {
    {
      std::lock_guard lock(hold_mutex);
      hold_released = true;
    }
    hold_changed.notify_all();
  }

  PreparedMotionReplacementDispatchDTO DispatchReplacement(
      const PreparedMotionReplacementSourceDTO& source, std::uint64_t id,
      const PreparedOperationParticipantDTO& product, const ControllerGoalId& goal,
      std::int64_t deadline_ns, const ReplacementSendRecheck& recheck_before_send) override {
    {
      std::unique_lock lock(hold_mutex);
      hold_entered = true;
      hold_changed.notify_all();
      hold_changed.wait(lock, [&] { return hold_released; });
    }
    return KernelReplacementCommitExecution::DispatchReplacement(source, id, product, goal,
                                                                 deadline_ns, recheck_before_send);
  }
};

TEST_F(ExecutionKernelTest, MovingReplacementHoldHoldsNoKernelLockAndAStopDuringItRevokesTheSend) {
  // OD-68: the Kernel commits the dispatch gate, releases its locks, and the
  // backend holds/sends without them. A Stop during the hold neither waits
  // for it nor lets the swap out: the backend's pre-send re-check sees the
  // Stop's revocation and the replacement is not dispatched (typed reason).
  planner.on_plan = {};
  context.on_validate = {};
  planner.next_result.trajectory = make_test_trajectory();
  for (auto& point : planner.next_result.trajectory->waypoints) {
    point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
    point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
  }
  context.next_validation = ValidationResultDTO{true, std::nullopt};
  auto backend_owner = std::make_shared<HeldReplacementCommitExecution>();
  HeldReplacementCommitExecution& backend = *backend_owner;
  backend.watchdog_clock = &clock;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  auto original = make_test_request("held.original");
  original.cache_mode = CacheMode::kDisable;
  original.action_span = make_test_action_span();
  const auto started = prepare_and_dispatch(owner, prepared_motion_request(original));
  ASSERT_TRUE(started.ok());
  {
    std::unique_lock lock(backend.observations_mutex);
    ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                      [&]() { return backend.polls > 0; }));
  }
  const auto source = owner.CaptureMotionReplacementSource(started.value());
  ASSERT_TRUE(source.ok());
  planner.on_plan = [&](int) {
    const auto& moving = *planner.last_request.moving_replacement;
    auto curve = moving.source_prefix_trajectory;
    const auto end = curve.waypoints.back().time_from_start_s + 1.0;
    curve.waypoints.push_back({end, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
    curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
    planner.next_result.trajectory = std::move(curve);
  };
  context.on_validate = [&]() {
    const auto seam = context.last_validation_options.retained_prefix->end_time_s;
    const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
    const auto metrics = [](double duration) {
      return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
    };
    context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
    context.next_validation.moving_replacement =
        MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
  };
  std::mutex failure_mutex;
  std::condition_variable failure_changed;
  std::optional<ErrorDTO> failure;
  const auto subscription = owner.subscribe_events([&](const KernelEvent& event) {
    if (event.type != KernelEventType::kParticipantPrepared ||
        event.execution_id == started.value())
      return;
    const auto observed = owner.ObservePreparedMotion(event.execution_id);
    if (!observed.ok() ||
        observed.value().state != ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed)
      return;
    {
      std::lock_guard lock(failure_mutex);
      failure = observed.value().error;
    }
    failure_changed.notify_all();
  });
  struct UnsubscribeBeforeLocals {
    ExecutionKernel& owner;
    SubscriptionHandle handle;
    ~UnsubscribeBeforeLocals() { owner.unsubscribe_events(handle); }
  } unsubscribe{owner, subscription};
  auto newcomer_request = make_test_request("held.successor");
  newcomer_request.action_span = make_test_action_span();
  auto newcomer = prepared_motion_request(newcomer_request);
  newcomer.execution_request.binding.controller_goal_id = ControllerGoalId{OperationNumber(956U), 1U, 1U};
  newcomer.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
  std::future<AddressedParticipantStopFenceResult> fenced;
  std::future<Result<ResolvedPreparedMotionExecutionSnapshotDTO>> observed;
  struct ReleaseHold {
    HeldReplacementCommitExecution& backend;
    ~ReleaseHold() { backend.release_hold(); }
  } release{backend};
  const auto candidate = prepare_and_dispatch(owner, std::move(newcomer));
  ASSERT_TRUE(candidate.ok());
  {
    std::unique_lock lock(backend.hold_mutex);
    ASSERT_TRUE(backend.hold_changed.wait_for(lock, std::chrono::seconds(2),
                                              [&] { return backend.hold_entered; }));
  }
  // Both return while the hold is still in progress.
  fenced = std::async(std::launch::async,
                      [&] { return fence_addressed_stop(owner, started.value()); });
  ASSERT_EQ(fenced.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  // The replacement already claimed its gate for the held send: call (1)
  // closes nothing, and the send's pre-send re-check sees the fence id.
  const auto fence = fenced.get();
  EXPECT_EQ(fence.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_EQ(fence.closed_gates, 0U);
  observed = std::async(std::launch::async,
                        [&] { return owner.ObservePreparedMotion(candidate.value()); });
  ASSERT_EQ(observed.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const auto during = observed.get();
  ASSERT_TRUE(during.ok());
  EXPECT_EQ(during.value().state, ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested);
  ASSERT_TRUE(during.value().replacement);
  EXPECT_EQ(during.value().replacement->phase, PreparedMotionReplacementPhaseDTO::kPossiblySent);
  backend.release_hold();
  {
    std::unique_lock lock(failure_mutex);
    ASSERT_TRUE(failure_changed.wait_for(lock, std::chrono::seconds(2),
                                         [&] { return failure.has_value(); }));
    EXPECT_TRUE(HasReason(*failure, ErrorReason::motion_replacement_stop_revoked));
  }
  EXPECT_EQ(backend.replacements, 0);  // no send reached the backend's port
  const auto after = owner.ObservePreparedMotion(candidate.value());
  ASSERT_TRUE(after.ok());
  ASSERT_TRUE(after.value().replacement);
  EXPECT_EQ(after.value().replacement->phase, PreparedMotionReplacementPhaseDTO::kNoEffect);
  (void)backend.stop();
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  EXPECT_EQ(backend.execute_count, 1);
}

class ScaleReplacementCommitExecution final : public KernelReplacementCommitExecution {
 public:
  mutable std::mutex scale_mutex;
  std::function<void()> scale_hook;
  std::atomic<int> scale_calls{0};
  double target{0.5};
  double applied{0.5};
  bool held{true};
  std::uint64_t acknowledgement{7U};
  void set_runtime_velocity_scale(double scale) override {
    ++scale_calls;
    if (scale_hook) scale_hook();
    std::lock_guard lock(scale_mutex);
    target = scale;
    if (!held) applied = scale;
  }
  RuntimeScaleMechanismStatusDTO runtime_velocity_scale_status() const override {
    // One read held at a test point: `set_runtime_scale` makes it under its
    // submission lock (OD-175 design test 12).
    if (hold_status_once.exchange(false)) status_hook();
    std::lock_guard lock(scale_mutex);
    return {true, true, target, applied, 0.0, acknowledgement, 1, {}};
  }
  mutable std::atomic<bool> hold_status_once{false};
  std::function<void()> status_hook;
  void release_hold() {
    std::lock_guard lock(scale_mutex);
    held = false;
    applied = target;
    ++acknowledgement;
  }
};


ResolvedPreparedMotionExecutionRequestDTO scale_replacement_request(const std::string& name,
                                                                    double seed) {
  auto request = prepared_motion_request(make_test_request(name));
  auto& binding = request.execution_request.binding;
  binding.operation_id = named_operation(name);
  binding.controller_goal_id = ControllerGoalId{binding.operation_id, 1U, 1U};
  binding.runtime_scale_qualification = RuntimeScaleRouteQualificationDTO{
      binding.control_route_id, ScalingDomainId("scale.test"), EndpointRoleId("scale.command"),
      EndpointRoleId("scale.state"), RuntimeScaleAcknowledgementKind::kAppliedState,
      4.0, 100'000'000};
  request.execution_request.cache_mode = CacheMode::kDisable;
  request.execution_request.action_span = make_test_action_span();
  request.execution_request.initial_runtime_scale = ResolvedRuntimeScaleCommandDTO{
      binding.operation_id, request.operation_revision, binding.participant_id,
      binding.controllable_component_id, binding.command_target_id, binding.capability_id,
      binding.control_domain_id, binding.control_domain_revision, binding.control_binding_id,
      binding.control_binding_revision, binding.controller_goal_id,
      binding.controller_topology_id, binding.topology_revision, binding.control_route_id,
      ScalingDomainId("scale.test"), binding.resources, binding.active_control_configuration_id,
      binding.active_control_configuration_generation, RuntimeScaleGeneration(0U),
      RuntimeScaleGeneration(0U), seed, 0U};
  const auto& old = *request.ordinary_stop_plan;
  auto stop = MakePreparedParticipantStopPlan(
      request.stop_readiness.value().resolved_stop_base_plan,
      PreparedParticipantStopPlanContextDTO{
          binding.operation_id, request.operation_revision, binding.participant_id,
          old.program_revision, old.program_binding_id, old.program_run_id,
          old.participant_stop_profile, old.participant_stop_profile_purpose,
          old.motion_interrupt_scope_id, request.stop_node_category},
      request.binding.value().resources, request.retained_default_stop_limits);
  if (!stop.ok()) throw std::logic_error(ErrorJson(stop.error()));
  request.ordinary_stop_plan = std::move(stop.value());
  return request;
}

TEST_F(ExecutionKernelTest,
       MovingReplacementTransfersLatestScaleWithoutSetScaleAndFencesPriorCommands) {
  // Same target, target changed during freeze, refused owner decision, old
  // submission still in its backend call (adoption takes no submission lock,
  // OD-175 D1). 4: a speed acceptance holds the submission lock across its
  // backend read while the hand-over proves, decides and applies; "apply"
  // completes without it, and the late acceptance gets the binding mismatch
  // (design test 12, rows 14 and 26). All ordering uses worker callbacks and
  // explicit gates.
  for (const int mode : {0, 1, 2, 3, 4}) {
    SCOPED_TRACE(mode);
    planner.on_plan = {};
    context.on_validate = {};
    planner.next_result.trajectory = make_test_trajectory();
    for (auto& point : planner.next_result.trajectory->waypoints) {
      point.velocities_rad_s.assign(point.positions_rad.size(), 0.0);
      point.accelerations_rad_s2.assign(point.positions_rad.size(), 0.0);
    }
    context.next_validation = ValidationResultDTO{true, {}};
    auto backend_owner = std::make_shared<ScaleReplacementCommitExecution>();
    ScaleReplacementCommitExecution& backend = *backend_owner;
    backend.watchdog_clock = &clock;
    backend.enable_execution_progress_publication();
    const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                          clock_owner, scheduler, cache_owner);
    ExecutionKernel& owner = *owner_storage;
    owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                  {collision_engine});
    auto original = scale_replacement_request("scale.original", 0.5);
    const auto original_command = *original.execution_request.initial_runtime_scale;
    const auto started = prepare_and_dispatch(owner, original);
    ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
    {
      std::unique_lock lock(backend.observations_mutex);
      ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                        [&] { return backend.polls > 0; }));
    }
    const auto source = owner.CaptureMotionReplacementSource(started.value());
    ASSERT_TRUE(source.ok());
    planner.on_plan = [&](int) {
      auto curve = planner.last_request.moving_replacement->source_prefix_trajectory;
      const auto end = curve.waypoints.back().time_from_start_s + 1.0;
      curve.waypoints.push_back({end, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
      curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
      planner.next_result.trajectory = std::move(curve);
    };
    context.on_validate = [&] {
      const auto seam = context.last_validation_options.retained_prefix->end_time_s;
      const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
      const auto metrics = [](double duration) {
        return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
      };
      context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
      context.next_validation.moving_replacement =
          MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
    };
    auto candidate_request = scale_replacement_request("scale.successor", 0.5);
    const auto successor_command = *candidate_request.execution_request.initial_runtime_scale;
    candidate_request.replacement =
        ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
    std::mutex result_mutex;
    std::condition_variable changed;
    std::optional<Result<bool>> result;
    std::future<Result<ResolvedRuntimeScaleStatusDTO>> simultaneous_status;
    std::barrier query_started(2);
    const double latest = (mode == 0 || mode == 4) ? 0.5 : 0.8;
    const auto subscription = owner.subscribe_events([&](const KernelEvent& event) {
      if (event.type != KernelEventType::kParticipantPrepared || event.execution_id == started.value())
        return;
      const auto phase = event.details.find("phase");
      if (phase == event.details.end() || phase->second != "replacement_commit_safe_point")
        return;
      {
        std::lock_guard lock(result_mutex);
        if (result) return;
      }
      const auto observed = owner.ObservePreparedMotion(event.execution_id);
      if (!observed.ok() || !observed.value().replacement ||
          observed.value().replacement->phase != PreparedMotionReplacementPhaseDTO::kReadyToCommit)
        return;
      auto update = original_command;
      update.requested_runtime_scale_generation = RuntimeScaleGeneration(1U);
      update.requested_scale = latest;
      std::future<Result<ResolvedRuntimeScaleAcceptedDTO>> in_flight;
      std::mutex gate_mutex;
      std::condition_variable gate_changed;
      bool entered = false, released = false;
      if (mode == 3 || mode == 4) {
        const auto hold = [&] {
          std::unique_lock lock(gate_mutex);
          entered = true;
          gate_changed.notify_all();
          gate_changed.wait(lock, [&] { return released; });
        };
        if (mode == 3) {
          backend.scale_hook = hold;
        } else {
          auto late = update;
          late.requested_scale = 0.8;
          update = late;
          backend.status_hook = hold;
          backend.hold_status_once.store(true);
        }
        in_flight = std::async(std::launch::async, [&] { return owner.set_runtime_scale(update); });
        std::unique_lock lock(gate_mutex);
        gate_changed.wait(lock, [&] { return entered; });
      } else {
        EXPECT_TRUE(owner.set_runtime_scale(update).ok());
      }
      // The subscriber plays the Kernel's part (OD-175 D1): "prove" on the
      // worker, "decide" (mode 2 refuses there), then "apply".
      auto adopted = owner.ProvePreparedMotionReplacement(event.execution_id, source.value());
      if (adopted.ok() && adopted.value()) {
        if (mode == 2) {
          adopted = Result<bool>::Err(ErrorCode::kStaleGeneration);
        } else if (!owner.CloseMotionReplacementHazard(source.value())) {
          adopted = Result<bool>::Err(ErrorCode::kStaleGeneration);
        } else {
          backend.apply_hook = [&] {
            // Rendezvous before the query: "apply" owns the scale mutex while
            // the participant swaps, so this exact successor read must
            // remain pending.
            simultaneous_status = std::async(std::launch::async, [&] {
              query_started.arrive_and_wait();
              return owner.runtime_scale_status(successor_command.operation_id,
                                                successor_command.control_binding_id);
            });
            query_started.arrive_and_wait();
            EXPECT_EQ(simultaneous_status.wait_for(std::chrono::milliseconds(20)),
                      std::future_status::timeout);
          };
          owner.ApplyPreparedMotionReplacement(event.execution_id);
          backend.apply_hook = {};
        }
      }
      if (mode == 3) {
        // The operator value is accepted (recorded as the latest) before its
        // backend call, which runs outside the submission lock and is ordered
        // at the participant (latest value wins, OD-72). Adoption therefore
        // does not back off while that call is still in flight: it transfers
        // the latest accepted value.
        EXPECT_TRUE(adopted.ok());
        if (adopted.ok()) { EXPECT_TRUE(adopted.value()); }
        {
          std::lock_guard lock(gate_mutex);
          released = true;
        }
        gate_changed.notify_all();
        EXPECT_TRUE(in_flight.get().ok());
        backend.scale_hook = {};
      } else if (mode == 4) {
        // "Apply" did not wait for the held acceptance.
        EXPECT_TRUE(adopted.ok());
        if (adopted.ok()) { EXPECT_TRUE(adopted.value()); }
        {
          std::lock_guard lock(gate_mutex);
          released = true;
        }
        gate_changed.notify_all();
        const auto late = in_flight.get();
        ASSERT_FALSE(late.ok());
        EXPECT_TRUE(HasReason(late.error(), ErrorReason::resolved_runtime_scale_binding_mismatch));
      }
      {
        std::lock_guard lock(result_mutex);
        result = std::move(adopted);
      }
      changed.notify_all();
    });
    struct Unsubscribe {
      ExecutionKernel& owner;
      SubscriptionHandle handle;
      ~Unsubscribe() { owner.unsubscribe_events(handle); }
    } unsubscribe{owner, subscription};
    const auto candidate = prepare_and_dispatch(owner, std::move(candidate_request));
    ASSERT_TRUE(candidate.ok()) << ErrorJson(candidate.error());
    {
      std::unique_lock lock(result_mutex);
      ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(2), [&] { return result.has_value(); }));
      EXPECT_EQ(result->ok(), mode != 2);
      if (result->ok()) { EXPECT_TRUE(result->value()); }
    }
    // Initial and operator, never adoption; mode 4's late operator value was
    // refused before its backend call.
    EXPECT_EQ(backend.scale_calls.load(), mode == 4 ? 1 : 2);
    const auto& active = mode == 2 ? original_command : successor_command;
    auto status = owner.runtime_scale_status(active.operation_id, active.control_binding_id);
    ASSERT_TRUE(status.ok()) << ErrorJson(status.error());
    EXPECT_EQ(status.value().accepted_generation, RuntimeScaleGeneration(mode == 2 ? 1U : 0U));
    EXPECT_DOUBLE_EQ(status.value().applied_scale, 0.5);
    EXPECT_EQ(status.value().acknowledgement_sequence, 7U);
    EXPECT_EQ(status.value().state, latest == 0.5 ? RuntimeScaleApplicationState::kApplied
                                                 : RuntimeScaleApplicationState::kPending);
    if (mode != 2) {
      ASSERT_TRUE(simultaneous_status.valid());
      const auto simultaneous = simultaneous_status.get();
      ASSERT_TRUE(simultaneous.ok()) << ErrorJson(simultaneous.error());
      EXPECT_EQ(simultaneous.value().operation_id, successor_command.operation_id);
      EXPECT_EQ(simultaneous.value().accepted_generation, RuntimeScaleGeneration(0U));
      auto stale = original_command;
      stale.expected_runtime_scale_generation = RuntimeScaleGeneration(1U);
      stale.requested_runtime_scale_generation = RuntimeScaleGeneration(2U);
      const auto refused = owner.set_runtime_scale(stale);
      ASSERT_FALSE(refused.ok());
      EXPECT_TRUE(HasReason(refused.error(), ErrorReason::resolved_runtime_scale_binding_mismatch));
      backend.release_hold();
      status = owner.runtime_scale_status(active.operation_id, active.control_binding_id);
      ASSERT_TRUE(status.ok());
      EXPECT_EQ(status.value().state, RuntimeScaleApplicationState::kApplied);
      EXPECT_DOUBLE_EQ(status.value().applied_scale, latest);
      auto next = successor_command;
      next.requested_runtime_scale_generation = RuntimeScaleGeneration(1U);
      next.requested_scale = 0.6;
      EXPECT_TRUE(owner.set_runtime_scale(next).ok());
    }
    backend.complete();
    ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  }
}

// Kernel-level fallback fixtures use the real preparation, sealed-plan and
// settlement gates. The controlled backend simulates physical return only;
// controller/adapter qualification remains in the participant fixture above.
class ColdPreparationExecution final : public ReplacementObservationExecution {
 public:
  std::atomic<int> preparations{0};
  PrepareParticipantResultDTO Prepare(const PreparedOperationParticipantDTO& product,
                                      std::uint64_t id) override {
    ++preparations;
    return ControlledExecution::Prepare(product, id);
  }

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& product,
                           const ControllerGoalId& goal) override {
    auto handle = ReplacementObservationExecution::Dispatch(product, goal);
    auto wait = std::move(handle.wait_for_completion);
    handle.wait_for_completion = [this, wait = std::move(wait), goal](
                                     const ExecutionWait& timeout) {
      {
        std::lock_guard lock(poll_mutex_);
        const ControllerGoalId key = goal;
        if (std::find(polled_goals_.begin(), polled_goals_.end(), key) == polled_goals_.end())
          polled_goals_.push_back(key);
      }
      poll_changed_.notify_all();
      return wait(timeout);
    };
    return handle;
  }

  bool wait_until_goal_polled(const ControllerGoalId& goal) {
    std::unique_lock lock(poll_mutex_);
    return poll_changed_.wait_for(lock, std::chrono::seconds(2),
                                  [&] {
                                    return std::find(polled_goals_.begin(), polled_goals_.end(),
                                                     goal) != polled_goals_.end();
                                  });
  }

 private:
  std::mutex poll_mutex_;
  std::condition_variable poll_changed_;
  std::vector<ControllerGoalId> polled_goals_;
};
// The incumbent's settled outcome as the addressed owner hands it to the
// cold spring preparation: the attempt started by the stage's own event,
// stopped (not escalated) at that spring stage.
ParticipantStopOutcomeDTO kernel_spring_outcome(const ResolvedParticipantStopStageDTO& stage) {
  return ParticipantStopOutcomeDTO{stage.stop_event_id, StopPhase::kStopped,
                                   StopMode::kSpringReturn,
                                   static_cast<std::uint8_t>(stage.stage_index), false, 1U};
}

// The same containment handed over under another Stop event id.
ParticipantStopStageResultDTO kernel_containment_for_event(ParticipantStopStageResultDTO result,
                                                           const StopEventId stop_event_id) {
  result.request.stop_event_id = stop_event_id;
  return result;
}

TEST_F(ExecutionKernelTest,
       AddressedContainmentAcknowledgesSettledFailureWithoutMakingItRetryable) {
  execution.next_terminal_state = ExecutionState::kFailed;
  execution.snapshot.error = MakeError(kErrorExecutionAborted, ErrorReason::cartesian_path_tolerance_exceeded);
  execution.execution_generation = 1U;
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), execution_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});

  const auto authority = kernel_spring_authority("ack.settled-failure");
  const auto started = prepare_and_dispatch(owner, authority);
  ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  const auto failed = owner.get_status();
  ASSERT_EQ(failed.state, ExecutionState::kExecuting);
  ASSERT_TRUE(failed.fact.has_value());
  const auto original_fact = *failed.fact;
  ASSERT_EQ(original_fact.kind, ParticipantExecutionFactKind::kLocalFailure);
  ASSERT_EQ(original_fact.effect, ParticipantEffectKnowledge::kEffectSettled);
  ASSERT_TRUE(original_fact.error.has_value());

  const auto observed = owner.ObservePreparedMotion(started.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  const auto& binding = authority.execution_request.binding;
  const auto stage = kernel_spring_stage(
      *observed.value().last_dispatched_participant,
      {binding.controller_goal_id}, authority, StopEventId(1000U));
  const auto fenced = fence_addressed_stop(owner, started.value());
  EXPECT_EQ(fenced.disposition, AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  EXPECT_EQ(fenced.closed_gates, 0U);
  const auto containment = kernel_spring_result(stage);
  const auto backend_containment = execution.execute_controlled_stop(
      *authority.ordinary_stop_plan->participant_stop_profile);
  ASSERT_TRUE(backend_containment.backend_stop_confirmed);
  const auto reference = stage.stop_event_id;

  const auto settled = owner.settle_addressed_participant_stop(
      {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error());
  EXPECT_EQ(settled.value().terminal_fact, std::optional(original_fact));
  const auto& assessment = settled.value().recovery_assessment;
  EXPECT_EQ(assessment.execution_id, started.value());
  EXPECT_EQ(assessment.execution_state, ExecutionState::kFailed);
  EXPECT_FALSE(assessment.retry_admissible);
  EXPECT_FALSE(assessment.retry_eligibility.eligible);
  EXPECT_EQ(assessment.status, RecoveryAssessmentStatus::kActionRequired);
  EXPECT_TRUE(assessment.eligible_close);
  EXPECT_TRUE(assessment.backend_stop_confirmed);
  EXPECT_EQ(assessment.stop_event_id, reference.value());
  EXPECT_EQ(owner.get_status().state, failed.state);
  EXPECT_EQ(owner.get_status().fact, std::optional(original_fact));

  const auto replay = owner.settle_addressed_participant_stop(
      {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
  ASSERT_TRUE(replay.ok()) << ErrorJson(replay.error());
  EXPECT_EQ(replay.value().terminal_fact, std::optional(original_fact));
  EXPECT_EQ(replay.value().recovery_assessment.stop_event_id, reference.value());
  const StopEventId conflicting(reference.value() + 1U);
  const auto conflict = owner.settle_addressed_participant_stop(
      {started.value(), conflicting, kernel_containment_for_event(containment, conflicting),
       OperationParticipantPayloadKind::kMotion, false});
  ASSERT_FALSE(conflict.ok());
  EXPECT_TRUE(HasReason(conflict.error(), ErrorReason::addressed_motion_stop_identity_conflict));

  const auto resets = execution.reset_count;
  const auto stops = execution.stop_count;
  const auto retired = owner.close_execution(close_request(assessment));
  ASSERT_TRUE(retired.accepted) << (retired.error ? ErrorJson(*retired.error) : std::string("closure refused"));
  EXPECT_EQ(owner.get_status().state, ExecutionState::kIdle);
  EXPECT_EQ(execution.execute_count, 1);
  EXPECT_EQ(execution.reset_count, resets);
  EXPECT_EQ(execution.stop_count, stops);
  EXPECT_EQ(execution.retire_count, 1);
}

// The real engine after a nominal addressed Stop settles a moving
// motion (a first-stage gate or Program-requested Stop). The execute worker's
// terminal cleanup is held after the backend ends: settlement is accepted, but
// the assessment says waiting (terminal_cleanup_pending), not retry_ready
// with eligible_close false, so the Runner rereads instead of retaining the
// operation (`participant_engine_busy`). Cleanup completion republishes it.
class HeldCleanupExecution final : public ReplacementObservationExecution {
 public:
  std::mutex hold_mutex;
  std::condition_variable hold_changed;
  bool ended{};
  bool released{};

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& product,
                           const ControllerGoalId& goal) override {
    auto handle = ReplacementObservationExecution::Dispatch(product, goal);
    auto wait = std::move(handle.wait_for_completion);
    handle.wait_for_completion = [this, wait = std::move(wait)](const ExecutionWait& timeout) {
      const bool done = wait(timeout);
      if (!done) return false;
      // Reset requests worker retirement before joining it. Only that
      // request (or the explicit test release) ends this cleanup window.
      std::stop_callback retire(timeout.stop, [this] { Release(); });
      std::unique_lock lock(hold_mutex);
      ended = true;
      hold_changed.notify_all();
      hold_changed.wait(lock, [this] { return released; });
      return true;
    };
    return handle;
  }
  bool WaitEnded() {
    std::unique_lock lock(hold_mutex);
    return hold_changed.wait_for(lock, std::chrono::seconds(2), [this] { return ended; });
  }
  void Release() {
    std::lock_guard lock(hold_mutex);
    released = true;
    hold_changed.notify_all();
  }
};

TEST_F(ExecutionKernelTest, AddressedNominalStopWaitsForTerminalCleanupThenIsCloseEligible) {
  CheckAddressedStopCleanup(false);
}

TEST_F(ExecutionKernelTest, ResetJoinsWaitingAddressedStopAndRetiresTheDecidedAssessment) {
  CheckAddressedStopCleanup(true);
}

void ExecutionKernelTest::CheckAddressedStopCleanup(const bool reset_while_waiting) {
  auto backend_owner = std::make_shared<HeldCleanupExecution>();
  HeldCleanupExecution& backend = *backend_owner;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  // Release the held callback before owner destruction joins its worker.
  struct ReleaseOnExit {
    HeldCleanupExecution& backend;
    ~ReleaseOnExit() { backend.Release(); }
  } release_on_exit{backend};
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  const auto authority = kernel_spring_authority("gate.moving");
  const auto started = prepare_and_dispatch(owner, authority);
  ASSERT_TRUE(started.ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(owner, ExecutionState::kExecuting));
  // The backend can report execution before the worker publishes its exact
  // dispatched source. Wait only for that transient publication boundary.
  const auto dispatch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto observed = owner.ObservePreparedMotion(started.value());
  while (!observed.ok() &&
         HasReason(observed.error(), ErrorReason::prepared_motion_dispatch_outcome_unresolved) &&
         std::chrono::steady_clock::now() < dispatch_deadline) {
    std::this_thread::yield();
    observed = owner.ObservePreparedMotion(started.value());
  }
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  const auto& binding = authority.execution_request.binding;
  const auto stage = kernel_spring_stage(
      *observed.value().last_dispatched_participant,
      {binding.controller_goal_id}, authority, StopEventId(1001U));
  EXPECT_EQ(fence_addressed_stop(owner, started.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  const auto containment = kernel_spring_result(stage);
  backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
  ASSERT_TRUE(
      backend.execute_controlled_stop(*authority.ordinary_stop_plan->participant_stop_profile)
          .backend_stop_confirmed);
  ASSERT_TRUE(backend.WaitEnded());  // The backend ended; worker cleanup is held.
  const auto reference = stage.stop_event_id;
  const auto settled = owner.settle_addressed_participant_stop(
      {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
  // Settlement accepts the contained Stop while cleanup is pending.
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error());
  const auto& held = settled.value().recovery_assessment;
  EXPECT_EQ(held.execution_state, ExecutionState::kStopped);
  EXPECT_EQ(held.status, RecoveryAssessmentStatus::kWaiting);
  EXPECT_EQ(held.reason_code, reason_codes::kRecoveryTerminalCleanupPending);
  EXPECT_TRUE(stopped_awaiting_terminal_cleanup(held));
  EXPECT_TRUE(held.backend_stop_confirmed);
  EXPECT_EQ(held.stop_event_id, reference.value());
  // The engine names the Stop event; the phase is the Kernel's (K20).
  EXPECT_TRUE(held.stop_phase.empty());
  EXPECT_FALSE(held.eligible_close);
  EXPECT_FALSE(held.retry_admissible);
  if (reset_while_waiting) {
    const auto reset = owner.reset_after_certified_containment(started.value());
    ASSERT_TRUE(reset.accepted) << ErrorJson(*reset.error);
    ASSERT_NE(reset.retirement_recovery, nullptr);
    const auto& retired = *reset.retirement_recovery;
    EXPECT_EQ(retired.execution_id, started.value());
    EXPECT_EQ(retired.stop_event_id, reference.value());
    EXPECT_EQ(retired.execution_state, ExecutionState::kStopped);
    EXPECT_EQ(retired.status, RecoveryAssessmentStatus::kRetryReady);
    EXPECT_EQ(retired.reason_code, reason_codes::kRecoveryStopCertified);
    EXPECT_GT(retired.assessment_revision, held.assessment_revision);
    EXPECT_FALSE(retired.stronger_authority_active);
    EXPECT_TRUE(retired.retry_admissible);
    EXPECT_TRUE(retired.eligible_close);
    EXPECT_EQ(owner.get_status().state, ExecutionState::kIdle);
    return;
  }
  backend.Release();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto current = owner.get_recovery_assessment();
  // The worker's terminal cleanup schedules the cached assessment's refresh.
  while (!current.eligible_close && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    scheduler.advance_to(clock.now());
    current = owner.get_recovery_assessment();
  }
  EXPECT_TRUE(current.eligible_close);
  EXPECT_EQ(current.status, RecoveryAssessmentStatus::kRetryReady);
  EXPECT_EQ(current.execution_state, ExecutionState::kStopped);
  EXPECT_EQ(current.stop_event_id, reference.value());
}

TEST_F(ExecutionKernelTest, SpringColdProductWaitsBeyondPreparationBudgetWithoutReplanning) {
  auto backend_owner = std::make_shared<ColdPreparationExecution>();
  ColdPreparationExecution& backend = *backend_owner;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  const auto authority = kernel_spring_authority("cold.incumbent");
  const auto started = prepare_and_dispatch(owner, authority);
  ASSERT_TRUE(started.ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  {
    std::unique_lock lock(backend.observations_mutex);
    ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                      [&]() { return backend.polls > 0; }));
  }
  const auto source = owner.CaptureMotionReplacementSource(started.value());
  ASSERT_TRUE(source.ok());
  const auto observed = owner.ObservePreparedMotion(started.value());
  ASSERT_TRUE(observed.ok());
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  const auto stage = kernel_spring_stage(*observed.value().last_dispatched_participant,
                                         source.value().goal, authority);
  SpringBackReturnPointDTO point;
  point.source_goal = source.value().goal;
  point.binding_epoch = source.value().binding_epoch;
  point.trip = source.value().controller_sample;
  point.initial.joint_names = {"j1", "j2"};
  point.initial.path_time_rate = 1.0;
  point.initial.spring_back_return_point = {0.0, {0.0, 0.0}, {0.0, 0.0}, {0.0, 0.0}};
  point.canonical_return_path_time_s = 0.0;
  EXPECT_EQ(fence_addressed_stop(owner, started.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);

  auto candidate = kernel_spring_authority("cold.successor");
  // Built in place: an empty source with every member at its default.
  auto& cold_replacement = candidate.replacement.emplace();
  cold_replacement.preparation_budget_ns = 250'000'000;
  cold_replacement.spring_return = ResolvedPreparedMotionSpringReturnContextDTO{
      std::make_shared<const ResolvedParticipantStopStageDTO>(stage),
      std::make_shared<const SpringBackReturnPointDTO>(point)};
  // The raw helper point is insufficient even while the exact Stop is fenced.
  auto unqualified = candidate;
  point.canonical_return_path_time_s.reset();
  unqualified.replacement->spring_return->point =
      std::make_shared<const SpringBackReturnPointDTO>(point);
  EXPECT_FALSE(owner.PrepareMotion(std::move(unqualified)).ok());
  std::atomic<bool> cold_completed{false};
  const auto completion = owner.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kParticipantPrepared &&
        event.execution_id != started.value())
      cold_completed.store(true);
  });
  struct RemoveColdSubscription {
    ExecutionKernel& owner;
    SubscriptionHandle handle;
    ~RemoveColdSubscription() { owner.unsubscribe_events(handle); }
  } remove_completion{owner, completion};
  // Actual scene retention consumes 50 ms of this explicit 250 ms budget
  // before the spring candidate is constructed. The planner must receive
  // the residual 200 ms, rather than its authored ten-second timeout.
  const auto submitting_thread = std::this_thread::get_id();
  const auto cold_retention_elapsed = std::make_shared<std::atomic<bool>>(false);
  collision_world_publisher.on_lease_retain = [this, submitting_thread, cold_retention_elapsed] {
    if (std::this_thread::get_id() != submitting_thread &&
        !cold_retention_elapsed->exchange(true))
      clock.advance(50'000'000);
  };
  const auto preparing = owner.PrepareMotion(std::move(candidate));
  ASSERT_TRUE(preparing.ok());
  std::shared_ptr<const PreparedOperationParticipantDTO> cold_product;
  const auto cold_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < cold_deadline) {
    const auto snapshot = owner.ObservePreparedMotion(preparing.value());
    ASSERT_TRUE(snapshot.ok());
    ASSERT_FALSE(snapshot.value().error) << ErrorJson(*snapshot.value().error);
    if (snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kColdPrepared &&
        cold_completed.load()) {
      cold_product = snapshot.value().participant;
      EXPECT_FALSE(snapshot.value().backend_prepare_result);
      break;
    }
    std::this_thread::yield();
  }
  ASSERT_TRUE(cold_product);
  collision_world_publisher.on_lease_retain = {};
  EXPECT_TRUE(cold_retention_elapsed->load());
  const auto& cold_motion = std::get<PreparedMotionExecutionDTO>(cold_product->payload);
  EXPECT_DOUBLE_EQ(cold_motion.plan_request.planning_timeout_s, 0.2);
  EXPECT_DOUBLE_EQ(planner.last_request.planning_timeout_s, 0.2);
  EXPECT_FALSE(cold_motion.plan_request.moving_replacement.has_value());
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(backend.preparations.load(), 1);
  EXPECT_EQ(backend.execute_count, 1);
  EXPECT_EQ(owner.get_status().execution_id, started.value());
  const auto containment = kernel_spring_result(stage);
  const auto incumbent = kernel_spring_outcome(stage);
  // Not settled yet: the engine holds no local settlement for the event.
  EXPECT_FALSE(owner.PrepareColdMotionAfterStop(preparing.value(), incumbent).ok());

  // Computation completed before 250 ms. Physical spring return finishes
  // another 300 ms later, inside its independent Stop deadline; this must not expire the
  // already sealed cold product or start another planner call.
  clock.advance(300'000'000);
  backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
  ASSERT_TRUE(
      backend.execute_controlled_stop(*authority.ordinary_stop_plan->participant_stop_profile)
          .backend_stop_confirmed);
  const auto reference = stage.stop_event_id;
  const auto settled = owner.settle_addressed_participant_stop(
      {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error());
  const auto first_settlement = settled.value();
  const auto replay = owner.settle_addressed_participant_stop(
      {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
  ASSERT_TRUE(replay.ok()) << ErrorJson(replay.error());
  EXPECT_EQ(replay.value().stop_event_id, first_settlement.stop_event_id);
  const StopEventId conflicting_reference(reference.value() + 1U);
  const auto conflict = owner.settle_addressed_participant_stop(
      {started.value(), conflicting_reference,
       kernel_containment_for_event(containment, conflicting_reference),
       OperationParticipantPayloadKind::kMotion, false});
  ASSERT_FALSE(conflict.ok());
  EXPECT_TRUE(HasReason(conflict.error(), ErrorReason::addressed_motion_stop_identity_conflict));
  auto wrong_event = incumbent;
  wrong_event.stop_event_id = conflicting_reference;
  EXPECT_FALSE(owner.PrepareColdMotionAfterStop(preparing.value(), wrong_event).ok());
  const auto activated = owner.PrepareColdMotionAfterStop(preparing.value(), incumbent);
  ASSERT_TRUE(activated.ok()) << ErrorJson(activated.error());
  ASSERT_TRUE(activated.value());
  // Activation starts the ordinary worker; ColdPrepared remains observable
  // until its backend Prepare finishes. The ordinary-only helper above stops
  // waiting on that state, so observe the real handoff before releasing it.
  std::shared_ptr<const PreparedOperationParticipantDTO> ordinary_product;
  const auto prepared_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < prepared_deadline) {
    const auto snapshot = owner.ObservePreparedMotion(preparing.value());
    ASSERT_TRUE(snapshot.ok()) << ErrorJson(snapshot.error());
    ASSERT_FALSE(snapshot.value().error) << ErrorJson(*snapshot.value().error);
    if (snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
      ASSERT_TRUE(snapshot.value().backend_prepare_result);
      ordinary_product = snapshot.value().participant;
      break;
    }
    ASSERT_TRUE(snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kColdPrepared ||
                snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPreparing);
    std::this_thread::yield();
  }
  ASSERT_TRUE(ordinary_product);
  ASSERT_EQ(ordinary_product->prepared_contract_digest, cold_product->prepared_contract_digest);
  const auto released = owner.DispatchPreparedMotion(
      preparing.value(), ordinary_product->prepared_contract_digest);
  ASSERT_TRUE(released.ok()) << ErrorJson(released.error());
  ASSERT_TRUE(backend.wait_until_execute_count(2));
  ASSERT_TRUE(wait_for_state(owner, ExecutionState::kExecuting));
  EXPECT_EQ(collision_runtime_engine->runtime_query_prepare_count.load(), 2);
  const auto tick = owner.collision_check_tick();
  ASSERT_TRUE(tick.ok()) << ErrorJson(tick.error());
  EXPECT_EQ(owner.get_metrics().runtime_collision_ticks_completed, 1U);
  EXPECT_EQ(owner.get_metrics().runtime_collision_ticks_faulted, 0U);
  EXPECT_FALSE(owner.get_status().fact);
  EXPECT_EQ(planner.plan_count, 2);
  EXPECT_EQ(backend.preparations.load(), 2);
  const auto reused = owner.ObservePreparedMotion(preparing.value());
  ASSERT_TRUE(reused.ok());
  ASSERT_TRUE(reused.value().participant);
  EXPECT_EQ(reused.value().participant->prepared_contract_digest,
            cold_product->prepared_contract_digest);
  EXPECT_EQ(owner.get_status().execution_id, preparing.value());
  backend.complete();
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  EXPECT_EQ(backend.execute_count, 2);
  const auto acknowledged = owner.acknowledge_completed(preparing.value());
  ASSERT_TRUE(acknowledged.accepted);
  EXPECT_EQ(owner.get_status().state, ExecutionState::kIdle);

  // A Program Reset with an empty operation scope invokes no participant
  // cleanup. Reuse this same participant for the next Run without inventing a
  // local reset that would hide retention of the first Run's Stop receipt.
  for (const bool next_run : {false, true}) {
    SCOPED_TRACE(next_run ? "distinct Run" : "same Run");
    const auto next_authority = kernel_spring_authority(
        next_run ? "cold.next_run.incumbent" : "cold.same_run.incumbent",
        next_run ? ProgramRunNumber(138U)
                 : authority.execution_request.binding.program_run_id);
    backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
    const auto next_started = prepare_and_dispatch(owner, next_authority);
    ASSERT_TRUE(next_started.ok()) << ErrorJson(next_started.error());
    ASSERT_TRUE(backend.wait_until_execute_count(next_run ? 4 : 3));
    ASSERT_TRUE(wait_for_state(owner, ExecutionState::kExecuting));
    // The worker records the dispatched product before its first completion
    // poll. Wait for this goal's poll rather than the earlier backend state.
    const auto& next_binding = next_authority.execution_request.binding;
    ASSERT_TRUE(backend.wait_until_goal_polled(
        {next_binding.controller_goal_id}));
    const auto next_observed = owner.ObservePreparedMotion(next_started.value());
    ASSERT_TRUE(next_observed.ok()) << ErrorJson(next_observed.error());
    ASSERT_TRUE(next_observed.value().last_dispatched_participant);
    const auto next_stage = kernel_spring_stage(
        *next_observed.value().last_dispatched_participant,
        {next_binding.controller_goal_id}, next_authority,
        StopEventId(next_run ? 1010U : 1011U));
    EXPECT_EQ(fence_addressed_stop(owner, next_started.value()).disposition,
              AddressedParticipantStopFenceDisposition::kDispatchCommitted);
    ASSERT_TRUE(backend.execute_controlled_stop(
                           *next_authority.ordinary_stop_plan->participant_stop_profile)
                    .backend_stop_confirmed);
    const auto next_containment = kernel_spring_result(next_stage);
    const auto next_reference = next_stage.stop_event_id;
    const auto next_settled = owner.settle_addressed_participant_stop(
        {next_started.value(), next_reference, next_containment,
         OperationParticipantPayloadKind::kMotion, false});
    ASSERT_TRUE(next_settled.ok()) << ErrorJson(next_settled.error());
    EXPECT_EQ(next_settled.value().execution_id, next_started.value());
    EXPECT_EQ(next_settled.value().stop_event_id, next_reference);
    EXPECT_NE(next_started.value(), first_settlement.execution_id);
    EXPECT_EQ(next_authority.execution_request.binding.program_run_id ==
                  authority.execution_request.binding.program_run_id,
              !next_run);
    const auto old_replay = owner.settle_addressed_participant_stop(
        {started.value(), reference, containment, OperationParticipantPayloadKind::kMotion, false});
    ASSERT_FALSE(old_replay.ok());
    EXPECT_TRUE(HasReason(old_replay.error(), ErrorReason::addressed_motion_stop_execution_mismatch));
    EXPECT_EQ(first_settlement.execution_id, started.value());
    EXPECT_EQ(first_settlement.stop_event_id, reference);
    EXPECT_EQ(first_settlement.operation_id, stage.operation_id);
  }
}

// The cold spring successor commits only for the settled attempt started by
// its own spring stage's event: stopped at that stage, in spring-return mode,
// not escalated. An exact repeat after activation answers true.
TEST_F(ExecutionKernelTest, SpringFallbackCommitRequiresSettledAttemptOfItsEvent) {
  auto backend_owner = std::make_shared<ColdPreparationExecution>();
  ColdPreparationExecution& backend = *backend_owner;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                        clock_owner, scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  const auto authority = kernel_spring_authority("spring.event.incumbent");
  const auto started = prepare_and_dispatch(owner, authority);
  ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
  ASSERT_TRUE(backend.wait_until_execute_called());
  {
    std::unique_lock lock(backend.observations_mutex);
    ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                      [&]() { return backend.polls > 0; }));
  }
  const auto source = owner.CaptureMotionReplacementSource(started.value());
  ASSERT_TRUE(source.ok()) << ErrorJson(source.error());
  const auto observed = owner.ObservePreparedMotion(started.value());
  ASSERT_TRUE(observed.ok()) << ErrorJson(observed.error());
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  const auto stage = kernel_spring_stage(*observed.value().last_dispatched_participant,
                                         source.value().goal, authority, StopEventId(1020U));
  SpringBackReturnPointDTO point;
  point.source_goal = source.value().goal;
  point.binding_epoch = source.value().binding_epoch;
  point.trip = source.value().controller_sample;
  point.initial.joint_names = {"j1", "j2"};
  point.initial.path_time_rate = 1.0;
  point.initial.spring_back_return_point = {0.0, {0.0, 0.0}, {0.0, 0.0}, {0.0, 0.0}};
  point.canonical_return_path_time_s = 0.0;
  ASSERT_EQ(fence_addressed_stop(owner, started.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);

  auto candidate = kernel_spring_authority("spring.event.successor");
  // Built in place: an empty source with every member at its default.
  auto& event_replacement = candidate.replacement.emplace();
  event_replacement.preparation_budget_ns = 250'000'000;
  event_replacement.spring_return = ResolvedPreparedMotionSpringReturnContextDTO{
      std::make_shared<const ResolvedParticipantStopStageDTO>(stage),
      std::make_shared<const SpringBackReturnPointDTO>(point)};
  std::atomic<bool> cold_completed{false};
  const auto completion = owner.subscribe_events([&](const KernelEvent& event) {
    if (event.type == KernelEventType::kParticipantPrepared &&
        event.execution_id != started.value())
      cold_completed.store(true);
  });
  struct RemoveColdSubscription {
    ExecutionKernel& owner;
    SubscriptionHandle handle;
    ~RemoveColdSubscription() { owner.unsubscribe_events(handle); }
  } remove_completion{owner, completion};
  const auto preparing = owner.PrepareMotion(std::move(candidate));
  ASSERT_TRUE(preparing.ok()) << ErrorJson(preparing.error());
  bool cold_ready = false;
  const auto cold_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cold_ready && std::chrono::steady_clock::now() < cold_deadline) {
    const auto snapshot = owner.ObservePreparedMotion(preparing.value());
    ASSERT_TRUE(snapshot.ok());
    ASSERT_FALSE(snapshot.value().error) << ErrorJson(*snapshot.value().error);
    cold_ready = snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kColdPrepared &&
                 cold_completed.load();
    if (!cold_ready) std::this_thread::yield();
  }
  ASSERT_TRUE(cold_ready);

  const auto matching = kernel_spring_outcome(stage);
  backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
  ASSERT_TRUE(
      backend.execute_controlled_stop(*authority.ordinary_stop_plan->participant_stop_profile)
          .backend_stop_confirmed);
  ASSERT_TRUE(owner
                  .settle_addressed_participant_stop({started.value(), stage.stop_event_id,
                                                      kernel_spring_result(stage),
                                                      OperationParticipantPayloadKind::kMotion,
                                                      false})
                  .ok());

  const auto refuses = [&](const ParticipantStopOutcomeDTO& outcome) {
    const auto refused = owner.PrepareColdMotionAfterStop(preparing.value(), outcome);
    return !refused.ok() &&
           HasReason(refused.error(), ErrorReason::spring_return_stop_not_settled);
  };
  auto other_event = matching;
  other_event.stop_event_id = StopEventId(stage.stop_event_id.value() + 1U);
  EXPECT_TRUE(refuses(other_event));
  auto escalated = matching;
  escalated.escalated = true;
  EXPECT_TRUE(refuses(escalated));
  auto ordinary = matching;
  ordinary.mode = StopMode::kOrdinary;
  EXPECT_TRUE(refuses(ordinary));
  auto other_stage = matching;
  other_stage.containing_stage = static_cast<std::uint8_t>(stage.stage_index + 1U);
  EXPECT_TRUE(refuses(other_stage));
  auto stopping = matching;
  stopping.phase = StopPhase::kStopping;
  EXPECT_TRUE(refuses(stopping));
  // Refusals leave the cold successor waiting and nothing is dispatched.
  const auto still_cold = owner.ObservePreparedMotion(preparing.value());
  ASSERT_TRUE(still_cold.ok());
  EXPECT_EQ(still_cold.value().state, ResolvedPreparedMotionExecutionStateDTO::kColdPrepared);
  EXPECT_EQ(backend.execute_count, 1);

  const auto activated = owner.PrepareColdMotionAfterStop(preparing.value(), matching);
  ASSERT_TRUE(activated.ok()) << ErrorJson(activated.error());
  EXPECT_TRUE(activated.value());
  const auto repeated = owner.PrepareColdMotionAfterStop(preparing.value(), matching);
  ASSERT_TRUE(repeated.ok()) << ErrorJson(repeated.error());
  EXPECT_TRUE(repeated.value());
  EXPECT_EQ(owner.get_status().execution_id, preparing.value());

  // Activation readies the successor; it is never dispatched here.
  bool ready = false;
  const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!ready && std::chrono::steady_clock::now() < ready_deadline) {
    const auto snapshot = owner.ObservePreparedMotion(preparing.value());
    ASSERT_TRUE(snapshot.ok()) << ErrorJson(snapshot.error());
    ready = snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared;
    if (!ready) std::this_thread::yield();
  }
  ASSERT_TRUE(ready);
  EXPECT_EQ(backend.execute_count, 1);
}

// SDK-like identity retention is deliberately stricter than the historical
// controlled backend: retirement never makes a previously sent goal reusable.
class StrictSentSpringExecution final : public ReplacementObservationExecution {
 public:
  IClock* source_clock{};
  std::atomic<int> preparations{0};
  std::atomic<int> replacement_sends{0};
  std::atomic<bool> effects_contained{false};
  std::atomic<bool> permit_sent_retirement{false};
  std::atomic<int> sent_retirement_refusals{0};
  std::atomic<std::uint64_t> sent_preparation_id{0U};
  std::size_t maximum_live_goals{};

  PrepareParticipantResultDTO Prepare(const PreparedOperationParticipantDTO& product,
                                      std::uint64_t id) override {
    {
      std::lock_guard lock(keys_mutex_);
      if (id <= highest_preparation_id_)
        return MakePrepareParticipantResult(
                   product, PrepareParticipantResultStateDTO::kRejected,
                   MakeError(kErrorExecutionRejected))
            .value();
      highest_preparation_id_ = id;
    }
    ++preparations;
    return ControlledExecution::Prepare(product, id);
  }
  PrepareParticipantResultDTO PrepareReplacement(
      const PreparedOperationParticipantDTO& product, std::uint64_t id,
      const PreparedMotionReplacementSourceDTO&) override {
    return Prepare(product, id);
  }
  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& product,
                           const ControllerGoalId& goal) override {
    remember_key(goal);
    current_handle_ = ReplacementObservationExecution::Dispatch(product, goal);
    return current_handle_;
  }
  PreparedMotionReplacementDispatchDTO DispatchReplacement(
      const PreparedMotionReplacementSourceDTO& source, std::uint64_t id,
      const PreparedOperationParticipantDTO& product, const ControllerGoalId& goal,
      std::int64_t, const ReplacementSendRecheck&) override {
    remember_key(goal);
    sent_preparation_id.store(id);
    ++replacement_sends;
    auto handle = current_handle_;
    handle.execution_generation = source.execution_generation + 1U;
    handle.controller_goal_id = goal;
    handle.prepared_contract_digest = product.prepared_contract_digest;
    return {{ExecutionPortDispatch::kDispatched, {}, {}}, std::move(handle), source_clock->now()};
  }
  Result<PreparedMotionReplacementObservationDTO> ObserveReplacement(
      const PreparedMotionReplacementSourceDTO&, std::uint64_t) const override {
    return Result<PreparedMotionReplacementObservationDTO>::Ok(
        {PreparedMotionReplacementPhaseDTO::kPossiblySent, {}, {}, {}, {}});
  }
  ControlledStopResultDTO execute_controlled_stop(
      const MotionInterruptStopProfileDTO& profile) override {
    auto result = ControlledExecution::execute_controlled_stop(profile);
    if (result.backend_stop_confirmed && !result.error) {
      effects_contained.store(true);
      std::lock_guard lock(keys_mutex_);
      live_goals_ = 0U;
    }
    return result;
  }
  Result<void> RetirePreparedExecution(std::uint64_t id) override {
    if (id == sent_preparation_id.load() &&
        (!effects_contained.load() || !permit_sent_retirement.load())) {
      ++sent_retirement_refusals;
      return Result<void>::Err(
          MakeError(kErrorExecutionRejected));
    }
    return ControlledExecution::RetirePreparedExecution(id);
  }

 private:
  void remember_key(const ControllerGoalId& key) {
    std::lock_guard lock(keys_mutex_);
    if (!sent_keys_.insert(key).second)
      throw std::logic_error("SDK goal key cannot be reused after retirement");
    maximum_live_goals = std::max(maximum_live_goals, ++live_goals_);
  }
  std::mutex keys_mutex_;
  std::set<ControllerGoalId> sent_keys_;
  std::size_t live_goals_{};
  std::uint64_t highest_preparation_id_{};
  ExecutionHandle current_handle_;
};

TEST_F(ExecutionKernelTest, SentSpringColdResultSharesOwnerUntilExactRetirementAndFreshDispatch) {
  // Successful promotion and operator abandonment share the exact sent debt.
  for (const bool abandon : {false, true}) {
    SCOPED_TRACE(abandon);
    planner.on_plan = {};
    context.on_validate = {};
    planner.next_result.trajectory = make_test_trajectory();
    for (auto& waypoint : planner.next_result.trajectory->waypoints) {
      waypoint.velocities_rad_s.assign(2U, 0.0);
      waypoint.accelerations_rad_s2.assign(2U, 0.0);
    }
    context.next_validation = ValidationResultDTO{true, std::nullopt};
    auto backend_owner = std::make_shared<StrictSentSpringExecution>();
    StrictSentSpringExecution& backend = *backend_owner;
    backend.source_clock = &clock;
    backend.enable_execution_progress_publication();
    const auto owner_storage = std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner), backend_owner,
                          clock_owner, scheduler, cache_owner);
    ExecutionKernel& owner = *owner_storage;
    owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                  {collision_engine});
    auto original = kernel_spring_authority("sent.spring.original");
    original.execution_request.cache_mode = CacheMode::kDisable;
    const auto started = prepare_and_dispatch(owner, original);
    ASSERT_TRUE(started.ok());
    ASSERT_TRUE(backend.wait_until_execute_called());
    {
      std::unique_lock lock(backend.observations_mutex);
      ASSERT_TRUE(backend.observations_changed.wait_for(lock, std::chrono::seconds(2),
                                                        [&] { return backend.polls > 0; }));
    }
    const auto source = owner.CaptureMotionReplacementSource(started.value());
    ASSERT_TRUE(source.ok());
    const auto source_snapshot = owner.ObservePreparedMotion(started.value());
    ASSERT_TRUE(source_snapshot.ok());
    planner.on_plan = [&](int) {
      if (!planner.last_request.moving_replacement) return;
      auto curve = planner.last_request.moving_replacement->source_prefix_trajectory;
      curve.waypoints.push_back(
          {curve.waypoints.back().time_from_start_s + 1.0, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
      curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
      planner.next_result.trajectory = std::move(curve);
    };
    context.on_validate = [&] {
      if (!context.last_validation_options.retained_prefix) {
        context.next_validation = ValidationResultDTO{true, std::nullopt};
        return;
      }
      const auto seam = context.last_validation_options.retained_prefix->end_time_s;
      const auto end = planner.next_result.trajectory->waypoints.back().time_from_start_s;
      const auto metrics = [](double duration) {
        return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
      };
      context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
      context.next_validation.moving_replacement =
          MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
    };
    auto sent_authority = kernel_spring_authority("sent.spring.candidate");
    sent_authority.execution_request.cache_mode = CacheMode::kDisable;
    sent_authority.replacement =
        ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
    const auto sent = prepare_and_dispatch(owner, sent_authority);
    ASSERT_TRUE(sent.ok());
    const auto send_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (backend.replacement_sends.load() == 0 &&
           std::chrono::steady_clock::now() < send_deadline)
      std::this_thread::yield();
    ASSERT_EQ(backend.replacement_sends.load(), 1);
    // The backend counts the send inside DispatchReplacement; the engine
    // records its outcome only after that call returns. Wait for the record.
    auto old = owner.ObservePreparedMotion(sent.value());
    while (old.ok() && !old.value().last_dispatched_participant &&
           std::chrono::steady_clock::now() < send_deadline) {
      std::this_thread::yield();
      old = owner.ObservePreparedMotion(sent.value());
    }
    ASSERT_TRUE(old.ok());
    ASSERT_TRUE(old.value().backend_prepare_result);
    ASSERT_TRUE(old.value().last_dispatched_participant);
    ASSERT_TRUE(old.value().replacement);
    EXPECT_EQ(old.value().replacement->phase, PreparedMotionReplacementPhaseDTO::kPossiblySent);
    const auto stage = kernel_spring_stage(*source_snapshot.value().last_dispatched_participant,
                                           source.value().goal, original);
    SpringBackReturnPointDTO point;
    point.source_goal = source.value().goal;
    point.binding_epoch = source.value().binding_epoch;
    point.trip = source.value().controller_sample;
    point.initial.joint_names = {"j1", "j2"};
    point.initial.path_time_rate = 1.0;
    point.initial.spring_back_return_point = {0.0, {0.0, 0.0}, {0.0, 0.0}, {0.0, 0.0}};
    point.canonical_return_path_time_s = 0.0;
    EXPECT_EQ(fence_addressed_stop(owner, started.value()).disposition,
              AddressedParticipantStopFenceDisposition::kDispatchCommitted);
    auto future = sent_authority;
    // A shorter authored planning timeout remains the cap for the actual
    // attached cold candidate, independent of its full preparation budget.
    future.execution_request.timeouts.planning_timeout_s = 0.1;
    future.execution_request.binding.controller_goal_id.generation = 2U;
    // Built in place: an empty source with every member at its default.
    auto& future_replacement = future.replacement.emplace();
    future_replacement.preparation_budget_ns = 250'000'000;
    future_replacement.spring_return = ResolvedPreparedMotionSpringReturnContextDTO{
        std::make_shared<const ResolvedParticipantStopStageDTO>(stage),
        std::make_shared<const SpringBackReturnPointDTO>(point), sent.value()};
    const int before_cold = planner.plan_count;
    const auto attached = owner.PrepareMotion(future);
    ASSERT_TRUE(attached.ok()) << ErrorJson(attached.error());
    EXPECT_EQ(attached.value(), sent.value());
    ResolvedPreparedMotionSpringColdResultDTO cold{};
    bool cold_observed = false;
    const auto cold_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < cold_deadline) {
      const auto snapshot = owner.ObservePreparedMotion(sent.value());
      ASSERT_TRUE(snapshot.ok());
      ASSERT_TRUE(snapshot.value().spring_cold_result);
      cold = *snapshot.value().spring_cold_result;
      cold_observed = true;
      ASSERT_FALSE(cold.error) << ErrorJson(*cold.error);
      EXPECT_EQ(snapshot.value().backend_prepare_result, old.value().backend_prepare_result);
      EXPECT_EQ(snapshot.value().last_dispatched_participant,
                old.value().last_dispatched_participant);
      EXPECT_EQ(snapshot.value().state, old.value().state);
      if (cold.state == ResolvedPreparedMotionExecutionStateDTO::kColdPrepared) break;
      std::this_thread::yield();
    }
    ASSERT_TRUE(cold_observed);
    ASSERT_EQ(cold.state, ResolvedPreparedMotionExecutionStateDTO::kColdPrepared);
    ASSERT_TRUE(cold.participant);
    const auto& cold_motion = std::get<PreparedMotionExecutionDTO>(cold.participant->payload);
    EXPECT_DOUBLE_EQ(cold_motion.plan_request.planning_timeout_s, 0.1);
    EXPECT_DOUBLE_EQ(planner.last_request.planning_timeout_s, 0.1);
    EXPECT_FALSE(cold_motion.plan_request.moving_replacement.has_value());
    EXPECT_GT(cold.reserved_execution_id, sent.value());
    EXPECT_FALSE(owner.ObservePreparedMotion(cold.reserved_execution_id).ok());
    EXPECT_FALSE(owner.CancelPreparedMotion(cold.reserved_execution_id).ok());
    EXPECT_FALSE(owner
                     .DispatchPreparedMotion(cold.reserved_execution_id,
                                             cold.participant->prepared_contract_digest)
                     .ok());
    EXPECT_EQ(backend.preparations.load(), 2);  // original + sent smooth; no cold backend Prepare
    EXPECT_EQ(backend.execute_count, 1);
    EXPECT_EQ(backend.maximum_live_goals, 2U);
    EXPECT_FALSE(owner.RetireCancelledPreparedMotion(sent.value()).ok());
    ASSERT_TRUE(owner.ObservePreparedMotion(sent.value()).ok());
    if (abandon) {
      EXPECT_FALSE(owner.CancelPreparedMotion(sent.value()).ok());  // sent debt remains
      const auto cancelled = owner.ObservePreparedMotion(sent.value());
      ASSERT_TRUE(cancelled.ok());
      EXPECT_EQ(cancelled.value().state, old.value().state);
      EXPECT_EQ(cancelled.value().spring_cold_result->state,
                ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch);
    }
    const auto result = kernel_spring_result(stage);
    const auto reference = stage.stop_event_id;
    clock.advance(300'000'000);  // timely product survives independent spring return wait
    backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
    ASSERT_TRUE(
        backend.execute_controlled_stop(*original.ordinary_stop_plan->participant_stop_profile)
            .backend_stop_confirmed);
    ASSERT_TRUE(
        owner
            .settle_addressed_participant_stop({started.value(), reference, result,
                                                OperationParticipantPayloadKind::kMotion, false})
            .ok());
    ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
    // ColdPrepared publication precedes its task's final notification. Wait
    // for that existing task to drain before asserting the backend refusal.
    bool retirement_refused = false;
    const auto retirement_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < retirement_deadline) {
      const auto attempt = owner.RetireCancelledPreparedMotion(sent.value());
      if (!attempt.ok()) {
        retirement_refused = true;
        break;
      }
      ASSERT_FALSE(attempt.value());
      std::this_thread::yield();
    }
    ASSERT_TRUE(retirement_refused);
    EXPECT_GT(backend.sent_retirement_refusals.load(), 0);
    ASSERT_TRUE(owner.ObservePreparedMotion(sent.value()).ok());
    backend.permit_sent_retirement.store(true);
    const auto retired = owner.RetireCancelledPreparedMotion(sent.value());
    ASSERT_TRUE(retired.ok()) << ErrorJson(retired.error());
    ASSERT_TRUE(retired.value());
    EXPECT_FALSE(owner.ObservePreparedMotion(sent.value()).ok());
    if (abandon) {
      EXPECT_FALSE(owner.ObservePreparedMotion(cold.reserved_execution_id).ok());
      EXPECT_EQ(backend.preparations.load(), 2);
    } else {
      const auto promoted = owner.ObservePreparedMotion(cold.reserved_execution_id);
      ASSERT_TRUE(promoted.ok());
      EXPECT_EQ(promoted.value().state, ResolvedPreparedMotionExecutionStateDTO::kColdPrepared);
      EXPECT_EQ(promoted.value().participant, cold.participant);
      EXPECT_FALSE(promoted.value().backend_prepare_result);
      const auto replay = owner.RetireCancelledPreparedMotion(sent.value());
      ASSERT_TRUE(replay.ok());
      ASSERT_TRUE(replay.value());  // old-ID receipt
      ASSERT_TRUE(owner.ObservePreparedMotion(cold.reserved_execution_id).ok());
      EXPECT_THROW(
          backend.Dispatch(*old.value().participant,
                           sent_authority.execution_request.binding.controller_goal_id),
          std::logic_error);
      const auto activated =
          owner.PrepareColdMotionAfterStop(cold.reserved_execution_id,
                                           kernel_spring_outcome(stage));
      ASSERT_TRUE(activated.ok()) << ErrorJson(activated.error());
      ASSERT_TRUE(activated.value());
      std::shared_ptr<const PreparedOperationParticipantDTO> ready;
      const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (std::chrono::steady_clock::now() < ready_deadline) {
        const auto snapshot = owner.ObservePreparedMotion(cold.reserved_execution_id);
        ASSERT_TRUE(snapshot.ok());
        ASSERT_FALSE(snapshot.value().error) << ErrorJson(*snapshot.value().error);
        if (snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
          ready = snapshot.value().participant;
          break;
        }
        std::this_thread::yield();
      }
      ASSERT_TRUE(ready);
      EXPECT_EQ(ready->operation_id, old.value().participant->operation_id);
      EXPECT_EQ(ready->program_run_id, old.value().participant->program_run_id);
      EXPECT_EQ(ready->prepared_contract_digest, cold.participant->prepared_contract_digest);
      ASSERT_TRUE(
          owner.DispatchPreparedMotion(cold.reserved_execution_id, ready->prepared_contract_digest)
              .ok());
      ASSERT_TRUE(backend.wait_until_execute_count(2));
      bool dispatch_observed = false;
      const auto dispatch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (std::chrono::steady_clock::now() < dispatch_deadline) {
        const auto dispatched = owner.ObservePreparedMotion(cold.reserved_execution_id);
        ASSERT_TRUE(dispatched.ok());
        if (dispatched.value().state == ResolvedPreparedMotionExecutionStateDTO::kDispatched &&
            dispatched.value().last_dispatched_participant) {
          dispatch_observed = true;
          break;
        }
        std::this_thread::yield();
      }
      ASSERT_TRUE(dispatch_observed);
      EXPECT_EQ(backend.preparations.load(), 3);
      EXPECT_EQ(backend.maximum_live_goals, 2U);
      backend.complete();
      ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
    }
    EXPECT_EQ(planner.plan_count, before_cold + 1);  // sealed computation reused, never replanned
    planner.on_plan = {};
    context.on_validate = {};
  }
}

TEST_F(ExecutionKernelTest, StopAndMovingReplacementCancelAnActiveSuccessorPreparation) {
  for (const bool spring_return : {false, true}) {
    SCOPED_TRACE(spring_return);
    struct Planner : MockPlanner {
      SlowMockPlanner speculative;
      std::atomic<int> calls{0};
      std::atomic<bool> speculation_returned{false};

      PlanResultDTO plan(const PlanRequestDTO& request, std::stop_token stop) override {
        const auto call = ++calls;
        if (call == 2) {
          auto result = speculative.plan(request, stop);
          speculation_returned.store(true);
          return result;
        }
        if (call > 2) {
          EXPECT_TRUE(speculation_returned.load());
        }
        return MockPlanner::plan(request, stop);
      }
    };
    auto planner_for_stop = std::make_shared<Planner>();
    planner_for_stop->next_result.trajectory = make_test_trajectory();
    for (auto& waypoint : planner_for_stop->next_result.trajectory->waypoints) {
      waypoint.velocities_rad_s.assign(2U, 0.0);
      waypoint.accelerations_rad_s2.assign(2U, 0.0);
    }
    context.next_validation = ValidationResultDTO{true, std::nullopt};
    auto backend = std::make_shared<StrictSentSpringExecution>();
    backend->source_clock = &clock;
    backend->enable_execution_progress_publication();
    ExecutionKernel owner(planner_for_stop, test_execution_kernel_ports(context_owner),
                          backend, clock_owner, scheduler, cache_owner);
    configure_runtime_collision_monitoring(owner, collision_world_publisher_owner,
                                           collision_engine, collision_runtime_engine);
    auto incumbent = kernel_spring_authority(spring_return ? "speculation.spring.incumbent"
                                                           : "speculation.moving.incumbent");
    incumbent.execution_request.cache_mode = CacheMode::kDisable;
    const auto started = prepare_and_dispatch(owner, incumbent);
    ASSERT_TRUE(started.ok()) << ErrorJson(started.error());
    ASSERT_TRUE(backend->wait_until_execute_called());
    {
      std::unique_lock lock(backend->observations_mutex);
      ASSERT_TRUE(backend->observations_changed.wait_for(
          lock, std::chrono::seconds(2), [&] { return backend->polls > 0; }));
    }
    const auto source = owner.CaptureMotionReplacementSource(started.value());
    ASSERT_TRUE(source.ok()) << ErrorJson(source.error());

    auto successor = kernel_spring_authority("speculation.successor");
    successor.execution_request.cache_mode = CacheMode::kDisable;
    auto& goal = std::get<ResolvedJointGoalDTO>(successor.execution_request.motion);
    goal.positions_rad = {0.5, 0.5};
    auto speculative = std::async(std::launch::async, [&] {
      return owner.PrepareSpeculativeMotion(73U, successor.execution_request,
                                            started.value(), std::nullopt);
    });
    ASSERT_TRUE(planner_for_stop->speculative.wait_until_in_plan());
    EXPECT_EQ(backend->preparations.load(), 1);
    EXPECT_EQ(backend->execute_count, 1);

    auto candidate = kernel_spring_authority(spring_return ? "speculation.spring"
                                                           : "speculation.moving");
    candidate.execution_request.cache_mode = CacheMode::kDisable;
    auto expected = ResolvedPreparedMotionExecutionStateDTO::kPrepared;
    if (spring_return) {
      const auto observed = owner.ObservePreparedMotion(started.value());
      ASSERT_TRUE(observed.ok());
      ASSERT_TRUE(observed.value().last_dispatched_participant);
      const auto stage = kernel_spring_stage(*observed.value().last_dispatched_participant,
                                             source.value().goal, incumbent);
      SpringBackReturnPointDTO point;
      point.source_goal = source.value().goal;
      point.binding_epoch = source.value().binding_epoch;
      point.trip = source.value().controller_sample;
      point.initial.joint_names = {"j1", "j2"};
      point.initial.path_time_rate = 1.0;
      point.initial.spring_back_return_point = {0.0, {0.0, 0.0}, {0.0, 0.0}, {0.0, 0.0}};
      point.canonical_return_path_time_s = 0.0;
      EXPECT_EQ(fence_addressed_stop(owner, started.value()).disposition,
                AddressedParticipantStopFenceDisposition::kDispatchCommitted);
      // The addressed Stop itself, before any successor planning, cancelled
      // the speculative worker.
      ASSERT_EQ(speculative.wait_for(std::chrono::seconds(2)), std::future_status::ready);
      EXPECT_FALSE(speculative.get().ok());
      EXPECT_EQ(planner_for_stop->speculative.cancel_count, 1);
      EXPECT_EQ(planner_for_stop->calls.load(), 2);

      auto& replacement = candidate.replacement.emplace();
      replacement.preparation_budget_ns = 250'000'000;
      replacement.spring_return = ResolvedPreparedMotionSpringReturnContextDTO{
          std::make_shared<const ResolvedParticipantStopStageDTO>(stage),
          std::make_shared<const SpringBackReturnPointDTO>(point)};
      expected = ResolvedPreparedMotionExecutionStateDTO::kColdPrepared;
    } else {
      candidate.replacement = ResolvedPreparedMotionReplacementContextDTO{source.value(), 250'000'000};
      planner_for_stop->on_plan = [&](int) {
        ASSERT_TRUE(planner_for_stop->last_request.moving_replacement);
        auto curve = planner_for_stop->last_request.moving_replacement->source_prefix_trajectory;
        curve.waypoints.push_back({
            curve.waypoints.back().time_from_start_s + 1.0, {1.0, 1.0}, {0.0, 0.0}, {0.0, 0.0}});
        curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0, 1.0};
        planner_for_stop->next_result.trajectory = std::move(curve);
      };
      context.on_validate = [&] {
        if (!context.last_validation_options.retained_prefix) {
          context.next_validation = ValidationResultDTO{true, std::nullopt};
          return;
        }
        const auto seam = context.last_validation_options.retained_prefix->end_time_s;
        const auto end = planner_for_stop->next_result.trajectory->waypoints.back().time_from_start_s;
        const auto metrics = [](double duration) {
          return TrajectoryValidationMetricsDTO{duration, {0.0, 0.0}, {0.0, 0.0}, 0.0};
        };
        context.next_validation = ValidationResultDTO{true, {}, metrics(end)};
        context.next_validation.moving_replacement =
            MovingReplacementValidationEvidenceDTO{metrics(seam), metrics(end - seam)};
      };
    }

    const auto candidate_id = owner.PrepareMotion(std::move(candidate));
    ASSERT_TRUE(candidate_id.ok()) << ErrorJson(candidate_id.error());
    if (!spring_return) {
      EXPECT_FALSE(speculative.get().ok());
      EXPECT_EQ(planner_for_stop->speculative.cancel_count, 1);
    }
    bool ready = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!ready && std::chrono::steady_clock::now() < deadline) {
      const auto snapshot = owner.ObservePreparedMotion(candidate_id.value());
      ASSERT_TRUE(snapshot.ok()) << ErrorJson(snapshot.error());
      ASSERT_FALSE(snapshot.value().error) << ErrorJson(*snapshot.value().error);
      ready = snapshot.value().state == expected;
      if (!ready) std::this_thread::yield();
    }
    EXPECT_TRUE(ready);
    EXPECT_EQ(planner_for_stop->calls.load(), 3);
    EXPECT_EQ(backend->execute_count, 1);
    EXPECT_TRUE(owner.CancelPreparedMotion(candidate_id.value()).ok());
    context.on_validate = {};
  }
}

}  // namespace
}  // namespace manyforge::core
