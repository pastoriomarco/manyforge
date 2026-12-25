#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <manyforge_core/bounded_operation_control_executor.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace manyforge::core {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] ErrorDTO unsupported() { return MakeError(ErrorCode::kUnsupportedCapability); }

class FakeEngine final : public IResolvedParticipantExecutionEngine,
                         public IResolvedPreparedParticipantExecutionEngine {
 public:
  ResetResultDTO reset_after_certified_containment(std::uint64_t,
                                                   std::optional<std::uint64_t>) override {
    std::lock_guard lock(mutex_);
    ++reset_after_containment_calls_;
    return {true, std::nullopt};
  }
  AcknowledgeCompletedResultDTO acknowledge_completed(const std::uint64_t execution_id,
                                                      std::optional<std::uint64_t>) override {
    std::unique_lock lock(mutex_);
    ++acknowledge_calls_;
    acknowledged_execution_id_ = execution_id;
    effect_thread_ = std::this_thread::get_id();
    entered_ = true;
    changed_.notify_all();
    if (throw_effect_) {
      throw std::runtime_error("fixture acknowledgement failure");
    }
    changed_.wait(lock, [this] { return !block_effect_; });
    return {true, std::nullopt};
  }
  Result<ResolvedRuntimeScaleAcceptedDTO> set_runtime_scale(
      const ResolvedRuntimeScaleCommandDTO&) override {
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(unsupported());
  }
  Result<ResolvedRuntimeScaleStatusDTO> runtime_scale_status(
      const OperationNumber&, const ControlBindingId&) const override {
    return Result<ResolvedRuntimeScaleStatusDTO>::Err(unsupported());
  }
  GripperCommandResultDTO command_gripper(const GripperCommandRequestDTO&) override { return {}; }
  Result<void> validate_gripper_command(const GripperCommandRequestDTO&) const override {
    return Result<void>::Err(unsupported());
  }
  GripperCommandStatusDTO get_gripper_status(const std::string&) const override { return {}; }
  Result<void> reset_gripper(const std::string& target, std::uint64_t command_id,
                             std::uint64_t generation) override {
    std::lock_guard lock(mutex_);
    ++reset_gripper_calls_;
    reset_gripper_target_ = target;
    reset_gripper_command_id_ = command_id;
    reset_gripper_generation_ = generation;
    return Result<void>::Ok();
  }
  ExecutionStatus get_status() const override { return {}; }
  SubscriptionHandle subscribe_events(EventCallback) override { return SubscriptionHandle{1U}; }
  void unsubscribe_events(SubscriptionHandle) override {}

  Result<std::uint64_t> PrepareMotion(ResolvedPreparedMotionExecutionRequestDTO) override {
    return Result<std::uint64_t>::Err(unsupported());
  }
  Result<ResolvedPreparedMotionExecutionSnapshotDTO> ObservePreparedMotion(
      std::uint64_t) const override {
    return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Err(unsupported());
  }
  Result<void> DispatchPreparedMotion(std::uint64_t, const ContentDigest&) override {
    return Result<void>::Err(unsupported());
  }
  Result<void> CancelPreparedMotion(std::uint64_t) override {
    return Result<void>::Err(unsupported());
  }
  Result<std::uint64_t> PrepareCapabilityCommand(
      ResolvedPreparedCapabilityCommandExecutionRequestDTO) override {
    return Result<std::uint64_t>::Err(unsupported());
  }
  Result<ResolvedPreparedCapabilityCommandSnapshotDTO> ObservePreparedCapabilityCommand(
      std::uint64_t) const override {
    return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Err(unsupported());
  }
  Result<GripperCommandResultDTO> DispatchPreparedCapabilityCommand(
      std::uint64_t, const ContentDigest&, const ControllerGoalId&) override {
    return Result<GripperCommandResultDTO>::Err(unsupported());
  }
  Result<void> CancelPreparedCapabilityCommand(std::uint64_t) override {
    return Result<void>::Err(unsupported());
  }

  void BlockEffect() {
    std::lock_guard lock(mutex_);
    block_effect_ = true;
    entered_ = false;
  }
  void ReleaseEffect() {
    {
      std::lock_guard lock(mutex_);
      block_effect_ = false;
    }
    changed_.notify_all();
  }
  void ThrowEffect() {
    std::lock_guard lock(mutex_);
    throw_effect_ = true;
  }
  [[nodiscard]] bool WaitForEffect() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, 1s, [this] { return entered_; });
  }
  [[nodiscard]] std::thread::id effect_thread() const {
    std::lock_guard lock(mutex_);
    return effect_thread_;
  }
  [[nodiscard]] std::size_t acknowledge_calls() const {
    std::lock_guard lock(mutex_);
    return acknowledge_calls_;
  }
  [[nodiscard]] std::uint64_t acknowledged_execution_id() const {
    std::lock_guard lock(mutex_);
    return acknowledged_execution_id_;
  }
  [[nodiscard]] std::size_t reset_after_containment_calls() const {
    std::lock_guard lock(mutex_);
    return reset_after_containment_calls_;
  }
  [[nodiscard]] std::size_t reset_gripper_calls() const {
    std::lock_guard lock(mutex_);
    return reset_gripper_calls_;
  }
  [[nodiscard]] std::string reset_gripper_target() const {
    std::lock_guard lock(mutex_);
    return reset_gripper_target_;
  }
  [[nodiscard]] std::uint64_t reset_gripper_command_id() const {
    std::lock_guard lock(mutex_);
    return reset_gripper_command_id_;
  }
  [[nodiscard]] std::uint64_t reset_gripper_generation() const {
    std::lock_guard lock(mutex_);
    return reset_gripper_generation_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  bool block_effect_{};
  bool entered_{};
  bool throw_effect_{};
  std::thread::id effect_thread_{};
  std::size_t acknowledge_calls_{};
  std::size_t reset_after_containment_calls_{};
  std::size_t reset_gripper_calls_{};
  std::string reset_gripper_target_;
  std::uint64_t reset_gripper_command_id_{};
  std::uint64_t reset_gripper_generation_{};
  std::uint64_t acknowledged_execution_id_{};
};

