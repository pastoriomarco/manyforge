#include "execution_host_surface.hpp"
#include "host_component_runtime.hpp"
#include "ros_managed_runtime_host.hpp"
#include "resource_addressed_kernel_test_fixture.hpp"
#include "../../manyforge_deployment/test/io_retained_fixture.hpp"
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <cstdlib>
#include <future>
#include <map>
#include <random>
#include <sstream>
#include <stop_token>
#include <filesystem>
#include <array>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <fstream>
#include <limits>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/schema_json.hpp>

namespace manyforge::roboplan_backend::host_detail {

struct ExecutionHostControlEndTestAccess {
  static auto Read(ExecutionCommandSurface &surface, const core::OperationControlAcceptedDTO &accepted) {
    return surface.engine_host_.ControlEnd(accepted.operation_id.value(), accepted.request_key,
                                          accepted.operation_revision_after_acceptance.value());
  }
  static auto RetireRun(ExecutionCommandSurface &surface, std::uint64_t run, std::stop_token stop) {
    return surface.engine_host_.RetireRunOperations(run, stop);
  }
  static auto ReleaseManual(ExecutionCommandSurface &surface, const core::PublicRequestContextDTO &context,
                            std::stop_token stop) {
    return surface.engine_host_.ReleaseManualOperations(context, stop);
  }
  static engine_facts::Source FactSource(ExecutionCommandSurface &surface) {
    return surface.EngineFactSource();
  }
  static std::optional<core::ErrorDTO> LastReconcileError(const ExecutionCommandSurface &surface) {
    return surface.LastReconcileError();
  }
  static void RunAnswered(ExecutionCommandSurface &surface, std::uint64_t run) {
    surface.engine_host_.RunAnswered(run);
  }
  static void Accept(ExecutionCommandSurface &surface, const CommandSocket &socket,
                     std::vector<FileDescriptor> &waiting) {
    surface.AcceptClient(socket, CommandLane::kObservation, waiting);
  }
  /// The listening descriptor the observation lane would poll now.
  /// (Raises the surface's permanent lane wake, so the wait returns at once.)
  static int PolledListener(ExecutionCommandSurface &surface, const int listening) {
    ExecutionCommandSurface::LaneConnections connections(CommandLane::kObservation);
    surface.WakeLanes();
    static_cast<void>(surface.WaitForLane(listening, CommandLane::kObservation, connections));
    return connections.descriptors.front().fd;
  }
  /// The event stream's `state` table, read from a finished buffer.
  static const link::ExecutionEventState &StreamState(ExecutionCommandSurface &surface,
                                                      flatbuffers::FlatBufferBuilder &fbb) {
    fbb.Finish(surface.WriteEventStreamState(fbb));
    return *flatbuffers::GetRoot<link::ExecutionEventState>(fbb.GetBufferPointer());
  }
  static std::size_t ObservationCapacity() {
    return ExecutionCommandSurface::LaneClientCapacity(CommandLane::kObservation);
  }
  static bool SendBuilt(ExecutionCommandSurface &surface, const int client, flatbuffers::FlatBufferBuilder &fbb,
                        const ReplyOutcome &reply, const std::optional<link::RefusedCommand> command) {
    return surface.SendResponse(client, fbb, reply, command);
  }
  static bool Send(ExecutionCommandSurface &surface, const int client, const ReplyOutcome &reply) {
    flatbuffers::FlatBufferBuilder fbb;
    return surface.SendResponse(client, fbb, reply, std::nullopt);
  }
  /// One request on the observation lane (`read_stop`, OD-537), as its
  /// thread serves it.
  static void ServeObservation(ExecutionCommandSurface &surface, FileDescriptor &client) {
    static_cast<void>(surface.ServeRequest(client, CommandLane::kObservation, {}));
  }
  /// The held Stop reads' two threads, as Run starts them.
  static std::array<std::jthread, 2> StartHeldStopReads(ExecutionCommandSurface &surface) {
    return {std::jthread([&surface](std::stop_token stop) { surface.RunHeldStopReads(stop); }),
            std::jthread([&surface](std::stop_token stop) { surface.RunStopChangeWaiter(stop); })};
  }
  static std::size_t HeldStopReads(ExecutionCommandSurface &surface) {
    return surface.held_stop_reads_.count.load();
  }
  /// The reconciliation lane, as Run starts it (OD-499 (57) F11).
  static void RunReconciliationLane(ExecutionCommandSurface &surface, std::stop_token stop) {
    surface.RunReconciliationLane(stop);
  }
  /// A command on a deferred lane (a socket's or an L1 line's worker).
  static ReplyOutcome Deferred(ExecutionCommandSurface &surface, const Command &command,
                               flatbuffers::FlatBufferBuilder &fbb) {
    return surface.DeferredResponse(command, {}, {}, fbb);
  }
};

namespace {

class RunDirectory {
 public:
  RunDirectory() {
    char pattern[] = "/tmp/mf-reset-end-XXXXXX";
    const char *directory = ::mkdtemp(pattern);
    if (directory == nullptr)
      throw std::runtime_error("could not make host test socket directory");
    path = directory;
  }

  ~RunDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

TEST(ExecutionHostControlEnd, ResetCompletesOnlyAfterTheKernelRetiresTheOperation) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.host-reset-end.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  const auto stopped = kernel->stop(stop_request("request.host-reset-end.stop", operation.value(),
                                                 operation.value().operation_revision.value()));
  ASSERT_EQ(stopped.covered.size(), 1U);
  ASSERT_TRUE(wait_stop_complete(*kernel, stopped.event_id));

  const auto before = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(before.ok()) << core::ErrorJson(before.error());
  ASSERT_TRUE(before.value().resident);
  ASSERT_EQ(before.value().operation.state, core::OperationStateKind::kStopped);

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);

  HeldSettlementCall reset_effect;
  participant.reset_effect_hook = reset_effect.Blocker();
  const auto accepted = kernel->reset(control_request("request.host-reset-end.reset", operation.value(),
                                                      before.value().operation.operation_revision.value()));
  ASSERT_TRUE(accepted.ok()) << core::ErrorJson(accepted.error());
  ASSERT_TRUE(reset_effect.Entered());
  EXPECT_FALSE(ExecutionHostControlEndTestAccess::Read(surface, accepted.value()).has_value());

  const auto check_superseded = [&](const core::OperationControlAcceptedDTO &other) {
    const auto result = ExecutionHostControlEndTestAccess::Read(surface, other);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->error.has_value());
    EXPECT_EQ(result->error->code, "operation_control_superseded");
  };
  auto other = accepted.value();
  other.request_key = core::TestRequestKey("request.host-reset-end.different");
  check_superseded(other);
  other = accepted.value();
  other.operation_revision_after_acceptance = core::OperationRevision(
      accepted.value().operation_revision_after_acceptance.value() + 1U);
  check_superseded(other);

  reset_effect.Release();
  ASSERT_TRUE(wait_until([&] {
    const auto observed = kernel->get_operation_projection(operation.value().operation_id);
    return observed.ok() && !observed.value().control_pending && !observed.value().resident;
  }));
  const auto result = ExecutionHostControlEndTestAccess::Read(surface, accepted.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->error.has_value());
  EXPECT_EQ(result->outcome, link::ControlOutcome::succeeded);
  ASSERT_TRUE(result->resident.has_value());
  EXPECT_FALSE(*result->resident);
}

enum class ResetTiming { StartsStop, AfterDecision, DuringCleanup, DuringAuthority };

void CheckRetirement(const ResetTiming timing) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.host-retirement.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  const auto id = operation.value().operation_id;
  if (timing != ResetTiming::StartsStop) {
    const auto stopped = kernel->stop(stop_request("request.host-retirement.stop", operation.value(),
                                                   operation.value().operation_revision.value()));
    ASSERT_EQ(stopped.covered.size(), 1U);
    ASSERT_TRUE(wait_stop_complete(*kernel, stopped.event_id));
  }
  const auto before = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(before.ok()) << core::ErrorJson(before.error());
  ASSERT_TRUE(before.value().resident);
  ASSERT_EQ(before.value().operation.state, timing == ResetTiming::StartsStop
                                               ? core::OperationStateKind::kExecuting
                                               : core::OperationStateKind::kStopped);

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);

  std::vector<std::string> rows;
  const auto collect = [&](std::string frame) {
    const auto *fact = link::GetL1Frame(frame.data())->message_as_fact();
    if (fact && fact->fact_as_operation_assessment()) rows.push_back(std::move(frame));
    return true;
  };
  engine_facts::EngineFactPublisher publisher(
      ExecutionHostControlEndTestAccess::FactSource(surface),
      engine_facts::Sink{collect, [&](std::uint32_t, std::string frame) { return collect(std::move(frame)); },
                         [](std::uint32_t, std::uint32_t) {}, [](std::uint32_t) { return false; },
                         [](std::size_t) {}, [](std::size_t) {}},
      engine_facts::Capacities{8U});
  const auto last = [&] {
    return link::GetL1Frame(rows.back().data())->message_as_fact()->fact_as_operation_assessment()->value();
  };
  publisher.BindOperation(1U, id.value());
  std::uint64_t waiting_revision{};
  if (timing != ResetTiming::StartsStop) {
    const auto decided = participant.get_recovery_assessment();  // its actual Stop decision
    ASSERT_EQ(decided.status, core::RecoveryAssessmentStatus::kRetryReady);
    participant.change_recovery_assessment([&](auto &stored) {
      stored.assessment_revision = decided.assessment_revision + 1U;
      stored.status = core::RecoveryAssessmentStatus::kWaiting;
      stored.retry_admissible = false;
      stored.allowed_actions = {core::RecoveryAction::kResetCycle};
      stored.stronger_authority_active = timing == ResetTiming::DuringAuthority;
      stored.reason_code = stored.stronger_authority_active ? "stronger_authority_active"
                                                            : "terminal_cleanup_pending";
    });
    const auto waiting = published_recovery(*kernel, id);
    ASSERT_TRUE(waiting.ok()) << core::ErrorJson(waiting.error());
    waiting_revision = waiting.value().assessment.assessment_revision;
    publisher.RunOnce();
    ASSERT_EQ(rows.size(), 1U);
    ASSERT_TRUE(last()->resident());
    ASSERT_NE(last()->recovery_assessment(), nullptr);
    ASSERT_EQ(last()->recovery_assessment()->status(), link::RecoveryAssessmentStatus::waiting);
    ASSERT_EQ(last()->recovery_assessment()->assessment_revision(), waiting_revision);
    // No host read between decision and retirement. In the late cases
    // Reset itself finishes cleanup before the participant returns Idle.
    const auto decide = [&participant, decided] {
      participant.change_recovery_assessment([&](auto &stored) {
        stored = decided;
        stored.assessment_revision = decided.assessment_revision + 2U;
      });
    };
    if (timing == ResetTiming::AfterDecision)
      decide();
    else
      participant.reset_effect_hook = decide;
  } else {
    ASSERT_TRUE(published_recovery(*kernel, id).ok());
    publisher.RunOnce();
    ASSERT_EQ(rows.size(), 1U);
    ASSERT_TRUE(last()->resident());
  }
  const auto reset = kernel->reset(control_request("request.host-retirement.reset", operation.value(),
                                                   before.value().operation.operation_revision.value()));
  ASSERT_TRUE(reset.ok()) << core::ErrorJson(reset.error());
  ASSERT_TRUE(wait_until([&] {
    const auto row = kernel->get_operation_projection(operation.value().operation_id);
    return row.ok() && !row.value().resident;
  }));
  const auto retired = kernel->get_operation_projection(id);
  ASSERT_TRUE(retired.ok());
  ASSERT_TRUE(retired.value().operation.stop_event_id);
  ASSERT_NE(retired.value().recovery, nullptr);
  EXPECT_EQ(retired.value().recovery->operation_revision,
            retired.value().operation.operation_revision);
  participant.change_recovery_assessment(
      [](auto &stored) { stored = core::KernelRecoveryAssessmentDTO{}; });
  ASSERT_TRUE(wait_until([&] {
    publisher.RunOnce();
    return rows.size() >= 2U;
  }));
  ASSERT_EQ(rows.size(), 2U);
  EXPECT_FALSE(last()->resident());
  const auto *decided = last()->recovery_assessment();
  ASSERT_NE(decided, nullptr);
  EXPECT_EQ(decided->stop_event_id(), retired.value().operation.stop_event_id->value());
  EXPECT_FALSE(decided->stronger_authority_active());
  EXPECT_EQ(decided->status(), link::RecoveryAssessmentStatus::retry_ready);
  EXPECT_EQ(decided->recovery_class(), link::RecoveryClass::ordinary_operator_stop);
  if (timing != ResetTiming::StartsStop) {
    EXPECT_EQ(decided->assessment_revision(),
              retired.value().recovery->assessment.assessment_revision);
    EXPECT_GT(decided->assessment_revision(), waiting_revision);
  }
  core::execution_fact_marks().Post(core::kFactMarkOperations);
  publisher.RunOnce();
  EXPECT_EQ(rows.size(), 2U);
}

