// S2.8: reference tests of manyforge_behavior/tests/test_gripper_wait.py
// ported to the engine's `gripper.wait_for_status` (S2.3, OD-422 (1);
// node_actions.cpp GripperWaitAction): evaluated by the engine on each
// pushed gripper status fact (F18), no request. The reads of the reference
// drop (D8/E6); each test keeps its result. Held time is set by the test
// (SetHeldTime), Program time too; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object Waiting(const std::string &while_held = "pause") {
  return {{"target", Target("gripper", "jaw")},
          {"expected_state", Text("reached")},
          {"timeout_s", Num(1.0)},
          {"timeout_while_held", Text(while_held)}};
}

/// F18's value: the state and the command scope (contract F18).
[[nodiscard]] CanonicalValue::Object StatusValue(const std::string &state) {
  return {{"active_control_configuration_generation", Int(1)},
          {"active_control_configuration_id", Text("config")},
          {"command_id", Int(1)},
          {"generation", Int(1)},
          {"grasp_confirmed", CanonicalValue(nullptr)},
          {"revision", Int(1)},
          {"source_epoch", Int(1)},
          {"source_id", Text("jaw_source")},
          {"source_revision", Int(1)},
          {"state", Text(state)}};
}

[[nodiscard]] RunEvent Status(const std::string &state) {
  el::Fact fact;
  fact.fact = std::string(el::kFactGripperStatus);
  fact.subject = {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}};
  fact.value = StatusValue(state);
  return LinkFrame{LinkId::kExecutionHost, fact};
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_failed_command_is_not_hidden_as_waiting.
TEST(GripperWaitReference, FailedCommandIsNotHiddenAsWaiting) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", Waiting());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, Status("failed"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "gripper_status_not_matched");
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_operator_stop_hold_does_not_turn_into_a_timeout_failure:
// `pause` leaves the held time out; the timeout still bounds the unheld wait.
TEST(GripperWaitReference, OperatorStopHoldDoesNotTurnIntoATimeoutFailure) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", Waiting("pause"));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  rig.held.held = 5 * kSecond;  // held well past the 1 s timeout
  context.now = 5 * kSecond + kSecond / 2;
  const LeafStep still = action->Resume(context, DeadlineReached{kSecond});
  ASSERT_TRUE(still.running());
  EXPECT_EQ(*still.wait()->deadline(), 6 * kSecond);
  context.now = 6 * kSecond;  // 1 s of unheld waiting
  const LeafStep failed = action->Resume(context, DeadlineReached{6 * kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "gripper_wait_timeout");
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_count_mode_counts_operator_stop_held_time.
TEST(GripperWaitReference, CountModeCountsOperatorStopHeldTime) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", Waiting("count"));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  rig.held.held = 5 * kSecond;
  context.now = 5 * kSecond;
  const LeafStep failed = action->Resume(context, DeadlineReached{kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "gripper_wait_timeout");
}

// KEEP-AS-REFERENCE test_gripper_wait.py::test_halted_program_time_never_counts_and_the_same_attempt_continues
// (both modes): a Halt leaves Program time standing; the same attempt
// continues after it and times out on Program time only.
TEST(GripperWaitReference, HaltedProgramTimeNeverCountsAndTheSameAttemptContinues) {
  for (const std::string &mode : std::vector<std::string>{"pause", "count"}) {
    Rig rig;
    auto action = rig.Make("gripper.wait_for_status", Waiting(mode));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    // The Halt: 60 s pass while Program time stands still; then Execute.
    ASSERT_TRUE(action->ResumeAfterHalt(context).running()) << mode;
    context.now = kSecond * 9 / 10;
    ASSERT_TRUE(action->Resume(context, Status("executing")).running()) << mode;
    context.now = kSecond;
    const LeafStep failed = action->Resume(context, DeadlineReached{kSecond});
    ASSERT_TRUE(failed.failed()) << mode;
    EXPECT_EQ(failed.failure()->code, "gripper_wait_timeout");
    EXPECT_TRUE(context.sent.empty());
  }
}

// CHANGED-BY D8/E6 test_gripper_wait.py::test_timeout_does_not_do_another_read_and_cancelling_wait_is_only_local:
// ending the wait is local (nothing sent); the next attempt times out on
// its own Program time, again with no request.
TEST(GripperWaitReference, TimeoutSendsNothingAndEndingTheWaitIsOnlyLocal) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", Waiting());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->End(context).ended());
  EXPECT_TRUE(context.sent.empty());
  auto again = rig.Again();
  auto next = rig.Context();
  ASSERT_TRUE(again->Enter(next).running());
  next.now = kSecond;
  const LeafStep failed = again->Resume(next, DeadlineReached{kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "gripper_wait_timeout");
  EXPECT_TRUE(next.sent.empty());
}

// CHANGED-BY D8/E6 test_gripper_wait.py::test_slow_read_cannot_report_late_success:
// a matching status the wait sees once `timeout_s` of Program time has
// passed (before its deadline event; the run dispatches frames before due
// deadlines) is no late success: the wait times out.
TEST(GripperWaitReference, ALateStatusCannotReportLateSuccess) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", Waiting());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  context.now = kSecond + kSecond / 10;
  const LeafStep late = action->Resume(context, Status("completed"));
  ASSERT_TRUE(late.failed());
  EXPECT_EQ(late.failure()->code, "gripper_wait_timeout");
}

}  // namespace
}  // namespace manyforge::program_engine::test
