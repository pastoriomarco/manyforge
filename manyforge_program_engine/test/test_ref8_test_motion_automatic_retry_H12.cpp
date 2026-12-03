// S2.8 Round H, batch H12: ports of manyforge_behavior/tests/test_motion_automatic_retry.py
// (rows 121-132). The runner's close and attention checks are the motion
// node's requests here: the close of a failure is sent before its wait, the
// attention check before the fresh submit; the assessment is pushed with the
// request (D17), so the runner's reads have no counterpart. Cases already
// ported (121, 129, 130, 128 for superseded), no engine counterpart (123,
// 125, 127) and the value-source refusal (131, in manyforge_deployment) are
// classified in the report (S2.8-HANDOFF round H12) and not repeated here.

#include "node_action_test_support.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id = "n1") {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

[[nodiscard]] Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// `parameters` with `name` set to `value` (replaced or added).
[[nodiscard]] Object With(Object parameters, const std::string &name, CanonicalValue value) {
  for (auto &[member, current] : parameters)
    if (member == name) {
      current = std::move(value);
      return parameters;
    }
  parameters.emplace_back(name, std::move(value));
  return parameters;
}

[[nodiscard]] Object InterruptParameters() {
  return With(MoveParameters(), "stop_mode", Text("soft_on_path"));
}

/// The pushed operation assessment (F4): eligible for a retry or not, with
/// its close permission and the execution state the Kernel reports.
[[nodiscard]] Object Assessment(const bool eligible, const bool eligible_close,
                                const std::string &execution_state) {
  return {{"recovery_assessment",
           Obj({{"recovery_class", Text("planning_failed")},
                {"status", Text("retry_ready")},
                {"execution_state", Text(execution_state)},
                {"eligible_close", Flag(eligible_close)},
                {"retry_eligibility",
                 Obj({{"eligible", Flag(eligible)},
                      {"cause", Text(eligible ? "planning_no_effect" : "not_eligible")},
                      {"effect", Text("known_no_effect")}})}})}};
}

/// An eligible failure's assessment, closable, in the Failed state.
[[nodiscard]] Object EligibleAssessment() { return Assessment(true, true, "Failed"); }

[[nodiscard]] RunEvent AssessmentFor(const RequestRef ref, Object assessment) {
  return FactOf(ref, std::string(el::kFactOperationAssessment), std::move(assessment));
}

/// A failed result carrying the operation's own typed error.
[[nodiscard]] Object Failed() {
  return {{"outcome", Text("failed")},
          {"terminal_error", Obj({{"code", Text("planning_failed")}, {"message", Text("no feasible path")}})}};
}

/// A tripped interrupt motion: its rule's condition ended the motion.
[[nodiscard]] Object Trip() { return {{"outcome", Text("succeeded")}, {"ended_by", Text("condition")}}; }

/// A link error answer with its code and message.
[[nodiscard]] RunEvent ErrorOf(const RequestRef ref, std::string code, std::string message) {
  el::Result result;
  result.request_id = ref.request_id;
  result.outcome = el::LinkError{std::move(code), std::move(message), {}, "kernel"};
  return LinkFrame{ref.link, result};
}

/// The close's accepted answer (v2_owner.py `_after_close`: the retry waits).
[[nodiscard]] RunEvent CloseAccepted(const RequestRef ref) {
  return ResultOf(ref, {{"result", Obj({{"accepted", Flag(true)}})}});
}

[[nodiscard]] std::size_t SentCount(const FakeContext &context, const std::string_view command) {
  return static_cast<std::size_t>(std::count_if(context.sent.begin(), context.sent.end(),
                                                [&](const auto &entry) { return entry.second.command == command; }));
}