TEST(ExecutionHostControlEnd, RetirementPublishesTheDecidedStopOnceAfterACachedWait) {
  CheckRetirement(ResetTiming::AfterDecision);
}

TEST(ExecutionHostControlEnd, ResetStartsItsOwnStopAndPublishesOneDecidedRetirement) {
  CheckRetirement(ResetTiming::StartsStop);
}

TEST(ExecutionHostControlEnd, ResetSettlesWaitingInsideCleanupBeforeTheLastAssessment) {
  CheckRetirement(ResetTiming::DuringCleanup);
  CheckRetirement(ResetTiming::DuringAuthority);
}

// OD-450: Program Reset (close_run) meets a Completed operation the Kernel is
// still retiring (its cleanup effect is held). It does not Reset it; it waits
// for the Kernel's retirement and then succeeds. Before, close_run sent Reset,
// which a Completed operation refuses: `invalid_state_transition` (live Stop
// matrix r7, reset@lite6_entry_held).
TEST(ExecutionHostControlEnd, ProgramResetWaitsForTheKernelToRetireACompletedOperation) {
  using namespace std::chrono_literals;
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.host-close-run.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  HeldSettlementCall retirement_effect;
  participant.acknowledge_effect_hook = retirement_effect.Blocker();
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kCompleted);
  ASSERT_TRUE(retirement_effect.Entered());
  const auto held = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(held.ok()) << core::ErrorJson(held.error());
  ASSERT_TRUE(held.value().resident);
  ASSERT_EQ(held.value().operation.state, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(held.value().operation.program_run_id.has_value());
  const auto program_run = held.value().operation.program_run_id->value();

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);

  std::stop_source stop;
  auto closing = std::async(std::launch::async, [&] {
    return ExecutionHostControlEndTestAccess::RetireRun(surface, program_run, stop.get_token());
  });
  if (closing.wait_for(200ms) == std::future_status::ready) {
    retirement_effect.Release();
    const auto early = closing.get();
    FAIL() << "close_run ended while the operation was still retiring: "
           << (early ? core::ErrorJson(*early) : std::string("no refusal"));
  }
  retirement_effect.Release();
  if (closing.wait_for(10s) != std::future_status::ready) {
    stop.request_stop();
    closing.get();
    FAIL() << "close_run did not end after the Kernel retired the operation";
  }
  const auto closed = closing.get();
  EXPECT_FALSE(closed.has_value()) << core::ErrorJson(*closed);
  const auto retired = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(retired.ok());
  EXPECT_FALSE(retired.value().resident);
  ASSERT_TRUE(retired.value().last_control.has_value());
  EXPECT_EQ(retired.value().last_control->control, core::OperationControlKind::kAcknowledgeCompleted);
  EXPECT_EQ(participant.certified_reset_calls.load(), 0);  // no Reset was sent
}

// Program Reset's release of an ended manual operation answers only once the
// operation is retired and its manual claim released (the Kernel admits the
// Program Reset claim from then on); with none resident it answers at once.
TEST(ExecutionHostControlEnd, ProgramResetReleasesTheEndedManualOperationAndItsClaim) {
  using namespace std::chrono_literals;
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto direct = registration(
      make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular), participant);
  direct.intrinsic_direct_control = true;
  core::ResourceAddressedExecutionKernelConfig config{core::kTestApplicationStartId, core::CellId("cell.test"), 8U};
  config.manager_liveness_required_set = EmptyManagerLivenessSet();
  auto kernel = make_unclaimed_kernel({direct}, clock, scheduler, journal, config);
  ASSERT_TRUE(ready_cell_admission(*kernel).ok());

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);
  EXPECT_FALSE(ExecutionHostControlEndTestAccess::ReleaseManual(
                   surface, {TestRequestKey("request.host-manual-release.none"), "operator_ui"}, {})
                   .has_value());

  const auto operation = kernel->execute(manual_motion_operation("request.host-manual-release.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  const auto state = [&] {
    return kernel->get_operation_projection(operation.value().operation_id).value().operation.state;
  };
  // The engine reports a state only of a motion it was sent.
  ASSERT_TRUE(wait_until([&] { return participant.dispatch_prepared_motion_calls == 1; }));
  ASSERT_TRUE(wait_until([&] {
    participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
    return state() == core::OperationStateKind::kExecuting;
  }));
  participant.emit_transition(core::ExecutionState::kExecuting, core::ExecutionState::kFailed,
                              core::MakeError("execution_aborted"));
  // Failed while it moved: the operator must act, and Program Reset is one way.
  ASSERT_TRUE(wait_until([&] { return state() == core::OperationStateKind::kInterventionRequired; }));
  HeldSettlementCall reset_effect;
  participant.reset_effect_hook = reset_effect.Blocker();
  std::stop_source stop;
  auto releasing = std::async(std::launch::async, [&] {
    return ExecutionHostControlEndTestAccess::ReleaseManual(
        surface, {TestRequestKey("request.host-manual-release.reset"), "operator_ui"}, stop.get_token());
  });
  EXPECT_TRUE(reset_effect.Entered());
  EXPECT_EQ(releasing.wait_for(100ms), std::future_status::timeout);  // the effect is in flight
  reset_effect.Release();
  EXPECT_TRUE(wait_until([&] { return kernel->get_resident_operations(std::nullopt).empty(); }));
  EXPECT_EQ(releasing.wait_for(100ms), std::future_status::timeout);  // the claim is still held
  EXPECT_TRUE(kernel->reconcile_manual_operation_admission().ok());
  if (releasing.wait_for(10s) != std::future_status::ready) {
    stop.request_stop();
    ADD_FAILURE() << "the release did not end after the manual claim's";
  }
  const auto refused = releasing.get();
  EXPECT_FALSE(refused.has_value()) << core::ErrorJson(*refused);
  EXPECT_TRUE(kernel->GetAuthoringAdmission().authoring_allowed);
}

