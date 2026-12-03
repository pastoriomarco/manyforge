#include "execution_host_surface.hpp"
#include "ros_managed_runtime_host.hpp"
#include "resource_addressed_kernel_test_fixture.hpp"

#include <chrono>
#include <cstdlib>
#include <future>
#include <map>
#include <random>
#include <sstream>
#include <stop_token>
#include <filesystem>

namespace manyforge::roboplan_backend::host_detail {

struct ExecutionHostControlEndTestAccess {
  static auto Read(ExecutionCommandSurface &surface, const core::OperationControlAcceptedDTO &accepted) {
    return surface.engine_host_.ControlEnd(accepted.operation_id.value(), accepted.request_key,
                                          accepted.operation_revision_after_acceptance.value());
  }
  static auto RetireRun(ExecutionCommandSurface &surface, std::uint64_t run, std::stop_token stop) {
    return surface.engine_host_.RetireRunOperations(run, stop);
  }
  static engine_facts::Source FactSource(ExecutionCommandSurface &surface) {
    return surface.EngineFactSource();
  }
  static void RunAnswered(ExecutionCommandSurface &surface, std::uint64_t run) {
    surface.engine_host_.RunAnswered(run);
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
  ASSERT_TRUE(operation.ok()) << operation.error().message;
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kExecuting);
  const auto stopped = kernel->stop(stop_request("request.host-reset-end.stop", operation.value(),
                                                 operation.value().operation_revision.value()));
  ASSERT_EQ(stopped.covered.size(), 1U);
  ASSERT_TRUE(wait_stop_complete(*kernel, stopped.event_id));

  const auto before = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(before.ok()) << before.error().message;
  ASSERT_TRUE(before.value().resident);
  ASSERT_EQ(before.value().operation.state, core::OperationStateKind::kStopped);

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId);

  HeldSettlementCall reset_effect;
  participant.reset_effect_hook = reset_effect.Blocker();
  const auto accepted = kernel->reset(control_request("request.host-reset-end.reset", operation.value(),
                                                      before.value().operation.operation_revision.value()));
  ASSERT_TRUE(accepted.ok()) << accepted.error().message;
  ASSERT_TRUE(reset_effect.Entered());
  EXPECT_FALSE(ExecutionHostControlEndTestAccess::Read(surface, accepted.value()).has_value());

  const auto check_superseded = [&](const core::OperationControlAcceptedDTO &other) {
    const auto result = ExecutionHostControlEndTestAccess::Read(surface, other);
    ASSERT_TRUE(result.has_value());
    const CanonicalValue value(*result);
    const auto *error = value.find_object_member("error");
    ASSERT_NE(error, nullptr);
    const auto *code = error->find_object_member("code");
    ASSERT_NE(code, nullptr);
    EXPECT_EQ(code->as_string(), "operation_control_superseded");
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
  const CanonicalValue value(*result);
  const auto *outcome = value.find_object_member("outcome");
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(outcome->as_string(), "succeeded");
  const auto *resident = value.find_object_member("resident");
  ASSERT_NE(resident, nullptr);
  EXPECT_FALSE(resident->as_bool());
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
  ASSERT_TRUE(operation.ok()) << operation.error().message;
  HeldSettlementCall retirement_effect;
  participant.acknowledge_effect_hook = retirement_effect.Blocker();
  participant.emit_transition(core::ExecutionState::kPlanning, core::ExecutionState::kCompleted);
  ASSERT_TRUE(retirement_effect.Entered());
  const auto held = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(held.ok()) << held.error().message;
  ASSERT_TRUE(held.value().resident);
  ASSERT_EQ(held.value().operation.state, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(held.value().operation.program_run_id.has_value());
  const auto program_run = held.value().operation.program_run_id->value();

  RunDirectory run;
  ExecutionCompositionAccess access;
  access.addressed_kernel.store(kernel.get());
  component_manager::detail::ManagerLivenessCommandAdmission admission;
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId);

  std::stop_source stop;
  auto closing = std::async(std::launch::async, [&] {
    return ExecutionHostControlEndTestAccess::RetireRun(surface, program_run, stop.get_token());
  });
  if (closing.wait_for(200ms) == std::future_status::ready) {
    retirement_effect.Release();
    const auto early = closing.get();
    FAIL() << "close_run ended while the operation was still retiring: "
           << (early ? early->code + ": " + early->message : std::string("no refusal"));
  }
  retirement_effect.Release();
  if (closing.wait_for(10s) != std::future_status::ready) {
    stop.request_stop();
    closing.get();
    FAIL() << "close_run did not end after the Kernel retired the operation";
  }
  const auto closed = closing.get();
  EXPECT_FALSE(closed.has_value()) << closed->code << ": " << closed->message;
  const auto retired = kernel->get_operation_projection(operation.value().operation_id);
  ASSERT_TRUE(retired.ok());
  EXPECT_FALSE(retired.value().resident);
  ASSERT_TRUE(retired.value().last_control.has_value());
  EXPECT_EQ(retired.value().last_control->control, core::OperationControlKind::kAcknowledgeCompleted);
  EXPECT_EQ(participant.certified_reset_calls.load(), 0);  // no Reset was sent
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
  EXPECT_EQ(refused->details.at("reason"), "reset_position_simulator_unsupported");
  // No identity stored at build: refused, never derived on read.
  arm.reset_position_runtime_identity.reset();
  target.component_runtime_identity = stored;
  EXPECT_TRUE(ResetPositionTargetRefusal(arm, target, joints).has_value());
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

engine_facts::Sink RecordFacts(SentFacts &sent) {
  return engine_facts::Sink{
      [](std::uint64_t, CanonicalValue::Object) { return true; },
      [](std::uint64_t, CanonicalValue::Object) { return true; },
      [](std::uint64_t, engine_link::LinkError) { return true; },
      [&sent](std::string fact, CanonicalValue::Object subject, CanonicalValue::Object value) {
        sent[fact + " " + content_identity::canonical_json(CanonicalValue(std::move(subject)))] =
            content_identity::canonical_json(CanonicalValue(std::move(value)));
        return true;
      }};
}

class FactsDifferential {
 public:
  FactsDifferential(ExecutionCommandSurface &surface, core::ResourceAddressedExecutionKernel &kernel)
      : surface_(surface), kernel_(kernel),
        tracked_(ExecutionHostControlEndTestAccess::FactSource(surface), RecordFacts(sent_)) {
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
                                               RecordFacts(full));
      // A retired operation's last F4 (`resident: false`) ends its subject:
      // it must have been sent, and is not read again.
      for (const auto &[request, operation] : bound_) {
        const auto projection = kernel_.get_operation_projection(core::OperationNumber(operation));
        if (projection.ok() && projection.value().resident) {
          oracle.BindOperation(request, operation);
          continue;
        }
        const auto sent = sent_.find(std::string(engine_facts::kOperationAssessment) + " " +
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
  ExecutionCommandSurface surface(run.path, access, admission, core::kTestApplicationStartId);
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

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
