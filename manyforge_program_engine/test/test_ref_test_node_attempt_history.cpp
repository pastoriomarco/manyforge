// S2.8: reference tests of manyforge_behavior/tests/test_node_attempt_history.py
// ported on the run owner's History records (S2.4, S2.5), with the rig's
// History sink. Expected results kept.

#include "owner_rig_support.hpp"

#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &Field(const CanonicalValue &value, const char *name) {
  static const CanonicalValue kNull;
  const CanonicalValue *found = value.is_object() ? value.find_object_member(name) : nullptr;
  return found != nullptr ? *found : kNull;
}

[[nodiscard]] std::vector<CanonicalValue> AttemptsOf(const OwnerRig &rig, const std::string &node) {
  std::vector<CanonicalValue> found;
  for (const auto &attempt : rig.records.attempts)
    if (Field(attempt, "node_instance_id") == Text(node))
      found.push_back(attempt);
  return found;
}

[[nodiscard]] OwnerRig HistoryRig(const RecoveryPolicy tool = RecoveryPolicy::kFail) {
  OwnerRigOptions options;
  options.history = true;
  return OwnerRig(tool, false, {}, false, options);
}

// KEEP-AS-REFERENCE test_without_a_sink_no_attempt_is_tracked.
TEST(NodeAttemptHistoryReference, WithoutASinkNoAttemptIsTracked) {
  OwnerRig rig;
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(rig.history, nullptr);
  EXPECT_TRUE(rig.records.attempts.empty());
}

// KEEP-AS-REFERENCE test_run_stop_closes_each_running_attempt_with_its_stop_result
// (re-expressed on the rig's two motions): a Program Stop closes each running
// attempt once its Stop settled: one whose cancellation was refused as
// `failed` `owner_cancellation_failed`; a cancellable one as `interrupted`
// with `program_node_interrupted`.
// CHANGED-BY D4 (INDUSTRIAL_EXECUTION_MODEL.md:468)
TEST(NodeAttemptHistoryReference, RunStopClosesEachRunningAttemptWithItsStopResult) {
  OwnerRig rig = HistoryRig();
  rig.Scope({}, {}, 2U, "program_end");
  const auto cancels = rig.Sent("cancel");
  ASSERT_EQ(cancels.size(), 2U);
  EXPECT_TRUE(rig.records.attempts.empty());  // closed once the Stop settled
  std::uint64_t arm_cancel = 0U;
  std::uint64_t tool_cancel = 0U;
  for (const auto *cancel : cancels) {
    const auto target = static_cast<std::uint64_t>(Member(cancel->members, "target_request_id").as_number());
    (target == rig.Submit("arm_move") ? arm_cancel : tool_cancel) = cancel->request_id;
  }
  rig.Refuse(arm_cancel, "owner_unreachable");
  rig.Result(tool_cancel, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  const auto arm = AttemptsOf(rig, "arm_move");
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(arm.size(), 1U);
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(arm[0], "error"), "code"), Text("owner_cancellation_failed"));
  EXPECT_EQ(Field(tool[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(Field(Field(tool[0], "error"), "code"), Text("program_node_interrupted"));
  EXPECT_EQ(Field(Field(tool[0], "error"), "message"), Text("the running attempt was stopped"));
}

// KEEP-AS-REFERENCE test_a_failed_attempt_carries_its_code_and_the_retry_is_a_new_attempt
// (re-expressed with the failure pause's Retry in place of a Retry node):
// the failed attempt is one row with its typed code; the retry is a new
// attempt that succeeds.
TEST(NodeAttemptHistoryReference, AFailedAttemptCarriesItsCodeAndTheRetryIsANewAttempt) {
  OwnerRig rig = HistoryRig(RecoveryPolicy::kPauseForOperator);
  // The reference's owner task fails (a failed operation with its typed
  // code), not a refused submit (that one is `owner_request_failed`).
  rig.Result(rig.Submit("tool_move"),
             {{"outcome", Text("failed")},
              {"terminal_error", Obj({{"code", Text("planning_no_feasible_plan")}, {"message", Text("no path")},
                                      {"details", Obj({})}})}});
  auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(tool[0], "outcome"), Text("failed"));
  EXPECT_EQ(Field(Field(tool[0], "error"), "code"), Text("planning_no_feasible_plan"));
  EXPECT_TRUE(Field(tool[0], "error").find_object_member("details") != nullptr);
  const double first = Field(tool[0], "node_attempt_id").as_number();
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "apply_recovery_action",
              {{"request_key", Text("0123456789abcdef0123456789abcdef")},
               {"source_label", Text("operator_ui")},
               {"offer_id", Text(offer.offer_id)},
               {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision))},
               {"action_id", Text("retry_runtime_step")},
               {"reason", CanonicalValue()}});
  for (const auto *check : rig.Sent("check_program_node_motion_attention"))
    rig.engine.Answer(check->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 4U);
  ASSERT_EQ(rig.Submits("tool_move"), 2U);
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 2U);
  EXPECT_EQ(Field(tool[1], "outcome"), Text("succeeded"));
  EXPECT_GT(Field(tool[1], "node_attempt_id").as_number(), first);
}