class Receiver final : public IOperationControlEffectCompletionReceiver {
 public:
  void OperationControlEffectCompleted(
      BoundedOperationControlExecutor& executor,
      const OperationControlEffectHandle handle) noexcept override {
    std::lock_guard lock(mutex_);
    completions_.emplace_back(&executor, handle);
    changed_.notify_all();
  }

  [[nodiscard]] bool Wait(BoundedOperationControlExecutor& executor,
                          const OperationControlEffectHandle handle) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, 1s, [&] {
      return std::find(completions_.begin(), completions_.end(), std::pair{&executor, handle}) !=
             completions_.end();
    });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::pair<BoundedOperationControlExecutor*, OperationControlEffectHandle>>
      completions_;
};

[[nodiscard]] OperationControlEffectRequest request(
    FakeEngine& engine, const std::uint64_t operation, const std::uint32_t participant_ordinal,
    const OperationControlKind control = OperationControlKind::kAcknowledgeCompleted,
    const std::uint64_t subordinate_id = 1U) {
  return OperationControlEffectRequest{&engine,
                                       OperationNumber(operation),
                                       OperationParticipantId{OperationNumber(operation),
                                                              participant_ordinal},
                                       OperationRevision(2U),
                                       control,
                                       subordinate_id,
                                       OperationParticipantPayloadKind::kMotion,
                                       {},
                                       0U};
}

[[nodiscard]] OperationControlEffectTakeResult WaitForResult(
    BoundedOperationControlExecutor& executor, const OperationControlEffectHandle handle) {
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (std::chrono::steady_clock::now() < deadline) {
    auto result = executor.TryTake(handle);
    if (result.status != OperationControlEffectTakeStatus::kPending) {
      return result;
    }
    std::this_thread::yield();
  }
  return {OperationControlEffectTakeStatus::kPending, std::nullopt};
}

