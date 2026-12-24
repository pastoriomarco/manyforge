// S2.8 Round H, batch H12: ports of manyforge_behavior/tests/test_motion_automatic_retry.py
// (rows 121-132). The runner's close and attention checks are the motion
// node's requests here: the close of a failure is sent before its wait, the
// attention check before the fresh submit; the assessment is pushed with the
// request (D17), so the runner's reads have no counterpart. Cases already
// ported (121, 129, 130, 128 for superseded), no engine counterpart (123,
// 125, 127) and the value-source refusal (131, in manyforge_deployment) are
// classified in the report (S2.8-HANDOFF round H12) and not repeated here.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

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
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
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

/// The Kernel's recovery assessment (shared.fbs RecoveryAssessment) of a
/// local failure, every member spelled out (the strict typed view). The
/// closed RecoveryClass has no `planning_failed`: `failed_validation`, a
/// class other than a Stop's, stands for it.
[[nodiscard]] CanonicalValue RecoveryAssessmentOf(const bool eligible, const std::string &status,
                                                  const bool eligible_close, const std::string &execution_state,
                                                  const std::string &effect) {
  return Obj({{"allowed_actions", Arr({Text("close_operation")})}, {"assessed_at_ns", Int(0)},
              {"assessment_revision", Int(1)}, {"backend_stop_confirmed", Flag(false)},
              {"containing_stage_id", Text("")}, {"control_command_epoch", Int(1)},
              {"eligible_close", Flag(eligible_close)}, {"evidence_refs", Arr({})}, {"execution_id", Int(9)},
              {"execution_state", Text(execution_state)}, {"observed_state_at_rest", Flag(true)},
              {"observed_state_authority_profile", Text("")}, {"observed_state_available", Flag(true)},
              {"observed_state_fresh", Flag(true)}, {"observed_state_measured", Flag(true)},
              {"observed_state_sequence", Int(1)}, {"observed_state_source_id", Text("")},
              {"observed_state_valid_until_ns", Int(0)}, {"policy_id", Text("")},
              {"preemption_result", Text("none_required")}, {"reason_code", Text("")},
              {"recovery_class", Text("failed_validation")}, {"retry_admissible", Flag(eligible)},
              {"retry_eligibility", Obj({{"cause", Text(eligible ? "planning_no_effect" : "not_eligible")},
                                         {"effect", Text(effect)},
                                         {"eligible", Flag(eligible)},
                                         {"reason", Text(eligible ? "none" : "not_retryable_state")}})},
              {"schema_version", Text("manyforge.kernel_recovery_assessment.v2")}, {"source_id", Text("")},
              {"status", Text(status)}, {"stop_event_id", Int(0)}, {"stop_owner_active", Flag(false)},
              {"stop_phase", Text("")}, {"stronger_authority_active", Flag(false)}});
}

/// F4's value: the failed operation and its assessment.
[[nodiscard]] Object AssessmentValue(CanonicalValue recovery_assessment) {
  return {{"operation", Obj({{"operation_id", Int(41)}, {"operation_revision", Int(1)}, {"participants", Arr({})},
                             {"program_binding_id", Text("binding-1")}, {"program_run_id", CanonicalValue(nullptr)},
                             {"runtime_scale_generation", CanonicalValue(nullptr)}, {"state", Text("failed")},
                             {"stop_event_id", CanonicalValue(nullptr)}})},
          {"operation_id", Int(41)},
          {"recovery_assessment", std::move(recovery_assessment)},
          {"recovery_participants", Arr({})},
          {"resident", Flag(true)}};
}

/// The close's answer (ApplyOperationRecoveryReply): accepted or not.
[[nodiscard]] Object CloseAnswer(const bool accepted) {
  return {{"result", Obj({{"accepted", Flag(accepted)}, {"action", Text("close_operation")},
                          {"error", CanonicalValue(nullptr)}, {"request_key", Text("c0" + std::string(30U, '0'))},
                          {"resulting_assessment",
                           RecoveryAssessmentOf(true, "retry_ready", true, "Failed", "known_no_effect")}})}};
}

/// The pushed operation assessment (F4): eligible for a retry or not, with
/// its close permission and the execution state the Kernel reports.
[[nodiscard]] Object Assessment(const bool eligible, const bool eligible_close,
                                const std::string &execution_state) {
  return AssessmentValue(RecoveryAssessmentOf(eligible, "retry_ready", eligible_close, execution_state,
                                              "known_no_effect"));
}