// OD-456, design test 12: the Reset-position capability's read compares an
// arm's reset target with the identity its composition stored when it was
// built (Apply; DeriveResetPositionRuntimeIdentity at the arm builds). The
// read never derives it: this arm has no bundle to derive from, and the
// stored identity alone decides (before, every read derived the identity
// from the bundle).
TEST(ResetPositionCapabilityStatics, TheReadUsesTheIdentityStoredAtBuild) {
  Composition arm(core::ControllableComponentId("arm"), nullptr, nullptr, nullptr, nullptr, nullptr,
                  std::nullopt, std::nullopt, std::nullopt, CanonicalValue(nullptr),
                  CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
                  core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
  const std::string stored(
      "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
  arm.reset_position_runtime_identity = core::ContentDigest(stored);
  const std::vector<std::string> joints{"joint1", "joint2"};
  MockResetPositionTarget target;
  target.joint_names = joints;
  target.positions = {0.0, 0.5};
  target.component_runtime_identity = stored;
  EXPECT_FALSE(ResetPositionTargetRefusal(arm, target, joints).has_value());
  // A target naming another identity is refused, typed.
  target.component_runtime_identity =
      "sha256:fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
  const auto refused = ResetPositionTargetRefusal(arm, target, joints);
  ASSERT_TRUE(refused.has_value());
  EXPECT_TRUE(core::HasReason(*refused, core::ErrorReason::reset_position_simulator_unsupported));
  // No identity stored at build: refused, never derived on read.
  arm.reset_position_runtime_identity.reset();
  target.component_runtime_identity = stored;
  EXPECT_TRUE(ResetPositionTargetRefusal(arm, target, joints).has_value());
}

// Manager audit R5 (review of fix3): the run-readiness read takes the
// direct-control targets the real replacement published (replace_current,
// replace_logical_product), never the composition mutex. A -> B ->
// logical-only, each read while the mutex is held exclusively (as an
// Apply holds it).
TEST(ExecutionHostControlEnd, DirectControlTargetsFollowTheReplacementWithoutTheCompositionMutex) {
  const auto composition = [](std::optional<core::RuntimeParticipantBinding> motion,
                              std::optional<core::RuntimeParticipantBinding> gripper) {
    return std::make_unique<Composition>(
        core::ControllableComponentId("arm"), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::move(motion), std::move(gripper), std::nullopt, CanonicalValue(nullptr),
        CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
  };
  const auto binding = [](std::string target) {
    return make_binding(std::move(target), "execution.trajectory.execute",
                        core::CoordinateKind::kAngular);
  };
  const auto a = composition(binding("arm"), std::nullopt);
  const auto b = composition(binding("arm_b"), binding("hand_b"));
  ExecutionCompositionAccess access;
  const auto targets_while_held = [&] {
    std::unique_lock held(access.mutex);
    auto read = std::async(std::launch::async, [&] {
      std::vector<std::string> names;
      const auto targets = access.direct_control_targets.Read();
      for (const auto &target : *targets)
        names.push_back(target.command_target_id.value());
      return names;
    });
    EXPECT_EQ(read.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    held.unlock();
    return read.get();
  };
  const auto replace = [&](Composition *replacement) {
    std::unique_lock held(access.mutex);
    static_cast<void>(access.replace_current(replacement));
  };
  EXPECT_TRUE(targets_while_held().empty());
  replace(a.get());
  EXPECT_EQ(targets_while_held(), (std::vector<std::string>{"arm"}));
  replace(b.get());
  EXPECT_EQ(targets_while_held(), (std::vector<std::string>{"arm_b", "hand_b"}));
  {
    std::unique_lock held(access.mutex);
    static_cast<void>(access.replace_logical_product(nullptr));
  }
  EXPECT_TRUE(targets_while_held().empty());
}


// --- OD-456: report by exception sends what a full read shows ---------------
//
// A differential test. Real Kernel work (claims, readiness, route recovery,
// the Manager-liveness set, manual and Program operations with their
// progress, Stops, Resets and the manual claim's reconciliation) runs in
// random but seeded order. After each step and once the Kernel is quiet, the
// publisher under test is drained; the last value it sent for every subject
// must equal what a fresh publisher's full read (every kind, the same
// operations bound) gives at that moment. A source change that posts no mark
// leaves the publisher with an older value and fails the step.

/// The last value sent per subject (fact + canonical subject).
using SentFacts = std::map<std::string, std::string>;

/// The fact a fact frame carries, as "<fact> <canonical subject>" and its
/// canonical value (the schema's own JSON view; test-only comparison).
void RecordFact(SentFacts &sent, const std::string &frame) {
  const auto *root = link::GetL1Frame(frame.data());
  if (root->message_type() != link::L1Message::fact) return;
  const auto json = link::schema_json::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(root), link::schema_json::TableIndex("L1Frame"));
  const auto member = [](const CanonicalValue::Object &object, const std::string_view name) {
    const auto found = std::find_if(object.begin(), object.end(),
                                    [&](const auto &entry) { return entry.first == name; });
    return found == object.end() ? nullptr : &found->second;
  };
  const CanonicalValue *subject = nullptr;
  const CanonicalValue *value = nullptr;
  const std::function<void(const CanonicalValue &)> find = [&](const CanonicalValue &node) {
    if (subject != nullptr || !node.is_object()) return;
    const auto &object = node.as_object();
    if (member(object, "subject") != nullptr && member(object, "value") != nullptr) {
      subject = member(object, "subject");
      value = member(object, "value");
      return;
    }
    for (const auto &entry : object) find(entry.second);
  };
  find(json);
  if (subject == nullptr) return;
  sent[std::string(link::EnumNameL1Fact(root->message_as_fact()->fact_type())) + " " +
       content_identity::canonical_json(*subject)] = content_identity::canonical_json(*value);
}

engine_facts::Sink RecordFacts(SentFacts &sent) {
  return engine_facts::Sink{
      [&sent](std::string frame) {
        RecordFact(sent, frame);
        return true;
      },
      [&sent](std::uint32_t, std::string frame) {
        RecordFact(sent, frame);
        return true;
      },
      [](std::uint32_t, std::uint32_t) {},
      [](std::uint32_t) { return false; },
      [](std::size_t) {},
      [](std::size_t) {}};
}

class FactsDifferential {
 public:
  FactsDifferential(ExecutionCommandSurface &surface, core::ResourceAddressedExecutionKernel &kernel)
      : surface_(surface), kernel_(kernel),
        tracked_(ExecutionHostControlEndTestAccess::FactSource(surface), RecordFacts(sent_),
                 engine_facts::Capacities{64U}) {
    std::vector<core::ExecutionFactMarks::Mark> stale;
    static_cast<void>(core::execution_fact_marks().Take(stale));
    tracked_.RunOnce();  // the baseline
  }

  void Bind(const core::OperationNumber &operation) {
    const auto request = ++requests_;
    bound_[request] = operation.value();
    tracked_.BindOperation(request, operation.value());
  }

  /// "" when every subject of a full read has its value; else the first
  /// difference. Waits a bounded time for marks a Kernel thread posts after
  /// its section (a Stop's end); a missing mark never comes.
  std::string Check() {
    std::string difference;
    const bool converged = wait_until(
        [&] {
          Drain();
          difference = Compare();
          return difference.empty();
        },
        std::chrono::milliseconds(2000));
    return converged ? std::string() : difference;
  }

 private:
  void Drain() {
    std::vector<core::ExecutionFactMarks::Mark> left;
    for (int round = 0; round < 8; ++round) {
      tracked_.RunOnce();
      static_cast<void>(core::execution_fact_marks().Take(left));
      if (left.empty()) return;
      for (const auto &mark : left) core::execution_fact_marks().Post(mark.kinds);
    }
  }

  std::string Compare() {
    SentFacts full;
    {
      engine_facts::EngineFactPublisher oracle(ExecutionHostControlEndTestAccess::FactSource(surface_),
                                               RecordFacts(full), engine_facts::Capacities{64U});
      // A retired operation's last F4 (`resident: false`) ends its subject:
      // it must have been sent, and is not read again.
      for (const auto &[request, operation] : bound_) {
        const auto projection = kernel_.get_operation_projection(core::OperationNumber(operation));
        if (projection.ok() && projection.value().resident) {
          oracle.BindOperation(request, operation);
          continue;
        }
        const auto sent = sent_.find(std::string(link::EnumNameL1Fact(link::L1Fact::operation_assessment)) + " " +
                                     content_identity::canonical_json(CanonicalValue(
                                         CanonicalValue::Object{{"request_id", CanonicalValue(
                                             static_cast<double>(request))}})));
        if (sent == sent_.end() || sent->second.find("\"resident\":false") == std::string::npos)
          return "operation " + std::to_string(operation) + " retired without its last F4";
      }
      // The oracle's own baseline reads everything; marks taken here belong
      // to the publisher under test and go back to it.
      std::vector<core::ExecutionFactMarks::Mark> marks;
      static_cast<void>(core::execution_fact_marks().Take(marks));
      oracle.RunOnce();
      std::vector<core::ExecutionFactMarks::Mark> caused;
      static_cast<void>(core::execution_fact_marks().Take(caused));
      for (const auto &mark : marks) core::execution_fact_marks().Post(mark.kinds);
      for (const auto &mark : caused) core::execution_fact_marks().Post(mark.kinds);
    }
    for (const auto &[key, value] : full) {
      const auto found = sent_.find(key);
      if (found == sent_.end()) return key + ": never sent; full read " + value;
      if (found->second != value)
        return key + ": sent " + found->second + "; full read " + value;
    }
    return {};
  }

  ExecutionCommandSurface &surface_;
  core::ResourceAddressedExecutionKernel &kernel_;
  SentFacts sent_;
  engine_facts::EngineFactPublisher tracked_;
  std::map<std::uint64_t, std::uint64_t> bound_;
  std::uint64_t requests_{0U};
};

/// One seeded run of `steps` random steps; "" or the failing step.
std::string RunFactsDifferential(const unsigned seed, const int steps, const bool program) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto arm = registration(
      make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular), participant);
  arm.intrinsic_direct_control = !program;
  core::ResourceAddressedExecutionKernelConfig config{core::kTestApplicationStartId,
                                                      core::CellId("cell.test"), 64U};
  config.manager_liveness_required_set = EmptyManagerLivenessSet();
  config.cell_admission_settlement_validator = [](const auto &, const auto &) {
    return core::Result<void>::Ok();
  };
  auto kernel = program ? make_claimed_kernel({arm}, clock, scheduler, journal, std::move(config))
                        : make_unclaimed_kernel({arm}, clock, scheduler, journal, std::move(config));
  if (!program && !ready_cell_admission(*kernel).ok()) return "the cell did not become ready";

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);
  if (program) ExecutionHostControlEndTestAccess::RunAnswered(surface, 1U);
  FactsDifferential facts(surface, *kernel);

  std::mt19937 random(seed);
  const auto pick = [&](const int count) {
    return std::uniform_int_distribution<int>(0, count - 1)(random);
  };
  std::vector<core::CellAdmissionClaimDTO> claims;
  std::optional<core::OperationAcceptedDTO> operation;
  std::vector<core::StopEventId> stops;
  int names = 0;
  const auto name = [&](const char *what) {
    return std::string("diff.") + std::to_string(seed) + "." + what + "." + std::to_string(++names);
  };
  const auto revision = [&]() -> std::uint64_t {
    const auto projection = kernel->get_operation_projection(operation->operation_id);
    return projection.ok() ? projection.value().operation.operation_revision.value() : 0U;
  };
  const auto ready = [&](const bool fault) {
    core::CellAdmissionReadinessSnapshotDTO snapshot{
        true,
        core::ProgramCycleStatusDTO{1U, core::ProgramCycleStateDTO::kIdleAfterReset, std::nullopt,
                                    std::nullopt, std::nullopt},
        true, 1U, 1U, true, true, fault ? 1U : 0U, 0U, 0U};
    static_cast<void>(kernel->UpdateCellAdmissionReadiness(snapshot));
  };
  const auto liveness_set = [](const bool other) {
    auto set = EmptyManagerLivenessSet();
    if (other) set.active_bundle_id = core::RetainedBundleId("bundle.other");
    return set;
  };
  const char *actions[] = {"claim",   "release", "readiness", "route_recovery", "liveness_set",
                           "execute", "advance", "stop",      "reset",          "reconcile"};
  std::ostringstream trail;
  for (int step = 0; step < steps; ++step) {
    const int action = pick(10);
    trail << actions[action] << ' ';
    switch (action) {
      case 0: {  // An authoring claim (F8: authoring closes).
        const auto claim = kernel->AcquireCellAdmissionClaim(
            {core::CellAdmissionClaimKindDTO::kAuthoringMutation,
             core::ApplicationRole::kAuthoringOwner, std::nullopt,
             core::TestRequestKey(name("claim")),
             kernel->GetAuthoringAdmission().admission_generation, {}, std::nullopt,
             std::nullopt});
        if (claim.ok()) claims.push_back(claim.value());
        break;
      }
      case 1: {  // Its release (F8: authoring reopens).
        if (claims.empty()) break;
        const auto index = static_cast<std::size_t>(pick(static_cast<int>(claims.size())));
        const auto held = claims[index];
        claims.erase(claims.begin() + static_cast<std::ptrdiff_t>(index));
        static_cast<void>(kernel->ReleaseCellAdmissionClaim(
            {held.intent.owner_role, held.intent.owner_transaction_id, held.intent.request_key,
             held.acquired_admission_generation, held.claim_generation,
             {core::CellAdmissionSettlementKindDTO::kOwnerCommit,
              core::ContentDigest(test_digest('0'))}}));
        break;
      }
      case 2:
        ready(pick(2) == 0);
        break;
      case 3:
        static_cast<void>(kernel->SetRouteRecoveryPending(pick(2) == 0));
        break;
      case 4:
        static_cast<void>(kernel->ReplaceManagerLivenessRequiredSet(liveness_set(pick(2) == 0)));
        break;
      case 5: {  // Manual work takes and keeps a manual claim; Program work runs in run 1.
        const auto accepted = kernel->execute(program ? motion_operation(name("motion"))
                                                      : manual_motion_operation(name("motion")));
        if (!accepted.ok()) break;
        operation = accepted.value();
        facts.Bind(operation->operation_id);
        break;
      }
      case 6: {  // The participant's progress: planning -> executing -> completed.
        if (!operation) break;
        const auto status = participant.get_status().state;
        if (status == core::ExecutionState::kPlanning)
          participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
        else if (status == core::ExecutionState::kExecuting)
          participant.emit_transition(core::ExecutionState::kExecuting, core::ExecutionState::kCompleted);
        break;
      }
      case 7: {
        if (!operation) break;
        const auto stopped = kernel->stop(stop_request(name("stop"), *operation, revision()));
        if (!stopped.covered.empty()) stops.push_back(stopped.event_id);
        break;
      }
      case 8:
        if (operation)
          static_cast<void>(kernel->reset(control_request(name("reset"), *operation, revision())));
        break;
      case 9:
        static_cast<void>(kernel->reconcile_manual_operation_admission());
        break;
    }
    for (const auto &stop : stops)
      if (!wait_stop_complete(*kernel, stop)) return "a Stop did not complete";
    if (!drain_journal(*kernel)) return "the journal did not drain";
    if (const auto difference = facts.Check(); !difference.empty())
      return "seed " + std::to_string(seed) + ", step " + std::to_string(step) + " (" +
             trail.str() + "): " + difference;
  }
  return {};
}