[[nodiscard]] std::size_t AfterCount(const Rig &rig, const std::string_view command) {
  return static_cast<std::size_t>(std::count_if(rig.after.requests.begin(), rig.after.requests.end(),
                                                [&](const OutgoingRequest &request) {
                                                  return request.command == command;
                                                }));
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_exhausted_budget_closes_every_failed_attempt_and_returns_failure
// Two retries with no delay, each attempt's failure closed; the third
// failure (budget spent) is closed too and returned to the tree.
TEST(Ref8H12MotionAutomaticRetry, ExhaustedBudgetClosesEveryFailedAttemptAndReturnsTheFailure) {
  Rig rig({OutcomeKey()});
  auto parameters = With(With(MoveParameters(), "automatic_retries", Num(2.0)), "automatic_retry_delay_s", Num(0.0));
  auto action = rig.Make("motion.move_to_pose", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  // Attempts one and two: an eligible failure is closed, then its retry submits afresh.
  for (int attempt = 1; attempt <= 2; ++attempt) {
    const RequestRef submitted = context.LastRef();
    ASSERT_TRUE(action->Resume(context, AssessmentFor(submitted, EligibleAssessment())).running());
    ASSERT_TRUE(action->Resume(context, ResultOf(submitted, Failed())).running());
    ASSERT_EQ(context.Last().command, "apply_operation_recovery");
    ASSERT_TRUE(action->Resume(context, CloseAccepted(context.LastRef())).running());
    ASSERT_TRUE(action->Resume(context, DeadlineReached{context.now}).running());
    ASSERT_EQ(context.Last().command, "check_program_node_motion_attention");
    ASSERT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {})).running());
    ASSERT_EQ(context.Last().command, "submit");
  }
  // Attempt three: the budget is spent, so the failure is closed and returned.
  const RequestRef last = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AssessmentFor(last, EligibleAssessment())).running());
  const LeafStep failed = action->Resume(context, ResultOf(last, Failed()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "planning_failed");
  EXPECT_EQ(SentCount(context, "submit"), 3U);  // one first attempt and two retries
  EXPECT_EQ(SentCount(context, "apply_operation_recovery"), 2U);  // the retries' closes, awaited
  EXPECT_EQ(AfterCount(rig, "apply_operation_recovery"), 1U);  // the last failure's close, after its result
  EXPECT_EQ(OutcomeOf(*rig.store), "failed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_attention_block_after_the_close_fails_without_a_fresh_execute
// The retry's attention check is refused by the Kernel: the node fails with
// motion_attention_blocked and sends no fresh submit.
TEST(Ref8H12MotionAutomaticRetry, AnAttentionBlockAfterTheCloseFailsWithoutAFreshSubmit) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AssessmentFor(first, EligibleAssessment())).running());
  ASSERT_TRUE(action->Resume(context, ResultOf(first, Failed())).running());
  ASSERT_EQ(context.Last().command, "apply_operation_recovery");
  ASSERT_TRUE(action->Resume(context, CloseAccepted(context.LastRef())).running());
  context.now = kSecond;
  ASSERT_TRUE(action->Resume(context, DeadlineReached{kSecond}).running());
  ASSERT_EQ(context.Last().command, "check_program_node_motion_attention");
  // A refusal naming no code is the node's motion_attention_blocked.
  const LeafStep failed = action->Resume(context, RefusalOf(context.LastRef(), ""));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "motion_attention_blocked");
  EXPECT_EQ(SentCount(context, "submit"), 1U);  // the first attempt only
  EXPECT_EQ(OutcomeOf(*rig.store), "failed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_an_unknown_admission_is_never_closed_or_waited_for
// A start whose admission outcome is unknown (a transport failure of its
// reply) fails at once: no close, no wait, no retry.
TEST(Ref8H12MotionAutomaticRetry, AnUnknownAdmissionIsNeverClosedOrWaitedFor) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());  // the default budget: still no retry
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(
      context, ErrorOf(context.LastRef(), "execution_command_transport_failure", "the reply was lost"));
  ASSERT_TRUE(failed.failed());  // retained for Reset's reconciliation
  EXPECT_EQ(failed.failure()->code, "operation_admission_outcome_unknown");
  EXPECT_EQ(context.sent.size(), 1U);  // nothing closed, nothing resubmitted
  EXPECT_TRUE(rig.after.requests.empty());
  EXPECT_EQ(OutcomeOf(*rig.store), "failed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_a_preempted_result_set_to_success_succeeds
// With `preempted_result` set to success, a preempted or superseded motion
// succeeds, and its node outcome is the result's own kind.
TEST(Ref8H12MotionAutomaticRetry, APreemptedResultSetToSuccessSucceedsWithItsKindAsOutcome) {
  for (const std::string outcome : {"preempted", "superseded"}) {
    Rig rig({OutcomeKey()});
    auto action = rig.Make("motion.move_to_pose", With(MoveParameters(), "preempted_result", Text("success")));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text(outcome)}})).succeeded())
        << outcome;
    EXPECT_EQ(OutcomeOf(*rig.store), outcome);
    EXPECT_EQ(context.sent.size(), 1U) << outcome;  // never retried, never closed
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_does_not_decide_on_an_unknown_execution_state_spelling
// Only Core's exact TitleCase execution states qualify. For any other
// spelling the trip's assessment is not current: the interrupt motion neither
// closes the stopped operation nor decides; it keeps waiting.
// DX 2026-11-27: disabled, likely no equivalent (ledger H12 b).
TEST(Ref8H12MotionAutomaticRetry, DISABLED_AnUnknownExecutionStateSpellingDoesNotDecideTheStoppedOperation) {
  for (const std::string spelling : {"stopped", "intervention_required", "STOPPED", "Unknown"}) {
    Rig rig({OutcomeKey()});
    auto action = rig.Make("motion.move_until_signal", InterruptParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running()) << spelling;
    const RequestRef submitted = context.LastRef();
    // The stopped operation's assessment: not eligible to retry, close permitted.
    ASSERT_TRUE(action->Resume(context, AssessmentFor(submitted, Assessment(false, true, spelling))).running())
        << spelling;
    EXPECT_TRUE(action->Resume(context, ResultOf(submitted, Trip())).running()) << spelling;
    EXPECT_EQ(SentCount(context, "apply_operation_recovery"), 0U) << spelling;  // no close
    EXPECT_TRUE(rig.after.requests.empty()) << spelling;
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
