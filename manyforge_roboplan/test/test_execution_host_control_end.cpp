#include "execution_host_surface.hpp"
#include "resource_addressed_kernel_test_fixture.hpp"

#include <chrono>
#include <cstdlib>
#include <future>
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

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