// A surface over an idle claimed Kernel, for the lane tests below.
struct IdleSurface {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  std::unique_ptr<core::ResourceAddressedExecutionKernel> kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  RunDirectory run;
  ExecutionCompositionAccess access;
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  std::optional<ExecutionCommandSurface> surface;
  IdleSurface() {
    access.addressed_kernel.store(kernel.get());
    surface.emplace(run.path, access, admission, core::kTestApplicationStartId, std::filesystem::path{}, keys);
  }
};

// V-H1a (OD-470 (az)): a failed accept (here EMFILE: the test lowers its own
// descriptor limit) never pauses the lane (was: a 1 s sleep on every lane,
// Stop's included) and never ends the host: the lane stops polling its
// listening socket (no spin on the pending client) and the latched typed fault
// is every component's (the component runtime's fault hook reads it).
TEST(ExecutionHostLanes, AFailedAcceptIsAComponentFaultAndNeverPausesOrEndsTheHost) {
  using namespace std::chrono_literals;
  IdleSurface host;
  EXPECT_EQ(host.access.command_accept_fault.load(), nullptr);
  RunDirectory other;
  CommandSocket listening(other.path, "probe.sock");
  FileDescriptor client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(client);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (other.path / "probe.sock").string();
  ASSERT_LT(path.size(), sizeof(address.sun_path));
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  ASSERT_EQ(::connect(client.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);

  EXPECT_EQ(ExecutionHostControlEndTestAccess::PolledListener(*host.surface, listening.get()),
            listening.get());
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  const int lowest_free = ::dup(0);
  ASSERT_GE(lowest_free, 0);
  ::close(lowest_free);
  rlimit lowered = saved;
  lowered.rlim_cur = static_cast<rlim_t>(lowest_free);
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
  std::vector<FileDescriptor> waiting;
  const auto started = std::chrono::steady_clock::now();
  ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  const auto took = std::chrono::steady_clock::now() - started;
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &saved), 0);

  EXPECT_TRUE(waiting.empty());
  EXPECT_LT(took, 500ms);
  const auto fault = host.access.command_accept_fault.load();
  ASSERT_NE(fault, nullptr);
  EXPECT_EQ(fault->code, core::FaultCode::kCommunication);
  EXPECT_FALSE(fault->clearable);
  EXPECT_EQ(fault->reason, core::ErrorReason::command_accept_failed);
  ASSERT_TRUE(fault->external_text.has_value());
  EXPECT_EQ(fault->external_text->text, std::strerror(EMFILE));
  EXPECT_FALSE(fault->external_text->cut);
  // The pending client stays in the backlog; the lane no longer polls it.
  EXPECT_EQ(ExecutionHostControlEndTestAccess::PolledListener(*host.surface, listening.get()), -1);
}

// OD-470 (bh): every event-stream `state` carries the host's projection
// health revision; a subscriber's writer re-reads it at each change signal.
TEST(ExecutionHostLanes, TheEventStreamStateCarriesTheProjectionHealthRevision) {
  IdleSurface host;
  flatbuffers::FlatBufferBuilder fbb;
  const auto &state = ExecutionHostControlEndTestAccess::StreamState(*host.surface, fbb);
  ASSERT_NE(state.staging_projection(), nullptr);
  EXPECT_EQ(state.staging_projection()->health_revision(), HostProjectionHealthRevision());
}

// OD-470 (bf), C3: a lane holds at most its fixed number of clients; one more
// is accepted, answered `execution_command_lane_busy` and closed, and the
// lane's table does not grow.
TEST(ExecutionHostLanes, AClientBeyondTheLaneCapacityIsAnsweredBusyAndClosed) {
  IdleSurface host;
  RunDirectory other;
  CommandSocket listening(other.path, "probe.sock");
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (other.path / "probe.sock").string();
  ASSERT_LT(path.size(), sizeof(address.sun_path));
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const auto connect = [&] {
    FileDescriptor client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    EXPECT_TRUE(client);
    EXPECT_EQ(::connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
                        sizeof(address)),
              0);
    return client;
  };
  const auto capacity = ExecutionHostControlEndTestAccess::ObservationCapacity();
  std::vector<FileDescriptor> clients;
  std::vector<FileDescriptor> waiting;
  waiting.reserve(capacity);
  for (std::size_t index = 0U; index < capacity; ++index) {
    clients.push_back(connect());
    ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  }
  ASSERT_EQ(waiting.size(), capacity);

  auto refused = connect();
  // As every client, it sends its request at once: the busy answer must not be
  // lost to the reset a close with that request unread would cause.
  ASSERT_EQ(::send(refused.get(), "request", 7U, MSG_NOSIGNAL), 7);
  ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  EXPECT_EQ(waiting.size(), capacity);
  EXPECT_EQ(waiting.capacity(), capacity);
  std::array<char, 4096> reply{};
  const auto received = ::recv(refused.get(), reply.data(), reply.size(), 0);
  ASSERT_GT(received, 0);
  // A typed refusal (ExecutionReply, MFXR) with the busy code.
  ASSERT_TRUE(link::ExecutionReplyBufferHasIdentifier(reply.data()));
  const auto *answer = link::GetExecutionReply(reply.data());
  EXPECT_FALSE(answer->ok());
  ASSERT_NE(answer->refusal(), nullptr);
  EXPECT_EQ(answer->refusal()->error()->code()->str(), "execution_command_lane_busy");
  // Then closed: the next read sees the end of the connection.
  EXPECT_EQ(::recv(refused.get(), reply.data(), reply.size(), 0), 0);
}

// BX-63: the busy answer takes at most the one request a one-shot client
// sends, without waiting: a client that already closed (its end reads as
// zero bytes, forever) or keeps sending never holds the lane.
TEST(ExecutionHostLanes, ABusyAnswerToAClosedOrRefillingClientNeverHoldsTheLane) {
  using namespace std::chrono_literals;
  IdleSurface host;
  RunDirectory other;
  CommandSocket listening(other.path, "probe.sock");
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto path = (other.path / "probe.sock").string();
  ASSERT_LT(path.size(), sizeof(address.sun_path));
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const auto connect = [&] {
    FileDescriptor client(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    EXPECT_TRUE(client);
    EXPECT_EQ(::connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
                        sizeof(address)),
              0);
    return client;
  };
  const auto capacity = ExecutionHostControlEndTestAccess::ObservationCapacity();
  std::vector<FileDescriptor> clients;
  std::vector<FileDescriptor> waiting;
  waiting.reserve(capacity);
  for (std::size_t index = 0U; index < capacity; ++index) {
    clients.push_back(connect());
    ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  }
  ASSERT_EQ(waiting.size(), capacity);
  // Closed after its request.
  {
    auto closed = connect();
    ASSERT_EQ(::send(closed.get(), "request", 7U, MSG_NOSIGNAL), 7);
  }
  auto accepted = std::async(std::launch::async, [&] {
    ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  });
  ASSERT_EQ(accepted.wait_for(5s), std::future_status::ready);
  accepted.get();
  EXPECT_EQ(waiting.size(), capacity);
  // Keeps sending: its two packets beyond the one request stay unread, the
  // close resets the connection, and the answer is read after the reset.
  auto refilling = connect();
  for (int packet = 0; packet < 3; ++packet)
    ASSERT_EQ(::send(refilling.get(), "request", 7U, MSG_NOSIGNAL), 7);
  ExecutionHostControlEndTestAccess::Accept(*host.surface, listening, waiting);
  EXPECT_EQ(waiting.size(), capacity);
  std::array<char, 4096> reply{};
  auto received = ::recv(refilling.get(), reply.data(), reply.size(), 0);
  ASSERT_LT(received, 0);
  EXPECT_EQ(errno, ECONNRESET);
  received = ::recv(refilling.get(), reply.data(), reply.size(), MSG_DONTWAIT);
  ASSERT_GT(received, 0);
  ASSERT_TRUE(link::ExecutionReplyBufferHasIdentifier(reply.data()));
  EXPECT_EQ(link::GetExecutionReply(reply.data())->refusal()->error()->code()->str(),
            "execution_command_lane_busy");
}

// V-H1b (OD-470 (az)): a reply is sent without waiting; one that does not fit
// (the client stopped reading) closes the client at once (was: a 100 ms wait,
// then a throw).
TEST(ExecutionHostLanes, AReplyThatDoesNotFitClosesTheClientWithoutWaiting) {
  using namespace std::chrono_literals;
  IdleSurface host;
  int pair[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
  FileDescriptor server(pair[0]);
  FileDescriptor reader(pair[1]);
  const auto value = RefuseKernel(core::MakeError("test_reply_padding"));
  EXPECT_TRUE(ExecutionHostControlEndTestAccess::Send(*host.surface, server.get(), value));
  const auto started = std::chrono::steady_clock::now();
  std::size_t sent = 1U;
  while (ExecutionHostControlEndTestAccess::Send(*host.surface, server.get(), value)) {
    ++sent;
    ASSERT_LT(sent, 100000U) << "the replies never filled the client's queue";
  }
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
  reader = FileDescriptor();
  EXPECT_FALSE(ExecutionHostControlEndTestAccess::Send(*host.surface, server.get(), value));
}

TEST(EngineFactsDifferential, ManualWorkAndAdmissionSendWhatAFullReadShows) {
  for (unsigned seed = 1U; seed <= 12U; ++seed) {
    const auto failed = RunFactsDifferential(seed, 40, false);
    ASSERT_TRUE(failed.empty()) << failed;
  }
}

TEST(EngineFactsDifferential, ProgramWorkSendsWhatAFullReadShows) {
  for (unsigned seed = 101U; seed <= 112U; ++seed) {
    const auto failed = RunFactsDifferential(seed, 40, true);
    ASSERT_TRUE(failed.empty()) << failed;
  }
}

// W2c: the execution sockets answer with one typed ExecutionReply (MFXR).
const link::ExecutionReply *FinishedReply(flatbuffers::FlatBufferBuilder &fbb, const ReplyOutcome &outcome) {
  const auto bytes = typed_values::FinishExecutionReply(fbb, outcome);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  EXPECT_TRUE(link::VerifyExecutionReplyBuffer(verifier));
  return link::GetExecutionReply(bytes.data());
}

TEST(ExecutionReplyTyped, AnOkReplyCarriesItsArmAndApiVersion) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto &reply = *FinishedReply(
      fbb, Ok(link::Reply::release_planning_job, link::CreateReleasePlanningJobReply(fbb)));
  EXPECT_TRUE(reply.ok());
  EXPECT_EQ(reply.schema_version(), link::catalog::kExecutionReplySchemaVersion);
  EXPECT_EQ(reply.api_version(), link::ResponseApiVersion::v8);
  EXPECT_EQ(reply.reply_type(), link::Reply::release_planning_job);
  EXPECT_NE(reply.reply_as_release_planning_job(), nullptr);
  EXPECT_EQ(reply.refusal(), nullptr);
}