/// An eligible failure's assessment, closable, in the Failed state.
[[nodiscard]] Object EligibleAssessment() { return Assessment(true, true, "Failed"); }

[[nodiscard]] HeldEvent AssessmentFor(const RequestRef ref, Object assessment) {
  return FactOf(ref, "operation_assessment", std::move(assessment));
}

/// A failed result carrying the operation's own typed error.
[[nodiscard]] Object Failed() {
  return {{"ended_by", CanonicalValue(nullptr)},
          {"outcome", Text("failed")},
          {"terminal_error",
           Obj({{"code", Text("planning_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}})}};
}

/// A link error answer with its code, reason and the peer's own words.
[[nodiscard]] HeldEvent ErrorOf(const RequestRef ref, std::string code, std::optional<ErrorReason> reason,
                                std::string_view external_text = {}) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), {}, reason, "kernel", external_text);
}

/// The close's accepted answer (v2_owner.py `_after_close`: the retry waits).
[[nodiscard]] HeldEvent CloseAccepted(const FakeContext &context, const RequestRef ref) {
  return CompleteResultOf(context, ref, CloseAnswer(true));
}

[[nodiscard]] std::size_t SentCount(const FakeContext &context, const std::string_view command) {
  return static_cast<std::size_t>(std::count_if(context.sent.begin(), context.sent.end(),
                                                [&](const auto &entry) { return entry.second.command == command; }));
}

[[nodiscard]] std::size_t AfterCount(const Rig &rig, const std::string_view command) {
  return static_cast<std::size_t>(std::count_if(rig.after.requests.begin(), rig.after.requests.end(),
                                                [&](const SentRequest &request) {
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
    ASSERT_TRUE(JudgeAct(*action, context, AssessmentFor(submitted, EligibleAssessment())).running());
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submitted, Failed())).running());
    ASSERT_EQ(context.Last().command, "apply_operation_recovery");
    ASSERT_TRUE(JudgeAct(*action, context, CloseAccepted(context, context.LastRef())).running());
    ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
    ASSERT_EQ(context.Last().command, "check_program_node_motion_attention");
    ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).running());
    ASSERT_EQ(context.Last().command, "submit");
  }
  // Attempt three: the budget is spent, so the failure is closed and returned.
  const RequestRef last = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, AssessmentFor(last, EligibleAssessment())).running());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, last, Failed()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(SentCount(context, "submit"), 3U);  // one first attempt and two retries
  EXPECT_EQ(SentCount(context, "apply_operation_recovery"), 2U);  // the retries' closes, awaited
  EXPECT_EQ(AfterCount(rig, "apply_operation_recovery"), 1U);  // the last failure's close, after its result
  EXPECT_EQ(OutcomeOf(*rig.store), "failed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_attention_block_after_the_close_fails_without_a_fresh_execute
// The retry's attention check is refused by the Kernel: the node fails with
// the Kernel's refusal and sends no fresh submit.
TEST(Ref8H12MotionAutomaticRetry, AnAttentionBlockAfterTheCloseFailsWithoutAFreshSubmit) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, AssessmentFor(first, EligibleAssessment())).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, first, Failed())).running());
  ASSERT_EQ(context.Last().command, "apply_operation_recovery");
  ASSERT_TRUE(JudgeAct(*action, context, CloseAccepted(context, context.LastRef())).running());
  context.now = kSecond;
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).running());
  ASSERT_EQ(context.Last().command, "check_program_node_motion_attention");
  // The Kernel's attention refusal (operator_alarm_attention.cpp) is the
  // node's failure as it is.
  const LeafStep failed =
      JudgeAct(*action, context, RefusalOf(context.LastRef(), "operator_alarm_interlock_active"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "operator_alarm_interlock_active");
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
  const LeafStep failed = JudgeAct(*action,
      context, ErrorOf(context.LastRef(), "execution_command_transport_failure", ErrorReason::limit_expired,
                       "the reply was lost"));
  ASSERT_TRUE(failed.failed());  // retained for Reset's reconciliation
  EXPECT_EQ(failed.failure()->code(), "operation_admission_outcome_unknown");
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
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"ended_by", CanonicalValue(nullptr)}, {"outcome", Text(outcome)}})).succeeded())
        << outcome;
    EXPECT_EQ(OutcomeOf(*rig.store), outcome);
    EXPECT_EQ(context.sent.size(), 1U) << outcome;  // never retried, never closed
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
