// Actual retained handle, participant, addressed Kernel and SQLite journal;
// the ROS controller and prepared planning engine are existing test peers.
#include "test_ros2_control_kernel_stop_integration.cpp"
#include "fake_host_error_history.hpp"
#include "retired_composition_release.hpp"
#include <manyforge_ros2_control_execution/detail/leaf_timing.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <future>

namespace manyforge::roboplan_backend {
class RetainedRos2ControlRuntimeHandleTestAccess final {
 public:
  static bool HandoffEmpty(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.pending_late_cancel_handoff_.empty();
  }

  static auto EpochResources(const RetainedRos2ControlRuntimeHandle &handle) {
    return handle.TestEpochResources();
  }
};
namespace {
enum class ShutdownCase { kStuck, kHandoffFailure, kTimelyRelease, kRetiredRetry, kSnapshotRetry, kDuplicateSnapshot,
                          kStopOwnedShutdown, kStopOwnedRotation };
void RunRetainedMotionLeafShutdown(ShutdownCase scenario) {
  namespace timing = manyforge::ros2_control_execution::detail;
  auto clock_owner = std::make_shared<WallClock>();
  auto &clock = *clock_owner;
  SimpleScheduler scheduler;
  const auto binding = KernelBinding();
  auto readiness = StopReadiness(binding, ExpectedDomain(binding));
  const std::string prefix = "/manyforge_leaf_shutdown_" + fake::unique_suffix();
  fake::FakeJtc jtc(prefix + "/arm_controller", {"source_joint_1"});
  fake::FakeControllerManager manager(prefix + "/controller_manager", "arm_controller", "TestSystem", &jtc);
  core::ObservedRobotStatePublication publication{
      {"joint_1"}, {core::ObservedRobotStateSourceConfig{
          core::ObservedRobotStateSourceKind::kCommandedState, "commanded_state",
          core::ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}}};
  RetainedRos2ControlArmTransport arm;
  arm.adapter = AdapterConfig(prefix + "/arm_controller");
  if (scenario == ShutdownCase::kRetiredRetry || scenario == ShutdownCase::kSnapshotRetry || scenario == ShutdownCase::kDuplicateSnapshot)
    arm.adapter.lifecycle_command_timeout_ns = 200'000'000;
  arm.controller = {prefix + "/controller_manager", "arm_controller", "TestSystem"};
  arm.compiled_joint_names = {"joint_1"};
  auto owner = ros2_control_execution::Ros2TransportResources::create(
      "manyforge_leaf_shutdown_" + fake::unique_suffix(), "/", 3U,
      std::make_shared<StateSink>(), "arm", clock);
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->Bind(owner, clock, scheduler, arm,
      [&](std::shared_ptr<core::IExecutionPort> port) {
        return std::make_shared<core::ExecutionPortParticipant>(
            binding, std::move(port), clock, scheduler, ControllerReportWaiter(clock, arm.adapter.change_signal),
            core::ExecutionPortParticipantStateAuthority{&publication, [] { return core::Result<void>::Ok(); }},
            ParticipantConfig());
      }, nullptr, binding, std::nullopt, clock_owner).ok());
  handle->StartBackend();
  const auto epoch_owner = RetainedRos2ControlRuntimeHandleTestAccess::EpochResources(*handle);
  ASSERT_TRUE(epoch_owner);
  auto participant_owner = handle->participant();
  ASSERT_TRUE(participant_owner);
  auto &participant = *participant_owner;
  RecordingRos2ControlStopPort stop_port(participant);
  Ros2ControlPreparedMotionEngine engine(participant);
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto activity = handle->arm_activity();
    return activity.observed && activity.controller_loaded && activity.hardware_active;
  }));
  ASSERT_EQ(handle->PrepareArmController({}, Soon()).outcome, RetainedRos2ControlSwitchOutcome::kSucceeded);
  ASSERT_EQ(handle->ActivateArmController({}, Soon()).outcome, RetainedRos2ControlSwitchOutcome::kSucceeded);
  const auto port = handle->current_port();
  ASSERT_TRUE(fake::WaitUntil([&] {
    const auto state = port->ReadReadiness();
    return state.controller_active && state.controller_bound && state.hardware_active && port->ReadSample().has_value();
  }));
  const auto journal_path = std::filesystem::temp_directory_path() /
      ("manyforge-retained-leaf-" + fake::unique_suffix() + ".sqlite");
  struct RemoveJournal {
    std::filesystem::path path;
    ~RemoveJournal() {
      std::error_code ignored;
      std::filesystem::remove(path, ignored);
      std::filesystem::remove(path.string() + "-wal", ignored);
      std::filesystem::remove(path.string() + "-shm", ignored);
    }
  } remove_journal{journal_path};
  core::SqliteOperationJournal journal(journal_path, core::CellId(kCellId), 16U);
  auto kernel_owner = core::testing::make_heap_resource_addressed_kernel(
      {Registration(binding, std::move(readiness), engine, stop_port)}, clock, scheduler, journal,
      ProgramCycleReadyConfig(
          core::ResourceAddressedExecutionKernelConfig{core::ApplicationStartId{1U}, core::CellId(kCellId), 16U},
          binding.value().retained_bundle_id));
  auto &kernel = *kernel_owner;
  // Program work names the run the Kernel holds ("leaf-shutdown" is run 2).
  HoldProgramRun(kernel, binding, core::ProgramRunNumber(2U));
  std::atomic<bool> handoff_succeeded{false};
  std::atomic<bool> owner_joined_during_handoff{true};
  std::string handoff_error_code;
  std::atomic<bool> inject_handoff_failure{scenario == ShutdownCase::kHandoffFailure};
  struct HandleCleanup {
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> &handle;
    ~HandleCleanup() { handle.reset(); }
  } cleanup{handle};
  handle->InstallLateCancelJournalHook(&engine, [&](std::uint64_t execution_id) {
    owner_joined_during_handoff = owner->joined() || epoch_owner->joined();
    auto result = kernel.record_late_cancel_uncertain(
        inject_handoff_failure.load() ? nullptr : &engine, execution_id);
    if (result.ok()) handoff_succeeded = true;
    else handoff_error_code = result.error().code;
    return result;
  });
  if (scenario == ShutdownCase::kStopOwnedShutdown || scenario == ShutdownCase::kStopOwnedRotation) {
    // OD-583: the controller aborts a live goal with no physical outcome.
    // Deliver that exact result before the activity loss so this case tests
    // Stop ownership independently of a late action response.
    const auto operation = ExecuteUntilActive(kernel, engine, binding, "leaf-shutdown");
    ASSERT_EQ(operation.participants.size(), 1U);
    const core::ControllerGoalId key = operation.participants.front().command_id;
    ASSERT_TRUE(fake::WaitUntil([&] {
      const auto goal = port->ReadGoal(key);
      return goal && goal->phase == core::ExecutionGoalPhase::kExecuting && goal->latest_feedback;
    }));
    jtc.SetActive(false);
    ASSERT_TRUE(fake::WaitUntil([&] {
      const auto goal = port->ReadGoal(key);
      return goal && goal->phase == core::ExecutionGoalPhase::kTerminal &&
             goal->result == core::ExecutionGoalResult::kEndedUnknown;
    }));
    manager.SetControllerActive(false);
    ASSERT_TRUE(fake::WaitUntil([&] { return !port->ReadReadiness().controller_active; }));
    // The prepared-engine test peer has no completion worker. Consume the
    // terminal report through the participant before reading its snapshot.
    participant.WaitUntilQuiescent({});
    ASSERT_EQ(participant.get_execution_snapshot().state, core::ExecutionState::kInterventionRequired);

    const auto accepted = kernel.halt(core::FullStopIntentDTO{Context("halt.leaf-shutdown"), {}});
    ASSERT_EQ(accepted.covered.size(), 1U);
    ASSERT_EQ(accepted.covered.front().operation_id, operation.operation_id);
    ASSERT_TRUE(accepted.covered.front().started);
    const auto status = WaitForCompleteStop(kernel, accepted.event_id);
    ASSERT_TRUE(status);
    ASSERT_EQ(status->result, core::StopEventResult::kSomeFailed);
    // A failed Halt starts one stop_failed_halt under the same Kernel
    // lock. That second event owns the operation when retirement begins.
    const auto failed = kernel.get_operation_state(operation.operation_id);
    ASSERT_TRUE(failed.ok());
    ASSERT_TRUE(failed.value().stop_event_id);
    const auto recovery_halt = WaitForCompleteStop(kernel, *failed.value().stop_event_id);
    ASSERT_TRUE(recovery_halt);
    ASSERT_EQ(recovery_halt->requested, core::StopKind::kStopFailedHalt);
    ASSERT_EQ(recovery_halt->result, core::StopEventResult::kSomeFailed);
    ASSERT_FALSE(handoff_succeeded.load());

    if (scenario == ShutdownCase::kStopOwnedRotation) {
      ASSERT_EQ(handle->PrepareArmController({}, Soon()).outcome, RetainedRos2ControlSwitchOutcome::kSucceeded);
      const auto activated = handle->ActivateArmController({}, Soon());
      ASSERT_EQ(activated.outcome, RetainedRos2ControlSwitchOutcome::kSucceeded) << handoff_error_code;
      const auto next = handle->current_port();
      ASSERT_NE(next, port);
      EXPECT_EQ(next->ReadReadiness().binding_epoch, core::ExecutionBindingEpoch(2U));
      const auto observation = handle->ReadObservation(clock.now());
      if (observation.guard_fault) {
        EXPECT_NE(observation.guard_fault->reason, core::ErrorReason::old_epoch_goal_cancel_unresolved);
      }
    } else {
      const auto stopped = handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 3s);
      EXPECT_EQ(stopped.outcome, RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kSettled)
          << stopped.stage << " " << stopped.code;
      EXPECT_TRUE(owner->joined());
      EXPECT_TRUE(epoch_owner->joined());
    }
    EXPECT_TRUE(handoff_succeeded.load()) << handoff_error_code;
    EXPECT_TRUE(RetainedRos2ControlRuntimeHandleTestAccess::HandoffEmpty(*handle));
    const auto state = kernel.get_operation_state(operation.operation_id);
    ASSERT_TRUE(state.ok());
    EXPECT_EQ(state.value().state, core::OperationStateKind::kInterventionRequired);
    EXPECT_EQ(state.value().stop_event_id, failed.value().stop_event_id);
    return;
  }
  timing::goal_admitted_entered = false;
  timing::release_goal_admitted = false;
  timing::block_goal_admitted = true;
  using ExecutionResult = decltype(kernel.execute(MotionOperation(binding, "leaf-shutdown")));
  std::future<ExecutionResult> execution;
  struct Release { ~Release() { timing::release_goal_admitted = true; timing::block_goal_admitted = false; } } release;
  execution = std::async(std::launch::async, [&] { return kernel.execute(MotionOperation(binding, "leaf-shutdown")); });
  const bool entered = fake::WaitUntil([] { return timing::goal_admitted_entered.load(); });
  RetainedRos2ControlRuntimeHandle::HostQuiesceResult stopped{
      RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kUnresolved, "not_entered", ""};
  bool close_fenced = false;
  std::unique_ptr<host_detail::Composition> retired;
  std::unique_ptr<host_detail::Composition> active, prepared, failed;
  std::set<core::IResolvedParticipantExecutionEngine *> retired_engines;
  const host_detail::Composition *logged = nullptr;
  std::optional<manyforge::roboplan_backend::RetiringOccupancyMap> retiring_map;
  std::mutex composition_mutex;
  int reclaimed = 0;
  auto release_retired = [&] {
    host_detail::TryReleaseRetiredComposition(
        composition_mutex, active, prepared, failed, retired, retired_engines, logged, retiring_map,
        [&] { return &kernel; },
        [](const host_detail::Composition &) {
          return std::set<core::IResolvedParticipantExecutionEngine *>{};
        },
        [](const host_detail::Composition &v) {
          return std::vector<std::pair<int, const host_detail::Composition *>>{{0, &v}};
        },
        [](const auto &) { ADD_FAILURE() << "unexpected controller retirement"; return true; },
        [&] { ++reclaimed; },
        [](bool ok, const char *message) { if (!ok) throw std::runtime_error(message); });
  };
  std::vector<host_detail::PendingDiscard> snapshot_pending;
  const auto registrations = [](const host_detail::Composition &) {
    return std::set<core::IResolvedParticipantExecutionEngine *>{};
  };
  const auto collect_pending = [&](const host_detail::PendingDiscard &p, auto &pins, auto &engines) {
    host_detail::CollectRetainedPendingProtection(p, pins, engines, registrations);
  };
  const auto retry_snapshots = [&] {
    std::vector<host_detail::PendingDiscard> batch;
    batch.swap(snapshot_pending);
    host_detail::SettleApplyPendingSnapshots(
        batch, snapshot_pending, {nullptr, nullptr, nullptr, nullptr}, [&] { return &kernel; },
        registrations, collect_pending);
    return snapshot_pending.empty();
  };
  bool retained_same_slot_twice = false;
  std::size_t leaf_sample_start = 0;
  testing_support::ScopedHostErrorHistory history;
  if (entered && (scenario == ShutdownCase::kSnapshotRetry ||
                  scenario == ShutdownCase::kDuplicateSnapshot)) {
    // Planning-product fields are unused by the cleanup helper; this fixture
    // tests the actual typed snapshot and its genuinely bound handle.
    host_detail::RetainedComponentSnapshot snapshot{
        nullptr, nullptr, nullptr,
        {core::ProductId("fixture-product"), core::RetainedProductKind::kPlanningCollisionModel,
         core::ProductContractId("fixture-contract"), core::ProductContractRevision("fixture-revision"), {}},
        std::nullopt, host_detail::CanonicalValue(nullptr), host_detail::CanonicalValue(nullptr), handle, nullptr};
    if (scenario == ShutdownCase::kDuplicateSnapshot) {
      std::vector<host_detail::PendingDiscard> local;
      local.push_back(host_detail::PendingDiscard{nullptr, {snapshot}, "retired-arm", false});
      local.push_back(host_detail::PendingDiscard{nullptr, {std::move(snapshot)}, "retired-arm-2", false});
      leaf_sample_start = timing::leaf_sample_count.load();
      host_detail::SettleApplyPendingSnapshots(
          local, snapshot_pending, {nullptr, nullptr, nullptr, nullptr}, [&] { return &kernel; },
          registrations, collect_pending);
      retained_same_slot_twice = local.size() == 2U && snapshot_pending.size() == 2U &&
          snapshot_pending[0].snapshots.front().ros2_control_runtime_handle == handle &&
          snapshot_pending[1].snapshots.front().ros2_control_runtime_handle == handle;
    } else {
      snapshot_pending.push_back(host_detail::PendingDiscard{nullptr, {std::move(snapshot)}, "retired-arm", false});
      const bool first_failed = !retry_snapshots();
      const bool same_pin_first = snapshot_pending.size() == 1U &&
          snapshot_pending.front().snapshots.front().ros2_control_runtime_handle == handle;
      const bool second_failed = !retry_snapshots();
      retained_same_slot_twice = first_failed && same_pin_first && second_failed &&
          snapshot_pending.size() == 1U && snapshot_pending.front().snapshots.front().ros2_control_runtime_handle == handle;
    }
  } else if (entered && scenario == ShutdownCase::kRetiredRetry) {
    retired = std::make_unique<host_detail::Composition>(
        core::ControllableComponentId("retired-arm"), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt, host_detail::CanonicalValue(nullptr),
        host_detail::CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
    retired->ros2_control_runtime_handle = handle;
    const auto *original = retired.get();
    release_retired();
    const bool first_retained = retired.get() == original && logged == original;
    release_retired();
    retained_same_slot_twice = first_retained && retired.get() == original && logged == original;
  } else if (entered && scenario == ShutdownCase::kTimelyRelease) {
    auto closing = std::async(std::launch::async, [&] {
      return handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 3s);
    });
    close_fenced = fake::WaitUntil([&] { return !port->ReadReadiness().controller_active; });
    timing::release_goal_admitted = true;
    stopped = closing.get();
  } else if (entered) {
    stopped = handle->QuiesceForHostShutdown(std::chrono::steady_clock::now() + 200ms);
  }
  const bool owner_retained = !owner->joined() && owner->cached_context_valid() &&
                              !epoch_owner->joined() && epoch_owner->cached_context_valid();
  timing::release_goal_admitted = true;
  const bool execution_returned = execution.wait_for(3s) == std::future_status::ready;
  std::optional<core::OperationNumber> operation_id;
  if (execution_returned) {
    const auto result = execution.get();
    if (result.ok()) operation_id = result.value().operation_id;
  }
  EXPECT_TRUE(entered) << "actual handle did not enter the instrumented action leaf";
  if (scenario == ShutdownCase::kRetiredRetry || scenario == ShutdownCase::kSnapshotRetry ||
      scenario == ShutdownCase::kDuplicateSnapshot) {
    EXPECT_TRUE(retained_same_slot_twice);
    EXPECT_TRUE(owner_retained);
    EXPECT_TRUE(handoff_succeeded.load());
    EXPECT_FALSE(owner_joined_during_handoff.load());
    // One condition per retiring slot, however often its release is tried.
    unsigned reported = 0U;
    for (const auto &report : history->reports()) {
      if (report.error.code != "retired_composition_not_released") continue;
      const auto *details = core::DetailsOf<link::ErrorDetailsHostEventT>(report.error);
      ASSERT_NE(details, nullptr);
      if (details->component_id != "retired-arm") continue;
      ++reported;
      EXPECT_EQ(report.kind, HostErrorReport::Kind::kRaised);
      EXPECT_EQ(details->stage, "leaf");
      if (scenario == ShutdownCase::kRetiredRetry) {
        EXPECT_EQ(details->publication_generation.value_or(0U), 1U);
      }
      ASSERT_TRUE(report.source.has_value());
      EXPECT_EQ(report.source->code, "component_quiesce_not_drained");
    }
    EXPECT_EQ(reported, 1U);
    EXPECT_TRUE(execution_returned);
    if (scenario == ShutdownCase::kRetiredRetry) {
      release_retired();
      EXPECT_FALSE(retired);
      EXPECT_EQ(logged, nullptr);
      EXPECT_EQ(reclaimed, 1);
    } else {
      EXPECT_TRUE(retry_snapshots());
      EXPECT_TRUE(snapshot_pending.empty());
    }
    // Released: the condition ends.
    EXPECT_EQ(history->count(HostErrorReport::Kind::kCleared),
              scenario == ShutdownCase::kDuplicateSnapshot ? 2U : 1U);
  }
  if (scenario == ShutdownCase::kHandoffFailure) {
    EXPECT_EQ(stopped.outcome, RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kUnresolved);
    EXPECT_STREQ(stopped.stage, "journal_handoff");
    EXPECT_FALSE(handoff_error_code.empty());
    EXPECT_EQ(stopped.code, handoff_error_code);
    EXPECT_FALSE(handoff_succeeded.load());
    EXPECT_FALSE(owner_joined_during_handoff.load());
    EXPECT_TRUE(owner_retained);
    // Restore the exact live Kernel handoff before teardown; the deliberately
    // unmapped engine above tests refusal propagation, not durable success.
    inject_handoff_failure = false;
    EXPECT_TRUE(execution_returned);
    return;
  }
  if (scenario == ShutdownCase::kTimelyRelease) {
    EXPECT_TRUE(close_fenced);
    EXPECT_EQ(stopped.outcome, RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kSettled);
    EXPECT_TRUE(owner->joined());
    EXPECT_TRUE(epoch_owner->joined());
  } else if (scenario == ShutdownCase::kStuck) {
    EXPECT_EQ(stopped.outcome, RetainedRos2ControlRuntimeHandle::HostQuiesceOutcome::kUnresolved);
    EXPECT_STREQ(stopped.stage, "leaf");
    EXPECT_EQ(stopped.code, "component_quiesce_not_drained");
    EXPECT_TRUE(owner_retained);
  }
  EXPECT_TRUE(handoff_succeeded.load());
  EXPECT_FALSE(owner_joined_during_handoff.load());
  EXPECT_TRUE(execution_returned);
  ASSERT_TRUE(operation_id.has_value());
  const auto state = kernel.get_operation_state(*operation_id);
  ASSERT_TRUE(state.ok());
  ASSERT_EQ(state.value().participants.size(), 1U);
  const auto participant_id =
      core::OperationParticipantIdValue(state.value().participants.front().participant_id);
  // The journal writer writes the row shortly after the action.
  EXPECT_TRUE(fake::WaitUntil([&] {
    const auto events = journal.ReadOperationalEvents(0U);
    if (!events.ok()) return false;
    return std::any_of(events.value().events.begin(), events.value().events.end(), [&](const auto &row) {
      if (!row.operation_id || *row.operation_id != *operation_id) return false;
      const auto payload = manyforge::content_identity::parse_canonical_json(row.payload_json);
      const auto *operation = payload.find_object_member("operation_state");
      const auto *participants = operation ? operation->find_object_member("participants") : nullptr;
      if (!participants || !participants->is_array()) return false;
      return std::any_of(participants->as_array().begin(), participants->as_array().end(), [&](const auto &p) {
        const auto *id = p.find_object_member("participant_id");
        const auto *fact = p.find_object_member("terminal_fact");
        const auto *effect = fact ? fact->find_object_member("effect") : nullptr;
        return id && *id == participant_id &&
               effect && effect->is_string() && effect->as_string() == "effect_uncertain";
      });
    });
  }));
  handle.reset(); // Kernel/journal hook remain live during final-owner cleanup.
  if (scenario == ShutdownCase::kDuplicateSnapshot) {
    // Destroy the addressed Kernel and its independent Stop/operation workers
    // before reading the buffer; then drain the separate scheduler.
    kernel_owner.reset();
    const bool owners_joined = execution_returned && owner->joined() && epoch_owner->joined();
    EXPECT_TRUE(owners_joined);
    bool scheduler_drained = false;
    if (owners_joined) {
      scheduler.close_admission_and_discard();
      scheduler_drained = scheduler.drain_all_for(std::chrono::seconds(2));
      EXPECT_TRUE(scheduler_drained);
    }
    if (owners_joined && scheduler_drained) {
      std::lock_guard samples_lock(timing::leaf_samples_mutex);
      const auto sample_end = timing::leaf_sample_count.load();
      ASSERT_LE(sample_end, timing::kLeafSampleCapacity);
      std::size_t barrier_attempts = 0;
      for (auto i = leaf_sample_start; i < sample_end; ++i)
        if (timing::leaf_samples[i].entity == timing::LeafEntity::kMotionStopBarrier)
          ++barrier_attempts;
      EXPECT_EQ(barrier_attempts, 2U); // failed shared settle + successful retry
    }
  }
}
TEST(RetainedMotionLeafTiming, FailedStopOwnsUnknownGoalAtHostShutdown) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kStopOwnedShutdown);
}
TEST(RetainedMotionLeafTiming, FailedStopOwnsUnknownGoalAcrossEpochRotation) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kStopOwnedRotation);
}
TEST(RetainedMotionLeafTiming, StuckActionLeafRetainsOwnersAfterDurableUnknown) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kStuck);
}
TEST(RetainedMotionLeafTiming, FailedHandoffRetainsOwners) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kHandoffFailure);
}
TEST(RetainedMotionLeafTiming, TimelyLeafReleaseHandsOffBeforeJoiningOwners) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kTimelyRelease);
}
TEST(RetainedMotionLeafTiming, RetiredBlockedOwnerKeepsSlotAndLogsOnceThenRetries) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kRetiredRetry);
}
TEST(RetainedMotionLeafTiming, SnapshotOnlyBlockedOwnerKeepsPinAndLogsOnceThenRetries) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kSnapshotRetry);
}
TEST(RetainedMotionLeafTiming, DuplicateLocalSnapshotsSettleSharedOwnerOnce) {
  RunRetainedMotionLeafShutdown(ShutdownCase::kDuplicateSnapshot);
}
} // namespace
} // namespace manyforge::roboplan_backend