[[nodiscard]] bool WaitForNoCalls(BoundedOperationControlExecutor& executor) {
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (executor.has_active_calls() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  return !executor.has_active_calls();
}

// The Kernel's sequence: stage before its state lock, commit under it,
// release after it.
[[nodiscard]] OperationControlLaneUpdateStatus Reconfigure(
    BoundedOperationControlExecutor& executor,
    std::vector<IResolvedParticipantExecutionEngine*> engines) {
  executor.StageEngines(std::move(engines));
  const auto status = executor.CommitStagedEngines();
  executor.ReleaseLaneUpdate();
  return status;
}

void CompleteAndRelease(BoundedOperationControlExecutor& executor, Receiver& receiver,
                        const OperationControlEffectHandle handle) {
  ASSERT_TRUE(receiver.Wait(executor, handle));
  ASSERT_EQ(WaitForResult(executor, handle).status, OperationControlEffectTakeStatus::kCompleted);
  ASSERT_EQ(executor.Release(handle), OperationControlEffectReleaseStatus::kReleased);
  ASSERT_TRUE(WaitForNoCalls(executor));
}

TEST(BoundedOperationControlExecutorTest, ConstructionRequiresCanonicalDistinctEngineLanes) {
  Receiver receiver;
  FakeEngine engine;
  EXPECT_THROW(BoundedOperationControlExecutor({}, receiver), std::invalid_argument);
  EXPECT_THROW(BoundedOperationControlExecutor({nullptr}, receiver), std::invalid_argument);
  EXPECT_THROW(BoundedOperationControlExecutor({&engine, &engine}, receiver),
               std::invalid_argument);
}

TEST(BoundedOperationControlExecutorTest,
     IncrementalUpdateRetainsUnaffectedWorkerAndRejectsRetiredEngine) {
  Receiver receiver;
  FakeEngine retained;
  FakeEngine removed;
  FakeEngine added;
  BoundedOperationControlExecutor executor({&retained, &removed}, receiver);
  const auto first = executor.TryStart(request(retained, 5U, 1U));
  ASSERT_TRUE(first.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *first.handle));
  ASSERT_EQ(WaitForResult(executor, *first.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  ASSERT_EQ(executor.Release(*first.handle), OperationControlEffectReleaseStatus::kReleased);
  ASSERT_TRUE(WaitForNoCalls(executor));
  const auto worker_before = retained.effect_thread();
  ASSERT_NE(worker_before, std::thread::id{});

  EXPECT_EQ(Reconfigure(executor, {&retained, &added}),
            OperationControlLaneUpdateStatus::kApplied);
  EXPECT_TRUE(executor.prequalified_ready());
  EXPECT_EQ(executor.capacity(), 2U);
  EXPECT_EQ(executor.TryStart(request(removed, 8U, 1U)).status,
            OperationControlEffectStartStatus::kNotPrequalified);
  const auto second = executor.TryStart(request(retained, 4U, 1U));
  ASSERT_TRUE(second.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *second.handle));
  ASSERT_EQ(WaitForResult(executor, *second.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(executor.Release(*second.handle), OperationControlEffectReleaseStatus::kReleased);
  EXPECT_EQ(retained.effect_thread(), worker_before);
  const auto new_effect = executor.TryStart(request(added, 3U, 1U));
  ASSERT_TRUE(new_effect.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *new_effect.handle));
  ASSERT_EQ(WaitForResult(executor, *new_effect.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(executor.Release(*new_effect.handle), OperationControlEffectReleaseStatus::kReleased);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, IncrementalUpdateRejectsLiveEffectWithoutMutation) {
  Receiver receiver;
  FakeEngine retained;
  FakeEngine replacement;
  retained.BlockEffect();
  BoundedOperationControlExecutor executor({&retained}, receiver);
  const auto active = executor.TryStart(request(retained, 6U, 1U));
  ASSERT_TRUE(active.handle.has_value());
  ASSERT_TRUE(retained.WaitForEffect());
  EXPECT_EQ(Reconfigure(executor, {&replacement}), OperationControlLaneUpdateStatus::kBusy);
  EXPECT_EQ(executor.capacity(), 1U);
  retained.ReleaseEffect();
  ASSERT_TRUE(receiver.Wait(executor, *active.handle));
  ASSERT_EQ(WaitForResult(executor, *active.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(executor.Release(*active.handle), OperationControlEffectReleaseStatus::kReleased);
  ASSERT_TRUE(WaitForNoCalls(executor));
  EXPECT_EQ(Reconfigure(executor, {&replacement}),
            OperationControlLaneUpdateStatus::kApplied);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest,
     StagedLaneUpdateLeavesExistingLanesUsableAndJoinsRetiredLaneAfterCommit) {
  Receiver receiver;
  FakeEngine retained;
  FakeEngine removed;
  FakeEngine added;
  BoundedOperationControlExecutor executor({&retained, &removed}, receiver);

  // Staging starts the added lane's worker without publishing it and without
  // holding any lock a control start needs.
  executor.StageEngines({&retained, &added});
  EXPECT_EQ(executor.capacity(), 2U);
  EXPECT_EQ(executor.TryStart(request(added, 1U, 1U)).status,
            OperationControlEffectStartStatus::kNotPrequalified);
  const auto during_stage = executor.TryStart(request(retained, 2U, 1U));
  ASSERT_EQ(during_stage.status, OperationControlEffectStartStatus::kStarted);
  ASSERT_TRUE(during_stage.handle.has_value());
  CompleteAndRelease(executor, receiver, *during_stage.handle);

  EXPECT_EQ(executor.CommitStagedEngines(), OperationControlLaneUpdateStatus::kApplied);
  // Before the retired lane's worker is joined, the committed lanes already
  // accept work and the retired engine is refused.
  EXPECT_TRUE(executor.prequalified_ready());
  EXPECT_EQ(executor.TryStart(request(removed, 3U, 1U)).status,
            OperationControlEffectStartStatus::kNotPrequalified);
  const auto new_lane = executor.TryStart(request(added, 4U, 1U));
  ASSERT_EQ(new_lane.status, OperationControlEffectStartStatus::kStarted);
  ASSERT_TRUE(new_lane.handle.has_value());
  CompleteAndRelease(executor, receiver, *new_lane.handle);
  executor.ReleaseLaneUpdate();

  EXPECT_EQ(executor.capacity(), 2U);
  const auto after_release = executor.TryStart(request(retained, 5U, 1U));
  ASSERT_TRUE(after_release.handle.has_value());
  CompleteAndRelease(executor, receiver, *after_release.handle);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, RefusedCommitKeepsOldLanesAndReleasesStagedWorkers) {
  Receiver receiver;
  FakeEngine retained;
  FakeEngine added;
  retained.BlockEffect();
  BoundedOperationControlExecutor executor({&retained}, receiver);
  const auto active = executor.TryStart(request(retained, 6U, 1U));
  ASSERT_TRUE(active.handle.has_value());
  ASSERT_TRUE(retained.WaitForEffect());

  executor.StageEngines({&retained, &added});
  EXPECT_EQ(executor.CommitStagedEngines(), OperationControlLaneUpdateStatus::kBusy);
  executor.ReleaseLaneUpdate();
  EXPECT_EQ(executor.capacity(), 1U);
  EXPECT_EQ(executor.TryStart(request(added, 7U, 1U)).status,
            OperationControlEffectStartStatus::kNotPrequalified);

  retained.ReleaseEffect();
  CompleteAndRelease(executor, receiver, *active.handle);
  // Nothing staged: a commit alone is refused without change.
  EXPECT_EQ(executor.CommitStagedEngines(), OperationControlLaneUpdateStatus::kInvalid);
  EXPECT_EQ(Reconfigure(executor, {&added, &added}), OperationControlLaneUpdateStatus::kInvalid);
  EXPECT_EQ(executor.capacity(), 1U);
  EXPECT_EQ(Reconfigure(executor, {&retained, &added}), OperationControlLaneUpdateStatus::kApplied);
  EXPECT_EQ(executor.capacity(), 2U);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, ClosedIngressRefusesStagedUpdate) {
  Receiver receiver;
  FakeEngine retained;
  FakeEngine added;
  BoundedOperationControlExecutor executor({&retained}, receiver);
  executor.StageEngines({&retained, &added});
  executor.CloseIngress();
  EXPECT_EQ(executor.CommitStagedEngines(), OperationControlLaneUpdateStatus::kClosed);
  executor.ReleaseLaneUpdate();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, BlockedEngineDoesNotStarveDisjointEngine) {
  Receiver receiver;
  FakeEngine blocked_engine;
  FakeEngine fast_engine;
  blocked_engine.BlockEffect();
  BoundedOperationControlExecutor executor({&blocked_engine, &fast_engine}, receiver);
  ASSERT_TRUE(executor.prequalified_ready());

  const auto blocked = executor.TryStart(request(blocked_engine, 1U, 1U));
  ASSERT_EQ(blocked.status, OperationControlEffectStartStatus::kStarted);
  ASSERT_TRUE(blocked.handle.has_value());
  ASSERT_TRUE(blocked_engine.WaitForEffect());

  const auto fast = executor.TryStart(request(fast_engine, 2U, 1U));
  ASSERT_EQ(fast.status, OperationControlEffectStartStatus::kStarted);
  ASSERT_TRUE(fast.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *fast.handle));
  auto fast_result = WaitForResult(executor, *fast.handle);
  ASSERT_EQ(fast_result.status, OperationControlEffectTakeStatus::kCompleted);
  ASSERT_TRUE(fast_result.result.has_value());
  EXPECT_TRUE(fast_result.result->accepted);
  EXPECT_EQ(executor.Release(*fast.handle), OperationControlEffectReleaseStatus::kReleased);

  executor.CloseIngress();
  EXPECT_FALSE(executor.DrainFor(10ms));
  blocked_engine.ReleaseEffect();
  ASSERT_TRUE(receiver.Wait(executor, *blocked.handle));
  EXPECT_EQ(WaitForResult(executor, *blocked.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(executor.Release(*blocked.handle), OperationControlEffectReleaseStatus::kReleased);
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, OneEngineLaneIsBusyUntilResultIsTakenAndReleased) {
  Receiver receiver;
  FakeEngine engine;
  engine.BlockEffect();
  BoundedOperationControlExecutor executor({&engine}, receiver);
  const auto first = executor.TryStart(request(engine, 1U, 1U));
  ASSERT_TRUE(first.handle.has_value());
  ASSERT_TRUE(engine.WaitForEffect());
  EXPECT_EQ(executor.TryStart(request(engine, 2U, 1U)).status,
            OperationControlEffectStartStatus::kLaneBusy);
  engine.ReleaseEffect();
  ASSERT_TRUE(receiver.Wait(executor, *first.handle));
  EXPECT_EQ(WaitForResult(executor, *first.handle).status,
            OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(executor.Release(*first.handle), OperationControlEffectReleaseStatus::kReleased);

  const auto second = executor.TryStart(request(engine, 2U, 1U,
                                                OperationControlKind::kAcknowledgeCompleted, 77U));
  ASSERT_TRUE(second.handle.has_value());
  EXPECT_EQ(second.handle->slot, first.handle->slot);
  EXPECT_GT(second.handle->generation, first.handle->generation);
  EXPECT_EQ(executor.TryTake(*first.handle).status, OperationControlEffectTakeStatus::kStaleHandle);
  auto second_result = WaitForResult(executor, *second.handle);
  ASSERT_EQ(second_result.status, OperationControlEffectTakeStatus::kCompleted);
  EXPECT_EQ(engine.acknowledge_calls(), 2U);
  EXPECT_EQ(engine.acknowledged_execution_id(), 77U);
  EXPECT_EQ(executor.Release(*second.handle), OperationControlEffectReleaseStatus::kReleased);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest, ThrowingEffectRetainsExactFailureIdentity) {
  Receiver receiver;
  FakeEngine engine;
  engine.ThrowEffect();
  BoundedOperationControlExecutor executor({&engine}, receiver);
  const auto started = executor.TryStart(request(engine, 1001U, 1U));
  ASSERT_TRUE(started.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *started.handle));
  auto result = WaitForResult(executor, *started.handle);
  ASSERT_EQ(result.status, OperationControlEffectTakeStatus::kInfrastructureFailure);
  ASSERT_TRUE(result.result.has_value());
  EXPECT_EQ(result.result->operation_id, OperationNumber(1001U));
  EXPECT_EQ(result.result->participant_id, (OperationParticipantId{OperationNumber(1001U), 1U}));
  EXPECT_FALSE(result.result->accepted);
  ASSERT_TRUE(result.result->error.has_value());
  EXPECT_TRUE(HasReason(*result.result->error, ErrorReason::operation_control_effect_threw));
  EXPECT_EQ(executor.Release(*started.handle), OperationControlEffectReleaseStatus::kReleased);
  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

TEST(BoundedOperationControlExecutorTest,
     ResetUsesCertifiedMotionRetirementOrExactCapabilityCommandGeneration) {
  Receiver receiver;
  FakeEngine engine;
  BoundedOperationControlExecutor executor({&engine}, receiver);

  const auto motion = executor.TryStart(
      request(engine, 7U, 1U, OperationControlKind::kReset, 77U));
  ASSERT_TRUE(motion.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *motion.handle));
  const auto motion_result = WaitForResult(executor, *motion.handle);
  ASSERT_EQ(motion_result.status, OperationControlEffectTakeStatus::kCompleted);
  ASSERT_TRUE(motion_result.result.has_value());
  EXPECT_TRUE(motion_result.result->accepted);
  EXPECT_EQ(engine.reset_after_containment_calls(), 1U);
  EXPECT_EQ(executor.Release(*motion.handle), OperationControlEffectReleaseStatus::kReleased);

  const auto command = executor.TryStart(
      OperationControlEffectRequest{&engine,
                                    OperationNumber(1002U),
                                    OperationParticipantId{OperationNumber(1002U), 1U},
                                    OperationRevision(4U),
                                    OperationControlKind::kReset,
                                    91U,
                                    OperationParticipantPayloadKind::kCapabilityCommand,
                                    "gripper.target",
                                    6U});
  ASSERT_TRUE(command.handle.has_value());
  ASSERT_TRUE(receiver.Wait(executor, *command.handle));
  const auto command_result = WaitForResult(executor, *command.handle);
  ASSERT_EQ(command_result.status, OperationControlEffectTakeStatus::kCompleted);
  ASSERT_TRUE(command_result.result.has_value());
  EXPECT_TRUE(command_result.result->accepted);
  EXPECT_EQ(engine.reset_gripper_calls(), 1U);
  EXPECT_EQ(engine.reset_gripper_target(), "gripper.target");
  EXPECT_EQ(engine.reset_gripper_command_id(), 91U);
  EXPECT_EQ(engine.reset_gripper_generation(), 6U);
  EXPECT_EQ(executor.Release(*command.handle), OperationControlEffectReleaseStatus::kReleased);

  executor.CloseIngress();
  EXPECT_TRUE(executor.DrainFor(1s));
}

// A start that crosses the closing of the ingress either runs or is refused,
// never left queued on a lane whose worker has ended.
TEST(BoundedOperationControlExecutorTest, AStartCrossingTheClosingRunsOrIsRefused) {
  for (int round = 0; round < 10000; ++round) {
    Receiver receiver;
    FakeEngine engine;
    BoundedOperationControlExecutor executor({&engine}, receiver);
    std::latch both(2);
    OperationControlEffectStartResult started;
    std::jthread starter([&] {
      auto effect = request(engine, 7U, 1U);
      both.arrive_and_wait();
      for (int spin = 0; spin < round % 64; ++spin) std::atomic_signal_fence(std::memory_order_seq_cst);
      started = executor.TryStart(std::move(effect));
    });
    both.arrive_and_wait();
    executor.CloseIngress();
    starter.join();
    if (!executor.DrainFor(10s)) {
      ADD_FAILURE() << "round " << round << ": a started effect was never run";
      std::fflush(nullptr);
      std::_Exit(1);
    }
    EXPECT_TRUE(started.status == OperationControlEffectStartStatus::kStarted ||
                started.status == OperationControlEffectStartStatus::kClosed ||
                started.status == OperationControlEffectStartStatus::kNotPrequalified);
  }
}

TEST(BoundedOperationControlExecutorTest, DestructionWithoutOwnerDrainDrainsInsteadOfTerminating) {
  // E.g. the owning Kernel's constructor throws after building its lanes.
  Receiver receiver;
  FakeEngine engine;
  testing::internal::CaptureStderr();
  {
    BoundedOperationControlExecutor executor({&engine}, receiver);
    EXPECT_TRUE(executor.prequalified_ready());
  }
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
}

}  // namespace
}  // namespace manyforge::core