TEST(ExecutionReplyTyped, ARefusalCarriesItsTypedDetailsAndProducer) {
  flatbuffers::FlatBufferBuilder fbb;
  link::ErrorDetailsKernelRefusalT details;
  details.effect_disposition = link::ErrorDetailsInvalidRequestEffectDisposition::known_no_effect;
  const auto &reply = *FinishedReply(
      fbb, RefuseKernel(core::MakeError("execution_owner_not_ready", std::move(details))));
  EXPECT_FALSE(reply.ok());
  EXPECT_EQ(reply.reply_type(), link::Reply::NONE);
  ASSERT_NE(reply.refusal(), nullptr);
  const auto &error = *reply.refusal()->error();
  EXPECT_EQ(error.code()->str(), "execution_owner_not_ready");
  ASSERT_NE(error.producer(), nullptr);
  EXPECT_EQ(error.producer()->str(), "kernel");
  const auto *carried = error.details_as_kernel_refusal();
  ASSERT_NE(carried, nullptr);
  ASSERT_TRUE(carried->effect_disposition().has_value());
  EXPECT_EQ(*carried->effect_disposition(),
            link::ErrorDetailsInvalidRequestEffectDisposition::known_no_effect);
  EXPECT_FALSE(reply.refusal()->refused_command().has_value());
}

TEST(ExecutionReplyTyped, AnUnknownCodeIsCarriedWithNoDetails) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto &reply = *FinishedReply(fbb, Refuse(core::MakeError("test_unknown_code")));
  const auto &error = *reply.refusal()->error();
  ASSERT_NE(error.producer(), nullptr);
  EXPECT_EQ(error.producer()->str(), "kernel");
  EXPECT_EQ(error.code()->str(), "test_unknown_code");
  EXPECT_EQ(error.details_type(), link::ErrorDetails::none);
}

TEST(ExecutionReplyTyped, TheStopReplyCarriesTheAcceptedEvent) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.typed-reply.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  const auto accepted = kernel->stop(stop_request("request.typed-reply.stop", operation.value(),
                                                  operation.value().operation_revision.value()));
  ASSERT_EQ(accepted.covered.size(), 1U);
  flatbuffers::FlatBufferBuilder fbb;
  const auto &reply = *FinishedReply(
      fbb, Ok(link::Reply::stop, link::CreateStopReply(fbb, typed_values::WriteStopAccepted(fbb, accepted))));
  ASSERT_TRUE(reply.ok());
  const auto *stop = reply.reply_as_stop();
  ASSERT_NE(stop, nullptr);
  const auto &value = *stop->accepted();
  EXPECT_EQ(value.event_id(), accepted.event_id.value());
  EXPECT_EQ(value.accepted_at_ns(), accepted.accepted_at_ns);
  EXPECT_EQ(value.request_key()->str(), core::RequestKeyText(accepted.request_key));
  EXPECT_EQ(value.hold_revision(), accepted.hold_revision);
  EXPECT_EQ(value.stale_total(), accepted.stale_total);
  ASSERT_EQ(value.covered()->size(), 1U);
  EXPECT_EQ(value.covered()->Get(0)->operation_id(), accepted.covered[0].operation_id.value());
  EXPECT_EQ(value.covered()->Get(0)->started(), accepted.covered[0].started);
  EXPECT_EQ(value.stale_diagnostics()->size(), accepted.stale_diagnostics.size());
}

TEST(ExecutionReplyTyped, AnOversizedReplyIsRefusedWithTheCellAdmissionCommand) {
  IdleSurface host;
  int pair[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
  FileDescriptor server(pair[0]);
  FileDescriptor reader(pair[1]);
  // Larger than any atomic packet the socket carries: the capacity the host
  // configures on the client before it sends (its send buffer is raised
  // first, so the default buffer size is not the bound).
  const std::size_t capacity = AtomicResponseCapacity(server.get());
  ASSERT_GT(capacity, 0U);
  flatbuffers::FlatBufferBuilder fbb;
  // An ok reply that cannot fit: a planning job with an oversized name.
  const auto job_id = fbb.CreateString(std::string(capacity + 4096U, 'j'));
  const auto schema = fbb.CreateString("manyforge.planning_job.v1");
  const auto job = link::CreatePlanningJob(fbb, 0, job_id, link::PickPlaceKind::pick, 0, schema,
                                           link::PlanningJobState::accepted);
  const auto outcome = Ok(link::Reply::read_planning_job, link::CreateReadPlanningJobReply(fbb, job));
  ASSERT_TRUE(ExecutionHostControlEndTestAccess::SendBuilt(*host.surface, server.get(), fbb, outcome,
                                                           link::RefusedCommand::cell_admission_acquire));
  std::vector<char> received(65536U);
  const auto count = ::recv(reader.get(), received.data(), received.size(), 0);
  ASSERT_GT(count, 0);
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(received.data()),
                                 static_cast<std::size_t>(count));
  ASSERT_TRUE(link::VerifyExecutionReplyBuffer(verifier));
  const auto *reply = link::GetExecutionReply(received.data());
  EXPECT_FALSE(reply->ok());
  EXPECT_EQ(reply->api_version(), link::ResponseApiVersion::v5);
  EXPECT_EQ(reply->refusal()->error()->code()->str(), "execution_command_response_oversized");
  ASSERT_TRUE(reply->refusal()->refused_command().has_value());
  EXPECT_EQ(*reply->refusal()->refused_command(), link::RefusedCommand::cell_admission_acquire);
}


// OD-499 (48): a held `read_stop` (it names the state its client knows) is
// answered once the Stop's state differs, woken by the Kernel's change, off
// the observation lane (OD-537; W2-STOP-1); at once when it already differs;
// a read without a known state is answered at once; a closed connection ends
// a held read.
std::vector<std::uint8_t> ReadStopFrame(const std::uint64_t event_id,
                                        const std::optional<link::StopStatusState> known) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto attribution = link::CreateRequestAttribution(fbb, link::AttributionAssurance::unverified, 0,
                                                          link::AttributionTransport::internal);
  link::ReadStopCommandBuilder body(fbb);
  body.add_attribution(attribution);
  body.add_event_id(event_id);
  if (known.has_value()) body.add_known_state(*known);
  const auto command = body.Finish();
  link::FinishExecutionCommandBuffer(
      fbb, link::CreateExecutionCommand(fbb, 1U, link::Command::read_stop, command.Union()));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

struct StopReadClient {
  FileDescriptor server;
  FileDescriptor client;
  StopReadClient(ExecutionCommandSurface &surface, const std::vector<std::uint8_t> &frame) {
    int pair[2] = {-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    server = FileDescriptor(pair[0]);
    client = FileDescriptor(pair[1]);
    const timeval bound{10, 0};
    ::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof(bound));
    EXPECT_EQ(::send(client.get(), frame.data(), frame.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(frame.size()));
    ExecutionHostControlEndTestAccess::ServeObservation(surface, server);
  }
  /// Whether an answer is already there (never waits).
  [[nodiscard]] bool Answered() const {
    char byte{};
    return ::recv(client.get(), &byte, 1U, MSG_PEEK | MSG_DONTWAIT) > 0;
  }
  /// The answer's Stop state; nullopt for a refusal or no answer.
  [[nodiscard]] std::optional<link::StopStatusState> State() const {
    std::vector<char> received(65536U);
    const auto count = ::recv(client.get(), received.data(), received.size(), 0);
    if (count <= 0) return std::nullopt;
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(received.data()),
                                   static_cast<std::size_t>(count));
    if (!link::VerifyExecutionReplyBuffer(verifier)) return std::nullopt;
    const auto *reply = link::GetExecutionReply(received.data());
    if (!reply->ok() || reply->reply_as_read_stop() == nullptr) return std::nullopt;
    return reply->reply_as_read_stop()->stop_status()->state();
  }
};

TEST(HeldStopRead, IsAnsweredWhenTheStopCompletesAndAtOnceWhenItAlreadyDiffers) {
  using enum link::StopStatusState;
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.held-stop-read.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  HeldSettlementCall settlement;
  participant.participant_stop_settlement_hook = settlement.Blocker();
  const auto stopped = kernel->stop(stop_request("request.held-stop-read.stop", operation.value(),
                                                 operation.value().operation_revision.value()));
  ASSERT_EQ(stopped.covered.size(), 1U);
  ASSERT_TRUE(settlement.Entered());
  const auto event = stopped.event_id.value();

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);
  auto threads = ExecutionHostControlEndTestAccess::StartHeldStopReads(surface);

  // Without a known state, and with one that already differs: at once.
  StopReadClient plain(surface, ReadStopFrame(event, std::nullopt));
  EXPECT_EQ(plain.State(), pending);
  StopReadClient differs(surface, ReadStopFrame(event, complete));
  EXPECT_EQ(differs.State(), pending);
  // Known pending: held; the observation lane is free (the connection was handed over).
  StopReadClient held(surface, ReadStopFrame(event, pending));
  EXPECT_FALSE(held.server);
  EXPECT_EQ(ExecutionHostControlEndTestAccess::HeldStopReads(surface), 1U);
  EXPECT_FALSE(held.Answered());
  settlement.Release();
  ASSERT_TRUE(wait_stop_complete(*kernel, stopped.event_id));
  EXPECT_EQ(held.State(), complete);
  EXPECT_TRUE(wait_until([&] { return ExecutionHostControlEndTestAccess::HeldStopReads(surface) == 0U; }));
  // Already complete, known pending: at once, on the observation lane.
  StopReadClient done(surface, ReadStopFrame(event, pending));
  EXPECT_EQ(done.State(), complete);
}