// KEEP-AS-REFERENCE test_a_preempted_attempt_is_preempted_whatever_its_literal_result
// (both literal results): a preempted motion's attempt is `preempted` with
// no error, whether its `preempted_result` made it a success or a failure.
TEST(NodeAttemptHistoryReference, APreemptedAttemptIsPreemptedWhateverItsLiteralResult) {
  for (const std::string literal : {"failure", "success"}) {
    OwnerRigOptions options;
    options.history = true;
    options.tool_preempted_result = literal;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    rig.Result(rig.Submit("tool_move"), {{"outcome", Text("preempted")}});
    const auto tool = AttemptsOf(rig, "tool_move");
    ASSERT_EQ(tool.size(), 1U) << literal;
    EXPECT_EQ(Field(tool[0], "outcome"), Text("preempted")) << literal;
    EXPECT_TRUE(Field(tool[0], "error").is_null()) << literal;
  }
}

// CHANGED-BY S2.3 (an automatic retry stays one node attempt, with a key
// per retry) test_an_automatic_retry_closes_the_failed_attempt_once: the
// motion's eligible failure is closed, waits its delay, passes its O5
// check and is submitted again within the same attempt; History gets one
// row for it, `succeeded` with that attempt, and none for the failure (the
// reference: a failed attempt, then a new one); the next node is the next
// attempt.
TEST(NodeAttemptHistoryReference, AnAutomaticRetryStaysOneAttemptWithOneRow) {
  OwnerRigOptions options;
  options.history = true;
  options.tree = OwnerRigOptions::Tree::kSequence;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t first = rig.Submit("arm_move");
  rig.engine.PostFact(std::string(el::kFactOperationAssessment),
                      {{"request_id", IntegerValue(static_cast<std::int64_t>(first))}},
                      {{"recovery_assessment",
                        Obj({{"recovery_class", Text("planning_failed")},
                             {"status", Text("retry_ready")},
                             {"execution_state", Text("Failed")},
                             {"eligible_close", CanonicalValue(true)},
                             {"retry_eligibility", Obj({{"eligible", CanonicalValue(true)},
                                                        {"cause", Text("planning_no_effect")},
                                                        {"effect", Text("known_no_effect")}})}})}});
  rig.engine.Settle();
  rig.Result(first, {{"outcome", Text("failed")},
                     {"terminal_error", Obj({{"code", Text("planning_failed")}, {"message", Text("no feasible path")},
                                             {"details", Obj({})}})}});
  // The close before the retry, the node's own request; accepted.
  const auto closes = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(closes.size(), 1U);
  rig.Result(closes[0]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  EXPECT_TRUE(AttemptsOf(rig, "arm_move").empty());  // the attempt goes on
  rig.engine.AdvanceAndSettle(kSecond);  // the retry delay (1 s by default)
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  rig.AnswerAttention();
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("succeeded"));
  EXPECT_EQ(Field(arm[0], "node_attempt_id").as_number(), 1.0);
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(tool[0], "node_attempt_id").as_number(), 2.0);
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): a Program Stop across a Sequence. ---

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] OwnerRigOptions SequenceWithHistory() {
  OwnerRigOptions options;
  options.history = true;
  options.tree = OwnerRigOptions::Tree::kSequence;
  return options;
}

// KEEP-AS-REFERENCE test_a_scene_change_sent_before_the_stop_records_its_real_result:
// Sequence(move, then a request already sent): a Program Stop does not
// end the sent request early; its real result ends its node and History
// records it once with that result (D4 (b)). (The scene node's own name in
// the row is HistoryRecords.ANodeAttemptCarriesItsFactsAndADisplayLine's.)
TEST(NodeAttemptHistoryReference, ARequestSentBeforeTheStopRecordsItsRealResult) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, SequenceWithHistory());
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  rig.Scope({}, {}, 2U, "program_end");
  ASSERT_EQ(AttemptsOf(rig, "tool_move").size(), 0U);  // not ended early
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const auto arm = AttemptsOf(rig, "arm_move");
  const auto tool = AttemptsOf(rig, "tool_move");
  ASSERT_EQ(arm.size(), 1U);
  ASSERT_EQ(tool.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("succeeded"));
  EXPECT_EQ(Field(tool[0], "outcome"), Text("succeeded"));
  EXPECT_TRUE(Field(tool[0], "error").is_null());
}

// CHANGED-BY D4 (INDUSTRIAL_EXECUTION_MODEL.md:468)
// CHANGED-BY D9/E4 test_a_start_a_program_stop_withdrew_records_base_s_cancelled_attempt:
// no withdrawn Start: a node a Program Stop prevented from being entered
// records no attempt; the running one records its interruption.
TEST(NodeAttemptHistoryReference, ANodeAProgramStopKeptFromBeingEnteredRecordsNoAttempt) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, SequenceWithHistory());
  ASSERT_EQ(rig.Submits("tool_move"), 0U);
  rig.Scope({}, {}, 2U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("arm_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_TRUE(AttemptsOf(rig, "tool_move").empty());
  const auto arm = AttemptsOf(rig, "arm_move");
  ASSERT_EQ(arm.size(), 1U);
  EXPECT_EQ(Field(arm[0], "outcome"), Text("interrupted"));
  EXPECT_EQ(Field(Field(arm[0], "error"), "code"), Text("program_node_interrupted"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
