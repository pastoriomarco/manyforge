// Isolated timing build: the Kernel test fixtures (shared header, compiled
// once here) over an instrumented Kernel; the product is uninstrumented.
// Most fixtures are used only by the Kernel test file, not here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-const-variable"
#include "execution_kernel_test_fixtures.hpp"
#pragma GCC diagnostic pop
#include <manyforge_core/detail/lookahead_retirement_timing.hpp>

namespace manyforge::core {
namespace {
class ExecutionKernelTiming : public ExecutionKernelTest {};
bool WaitTiming(const std::function<bool()> &predicate) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::yield();
  }
  return predicate();
}

TEST_F(ExecutionKernelTiming, DetachWaitsForBothRetiredLookaheadSessions) {
  detail::lookahead_retirement_entries = 0;
  detail::lookahead_retirement_release[0] = false;
  detail::lookahead_retirement_release[1] = false;
  detail::lookahead_retirement_latch_timeout = false;
  std::atomic<unsigned> callbacks{0};
  auto controlled = std::make_shared<ControlledExecution>();
  controlled->enable_execution_progress_publication();
  ExecutionKernelConfig config;
  config.runtime_collision_lookahead_workers = 1;
  config.runtime_collision_lookahead_workers_declared = true;
  ExecutionKernel owner{planner_owner, test_execution_kernel_ports(context_owner), controlled,
                        clock_owner, scheduler, cache_owner, config};
  auto initial = make_owned_collision_pipeline_resources();
  initial.runtime_lookahead_engines.push_back(std::make_shared<MockCollisionEngine>());
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(initial.snapshot_publisher, initial.runtime_monitor_engine,
                                initial.validation_engines, initial.runtime_lookahead_engines);
  const ConfigurationFenceId fence_id{"apply:two-retired-lookahead"};
  const auto scope = make_collision_apply_fence_scope();
  FakeCollisionApplyFenceAdmissionGate gate;
  gate.held_fence_id = fence_id;
  gate.held_scope = scope;
  auto candidate_a = make_owned_collision_pipeline_resources();
  auto candidate_b = make_owned_collision_pipeline_resources();
  candidate_a.runtime_lookahead_engines.push_back(std::make_shared<MockCollisionEngine>());
  candidate_b.runtime_lookahead_engines.push_back(std::make_shared<MockCollisionEngine>());
  owner.subscribe_events([&](const KernelEvent &) { ++callbacks; });
  using ReplacementResult = decltype(owner.replace_collision_resources_under_apply_fence(
      fence_id, scope, gate, candidate_a));
  using DetachResult = decltype(owner.detach(std::chrono::steady_clock::now()));
  std::future<ReplacementResult> first, second;
  std::future<DetachResult> detached;
  struct ReleaseAll {
    ~ReleaseAll() {
      detail::lookahead_retirement_release[0] = true;
      detail::lookahead_retirement_release[1] = true;
    }
  } release;
  first = std::async(std::launch::async, [&] {
    return owner.replace_collision_resources_under_apply_fence(fence_id, scope, gate, candidate_a);
  });
  ASSERT_TRUE(WaitTiming([] { return detail::lookahead_retirement_entries.load() >= 1U; }));
  second = std::async(std::launch::async, [&] {
    return owner.replace_collision_resources_under_apply_fence(fence_id, scope, gate, candidate_b);
  });
  ASSERT_TRUE(WaitTiming([] { return detail::lookahead_retirement_entries.load() >= 2U; }));
  detached = std::async(std::launch::async, [&] {
    return owner.detach(std::chrono::steady_clock::now() + std::chrono::seconds(3));
  });
  EXPECT_EQ(detached.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
  detail::lookahead_retirement_release[0] = true;
  ASSERT_EQ(first.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(first.get().ok());
  EXPECT_EQ(detached.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
  detail::lookahead_retirement_release[1] = true;
  ASSERT_EQ(second.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(second.get().ok());
  ASSERT_EQ(detached.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  EXPECT_TRUE(detached.get().ok());
  EXPECT_FALSE(detail::lookahead_retirement_latch_timeout.load());
  const auto after_detach = callbacks.load();
  clock.advance(1'000'000'000);
  scheduler.advance_to(clock.now());
  EXPECT_EQ(callbacks.load(), after_detach);
}

TEST_F(ExecutionKernelTiming, DetachedKernelRefusesParkedLauncher) {
  detail::pre_execute_enabled = true;
  detail::pre_execute_entered = false;
  detail::pre_execute_release = false;
  detail::pre_execute_timeout = false;
  using LaunchResult = decltype(kernel.PrepareMotion(
      prepared_motion_request(make_test_request("detached_parked_launcher"))));
  std::future<LaunchResult> launch;
  struct Release {
    ~Release() { detail::pre_execute_release = true; detail::pre_execute_enabled = false; }
  } release;
  launch = std::async(std::launch::async, [&] {
    return kernel.PrepareMotion(prepared_motion_request(make_test_request("detached_parked_launcher")));
  });
  ASSERT_TRUE(WaitTiming([] { return detail::pre_execute_entered.load(); }));
  const auto detached = kernel.detach(std::chrono::steady_clock::now() + std::chrono::seconds(2));
  EXPECT_TRUE(detached.ok());
  detail::pre_execute_release = true;
  ASSERT_EQ(launch.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const auto result = launch.get();
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::scheduler_not_ready));
  EXPECT_EQ(planner.plan_count, 0);
  EXPECT_EQ(execution.execute_count, 0);
  EXPECT_FALSE(detail::pre_execute_timeout.load());
}
class PortParticipantKernelTiming : public PortParticipantKernelTest {};

// The controller cancels the goal without an addressed Stop and without an
// error; the Kernel names the error. Held after the fact is recorded and
// before its snapshot is published, a reader that sees the ended execution
// sees its error too.
TEST_F(PortParticipantKernelTiming, EndedExecutionShowsItsErrorWithItsFact) {
  detail::settle_publication_entered = false;
  detail::settle_publication_release = false;
  detail::settle_publication_timeout = false;
  struct Release {
    ~Release() {
      detail::settle_publication_enabled = false;
      detail::settle_publication_release = true;
    }
  } release;
  Build(Config(StateAuthorityClass::kCommanded));
  std::atomic<int> step{0};
  tick = [&] {
    const auto key = SubmittedKey();
    if (!key) return;
    ++step;
    if (step == 1) Executing(*key);
    if (step == 3) port->FinishGoal(*key, ExecutionGoalResult::kCanceled, std::nullopt, pclock.now());
  };
  detail::settle_publication_enabled = true;
  ASSERT_TRUE(Start(PortRequest("settle_publication")).ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (!detail::settle_publication_entered.load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  ASSERT_TRUE(detail::settle_publication_entered.load());
  EXPECT_EQ(ended_as(*pkernel), "failed");
  const auto error = pkernel->get_execution_snapshot().error;
  ASSERT_TRUE(error.has_value());
  EXPECT_TRUE(HasReason(*error, ErrorReason::backend_stopped_without_addressed_stop));
  EXPECT_EQ(pkernel->get_status().fact->error, error);
  detail::settle_publication_release = true;
  ASSERT_TRUE(wait_for_ended(*pkernel, "failed"));
  EXPECT_EQ(pkernel->get_execution_snapshot().error, error);
  EXPECT_FALSE(detail::settle_publication_timeout.load());
}

// Second settler: the worker found the execution unsettled and is about to
// settle it when the addressed Stop settles first. The Stop's end is the one
// published; the worker's late settlement publishes nothing (no snapshot, no
// progress) and the end stays the Stop's (OD-444).
TEST_F(ExecutionKernelTiming, LateSettlerPublishesNothingAfterTheEnd) {
  detail::finalize_settle_entered = false;
  detail::finalize_settle_release = false;
  detail::finalize_settle_timeout = false;
  struct Release {
    ~Release() {
      detail::finalize_settle_enabled = false;
      detail::finalize_settle_release = true;
    }
  } release;
  auto backend_owner = std::make_shared<ReplacementObservationExecution>();
  auto& backend = *backend_owner;
  backend.enable_execution_progress_publication();
  const auto owner_storage = std::make_unique<ExecutionKernel>(
      planner_owner, test_execution_kernel_ports(context_owner), backend_owner, clock_owner,
      scheduler, cache_owner);
  ExecutionKernel& owner = *owner_storage;
  owner.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
  owner.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                {collision_engine});
  const auto authority = kernel_spring_authority("second.settler");
  detail::finalize_settle_enabled = true;
  const auto started = prepare_and_dispatch(owner, authority);
  ASSERT_TRUE(started.ok());
  ASSERT_TRUE(backend.wait_until_execute_called());
  ASSERT_TRUE(wait_for_state(owner, ExecutionState::kExecuting));
  auto observed = owner.ObservePreparedMotion(started.value());
  ASSERT_TRUE(WaitTiming([&] {
    observed = owner.ObservePreparedMotion(started.value());
    return observed.ok();
  }));
  ASSERT_TRUE(observed.value().last_dispatched_participant);
  const auto& binding = authority.execution_request.binding;
  const auto stage = kernel_spring_stage(*observed.value().last_dispatched_participant,
                                         {binding.controller_goal_id}, authority,
                                         StopEventId(1002U));
  const auto containment = kernel_spring_result(stage);
  backend.publish_observed_state(clock.now(), {0.0, 0.0}, {0.0, 0.0});
  ASSERT_TRUE(
      backend.execute_controlled_stop(*authority.ordinary_stop_plan->participant_stop_profile)
          .backend_stop_confirmed);
  // The worker saw the backend end, found no fact and is held before settling.
  ASSERT_TRUE(WaitTiming([] { return detail::finalize_settle_entered.load(); }));
  ASSERT_FALSE(owner.get_status().fact.has_value());
  EXPECT_EQ(fence_addressed_stop(owner, started.value()).disposition,
            AddressedParticipantStopFenceDisposition::kDispatchCommitted);
  const auto settled = owner.settle_addressed_participant_stop(
      {started.value(), stage.stop_event_id, containment, OperationParticipantPayloadKind::kMotion,
       false});
  ASSERT_TRUE(settled.ok()) << ErrorJson(settled.error());
  const auto ended = owner.get_status();
  ASSERT_TRUE(ended.fact.has_value());
  EXPECT_EQ(ended.fact->kind, ParticipantExecutionFactKind::kPreemptedByAddressedStop);
  const auto final_snapshot = owner.get_execution_snapshot();
  const auto published = owner.get_metrics().snapshots_published;

  detail::finalize_settle_release = true;
  ASSERT_TRUE(owner.wait_for_completion(2'000'000'000));
  EXPECT_FALSE(detail::finalize_settle_timeout.load());
  const auto after = owner.get_status();
  ASSERT_TRUE(after.fact.has_value());
  EXPECT_EQ(after.fact, ended.fact);
  EXPECT_EQ(after.progress, ended.progress);
  EXPECT_EQ(owner.get_metrics().snapshots_published, published);
  const auto snapshot = owner.get_execution_snapshot();
  EXPECT_EQ(snapshot.sequence_number, final_snapshot.sequence_number);
  EXPECT_EQ(snapshot.error, final_snapshot.error);
}
} // namespace
} // namespace manyforge::core