TEST(HeldStopRead, EndsWhenItsConnectionCloses) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  const auto operation = kernel->execute(motion_operation("request.held-stop-close.motion"));
  ASSERT_TRUE(operation.ok()) << core::ErrorJson(operation.error());
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  const auto stopped = kernel->stop(stop_request("request.held-stop-close.stop", operation.value(),
                                                 operation.value().operation_revision.value()));
  ASSERT_TRUE(wait_stop_complete(*kernel, stopped.event_id));

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);
  auto threads = ExecutionHostControlEndTestAccess::StartHeldStopReads(surface);
  // A complete Stop never changes again: the read stays held until its client
  // closes the connection.
  StopReadClient held(surface, ReadStopFrame(stopped.event_id.value(), link::StopStatusState::complete));
  ASSERT_EQ(ExecutionHostControlEndTestAccess::HeldStopReads(surface), 1U);
  held.client = FileDescriptor();
  EXPECT_TRUE(wait_until([&] { return ExecutionHostControlEndTestAccess::HeldStopReads(surface) == 0U; }));
}

TEST(HeldStopRead, TheDecoderReadsTheKnownState) {
  const auto decode = [](const std::optional<link::StopStatusState> known) {
    const auto frame = ReadStopFrame(7U, known);
    const auto *command = VerifiedExecutionCommand(
        std::string_view(reinterpret_cast<const char *>(frame.data()), frame.size()));
    EXPECT_NE(command, nullptr);
    return DecodeCommand(*command).stop_known_complete;
  };
  EXPECT_EQ(decode(std::nullopt), std::nullopt);
  EXPECT_EQ(decode(link::StopStatusState::pending), std::optional(false));
  EXPECT_EQ(decode(link::StopStatusState::complete), std::optional(true));
  EXPECT_THROW((void)decode(static_cast<link::StopStatusState>(7)), std::exception);
}


// BATCH-050-ROWS-2 C3 (OD-499 (59)): the preview receipts' digest is read from
// the typed receipt through the generated view; it is the value the former
// JSON builders computed (byte test against them before their deletion) and
// the one Headless recomputes from the reply's JSON.
[[nodiscard]] core::RuntimeParticipantBindingDTO PreviewBinding() {
  std::vector<core::RuntimeResourceBindingDTO> resources;
  for (const char *name : {"j1", "j2"})
    resources.push_back({core::ResourceRoleId(std::string("joint_") + name),
                         core::ResourceId(std::string("robot.") + name), std::string("local_") + name,
                         std::string("robot_") + name, core::CoordinateKind::kAngular});
  return core::RuntimeParticipantBindingDTO{core::ProgramRevision("program.rev"),
                                            core::ProgramBindingId("binding.arm"),
                                            core::RetainedBundleId("bundle.1"),
                                            core::GraphRevision("graph.1"),
                                            core::ControllableComponentId("robot"),
                                            core::ComponentTypeId("robot.type"),
                                            core::ComponentTypeRevision("1"),
                                            core::CommandTargetId("arm"),
                                            core::CapabilityId("execution.trajectory.execute"),
                                            core::CapabilityDefinitionRevision("1"),
                                            std::nullopt,
                                            {},
                                            {},
                                            {},
                                            std::move(resources),
                                            {},
                                            std::nullopt,
                                            std::nullopt,
                                            {},
                                            {}};
}

[[nodiscard]] core::OperationIntentDTO PreviewIntent() {
  return core::OperationIntentDTO{
      {core::TestRequestKey("receipt.digest"), "test"},
      core::ProgramRevision("program.rev"),
      core::ProgramBindingId("binding.arm"),
      core::ProgramRunNumber(3U),
      core::GraphRevision("graph.1"),
      core::RetainedBundleId("bundle.1"),
      std::nullopt,
      {core::OperationParticipantIntentDTO{{core::ControllableComponentId("robot"), core::CommandTargetId("arm")},
                                           core::CapabilityId("execution.trajectory.execute"),
                                           std::nullopt,
                                           core::SetTcpParticipantIntentDTO{core::CurrentTcpDTO{}}}}};
}

[[nodiscard]] core::MotionPreviewResultDTO PreviewMotion(const core::RuntimeParticipantBindingDTO &binding) {
  std::vector<core::ResourceId> resources;
  std::vector<std::string> joints;
  for (const auto &resource : binding.resources) {
    resources.push_back(resource.resource_id);
    joints.push_back(resource.compiled_resource_name);
  }
  core::ProjectionLeaseBindingDTO projection;
  projection.projection_revision.scene_revision.scene_id = core::SceneId("sha256:" + std::string(64U, 'd'));
  projection.projection_revision.scene_revision.revision_id = 4U;
  projection.projection_revision.scene_revision.content_hash = core::ContentDigest("sha256:" + std::string(64U, 'e'));
  core::MotionPreviewResultDTO motion{
      core::TrajectoryDTO{resources, joints, {}},
      core::RobotStateDTO{joints, {0.0, 0.125}, {}},
      core::RobotStateDTO{joints, {0.25, -1.5}, {}},
      core::ControlledStateDTO{binding.controllable_component_id, binding.command_target_id,
                               core::ControlDomainId("domain.arm"), core::ControlDomainRevision("1"),
                               core::ControlBindingId("binding.arm"), core::ControlBindingRevision("1"),
                               core::ControllerTopologyId("topology"), core::TopologyRevision("1"),
                               core::ControlRouteId("route"), core::ActiveControlConfigurationId("active"),
                               core::ActiveControlConfigurationGeneration(1U), resources, joints,
                               {core::AngularPositionDTO{0.25}, core::AngularPositionDTO{-1.5}}, std::nullopt},
      core::Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
      projection,
      core::CollisionWorldRevision{7U, "sha256:" + std::string(64U, 'c')},
      0U,
      core::PreviewTcpCapture{core::TcpEntryReferenceDTO{{core::ControllableComponentId("robot"),
                                                          core::CommandTargetId("arm")},
                                                         {core::ControllableComponentId("robot"),
                                                          core::FrameRoleId("tool0")}},
                              2U, 9U, core::PreviewTcpCaptureSource::kActiveTcp}};
  return motion;
}

struct PreviewReceiptFixture {
  core::RuntimeParticipantBindingDTO binding{PreviewBinding()};
  core::OperationIntentDTO intent{PreviewIntent()};
  core::MotionPreviewResultDTO motion{PreviewMotion(binding)};
  core::MotionPathPreview path;
  core::CapabilityCommandPreviewResultDTO capability{binding, {}};
  core::ContentDigest intent_digest{"sha256:" + std::string(64U, 'a')};
  PreviewReceiptFixture() {
    path.joint_names = {"robot_j1", "robot_j2"};
    path.pairs = {{"a", "b"}};
    core::MotionPreviewSample sample;
    sample.time_from_start_s = 0.5;
    sample.positions_rad = {0.1, 0.2};
    sample.contacts = {{0U, core::MotionPreviewContactDisposition::kAllowed}};
    sample.status = core::MotionPreviewSampleStatus::kChecked;
    path.samples = {sample};
    capability.binding.resources.resize(1U, capability.binding.resources.front());
    capability.binding.command_schema =
        core::ProgramCommandSchemaRefDTO{core::CommandSchemaId("gripper.command"), core::CommandSchemaRevision("1")};
    capability.command_request.gripper_id = "arm";
    capability.command_request.joint_name = "robot_j1";
    capability.command_request.target_position = 0.02;
  }
};

template <class Receipt>
std::string TypedReceiptDigest(flatbuffers::FlatBufferBuilder &fbb, const flatbuffers::Offset<Receipt> receipt) {
  fbb.Finish(receipt);
  return flatbuffers::GetRoot<Receipt>(fbb.GetBufferPointer())->receipt_digest()->str();
}

// The digests below are the former JSON builders' (MotionPreviewReceiptValue,
// CapabilityCommandPreviewReceiptValue) for this fixture, byte-checked against
// them before their deletion (BATCH-050-ROWS-2 C3).
TEST(PreviewReceiptDigest, IsTheFormerJsonBuildersDigest) {
  PreviewReceiptFixture fixture;
  {
    flatbuffers::FlatBufferBuilder fbb;
    const auto path = typed_values::WriteMotionPathPreview(fbb, fixture.path, fixture.binding, nullptr);
    EXPECT_EQ(TypedReceiptDigest(fbb, typed_values::WriteMotionPreviewReceipt(fbb, fixture.motion, fixture.intent,
                                                                              fixture.intent_digest.value(),
                                                                              fixture.binding, path)),
              "sha256:e598739107474f107fc5389f81f0b45e62575c60188e66b6c2b8f5db2993194c");
  }
  for (const bool limited : {false, true}) {
    auto capability = fixture.capability;
    std::optional<RetainedGripperPositionLimits> limits;
    if (limited) limits = RetainedGripperPositionLimits{core::CoordinateKind::kAngular, 0.0, 0.05};
    else capability.binding.resources.front().source_joint_name.reset();
    flatbuffers::FlatBufferBuilder fbb;
    EXPECT_EQ(TypedReceiptDigest(fbb, typed_values::WriteCapabilityCommandPreviewReceipt(
                                          fbb, capability, fixture.intent, fixture.intent_digest.value(), limits)),
              limited ? "sha256:27a531e526705458b2ef49c567ed1f07294d2b819190d4c2fe4a69311caf820e"
                      : "sha256:94ed5b694ef3852c58cb0b28e5909040f933da7850c726885208833ba5ac4b04");
  }
}


// OD-499 (57) F11: the idle cost of the host's reconciliation lane, measured
// on the lane thread itself (utime + stime and context switches from
// /proc/self/task/<tid>), with the stable Kernel installed and a component
// runtime of four components whose adapters report nothing. Runs only with
// MF_RECONCILE_IDLE_SECONDS set (the measurement window); prints one line.
class QuietAdapter final : public core::IComponentAdapter {
 public:
  core::ComponentState State(const std::int64_t now_ns) const override {
    std::lock_guard lock(mutex_);
    core::ComponentState state;
    state.lifecycle = core::ComponentLifecycle::kEnabled;
    state.activity = core::ComponentActivity::kIdle;
    state.observed_at_ns = now_ns;
    return state;
  }
  core::ActionResult Run(core::ComponentAction action, std::stop_token) override {
    core::ActionResult result;
    result.action = action;
    result.outcome = core::ActionOutcome::kSucceeded;
    return result;
  }
  std::vector<core::Capability> capabilities() const override { return {}; }

 private:
  mutable std::mutex mutex_;
};

struct ThreadCost final {
  long long cpu_ticks{};
  long long voluntary{};
  long long involuntary{};
};

