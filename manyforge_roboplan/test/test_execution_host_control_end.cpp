#include "execution_host_surface.hpp"
#include "resource_addressed_kernel_test_fixture.hpp"

#include <cstdlib>
#include <filesystem>

namespace manyforge::roboplan_backend::host_detail {

struct ExecutionHostControlEndTestAccess {
  static auto Read(ExecutionCommandSurface &surface, const core::OperationControlAcceptedDTO &accepted) {
    return surface.engine_host_.ControlEnd(accepted.operation_id.value(), accepted.request_key,
                                          accepted.operation_revision_after_acceptance.value());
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

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