[[nodiscard]] ThreadCost ReadThreadCost(const long tid) {
  ThreadCost cost;
  const auto task = "/proc/self/task/" + std::to_string(tid);
  std::ifstream stat(task + "/stat");
  std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
  // Fields after the parenthesised name: state is field 3; utime 14, stime 15.
  std::istringstream fields(text.substr(text.rfind(')') + 2));
  std::string field;
  for (int index = 3; index <= 15 && (fields >> field); ++index)
    if (index == 14 || index == 15) cost.cpu_ticks += std::stoll(field);
  std::ifstream status(task + "/status");
  for (std::string line; std::getline(status, line);) {
    if (line.rfind("voluntary_ctxt_switches:", 0) == 0) cost.voluntary = std::stoll(line.substr(24));
    if (line.rfind("nonvoluntary_ctxt_switches:", 0) == 0) cost.involuntary = std::stoll(line.substr(27));
  }
  return cost;
}

TEST(ExecutionHostReconcileLane, IdleCost) {
  const char *window_text = std::getenv("MF_RECONCILE_IDLE_SECONDS");
  if (window_text == nullptr) GTEST_SKIP() << "set MF_RECONCILE_IDLE_SECONDS to measure";
  const auto window = std::chrono::seconds(std::stoi(window_text));
  core::FakeClock kernel_clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      kernel_clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  WallClock clock;
  access.component_runtime = std::make_shared<HostComponentRuntime>(
      clock, HostComponentRuntime::Hooks{});
  std::vector<core::CoordinatedComponent> components;
  for (const char *id : {"arm", "gripper", "io", "simulator"})
    components.push_back({id, std::make_shared<QuietAdapter>()});
  static_cast<void>(access.component_runtime->SetComponents(std::move(components)));
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);

  std::atomic<long> lane_tid{0};
  std::jthread lane([&](std::stop_token stop) {
    lane_tid.store(static_cast<long>(::syscall(SYS_gettid)));
    ExecutionHostControlEndTestAccess::RunReconciliationLane(surface, stop);
  });
  std::this_thread::sleep_for(std::chrono::seconds(1));
  const auto before = ReadThreadCost(lane_tid.load());
  const auto started = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(window);
  const auto after = ReadThreadCost(lane_tid.load());
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  const double ticks = static_cast<double>(::sysconf(_SC_CLK_TCK));
  const double cpu_s = static_cast<double>(after.cpu_ticks - before.cpu_ticks) / ticks;
  std::printf("F11 idle lane: window %.1f s, cpu %.3f s (%.3f %% of one core), "
              "voluntary %lld (%.1f/s), involuntary %lld\n",
              elapsed, cpu_s, 100.0 * cpu_s / elapsed, after.voluntary - before.voluntary,
              static_cast<double>(after.voluntary - before.voluntary) / elapsed,
              after.involuntary - before.involuntary);
  lane.request_stop();
}

/// OD-499 (57) F11: a component whose state the test moves; `fault_at_ns`
/// is a time-based fact (no report announces it, only `NextStateChangeAt`).
class SteppedAdapter final : public core::IComponentAdapter {
 public:
  core::ComponentState State(const std::int64_t now_ns) const override {
    core::ComponentState state;
    const bool fault = faulted.load() || now_ns >= fault_at_ns.load();
    state.lifecycle = fault ? core::ComponentLifecycle::kFault : core::ComponentLifecycle::kEnabled;
    if (fault) {
      core::Fault stream_fault;
      stream_fault.code = core::FaultCode::kStreamStale;
      stream_fault.clearable = true;
      stream_fault.operator_action = core::FaultOperatorAction::kRecover;
      stream_fault.since_ns = now_ns;
      state.fault = std::make_shared<const core::Fault>(std::move(stream_fault));
    }
    state.activity = core::ComponentActivity::kIdle;
    state.observed_at_ns = now_ns;
    return state;
  }
  std::optional<std::int64_t> NextStateChangeAt(const std::int64_t now_ns) const override {
    const auto at = fault_at_ns.load();
    return at > now_ns ? std::optional<std::int64_t>(at) : std::nullopt;
  }
  core::ActionResult Run(core::ComponentAction action, std::stop_token) override {
    core::ActionResult result;
    result.action = action;
    result.outcome = core::ActionOutcome::kSucceeded;
    return result;
  }
  std::vector<core::Capability> capabilities() const override { return {}; }

  std::atomic<bool> faulted{false};
  std::atomic<std::int64_t> fault_at_ns{std::numeric_limits<std::int64_t>::max()};
};

/// The host's reconciliation lane over an idle Kernel and one stepped
/// component, on the wall clock.
struct LaneUnderTest final {
  /// `cell_selected`: a physical cell is selected, so each pass also runs the
  /// Kernel's reconciliation.
  explicit LaneUnderTest(const bool cell_selected = false) {
    kernel = make_claimed_kernel(
        {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                      participant)},
        kernel_clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
    access.addressed_kernel.store(kernel.get());
    access.physical_cell.store(cell_selected);
    access.component_runtime =
        std::make_shared<HostComponentRuntime>(clock, HostComponentRuntime::Hooks{});
    static_cast<void>(access.component_runtime->SetComponents({{"stepped", adapter}}));
    surface.emplace(run.path, access, admission, core::kTestApplicationStartId, std::filesystem::path{}, keys);
    lane = std::jthread([this](std::stop_token stop) {
      tid.store(static_cast<long>(::syscall(SYS_gettid)));
      ExecutionHostControlEndTestAccess::RunReconciliationLane(*surface, stop);
    });
  }
  ~LaneUnderTest() {
    lane.request_stop();
    lane.join();
  }
  [[nodiscard]] bool Faulted() const {
    for (const auto &state : access.component_runtime->Read().states)
      if (state.component_id == "stepped") return state.lifecycle == core::ComponentLifecycle::kFault;
    return false;
  }
  /// When the publication first shows the fault (steady clock), polled
  /// every 1 ms up to `limit`.
  [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
  FaultSeenWithin(const std::chrono::milliseconds limit) const {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < until) {
      if (Faulted()) return std::chrono::steady_clock::now();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
  }

  core::FakeClock kernel_clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  std::unique_ptr<core::ResourceAddressedExecutionKernel> kernel;
  RunDirectory run;
  ExecutionCompositionAccess access;
  WallClock clock;
  std::shared_ptr<SteppedAdapter> adapter = std::make_shared<SteppedAdapter>();
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  std::optional<ExecutionCommandSurface> surface;
  std::atomic<long> tid{0};
  std::jthread lane;
};

TEST(ExecutionHostReconcileLane, AnIdleLaneDoesNotWakeItself) {
  LaneUnderTest under;
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto generation = core::reconcile_wake().Generation();
  const auto before = ReadThreadCost(under.tid.load());
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const auto after = ReadThreadCost(under.tid.load());
  // The old 5 ms period woke it about 100 times here; a pass that changed
  // nothing raises nothing (E7), so it sleeps through.
  EXPECT_EQ(core::reconcile_wake().Generation(), generation);
  EXPECT_LE(after.voluntary - before.voluntary, 2);
}

// OD-507 P6: with a cell selected, an idle Kernel pass raises nothing either.
TEST(ExecutionHostReconcileLane, AnIdleLaneWithASelectedCellDoesNotWakeItself) {
  LaneUnderTest under(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto generation = core::reconcile_wake().Generation();
  const auto before = ReadThreadCost(under.tid.load());
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const auto after = ReadThreadCost(under.tid.load());
  EXPECT_EQ(core::reconcile_wake().Generation(), generation);
  EXPECT_LE(after.voluntary - before.voluntary, 2);
  EXPECT_FALSE(ExecutionHostControlEndTestAccess::LastReconcileError(*under.surface).has_value());
}

// OD-507 P6: the pass holds no composition lock. Before, it took the
// composition's shared lock for the whole pass, so a held exclusive lock (an
// Apply installing a composition) stopped the lane, its Kernel pass and its
// component reads with it.
TEST(ExecutionHostReconcileLane, APassDoesNotWaitForTheCompositionLock) {
  LaneUnderTest under(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_FALSE(under.Faulted());
  std::unique_lock exclusive(under.access.mutex);
  under.adapter->faulted.store(true);
  core::NotifyComponentChange();
  EXPECT_TRUE(under.FaultSeenWithin(std::chrono::seconds(2)).has_value());
}

TEST(ExecutionHostReconcileLane, AComponentReportWakesTheLane) {
  LaneUnderTest under;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_FALSE(under.Faulted());
  under.adapter->faulted.store(true);
  const auto reported = std::chrono::steady_clock::now();
  core::NotifyComponentChange();
  const auto seen = under.FaultSeenWithin(std::chrono::seconds(2));
  ASSERT_TRUE(seen.has_value());
  // No tick serves it: the signal does, well inside one old period.
  EXPECT_LT(*seen - reported, std::chrono::milliseconds(50));
}

TEST(ExecutionHostReconcileLane, ADeadlineOnlyFactIsServedAtItsDeadline) {
  LaneUnderTest under;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_FALSE(under.Faulted());
  // Announced once (as a fresh sample would be); the fault itself has no
  // report: only its deadline brings the lane back.
  const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  under.adapter->fault_at_ns.store(under.clock.now() + 300'000'000);
  core::NotifyComponentChange();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(under.Faulted());
  const auto seen = under.FaultSeenWithin(std::chrono::seconds(2));
  ASSERT_TRUE(seen.has_value());
  EXPECT_GE(*seen, due);
  EXPECT_LT(*seen - due, std::chrono::milliseconds(50));
}


// --- OD-510 (6): the cell fact follows each Apply -----------------------------
//
// The engine starts a run only with the `cell` fact of its `targets` reply's
// publication. No Apply-specific publish exists: the Apply's exclusive
// composition hold ends with a mark of every fact kind
// (CompositionMutex::unlock), and that cut carries the new publication with
// its capacities, even when nothing else of the cell changed.

/// The cell fact's value a publisher sent last (schema JSON), "" before any.
std::string SentCell(const SentFacts &sent) {
  for (const auto &[key, value] : sent)
    if (key.starts_with("cell ")) return value;
  return {};
}

/// `cell` without the members OD-510 (6) added and the publication's rule
/// catalog (checked on its own).
std::string CellWithoutPublication(const std::string &cell) {
  const auto value = content_identity::parse_canonical_json(cell);
  CanonicalValue::Object rest;
  for (const auto &[name, member] : value.as_object())
    if (name != "publication_generation" && name != "capacities" && name != "rule_catalog")
      rest.emplace_back(name, member);
  return content_identity::canonical_json(CanonicalValue(std::move(rest)));
}

std::uint64_t Member(const std::string &cell, const std::string_view path_first,
                     const std::string_view path_second = {}) {
  const auto value = content_identity::parse_canonical_json(cell);
  const auto *member = value.find_object_member(path_first);
  if (member != nullptr && !path_second.empty()) member = member->find_object_member(path_second);
  if (member == nullptr) return 0U;  // a zero scalar is omitted from the JSON view
  return member->is_number() ? static_cast<std::uint64_t>(member->as_number())
                             : std::stoull(member->as_string());
}

TEST(ExecutionHostCellFact, EachApplysReleasePublishesTheNewPublicationWithItsCapacities) {
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  FakeParticipantEngine participant;
  FakeOperationJournal journal;
  auto kernel = make_claimed_kernel(
      {registration(make_binding("arm", "execution.trajectory.execute", core::CoordinateKind::kAngular),
                    participant)},
      clock, scheduler, journal, {core::kTestApplicationStartId, core::CellId("cell.test"), 8U});
  RunDirectory run;
  const auto package = run.path / "package";
  ASSERT_TRUE(std::filesystem::create_directory(package));
  // A real retained product with two I/O signals (one input, one output).
  const auto bundle = deployment::test::materialize_boolean_io_retained_fixture(package, true, true).bundle;
  ASSERT_NE(bundle, nullptr);
  const core::ProjectionRevisionDTO projection{
      bundle->retained_bundle_id(), bundle->value().cell_graph.graph_revision,
      {core::SceneId(content_identity::sha256_digest("cell fact scene")), 1U,
       core::ContentDigest(content_identity::sha256_digest("cell fact scene digest"))}};
  Composition composition(bundle->value().cell_graph.controllable_components.front().controllable_component_id,
                          bundle, nullptr, nullptr, nullptr, nullptr, std::nullopt, std::nullopt, std::nullopt,
                          CanonicalValue(CanonicalValue::Object{}), CanonicalValue(CanonicalValue::Object{}),
                          nullptr, nullptr, projection, core::ActiveBundlePublicationGeneration(3U),
                          std::nullopt, std::nullopt);

  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  RequestKeyMinter keys;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId, {}, keys);
  SentFacts sent;
  std::vector<core::ExecutionFactMarks::Mark> marks;
  static_cast<void>(core::execution_fact_marks().Take(marks));
  engine_facts::EngineFactPublisher publisher(ExecutionHostControlEndTestAccess::FactSource(surface),
                                              RecordFacts(sent), engine_facts::Capacities{64U});
  publisher.RunOnce();  // the baseline: no publication, no capacities
  const auto before = SentCell(sent);
  ASSERT_FALSE(before.empty());
  EXPECT_EQ(Member(before, "publication_generation"), 0U);
  EXPECT_EQ(Member(before, "capacities", "io_signals"), 0U);

  // An Apply installs the composition (publication 3) under the exclusive lock.
  {
    std::unique_lock lock(access.mutex);
    static_cast<void>(access.replace_current(&composition));
  }
  publisher.RunOnce();  // the release's mark, nothing else
  const auto installed = SentCell(sent);
  EXPECT_EQ(Member(installed, "publication_generation"), 3U);
  const auto catalog = deployment::ResolveCompiledIoSignalCatalog(bundle->value().cell_graph);
  ASSERT_TRUE(catalog.ok());
  ASSERT_FALSE(catalog.value().empty());
  EXPECT_EQ(Member(installed, "capacities", "io_signals"), catalog.value().size());
  EXPECT_EQ(Member(installed, "capacities", "components"),
            bundle->value().cell_graph.controllable_components.size());
  EXPECT_EQ(CellWithoutPublication(installed), CellWithoutPublication(before));
  // The rule catalog is the installed publication's (425ef7a): none before.
  const auto before_value = content_identity::parse_canonical_json(before);
  const auto *before_catalog = before_value.find_object_member("rule_catalog");
  EXPECT_TRUE(before_catalog == nullptr || before_catalog->is_null());
  const auto installed_value = content_identity::parse_canonical_json(installed);
  const auto *installed_catalog = installed_value.find_object_member("rule_catalog");
  ASSERT_NE(installed_catalog, nullptr);
  ASSERT_TRUE(installed_catalog->is_object());
  EXPECT_EQ(installed_catalog->find_object_member("retained_bundle_id")->as_string(),
            bundle->retained_bundle_id().value());

  // A Program/Scene-only Apply: the same composition, a new publication.
  {
    std::unique_lock lock(access.mutex);
    composition.publication_generation = core::ActiveBundlePublicationGeneration(4U);
  }
  publisher.RunOnce();
  const auto republished = SentCell(sent);
  EXPECT_EQ(Member(republished, "publication_generation"), 4U);
  EXPECT_EQ(CellWithoutPublication(republished), CellWithoutPublication(installed));
  EXPECT_EQ(*content_identity::parse_canonical_json(republished).find_object_member("capacities"),
            *content_identity::parse_canonical_json(installed).find_object_member("capacities"));

  {  // Uninstalled before the composition ends.
    std::unique_lock lock(access.mutex);
    static_cast<void>(access.replace_current(nullptr));
  }
}


// OD-523: a reset of the robot position or of the Active TCP, on a deferred
// lane, for publication 3 of a real retained product. Its effect is held as
// a wait on ROS (the Mock position writer, the vendor's tool-offset service);
// meanwhile an Apply takes the composition lock and may publish 4.
struct HeldReset : IdleSurface {
  std::unique_ptr<Composition> composition;
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();

  explicit HeldReset(const bool active_tcp) {
    admission.Open();
    const auto package = run.path / "package";
    std::filesystem::create_directory(package);
    const auto bundle = deployment::test::materialize_boolean_io_retained_fixture(package, true, true).bundle;
    if (bundle == nullptr) throw std::runtime_error("no retained fixture");
    const core::ProjectionRevisionDTO projection{
        bundle->retained_bundle_id(), bundle->value().cell_graph.graph_revision,
        {core::SceneId(content_identity::sha256_digest("reset scene")), 1U,
         core::ContentDigest(content_identity::sha256_digest("reset scene digest"))}};
    composition = std::make_unique<Composition>(
        bundle->value().cell_graph.controllable_components.front().controllable_component_id, bundle, nullptr,
        nullptr, nullptr, nullptr, std::nullopt, std::nullopt, std::nullopt, CanonicalValue(CanonicalValue::Object{}),
        CanonicalValue(CanonicalValue::Object{}), nullptr, nullptr, projection,
        core::ActiveBundlePublicationGeneration(3U), std::nullopt, std::nullopt);
    const auto hold = [this] {
      entered.set_value();
      released.wait();
    };
    if (active_tcp) {
      // Without a host transport gate the handle admits itself in the effect.
      auto handle = RetainedRos2ControlRuntimeHandle::Create();
      handle->InstallActiveTcp(composition->controllable_component_id, {}, {}, false);
      handle->InstallTransportEffectClaim([hold] {
        hold();
        return core::Result<std::shared_ptr<void>>::Ok(nullptr);
      });
      composition->ros2_control_runtime_handle = std::move(handle);
    } else {
      access.reset_robot_position = [hold](Composition &, const ProgramResetPositionRequest &) {
        return core::Result<ExecutionCompositionAccess::ResetRobotPositionEffect>::Ok([hold](std::stop_token) {
          hold();
          return core::Result<void>::Ok();
        });
      };
    }
    std::unique_lock lock(access.mutex);
    static_cast<void>(access.replace_current(composition.get()));
  }
  ~HeldReset() {
    std::unique_lock lock(access.mutex);
    static_cast<void>(access.replace_current(nullptr));
  }

  struct Outcome {
    bool apply_took_the_lock{};
    ReplyOutcome answer;
  };
  /// The reset; while its effect waits, the Apply (publishing `publication`
  /// when given); then the effect ends.
  Outcome Run(const Command &command, const std::optional<std::uint64_t> publication) {
    auto answer = std::async(std::launch::async, [&] {
      flatbuffers::FlatBufferBuilder fbb;
      return ExecutionHostControlEndTestAccess::Deferred(*surface, command, fbb);
    });
    Outcome outcome;
    if (entered.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready) {
      std::unique_lock apply(access.mutex, std::try_to_lock);
      outcome.apply_took_the_lock = apply.owns_lock();
      if (apply.owns_lock() && publication)
        composition->publication_generation = core::ActiveBundlePublicationGeneration(*publication);
    }
    release.set_value();
    outcome.answer = answer.get();
    return outcome;
  }
};

Command ResetPosition() {
  Command command(CommandKind::kResetRobotPosition);
  // The fake admission reads none of it.
  command.reset_robot_position.emplace(ProgramResetPositionRequest{
      core::ProgramResetPositionAuthorizationDTO{
          1U, core::TestRequestKey("request.reset"),
          core::ContentDigest("sha256:" + std::string(64U, '0')), std::nullopt, std::nullopt,
          std::nullopt, std::nullopt, {}},
      core::kTestApplicationStartId, core::ActiveBundlePublicationGeneration(3U),
      core::RetainedBundleId("bundle.reset"), core::GraphRevision("graph.reset")});
  return command;
}

const core::ErrorDTO *RefusalOf(const ReplyOutcome &outcome) {
  const auto *refusal = std::get_if<ReplyRefusal>(&outcome);
  return refusal != nullptr ? &refusal->error : nullptr;
}

TEST(ExecutionHostResetEffect, AnApplyProceedsWhileAPositionResetWaitsOnRos) {
  HeldReset host(false);
  const auto outcome = host.Run(ResetPosition(), std::nullopt);
  EXPECT_TRUE(outcome.apply_took_the_lock);
  const auto *refused = RefusalOf(outcome.answer);
  EXPECT_EQ(refused, nullptr) << refused->code;
  EXPECT_EQ(std::get<ReplyValue>(outcome.answer).type, link::Reply::reset_robot_position);
}

TEST(ExecutionHostResetEffect, APositionResetAcrossAnApplyIsRefusedTyped) {
  HeldReset host(false);
  const auto outcome = host.Run(ResetPosition(), 4U);
  EXPECT_TRUE(outcome.apply_took_the_lock);
  const auto *refused = RefusalOf(outcome.answer);
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(refused->code, "program_reset_position_unavailable");
  EXPECT_EQ(refused->reason, core::ErrorReason::reset_position_deployment_changed);
  ASSERT_NE(core::DetailsOf<link::ErrorDetailsProgramRunT>(*refused), nullptr);
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsProgramRunT>(*refused)->effect_disposition, "unknown");
}

TEST(ExecutionHostResetEffect, AnApplyProceedsWhileAnActiveTcpResetWaitsOnRos) {
  HeldReset host(true);
  const auto outcome = host.Run(Command(CommandKind::kResetActiveTcp), std::nullopt);
  EXPECT_TRUE(outcome.apply_took_the_lock);
  const auto *refused = RefusalOf(outcome.answer);
  EXPECT_EQ(refused, nullptr) << refused->code;
  EXPECT_EQ(std::get<ReplyValue>(outcome.answer).type, link::Reply::reset_active_tcp);
}

TEST(ExecutionHostResetEffect, AnActiveTcpResetAcrossAnApplyIsRefusedTyped) {
  HeldReset host(true);
  const auto outcome = host.Run(Command(CommandKind::kResetActiveTcp), 4U);
  EXPECT_TRUE(outcome.apply_took_the_lock);
  const auto *refused = RefusalOf(outcome.answer);
  ASSERT_NE(refused, nullptr);
  EXPECT_EQ(refused->code, "active_bundle_publication_not_current");
  ASSERT_NE(core::DetailsOf<link::ErrorDetailsProgramRunT>(*refused), nullptr);
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsProgramRunT>(*refused)->effect_disposition, "unknown");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
