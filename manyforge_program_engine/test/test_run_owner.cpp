// S2.4: the run owner (model E11, E12, §2.8; D17; OD-395, OD-396, OD-420
// (D), OD-414 (2) O18; account R4, R10, R11, R21). A real run of two motion
// nodes in two groups (arm: `arm_move`, tools: `tool_move`, the shape of B's
// equivalence scenario, stop_equivalence_support.py), S2.3's real motion
// actions, a fake link; the host's facts are posted by hand. No sleep; fake
// clock.
//
// Mapped references (merge-s1-obs manyforge_behavior/tests):
// - test_stop_outcome_owner.py L243-378 (owner recording; read mechanics
//   CHANGED by D17 to pushed facts; L362 and L370's withdrawn start DELETED);
// - test_stop_outcome_views.py L130-236 (L236 DELETED, L180 pushed);
// - test_stop_outcome_restorations.py L52, L67, L93 (L23 drops "withdraws
//   the queue": covered by OD-423's test_halt_waits; L82 re-judged: with
//   D17 the assessment is always pushed, so a Resume during cleanup always
//   waits; no refusal case is left);
// - test_program_run_owner.py: the seeded harness L5059-5271 and the four
//   reproductions L4627, L4808, L4926, L7665 (the dual-robot "Stopping"
//   defect class), re-expressed on pushed facts.

#include "real_producer_fixtures.hpp"
#include "execution_host_support.hpp"
#include "owner_rig_support.hpp"
#include "p1_request_support.hpp"
#include "manyforge_program_engine/captured_program.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <memory>
#include <map>
#include <random>
#include <set>
#include <stdexcept>

namespace manyforge::program_engine::test {
namespace {

// The rig (OwnerRig, MotionLeaf, Progress, StateSink) is owner_rig_support.hpp's.

/// The `index`-th request sent with `command` (the last when no index is
/// given). A request that was never sent fails the test here (gtest reports
/// the exception) instead of reading past the end.
[[nodiscard]] const SentRequest *SentAt(const OwnerRig &rig, const std::string &command,
                                        const std::optional<std::size_t> index = std::nullopt) {
  const auto sent = rig.Sent(command);
  const std::size_t at = index.value_or(sent.empty() ? 0U : sent.size() - 1U);
  if (at >= sent.size())
    throw std::logic_error("no " + command + " request #" + std::to_string(at) + " was sent");
  return sent[at];
}

// --- Recording from pushed facts (E12, D17). ---

// test_stop_outcome_owner.py L254 (CHANGED by D17: no read on the sender, the
// assessment is pushed) and "never twice": one record, no request of its own.
TEST(StopOutcomeOwner, AnOperatorStopIsRecordedOnceFromPushedFactsWithNoRequest) {
  OwnerRig rig;
  const std::size_t sent = rig.engine.host.sent.size();
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  const auto *hold = rig.Hold("arm_move");
  ASSERT_NE(hold, nullptr);
  EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldIntervention);
  const auto first = *hold;
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const auto offer = rig.owner->Offers()[0];
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");  // the same Stop again
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  // Once: the same hold, the same one offer.
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_EQ(rig.Hold("arm_move")->node_attempt_id, first.node_attempt_id);
  EXPECT_EQ(rig.Hold("arm_move")->stop_event_id, first.stop_event_id);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(rig.owner->Offers()[0].offer_id, offer.offer_id);
  EXPECT_EQ(rig.owner->Offers()[0].offer_revision, offer.offer_revision);
  EXPECT_EQ(rig.engine.host.sent.size(), sent);  // the owner sent nothing for it
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_TRUE(Member(controls, "audit").as_array().empty());
  EXPECT_EQ(Member(controls, "runtime_control_revision"), IntegerValue(1));
}

// L243: nothing is recorded while the operation still runs or stops.
TEST(StopOutcomeOwner, NothingIsRecordedWhileTheOperationStillRunsOrStops) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopping", "ordinary_operator_stop", true);
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_TRUE(rig.owner->Offers().empty());
}

TEST(StopOutcomeOwner, OnlyTheDecidedRowRecordsTheStopOnce) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  const auto submit = rig.Submit("arm_move");
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", true);
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.owner->Offers().empty());
  rig.Assessment(submit, "stopped", "ordinary_operator_stop");
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.Hold("arm_move")->outcome.has_assessment);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const auto id = rig.owner->Offers().front().offer_id;
  rig.Assessment(submit, "stopped", "ordinary_operator_stop");
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(rig.owner->Offers().front().offer_id, id);
}

TEST(StopOutcomeOwner, ARetiredDecisionReplacesWaitingAndRecordsTheOperatorStopOnce) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  const auto submit = rig.Submit("arm_move");
  rig.Assessment(submit, "stopped", "ordinary_program_stop", true);
  ASSERT_EQ(rig.Hold("arm_move"), nullptr);
  ASSERT_TRUE(rig.owner->Offers().empty());
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", false, 3, "effect_settled", "", false);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_EQ(rig.Hold("arm_move")->outcome.kind, StopOutcomeKind::kHoldIntervention);
  EXPECT_TRUE(rig.Hold("arm_move")->outcome.has_assessment);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const auto id = rig.owner->Offers().front().offer_id;
  rig.Result(submit, {{"outcome", Text("interrupted")}, {"resident", CanonicalValue(false)}});
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(rig.owner->Offers().front().offer_id, id);
}

TEST(StopOutcomeOwner, EarlyOperatorClassDoesNotTurnAProgramStopIntoAHold) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  const auto submit = rig.Submit("arm_move");
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", true);
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.owner->NodeStatuses().at("arm_move"), "failed");
  rig.Assessment(submit, "stopped", "ordinary_program_stop");
  EXPECT_NE(rig.owner->NodeStatuses().at("arm_move"), "failed");  // its result decides
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.owner->Offers().empty());
}

TEST(StopOutcomeOwner, WaitingForAuthorityDefersReplanUntilThePushedVerdict) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  const auto submit = rig.Submit("arm_move");
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", true, 3, "effect_settled", "", std::nullopt,
                 "stronger_authority_active");
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 2U);
  EXPECT_TRUE(rig.owner->Offers().empty());
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
  ASSERT_FALSE(rig.progress.steps[1U].empty());
  EXPECT_EQ(rig.progress.steps[1U].front(), std::string(kWaitingForStopToSettle));
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());
  rig.Assessment(submit, "stopped", "ordinary_operator_stop");
  rig.AnswerAttention();
  EXPECT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
}

// L139 at the owner: a Program Stop fails the node with its cause; a failed
// node is not held, so its branch does not wait for a Resume.
TEST(StopOutcomeOwner, AProgramStopFailsTheNodeAndItIsNotHeld) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_program_stop");
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  // The FAIL record: the node failed, no hold, no offer.
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_FALSE(rig.owner->Held(MotionLeaf("arm_move")));
}

// L325: the Stop's fence held the Start before admission.
TEST(StopOutcomeOwner, AHeldPreparationIsHeldBeforeAdmission) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 4U);
  rig.Refuse(rig.Submit("arm_move"), "program_node_stop_fence_active");
  const auto *hold = rig.Hold("arm_move");
  ASSERT_NE(hold, nullptr);
  EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldAdmission);
  EXPECT_EQ(hold->outcome.hold_revision, std::optional<std::uint64_t>(4U));
  // Held before admission: the node keeps waiting.
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "waiting");
}

// L370: a node no Stop holds is left to its own path.
TEST(StopOutcomeOwner, ANodeNoStopHoldsIsLeftToItsOwnPath) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Assessment(rig.Submit("tool_move"), "executing", "ordinary_operator_stop");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.Hold("tool_move"), nullptr);
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
}

// test_stop_outcome_views.py L168: a task that completed while held is not a
// Stop outcome; the node takes its real result.
TEST(StopOutcomeViews, ATaskThatCompletedWhileHeldTakesItsRealResult) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "completed", "ordinary_operator_stop");
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
}

// Interrupt motions: recorded only once their participants' stops ended
// (B InterruptMotionTaskAdapter._take_stop_outcome, kept, plan §4).
TEST(StopOutcomeViews, AnInterruptMotionIsRecordedOnlyOnceItsParticipantsStopped) {
  OwnerRig rig(RecoveryPolicy::kFail, true);
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", false, 3, "effect_settled", "stopping");
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", false, 3, "effect_settled", "stopped");
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
}

// --- A pneumatic command a hold ends (contract §5.2 row 3; OD-447, OD-448;
// the live stop matrix's stop:lite6_arm@pneumatic_gripper and
// halt@pneumatic_gripper). ---

/// The History outcomes of `node`'s attempts, in order.
[[nodiscard]] std::vector<std::string> OutcomesOf(const OwnerRig &rig, const std::string &node) {
  std::vector<std::string> outcomes;
  for (const auto &attempt : rig.records.attempts) {
    const CanonicalValue *id = attempt.find_object_member("node_instance_id");
    const CanonicalValue *outcome = attempt.find_object_member("outcome");
    if (id != nullptr && *id == Text(node) && outcome != nullptr && outcome->is_string())
      outcomes.push_back(outcome->as_string());
  }
  return outcomes;
}

TEST(IoWriteAttempt, OnlyTheUnobservedEffectIsKeptInHistory) {
  for (const bool multiple : {false, true}) {
    const auto superseded = Text("superseded");
    const auto unobserved = Text("effect_not_observed");
    const std::vector<CanonicalValue::Array> cases{{}, {superseded}, {unobserved}, {superseded, unobserved}};
    for (const auto &details : cases) {
      SCOPED_TRACE(multiple);
      SCOPED_TRACE(details.size());
      if (!multiple && details.size() == 2U)
        continue;
      OwnerRigOptions options;
      options.history = true;
      options.tool_io_write = multiple ? "io.set_outputs" : "io.set_output";
      OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
      Object result{{"outcome", Text("succeeded")}};
      if (!details.empty())
        result.emplace_back("details", CanonicalValue(details));
      const auto *request = SentAt(rig, multiple ? "set_io_outputs" : "set_io_output");
      rig.Result(request->request_id, {{"result", Obj(std::move(result))}});
      const auto status = rig.owner->StatusObject();
      const auto *shown = Member(status, "node_io_write_details").find_object_member("tool_move");
      if (details.empty()) {
        EXPECT_EQ(shown, nullptr);
      } else {
        ASSERT_NE(shown, nullptr);
        EXPECT_EQ(*shown, CanonicalValue(details));
      }
      ASSERT_EQ(rig.records.attempts.size(), 1U);
      const auto &attempt = rig.records.attempts.front();
      EXPECT_EQ(Member(attempt.as_object(), "node_id"), Text(options.tool_io_write));
      EXPECT_EQ(Member(attempt.as_object(), "outcome"), Text("succeeded"));
      if (std::find(details.begin(), details.end(), unobserved) != details.end()) {
        ASSERT_NE(attempt.find_object_member("detail"), nullptr);
        EXPECT_EQ(*attempt.find_object_member("detail"), Text("effect_not_observed"));
      } else {
        EXPECT_EQ(attempt.find_object_member("detail"), nullptr);
      }
    }
  }
}

[[nodiscard]] OwnerRigOptions PneumaticToolRig() {
  OwnerRigOptions options;
  options.tool_pneumatic = true;
  options.history = true;
  return options;
}

// The element ends the command on the group's hold (`interrupted`, the
// valves written): the node shows `stopping` until that result, then `held`
// (it has no Kernel operation, so no recorded hold); the run stays running
// (nothing to intervene); Resume enters it again and History records the
// held attempt `stopped`, then the new attempt.
TEST(PneumaticHold, AGroupStopEndsTheCommandHeldAndItsAttemptIsStoppedWhenItRunsAgain) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, PneumaticToolRig());
  ASSERT_EQ(rig.Sent("gripper_command").size(), 1U);
  const std::uint64_t first = SentAt(rig, "gripper_command")->request_id;
  rig.Scope({"tool_move"}, {}, 2U);
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "stopping");
  EXPECT_EQ(rig.owner->Groups().at("tools").state, "stopping");
  rig.Result(first, {{"outcome", Text("interrupted")}, {"position", Text("close")}, {"valves_written", Num(1.0)}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "held");
  EXPECT_EQ(rig.owner->Groups().at("tools").state, "held");
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_TRUE(OutcomesOf(rig, "tool_move").empty());  // written when the hold ends
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("tools")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());  // nothing to recover
  rig.engine.Answer(SentAt(rig, "release_program_selection", 0)->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
  ASSERT_EQ(rig.Sent("gripper_command").size(), 2U);  // entered again
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), (std::vector<std::string>{"stopped"}));
  rig.Result(SentAt(rig, "gripper_command")->request_id, {{"outcome", Text("succeeded")}});
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), (std::vector<std::string>{"stopped", "succeeded"}));
}

// OD-434, OD-446: the record completes under the hold (the Kernel admits it
// after the valves): the command's real result `succeeded` ends the node
// success while its group is held, one attempt; Resume has nothing to
// recover and the branch goes on.
TEST(PneumaticHold, ACommandThatCompletesUnderTheHoldSucceeds) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, PneumaticToolRig());
  const std::uint64_t first = SentAt(rig, "gripper_command")->request_id;
  rig.Scope({"tool_move"}, {}, 2U);
  rig.Result(first, {{"outcome", Text("succeeded")}, {"position", Text("close")}, {"valves_written", Num(1.0)}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), (std::vector<std::string>{"succeeded"}));
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("tools")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd03")}});
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  EXPECT_EQ(rig.Sent("gripper_command").size(), 1U);  // never sent again
}

// OD-439, OD-447 (live Orin halt@pneumatic_gripper, halt@servo_gripper): a
// request that completes by itself as a Halt lands reports success while the
// tree is halted. The node shows its real result (not `running`), and a
// node whose operation completed is not `stopping` (it has no Stop to
// report). The tree takes the results at Execute.
TEST(PneumaticHold, ARequestThatCompletesWhileHaltedShowsItsResultAndIsNotStopping) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, PneumaticToolRig());
  const std::uint64_t gripper = SentAt(rig, "gripper_command")->request_id;
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "halt");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  rig.Result(gripper, {{"outcome", Text("succeeded")}, {"position", Text("close")}, {"valves_written", Num(1.0)}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  rig.Result(rig.Submit("arm_move"),
             {{"outcome", Text("succeeded")},
              {"operation", Obj({{"operation_id", IntegerValue(static_cast<std::int64_t>(rig.Submit("arm_move")))},
                                 {"operation_revision", IntegerValue(2)},
                                 {"state", Text("completed")}})}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
  EXPECT_EQ(rig.owner->Groups().at("arm").state, "held");
  EXPECT_TRUE(OutcomesOf(rig, "tool_move").empty());  // taken at Execute
}

// Under a Halt the tree takes the result only at Execute: the node is
// `held` once the element reported it, not `running`.
TEST(PneumaticHold, AHaltedCommandIsHeldOnceTheElementEndedIt) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, PneumaticToolRig());
  const std::uint64_t first = SentAt(rig, "gripper_command")->request_id;
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "halt");
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "stopping");
  rig.Result(first, {{"outcome", Text("interrupted")}, {"position", Text("close")}, {"valves_written", Num(1.0)}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "held");
  EXPECT_TRUE(OutcomesOf(rig, "tool_move").empty());
}

// Execute after a Halt: its `halt_resumed` run event carries no fact the
// run event names itself (`program_run_id`); with one, History dropped the
// record at every Execute (`activity_record_invalid`, live Orin merge-1129).
TEST(HaltHistory, TheHaltResumedRunEventNamesItsRunOnce) {
  OwnerRigOptions options;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  rig.Command(1U, "resume_halt",
              {{"expected_run_revision", IntegerValue(static_cast<std::int64_t>(rig.owner->revision()))},
               {"reason", Text("stop matrix")}});
  ASSERT_FALSE(rig.Sent("release_halt").empty());
  const auto resumed = std::find_if(rig.records.events.begin(), rig.records.events.end(), [](const auto &event) {
    const CanonicalValue *name = event.find_object_member("event");
    return name != nullptr && *name == Text("halt_resumed");
  });
  ASSERT_NE(resumed, rig.records.events.end());
  const CanonicalValue *facts = resumed->find_object_member("facts");
  ASSERT_NE(facts, nullptr);
  EXPECT_EQ(facts->find_object_member("program_run_id"), nullptr);
  EXPECT_EQ(*facts->find_object_member("reason"), Text("stop matrix"));
}

// --- Restorations (test_stop_outcome_restorations.py). ---

// L67 (OD-396): a Resume pressed during cleanup is accepted and waits as the
// visible step; the pushed assessment change continues it; Resume replans
// from the stopped state (a fresh submit).
TEST(StopOutcomeRestorations, AResumeDuringCleanupWaitsForThePushedAssessment) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U, true);
  const std::size_t submits = rig.Submits("arm_move");
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  ASSERT_EQ(rig.progress.steps[1U], std::vector<std::string>{std::string(kWaitingForStopToSettle)});
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  EXPECT_FALSE(rig.progress.ended.contains(1U));
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", false);
  rig.AnswerAttention();  // O5 again on Resume (contract §3.2)
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.engine.Answer(SentAt(rig, "release_program_selection", 0)->request_id);
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  rig.Scope({}, {}, 3U);  // released
  EXPECT_EQ(rig.Submits("arm_move"), submits + 1U);
}

// L93: a failure pause leaves the other held node undecided while it settles.
TEST(StopOutcomeRestorations, AFailurePauseLeavesTheOtherHeldNodeUndecided) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Scope({"arm_move", "tool_move"}, {"arm_move", "tool_move"}, 2U);
  rig.Assessment(rig.Submit("tool_move"), "stopped", "ordinary_program_stop");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.Assessment(rig.Submit("arm_move"), "stopping", "ordinary_program_stop", true);
  // Only tool_move's Stop is recorded (its FAIL, paused for the operator:
  // the node is held); arm_move is undecided.
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "held");
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  // OD-447: its Stop is still ending its operation.
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  EXPECT_FALSE(rig.run->tree_scheduled());  // dormant (R4)
}

// --- Selections (R10, OD-420 D). ---

TEST(Selections, AStaleHoldRevisionIsRefusedAtOnce) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion", {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(1)}});
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "program_selection_revision_stale");
}

TEST(Selections, AResumeOfAllRobotsLeavesTheRunningGroupUndisturbed) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
  EXPECT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);  // the held motion only
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  const auto releases = rig.Sent("release_program_selection");
  ASSERT_EQ(releases.size(), 1U);
  const auto &ids = Member(Member(releases[0]->members, "request").as_object(), "group_ids").as_array();
  ASSERT_EQ(ids.size(), 1U);
  EXPECT_EQ(ids[0], Text("arm"));
  EXPECT_EQ(rig.Submits("tool_move"), 1U);  // its motion is not disturbed
}

TEST(Selections, AResumeOfOneRunningGroupIsNotHeld) {
  OwnerRig rig;
  rig.Command(1U, "resume_motion", {{"group_id", Text("tools")}, {"expected_hold_revision", IntegerValue(0)}});
  // No F3 yet: no hold revision, so the fence refuses it first.
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  rig.Scope({}, {}, 1U);
  rig.Command(2U, "resume_motion", {{"group_id", Text("tools")}, {"expected_hold_revision", IntegerValue(1)}});
  ASSERT_TRUE(rig.progress.ended[2U].has_value());
  EXPECT_EQ(rig.progress.ended[2U]->code(), "selection_not_held");
}

TEST(Selections, HeldGroupsNeverAdvanceBeforeTheirResume) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_FALSE(rig.run->tree_end().has_value());
}

// --- Halt (F3 frozen) and Program end. ---

TEST(Halt, AHaltHaltsTheTreeAndExecuteReleasesIt) {
  OwnerRig rig;
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "halt");
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_TRUE(rig.run->halted());
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(2)}});
  ASSERT_EQ(rig.Sent("release_halt").size(), 1U);
  rig.Scope({}, {}, 3U, "none");
  EXPECT_FALSE(rig.run->halted());
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
}

// A frozen run refuses the selection release a held operator-Stop node's
// replan / retry goes through (Kernel `program_halt_active`): the offer says so
// until Execute releases the freeze.
namespace {
void ExpectReleaseOffers(OwnerRig &rig, const bool enabled, const std::vector<std::string> &ids = {
                                                             "replan_from_stopped_state", "retry_runtime_step"}) {
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  std::size_t seen = 0U;
  for (const auto &action : Member(offers[0].wire, "actions").as_array()) {
    const Object &row = action.as_object();
    const CanonicalValue id = Member(row, "action_id");
    if (std::find_if(ids.begin(), ids.end(), [&id](const std::string &want) { return id == Text(want); }) == ids.end())
      continue;
    ++seen;
    EXPECT_EQ(Member(row, "enabled"), CanonicalValue(enabled));
    if (!enabled)
      EXPECT_EQ(Member(row, "disabled_reason_code"), Text("program_halt_active"));
    else
      EXPECT_TRUE(Member(row, "disabled_reason_code").is_null());
  }
  EXPECT_GT(seen, 0U);
}
}  // namespace

TEST(Halt, AHaltDisablesTheReleaseOffersUntilExecuteReleasesIt) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", false);
  ExpectReleaseOffers(rig, true);
  rig.Scope({"arm_move"}, {}, 3U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  ExpectReleaseOffers(rig, false);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  rig.Scope({"arm_move"}, {}, 4U, "none");
  ExpectReleaseOffers(rig, true);
}

TEST(Halt, ARunnerLossFreezeDisablesTheReleaseOffers) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", false);
  rig.Scope({"arm_move"}, {}, 3U, "runner_loss");
  ExpectReleaseOffers(rig, false);
}

// A failure hold's Retry and Continue are refused the same way while frozen
// (the next motion is refused, L9); Reset stays enabled.
TEST(Halt, AHaltDisablesAFailureHoldsRetryAndContinueUntilExecuteReleasesIt) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  // Establish a settled failure pause before applying the independent Halt.
  const auto stops = rig.Sent("stop_program_selection");
  ASSERT_EQ(stops.size(), 1U);
  rig.engine.Answer(stops.front()->request_id);
  rig.engine.Settle();
  const std::vector<std::string> ids{"retry_runtime_step", "retry_motion_from_current_state", "continue_with_failure"};
  ExpectReleaseOffers(rig, true, ids);
  rig.Scope({"arm_move", "tool_move"}, {}, 3U, "halt");
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  ExpectReleaseOffers(rig, false, ids);
  rig.Command(1U, "resume_halt", {{"expected_hold_revision", IntegerValue(3)}});
  rig.Scope({"arm_move", "tool_move"}, {}, 4U, "none");
  ExpectReleaseOffers(rig, true, ids);
}

// CHANGED-BY D4
TEST(ProgramEnd, AProgramStopEndsTheTreeAndTheRunIsStopped) {
  OwnerRig rig;
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "program_end");
  EXPECT_EQ(rig.owner->state(), RunState::kStopping);
  ASSERT_EQ(rig.Sent("cancel").size(), 2U);
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  EXPECT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kStopped));
}

// --- Failure pause (R4, O18) and recovery offers (R11, O5). ---

/// CycleRecoveryActionRequest's members for one of the offer's actions.
Object RecoveryAction(const RecoveryOffer &offer, const std::string &action, const std::uint64_t stale = 0U) {
  return {{"request_key", Text("0123456789abcdef0123456789abcdef")},
          {"source_label", Text("operator_ui")},
          {"offer_id", Text(offer.offer_id)},
          {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision + stale))},
          {"action_id", Text(action)},
          {"reason", CanonicalValue()}};
}

TEST(FailurePause, AFailedNodeIsHeldTheTreeDormantAndItsScopeStopped) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  EXPECT_FALSE(rig.run->tree_scheduled());
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  ASSERT_EQ(rig.Sent("stop_program_selection").size(), 1U);
  EXPECT_EQ(Member(Member(SentAt(rig, "stop_program_selection", 0)->members, "request").as_object(), "group_ids")
                .as_array()
                .size(),
            2U);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  EXPECT_EQ(rig.owner->Offers()[0].kind, "failure");
}

// Live Orin stop matrix r3 stop_all@failure_hold, halt@failure_hold (Mock
// lane): the cell's Stop all or Halt changes the held mask, so the owner
// sends the Mock pause (a `kStopGroups` request); while it is unanswered the
// failure pause's moving actions are disabled
// (`failure_pause_containment_unconfirmed`). Its answer was the last change
// and published nothing, so the offer stayed disabled. The answer publishes
// the run again, with Continue enabled.
TEST(FailurePause, TheStopGroupsAnswerPublishesTheOfferItEnables) {
  OwnerRigOptions options;
  options.mock_lane = true;
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  const auto answer = [&rig](const char *command) {
    for (const auto *request : rig.Sent(command))
      if (rig.answered.insert(request->request_id).second)
        rig.engine.Answer(request->request_id);
    rig.engine.Settle();
  };
  answer("stop_program_selection");
  answer("set_mock_io_run_paused");
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);  // the cell's Stop all
  const auto disabled = rig.owner->Offers()[0].actions;
  EXPECT_TRUE(std::find(disabled.begin(), disabled.end(), "continue_with_failure") == disabled.end());
  ASSERT_FALSE(rig.Sent("set_mock_io_run_paused").empty());
  const std::size_t changes = rig.sink.changes;
  answer("set_mock_io_run_paused");
  EXPECT_GT(rig.sink.changes, changes);  // published again
  const auto enabled = rig.owner->Offers()[0].actions;
  EXPECT_TRUE(std::find(enabled.begin(), enabled.end(), "continue_with_failure") != enabled.end());
}

TEST(FailurePause, ARetryAgainstAStaleOfferIsRefused) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "apply_recovery_action", RecoveryAction(offer, "continue_with_failure", 1U));
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "cycle_recovery_offer_stale");
}

// O5: a motion's Retry first makes the attention check; then the node is
// entered again (a new attempt, planned afresh) and the tree runs again.
TEST(FailurePause, AMotionRetryChecksAttentionFirstThenEntersTheNodeAgain) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);  // the pause's Stop held both groups
  // The pause's Stop is answered: its containment is confirmed.
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "apply_recovery_action", RecoveryAction(offer, "retry_runtime_step"));
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id);
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  EXPECT_TRUE(rig.run->tree_scheduled());
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(rig.Submits("tool_move"), 2U);
}

TEST(FailurePause, ContinueResolvesTheHoldWithTheFailure) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  // The pause's Stop is answered: its containment is confirmed (until then
  // Continue is not offered, runtime_controls.py `containment_pending`).
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "apply_recovery_action", RecoveryAction(offer, "continue_with_failure"));
  EXPECT_EQ(rig.Submits("tool_move"), 1U);  // not entered again
  EXPECT_TRUE(rig.owner->Offers().empty());
  // The Parallel fails (`all`) and ends the arm's motion: its cancel.
  EXPECT_EQ(rig.Sent("cancel").size(), 1U);
}

// CHANGED-BY D4
// Runner: test_continue_closes_the_held_operation_and_the_node_fails_to_the_tree.
TEST(FailurePause, ContinueClosesBeforeReleasingOnlyItsNamedGroup) {
  for (const bool newer_stop : {false, true}) {
    OwnerRigOptions options;
    options.builtin_all = true;
    options.arm_policy = RecoveryPolicy::kPauseForOperator;
    options.arm_stop_scope = std::vector<std::string>{"arm"};
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    rig.HoldRecoverableFailure("arm_move", {}, false);
    rig.Scope({"arm_move"}, {}, 3U);
    // The owner proves closure only after the leaf has entered its hold.
    const auto id = IntegerValue(static_cast<std::int64_t>(rig.Submit("arm_move")));
    rig.Accept(rig.Submit("arm_move"));
    PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
                        {{"operation_id", id}, {"resident", CanonicalValue(true)},
                         {"operation", Obj({{"operation_id", id}, {"operation_revision", IntegerValue(2)},
                                             {"state", Text("intervention_required")}})},
                         {"recovery_assessment", Obj({{"eligible_close", CanonicalValue(true)},
                                                       {"assessment_revision", IntegerValue(5)},
                                                       {"control_command_epoch", IntegerValue(2)},
                                                       {"execution_id", IntegerValue(9)}})}});
    rig.engine.Settle();
    ASSERT_EQ(rig.owner->Offers().size(), 1U);
    rig.Command(1U, "apply_recovery_action", RecoveryAction(rig.owner->Offers().front(), "continue_with_failure"));
    const auto closes = rig.Sent("close_operation");
    ASSERT_EQ(closes.size(), 1U);
    // It requires intervention: the close names the assessment it was offered on.
    const Object &close = closes.front()->members;
    EXPECT_EQ(Member(close, "operation_id"), id);
    EXPECT_EQ(Member(close, "expected_operation_revision"), IntegerValue(2));
    EXPECT_EQ(Member(close, "request_key"), Text("0123456789abcdef0123456789abcdef"));
    EXPECT_EQ(Member(close, "principal_id"), Text("program_runner"));
    EXPECT_EQ(Member(close, "expected_assessment_revision"), IntegerValue(5));
    EXPECT_EQ(Member(close, "expected_control_command_epoch"), IntegerValue(2));
    EXPECT_EQ(Member(close, "expected_execution_id"), IntegerValue(9));
    EXPECT_TRUE(rig.Sent("release_program_selection").empty());
    EXPECT_EQ(rig.owner->Offers().size(), 1U);
    if (newer_stop)
      rig.Scope({"arm_move"}, {}, 4U);
    rig.Result(closes.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    const auto releases = rig.Sent("release_program_selection");
    ASSERT_EQ(rig.owner->Offers().size(), 1U);
    if (newer_stop) {
      EXPECT_TRUE(releases.empty());
      ASSERT_TRUE(rig.progress.ended[1U].has_value());
      EXPECT_EQ(rig.progress.ended[1U]->code(), "program_motion_resume_incomplete");
    } else {
      ASSERT_EQ(releases.size(), 1U);
      const auto &request = Member(releases.front()->members, "request").as_object();
      EXPECT_EQ(Member(request, "group_ids").as_array(), (CanonicalValue::Array{Text("arm")}));
      EXPECT_EQ(Member(releases.front()->members, "expected_hold_revision"), IntegerValue(3));
      EXPECT_FALSE(rig.progress.ended.contains(1U));
      rig.Scope({}, {}, 4U);
      rig.Result(releases.front()->request_id, {});
      ASSERT_TRUE(rig.progress.ended.contains(1U));
      EXPECT_FALSE(rig.progress.ended[1U].has_value());
      EXPECT_TRUE(rig.owner->Offers().empty());
      EXPECT_EQ(rig.Submits("arm_move"), 1U);
      for (const auto *cancel : rig.Sent("cancel"))
        rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
      rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
      rig.SettleInterrupted("tool_move");
      ASSERT_EQ(rig.owner->state(), RunState::kFailed);
      EXPECT_EQ(Member(Member(rig.owner->StatusObject(), "node_statuses").as_object(), "arm_move"),
                Text("failure"));
    }
  }
}

// OD-442: both motions of the Parallel `all` fail in one turn into their
// holds; Continue on one of them fails the Parallel and ends the other's
// branch. The continued node is the run's cause; the other is not named and
// keeps no hold, offer or operation-failure row; History has one failed
// attempt of each and the one Continue.
TEST(FailurePause, ContinueOnOneOfTwoHeldFailuresNamesItAsTheParallelsCause) {
  for (const std::string continued : {"arm_move", "tool_move"}) {
    const std::string other = continued == "arm_move" ? "tool_move" : "arm_move";
    OwnerRigOptions options;
    options.history = true;
    options.arm_policy = RecoveryPolicy::kPauseForOperator;
    options.arm_stop_scope = std::vector<std::string>{"arm"};
    options.tool_stop_scope = std::vector<std::string>{"tools"};
    OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
    // Each failed operation's F4 (closable), then both failed results in one
    // turn: two holds at once.
    for (const auto &node : kNodes) {
      const auto id = IntegerValue(static_cast<std::int64_t>(rig.Submit(node)));
      rig.Accept(rig.Submit(node));
      PostFact(rig.engine,
          "operation_assessment", {{"request_id", id}},
          {{"operation", Obj({{"state", Text("failed")}, {"stop_event_id", IntegerValue(0)}, {"operation_id", id},
                              {"operation_revision", IntegerValue(2)},
                              {"participants", Arr({Obj({{"state", Text("failed")},
                                                         {"resources", Arr({Text("arm")})},
                                                         {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                                {"effect", Text("no_effect")}})}})})}})},
           {"operation_id", id},
           {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                        {"status", Text("action_required")},
                                        {"execution_state", Text("Failed")},
                                        {"eligible_close", CanonicalValue(true)},
                                        {"assessment_revision", IntegerValue(4)},
                                        {"control_command_epoch", IntegerValue(1)},
                                        {"execution_id", IntegerValue(9)},
                                        {"allowed_actions", Arr({})}})},
           {"recovery_participants", Arr({})},
           {"resident", CanonicalValue(true)}});  // a required member now; the failed operation is not retired
    }
    rig.engine.Settle();
    for (const auto &node : kNodes) {
      rig.Arrive(rig.Submit(node), {{"outcome", Text("failed")},
                                    {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                            {"details", Obj({})}})}});
    }
    rig.engine.Settle();
    rig.AnswerPauseStops();
    rig.Scope({"arm_move", "tool_move"}, {}, 3U);
    ASSERT_EQ(rig.owner->Offers().size(), 2U) << continued;
    ASSERT_EQ(Member(rig.owner->StatusObject(), "operation_failures").as_array().size(), 2U) << continued;
    const auto offers = rig.owner->Offers();
    const auto offer = std::find_if(offers.begin(), offers.end(), [&continued](const RecoveryOffer &candidate) {
      return candidate.node_instance_id == continued;
    });
    ASSERT_NE(offer, offers.end()) << continued;
    rig.Command(1U, "apply_recovery_action", RecoveryAction(*offer, "continue_with_failure"));
    // Its operation is closed, then its own group released.
    const auto closes = rig.Sent("close_operation");
    ASSERT_EQ(closes.size(), 1U) << continued;
    // A failure that needs no intervention: the Kernel decides on its own facts.
    EXPECT_EQ(link::json_view::FindMember(closes.front()->members, "expected_assessment_revision"), nullptr);
    EXPECT_EQ(Member(closes.front()->members, "expected_execution_id"), IntegerValue(9)) << continued;
    rig.Result(closes.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    const auto releases = rig.Sent("release_program_selection");
    ASSERT_EQ(releases.size(), 1U) << continued;
    rig.Scope({other}, {}, 4U);
    rig.Result(releases.front()->request_id, {});
    ASSERT_TRUE(rig.progress.ended.contains(1U)) << continued;
    EXPECT_FALSE(rig.progress.ended[1U].has_value()) << continued;

    ASSERT_EQ(rig.owner->state(), RunState::kFailed) << continued;
    const Object status = rig.owner->StatusObject();
    EXPECT_TRUE(Member(status, "reason_code").is_null()) << continued;  // OD-520 (4): the failure is `error`
    const Object &error = Member(status, "error").as_object();
    EXPECT_EQ(Member(error, "code"), Text("planning_failed")) << continued;
    EXPECT_EQ(Member(error, "details"), CanonicalValue(Object{})) << continued;  // planning_failure: no members
    const Object &end = Member(status, "run_end").as_object();
    EXPECT_EQ(Member(end, "end_reason"), Text("failed")) << continued;
    EXPECT_EQ(Member(Member(end, "details").as_object(), "node_instance_id"), Text(continued)) << continued;
    // Only the cause's own failure row; no hold is left.
    const auto &rows = Member(status, "operation_failures").as_array();
    ASSERT_EQ(rows.size(), 1U) << continued;
    EXPECT_EQ(Member(rows.front().as_object(), "node_instance_id"), Text(continued)) << continued;
    EXPECT_TRUE(rig.owner->Offers().empty()) << continued;
    EXPECT_FALSE(rig.owner->HoldsResult(MotionLeaf(other))) << continued;
    EXPECT_EQ(rig.owner->NodeStatuses().at(other), "failed") << continued;
    // History: each node's one failed attempt, and the one Continue.
    for (const auto &node : kNodes) {
      std::size_t failed = 0U;
      for (const auto &attempt : rig.records.attempts)
        if (Member(attempt.as_object(), "node_instance_id") == Text(node)) {
          EXPECT_EQ(Member(attempt.as_object(), "outcome"), Text("failed")) << continued << " " << node;
          ++failed;
        }
      EXPECT_EQ(failed, 1U) << continued << " " << node;
    }
    std::size_t applied = 0U;
    for (const auto &event : rig.records.events)
      if (const CanonicalValue *kind = event.find_object_member("event");
          kind != nullptr && *kind == Text("cycle_recovery_action_applied"))
        ++applied;
    EXPECT_EQ(applied, 1U) << continued;
  }
}

/// Each node's failed operation (F4, closable), then their failed results in
/// one turn: one failure hold each; the round's pause Stops are accepted.
void FailInOneTurn(OwnerRig &rig, const std::vector<std::string> &nodes) {
  for (const auto &node : nodes) {
    const auto id = IntegerValue(static_cast<std::int64_t>(rig.Submit(node)));
    rig.Accept(rig.Submit(node));
    PostFact(rig.engine,
        "operation_assessment", {{"request_id", id}},
        {{"operation", Obj({{"state", Text("failed")}, {"stop_event_id", IntegerValue(0)}, {"operation_id", id},
                            {"operation_revision", IntegerValue(2)},
                            {"participants", Arr({Obj({{"state", Text("failed")},
                                                       {"resources", Arr({Text("arm")})},
                                                       {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                              {"effect", Text("no_effect")}})}})})}})},
         {"operation_id", id},
         {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                      {"status", Text("action_required")},
                                      {"execution_state", Text("Failed")},
                                      {"eligible_close", CanonicalValue(true)},
                                      {"assessment_revision", IntegerValue(4)},
                                      {"control_command_epoch", IntegerValue(1)},
                                      {"execution_id", IntegerValue(9)},
                                      {"allowed_actions", Arr({})}})},
         {"recovery_participants", Arr({})},
         {"resident", CanonicalValue(true)}});  // a required member now; the failed operation is not retired
  }
  rig.engine.Settle();
  for (const auto &node : nodes) {
    rig.Arrive(rig.Submit(node), {{"outcome", Text("failed")},
                                  {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                          {"details", Obj({})}})}});
  }
  rig.engine.Settle();
  rig.AnswerPauseStops();
}

/// The group ids of a `release_program_selection`.
[[nodiscard]] CanonicalValue ReleasedGroups(const SentRequest &release) {
  return Member(Member(release.members, "request").as_object(), "group_ids");
}

// OD-445 (2): a Parallel inside a Fallback; both its motions fail in one turn
// into their holds (each stops its own group). Continue on `arm_move` fails
// the Parallel and ends `tool_move`'s branch: its hold is resolved as
// Continue with `failed` resolves it, without a command: its failed
// operation is closed, then only its own group `tools` is released. The run
// is not left in intervention_required, no Stop scope stays, and the
// Fallback's next motion, on the same group, runs.
TEST(FailurePause, AParallelEndingAHeldFailureResolvesItLikeContinue) {
  OwnerRigOptions options;
  options.history = true;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  options.free_move = true;
  options.nested = true;
  options.nested_fallback = true;
  options.free_groups = {"tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  FailInOneTurn(rig, {"arm_move", "tool_move"});
  rig.Scope({"arm_move", "tool_move", "free_move"}, {}, 3U);
  ASSERT_EQ(rig.owner->Offers().size(), 2U);
  ASSERT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  const auto offers = rig.owner->Offers();
  const auto arm = std::find_if(offers.begin(), offers.end(), [](const RecoveryOffer &candidate) {
    return candidate.node_instance_id == "arm_move";
  });
  ASSERT_NE(arm, offers.end());
  rig.Command(1U, "apply_recovery_action", RecoveryAction(*arm, "continue_with_failure"));
  ASSERT_EQ(rig.Sent("close_operation").size(), 1U);
  rig.Result(SentAt(rig, "close_operation", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  EXPECT_EQ(ReleasedGroups(*SentAt(rig, "release_program_selection", 0)), Arr({Text("arm")}));
  rig.Scope({"tool_move", "free_move"}, {}, 4U);
  rig.Result(SentAt(rig, "release_program_selection", 0)->request_id, {});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());

  // The Parallel failed; `tool_move`'s hold ended with its branch: no offer,
  // no operation-failure row, not intervention_required; its operation's
  // close is sent at once, under the run's own key.
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "operation_failures").as_array().empty());
  // OD-457: Continue's command released `arm_move`; the branch's end names
  // no command for `tool_move`.
  EXPECT_EQ(rig.sink.released_by,
            (std::map<std::string, std::optional<std::uint64_t>>{{"arm_move", 1U}, {"tool_move", std::nullopt}}));
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "failed");
  EXPECT_FALSE(rig.owner->HoldsResult(MotionLeaf("tool_move")));
  const auto closes = rig.Sent("close_operation");
  ASSERT_EQ(closes.size(), 2U);
  EXPECT_EQ(Member(closes[1]->members, "operation_id"),
            IntegerValue(static_cast<std::int64_t>(rig.Submit("tool_move"))));
  EXPECT_EQ(link::json_view::FindMember(closes[1]->members, "expected_assessment_revision"), nullptr);
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);  // after the close
  EXPECT_EQ(rig.Submits("free_move"), 0U);  // its group is still held
  rig.Result(closes[1]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  const auto releases = rig.Sent("release_program_selection");
  ASSERT_EQ(releases.size(), 2U);
  EXPECT_EQ(ReleasedGroups(*releases[1]), Arr({Text("tools")}));  // only its own group
  EXPECT_EQ(Member(releases[1]->members, "expected_hold_revision"), IntegerValue(4));
  rig.Scope({}, {}, 5U);
  rig.Result(releases[1]->request_id, {});

  // No Stop scope is left: the Fallback's next motion on `tools` runs.
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  // History: one failed attempt of each failed motion.
  for (const std::string node : {"arm_move", "tool_move"}) {
    std::size_t failed = 0U;
    for (const auto &attempt : rig.records.attempts)
      if (Member(attempt.as_object(), "node_instance_id") == Text(node)) {
        EXPECT_EQ(Member(attempt.as_object(), "outcome"), Text("failed")) << node;
        ++failed;
      }
    EXPECT_EQ(failed, 1U) << node;
  }
}

// OD-467 (h): the close of a hold its branch's ending resolved (no command
// row) retires its operation while its release is still pending: the run is
// marked changed then, so the status shows the offers as they are now.
TEST(FailurePause, ARowlessCloseMarksTheRunChangedBeforeItsReleaseIsAnswered) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  options.free_move = true;
  options.nested = true;
  options.nested_fallback = true;
  options.free_groups = {"tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  FailInOneTurn(rig, {"arm_move", "tool_move"});
  rig.Scope({"arm_move", "tool_move", "free_move"}, {}, 3U);
  const auto offers = rig.owner->Offers();
  const auto arm = std::find_if(offers.begin(), offers.end(), [](const RecoveryOffer &candidate) {
    return candidate.node_instance_id == "arm_move";
  });
  ASSERT_NE(arm, offers.end());
  rig.Command(1U, "apply_recovery_action", RecoveryAction(*arm, "continue_with_failure"));
  rig.Result(SentAt(rig, "close_operation", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  rig.Scope({"tool_move", "free_move"}, {}, 4U);
  rig.Result(SentAt(rig, "release_program_selection", 0)->request_id, {});
  const auto closes = rig.Sent("close_operation");
  ASSERT_EQ(closes.size(), 2U);
  const std::size_t before = rig.sink.changes;
  rig.Result(closes[1]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  // Its release is sent and not answered yet; the run was marked changed.
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 2U);
  EXPECT_GT(rig.sink.changes, before);
}

// OD-445 (2), (3): a Program Stop that ends the Parallel during the pause
// only clears the held nodes' rows and offers: nothing is closed or released
// for them (the run's end settles its holds).
TEST(FailurePause, AProgramStopEndingHeldFailuresClosesAndReleasesNothing) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  FailInOneTurn(rig, {"arm_move", "tool_move"});
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  ASSERT_EQ(rig.owner->Offers().size(), 2U);
  rig.Scope({"arm_move", "tool_move"}, {}, 4U, "program_end");
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "operation_failures").as_array().empty());
  EXPECT_TRUE(rig.Sent("close_operation").empty());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

// OD-445 (4): a manual result `failed` names its node as the run's cause,
// as Continue does: both motions of the Parallel `all` are refused in one
// turn into their holds (`tool_move` last, the latest failure); the focused
// hold's (`arm_move`) failed manual result fails the Parallel.
TEST(FailurePause, AFailedManualResultNamesItsNodeAsTheRunsCause) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  for (const auto &node : kNodes) {
    Deliver(rig.engine.loop,
            RefusalFrame(LinkId::kExecutionHost, rig.Submit(node), "planning_no_feasible_plan", {}));
  }
  rig.engine.Settle();
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 2U);
  const auto focused = std::find_if(offers.begin(), offers.end(), [](const RecoveryOffer &candidate) {
    return candidate.node_instance_id == "arm_move";
  });
  ASSERT_NE(focused, offers.end());
  rig.Command(1U, "manual_result",
              {{"node_instance_id", Text("arm_move")},
               {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(focused->node_attempt_id))},
               {"outcome", Text("failed")}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  ASSERT_FALSE(rig.progress.ended[1U].has_value()) << rig.progress.ended[1U]->code();
  for (const auto *release : rig.Sent("release_program_selection"))
    if (rig.answered.insert(release->request_id).second)
      rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  ASSERT_EQ(rig.owner->state(), RunState::kFailed);
  const Object status = rig.owner->StatusObject();
  EXPECT_TRUE(Member(status, "reason_code").is_null());
  const Object &error = Member(status, "error").as_object();
  EXPECT_EQ(Member(error, "code"), Text("owner_request_failed"));  // the submit's refusal, recoded
  EXPECT_EQ(Member(error, "reason"), Text("owner_refused"));
  EXPECT_EQ(Member(error, "details"), CanonicalValue(Object{}));  // owner_state: no members
  EXPECT_EQ(Member(Member(error, "cause").as_object(), "code"), Text("planning_no_feasible_plan"));
  EXPECT_EQ(Member(Member(Member(status, "run_end").as_object(), "details").as_object(), "node_instance_id"),
            Text("arm_move"));
}

// Runner: test_selected_resume_refreshes_siblings_and_retains_partial_cleanup.
TEST(Selections, CurtainResumeWaitsForTheExactStopAssessment) {
  OwnerRigOptions options;
  options.builtin_all = true;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto submit = rig.Submit("arm_move");
  const auto id = IntegerValue(static_cast<std::int64_t>(submit));
  rig.Assessment(submit, "validating", "none", false, 0, "no_effect", "", true);
  rig.Scope({"arm_move"}, {}, 3U);
  rig.Result(submit, {{"outcome", Text("interrupted")},
                      {"resident", CanonicalValue(true)},
                      {"operation", Obj({{"state", Text("stopped")}, {"operation_id", id},
                                          {"operation_revision", IntegerValue(2)}, {"stop_event_id", IntegerValue(9)}})}});
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.Sent("stop_program_selection").empty());
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", false, 9, "no_effect", "", true);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_TRUE(rig.Sent("stop_program_selection").empty());
  rig.Command(1U, "resume_motion",
              {{"group_ids", CanonicalValue(CanonicalValue::Array{Text("all")})},
               {"expected_hold_revision", IntegerValue(3)},
               {"request_key", Text("21000000000000000000000000000000")}});
  rig.AnswerAttention();
  const auto recoveries = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(recoveries.size(), 1U);
  EXPECT_EQ(Member(Member(recoveries.front()->members, "request").as_object(), "action"),
            Text("replan_from_stopped_state"));
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  rig.Result(recoveries.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
}

// BC-4, runtime.py `prepare_manual_handover` (6511-6568) and
// program_run_owner.py (2692-2735): the Kernel's proof is read, its context
// must equal the request's, its producers' stopped attempts are recovered and
// no hold is released. Answers from the real host encoder (C13).
namespace handover {
[[nodiscard]] Object Context(const std::int64_t hold) {
  return {{"claim_generation", IntegerValue(5)}, {"program_run_id", IntegerValue(7)},
          {"hold_revision", IntegerValue(hold)}};
}
/// `tool_move` (index 1, the sample's producer) held by an ordinary operator
/// Stop at hold revision 4, whose assessment offers a replan.
void HoldTool(OwnerRig &rig) {
  const auto submit = rig.Submit("tool_move");
  const auto id = IntegerValue(static_cast<std::int64_t>(submit));
  rig.Assessment(submit, "validating", "none", false, 0, "no_effect", "", true);
  rig.Scope({"tool_move"}, {}, 4U);
  rig.Result(submit, {{"outcome", Text("interrupted")},
                      {"resident", CanonicalValue(true)},
                      {"operation", Obj({{"state", Text("stopped")}, {"operation_id", id},
                                          {"operation_revision", IntegerValue(2)}, {"stop_event_id", IntegerValue(9)}})}});
  rig.Assessment(submit, "stopped", "ordinary_operator_stop", false, 9, "no_effect", "", true);
}
/// The operator's `prepare_manual_handover` at `run_revision`, as the GUI
/// sends it (useRobotControl.ts `{...intent, manual_handover}`): a complete
/// operation of the held tool with `context`, through P1 and the port's
/// decoder (C13), posted to the run owner as row `row`.
void Prepare(OwnerRig &rig, const std::uint64_t row, Object context, const std::uint64_t run_revision) {
  const CanonicalValue operation = Obj(
      {{"request_context", Obj({{"request_key", Text("22000000000000000000000000000000")},
                                {"source_label", Text("manyforge_behavior")}})},
       {"program_revision", Text("sha256:program")},
       {"program_binding_id", Text("binding")},
       {"program_run_id", IntegerValue(7)},
       {"expected_graph_revision", Text("sha256:graph")},
       {"expected_retained_bundle_id", Text("bundle")},
       {"expected_scene_revision", CanonicalValue()},
       {"participants",
        Arr({Obj({{"target", Obj({{"component_id", Text("tool")}, {"command_target_id", Text("main")}})},
                  {"required_capability_id", Text("tcp.set")},
                  {"action_span", CanonicalValue()},
                  {"payload", Obj({{"kind", Text("set_tcp")}, {"tcp", Obj({{"kind", Text("current")}})}})}})})},
       {"manual_handover", CanonicalValue(std::move(context))}});
  const CanonicalValue request(
      Object{{"program_run_id", IntegerValue(7)},
             {"body", Obj({{"request_key", Text("22000000000000000000000000000000")},
                           {"source_label", Text("operator")},
                           {"program_run_id", IntegerValue(7)},
                           {"reason", Text("operator takes the tool")},
                           {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(run_revision))},
                           {"operation", operation}})}});
  auto decoded = DecodeP1("prepare_manual_handover", request);
  ASSERT_TRUE(std::holds_alternative<OperatorCommand>(decoded));
  rig.owner->Post(RunCommand{row, RunCommandKind::kPrepareManualHandover,
                             std::get<ManualHandoverRequest>(std::get<OperatorCommand>(decoded).request)});
  rig.engine.Settle();
}
void Prepare(OwnerRig &rig, const std::uint64_t row, Object context) {
  Prepare(rig, row, std::move(context), rig.owner->revision());
}
void AnswerProof(OwnerRig &rig, const std::string_view sample) {
  const auto reads = rig.Sent("read_manual_handover");
  ASSERT_FALSE(reads.empty());
  const Object frame = test_fixtures::LoadFixtureObject("l1", sample);
  rig.Result(reads.back()->request_id, Member(frame, "value").as_object());
}
}  // namespace handover

TEST(ManualHandover, RecoversTheProducersStoppedAttemptsAndReleasesNoHold) {
  OwnerRigOptions options;
  options.builtin_all = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  handover::HoldTool(rig);
  handover::Prepare(rig, 7U, handover::Context(4));
  handover::AnswerProof(rig, "read_manual_handover_held");
  const auto recoveries = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(recoveries.size(), 1U);
  EXPECT_EQ(Member(Member(recoveries.front()->members, "request").as_object(), "action"),
            Text("replan_from_stopped_state"));
  rig.Result(recoveries.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_TRUE(rig.progress.ended.contains(7U));
  EXPECT_FALSE(rig.progress.ended.at(7U).has_value());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

TEST(ManualHandover, AChangedHeldProgramIsStaleAndNothingIsRecovered) {
  OwnerRigOptions options;
  options.builtin_all = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  handover::HoldTool(rig);
  handover::Prepare(rig, 8U, handover::Context(3));
  handover::AnswerProof(rig, "read_manual_handover_held");
  ASSERT_TRUE(rig.progress.ended.contains(8U));
  ASSERT_TRUE(rig.progress.ended.at(8U).has_value());
  EXPECT_EQ(rig.progress.ended.at(8U)->code(), "manual_handover_scope_stale");
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());
}

TEST(ManualHandover, AProofWithoutProducersEndsAtOnce) {
  OwnerRigOptions options;
  options.builtin_all = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  handover::HoldTool(rig);
  handover::Prepare(rig, 9U, handover::Context(4));
  handover::AnswerProof(rig, "read_manual_handover_clear");
  ASSERT_TRUE(rig.progress.ended.contains(9U));
  EXPECT_FALSE(rig.progress.ended.at(9U).has_value());
  EXPECT_TRUE(rig.Sent("apply_operation_recovery").empty());
  // The stale run revision is refused by the cycle owner before acceptance
  // (F5): CycleOwner.AManualHandoverOnAStaleRunRevisionIsRefusedBeforeAcceptance.
}

// Runner: test_motion_group_state_key_follows_run_stop_resume_and_run_end,
// test_a_halt_shows_its_groups_stopping_then_held, and
// test_a_halt_with_a_faulted_stop_shows_the_fault (OD-339).
TEST(Selections, MotionGroupKeysFollowRuntimeControls) {
  for (const bool builtin_all : {false, true}) {
    SCOPED_TRACE(builtin_all);
    OwnerRigOptions options;
    options.builtin_all = builtin_all;
    options.motion_group_states = true;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    const auto expect = [&rig](const std::string_view arm, const std::string_view tools,
                               const std::string_view all) {
      const std::map<std::string, std::string_view> expected{
          {"arm", arm}, {"tools", tools}, {"all", all}};
      const auto controls = rig.owner->RuntimeControlsObject();
      const auto selections = Member(controls, "execution_selections").as_object();
      const auto groups = Member(selections, "groups").as_array();
      ASSERT_EQ(groups.size(), expected.size());
      for (const auto &row : groups) {
        const std::string group = Member(row.as_object(), "group_id").as_string();
        SCOPED_TRACE(group);
        ASSERT_TRUE(expected.contains(group));
        const auto state = rig.rig.store->Read(MotionGroupStateKey(group));
        ASSERT_TRUE(std::holds_alternative<CanonicalValue>(state));
        EXPECT_EQ(Member(row.as_object(), "state"), Text(std::string(expected.at(group))));
        EXPECT_EQ(std::get<CanonicalValue>(state), Text(std::string(expected.at(group))));
      }
    };

    const std::set<std::string> both{"arm_move", "tool_move"};
    rig.Scope(both, {}, 2U, "none", {}, {}, both);
    expect("ready", "ready", "ready");
    rig.Scope({}, {}, 3U);
    expect("running", "running", "running");
    rig.Scope({"arm_move"}, {"arm_move"}, 4U);
    expect("stopping", "running", "stopping");
    rig.Scope({"arm_move"}, {}, 4U);
    // OD-447: stopping until the node's stopped operation is reported.
    expect("stopping", "running", "stopping");
    rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
    expect("held", "running", "mixed");
    rig.Scope({}, {}, 5U);
    expect("running", "running", "running");

    rig.Scope(both, both, 6U, "halt");
    expect("stopping", "stopping", "stopping");
    rig.Scope(both, {}, 6U, "halt");
    expect("held", "held", "held");
    rig.Scope(both, {}, 7U, "halt", {"arm_move"});
    expect("faulted", "held", "faulted");

    rig.Scope({}, {}, 8U);
    rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
    rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
    ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
    expect("unavailable", "unavailable", "unavailable");
  }
}

// --- R21: simulation not playing. ---

TEST(Simulation, AMotionNotStartedBecauseTheSimulationIsNotPlayingStopsItsGroups) {
  OwnerRig rig;
  rig.Refuse(rig.Submit("arm_move"), "simulation_not_playing");
  const auto stops = rig.Sent("stop_program_selection");
  ASSERT_EQ(stops.size(), 1U);
  // Today's selection Stop: the node it stops for is its `stopped_by`; the
  // reason stays local (program_run_owner.py `stop_selection`).
  EXPECT_EQ(Member(Member(stops[0]->members, "request").as_object(), "stopped_by_node_instance_id"),
            Text("arm_move"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "waiting");
  EXPECT_FALSE(rig.run->tree_end().has_value());  // not a failure
}

TEST(Observation, AnUngroupedObserveWaitsForReleaseWhenItsCameraIsMissing) {
  OwnerRigOptions options;
  options.builtin_all = true;
  options.tool_observes = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  ASSERT_EQ(rig.Sent("observe").size(), 1U);
  const auto request = rig.Sent("observe").front()->request_id;
  rig.no_accepted_owed.insert(request);
  Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, request, "perception_camera_unavailable",
                                        {{"component_id", Text("bin_camera")}}));
  rig.engine.Settle();
  const auto stops = rig.Sent("stop_program_selection");
  ASSERT_EQ(stops.size(), 1U);
  const auto &stop = Member(stops.front()->members, "request").as_object();
  EXPECT_EQ(Member(stop, "group_ids"), Arr({Text("all")}));
  EXPECT_EQ(Member(stop, "stopped_by_node_instance_id"), Text("tool_move"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "waiting");
  EXPECT_FALSE(rig.run->tree_end().has_value());
  rig.Scope({"arm_move", "tool_move"}, {}, 2U);
  EXPECT_EQ(rig.Sent("observe").size(), 1U);
  rig.Scope({}, {}, 3U);
  EXPECT_EQ(rig.Sent("observe").size(), 2U);
}

// --- The S2.3 interfaces. ---

// OD-450: the Kernel retires a completed operation itself: nothing is sent
// after the motion's result, whatever F4 follows; the node keeps its result.
TEST(AfterResult, ACompletedMotionSendsNothingAfterItsResult) {
  OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  const std::size_t sent = rig.engine.host.sent.size();
  rig.Result(submit, {{"outcome", Text("succeeded")}});
  rig.Assessment(submit, "completed", "none", false);  // RecoveryClass is closed: none
  EXPECT_TRUE(rig.Sent("acknowledge_completed").empty());
  EXPECT_EQ(rig.engine.host.sent.size(), sent);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
}

// C: with no bookkeeping after the result, the submit's route ends with the
// node: a later F4 of it reaches nothing.
TEST(AfterResult, TheSubmitsRouteEndsWithTheNode) {
  OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  rig.Result(submit, {{"outcome", Text("succeeded")}});
  const std::size_t changes = rig.sink.changes;
  rig.Assessment(submit, "completed", "none", false);  // RecoveryClass is closed: none
  EXPECT_EQ(rig.sink.changes, changes);  // not routed to the run any more
}

// --- Late answers and late failures (S5.1, S5.3; D26, D33, D35; R5). ---

/// The History attempt record of `node` (its last).
[[nodiscard]] const CanonicalValue *AttemptOf(const OwnerRig &rig, const std::string &node) {
  const CanonicalValue *found = nullptr;
  for (const auto &attempt : rig.records.attempts)
    if (const CanonicalValue *id = attempt.find_object_member("node_instance_id"); id != nullptr && *id == Text(node))
      found = &attempt;
  return found;
}

/// `arm_move`, then `tool_move`, in a Sequence `pair` inside the Fallback
/// `root` whose next child is `free_move`; History recorded.
[[nodiscard]] OwnerRigOptions LateRigOptions() {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kSequence;
  options.free_move = true;
  options.nested = true;
  options.nested_fallback = true;
  options.history = true;
  return options;
}

[[nodiscard]] CanonicalValue TriggerWriteFailed() {
  return Obj({{"code", Text("motion_trigger_write_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}});
}

void ExpectOnlyArmWarning(const OwnerRig &rig, const CanonicalValue &attempt, const std::string &code) {
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_EQ(Member(controls, "runtime_control_revision"), IntegerValue(2));
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 1U);
  const auto &event = audit.front().as_object();
  EXPECT_EQ(Member(event, "event_revision"), IntegerValue(1));
  EXPECT_EQ(Member(event, "kind"), Text("program_motion_failed"));
  EXPECT_EQ(Member(event, "node_instance_id"), Text("arm_move"));
  EXPECT_EQ(Member(event, "node_attempt_id"), attempt);
  EXPECT_EQ(Member(Member(event, "error").as_object(), "code"), Text(code));
  EXPECT_TRUE(Member(event, "retry_number").is_null());
  EXPECT_TRUE(Member(event, "retry_limit").is_null());
}

TEST(MotionWarnings, CollisionStopHandledByFallbackStillWarnsOnce) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const auto arm = rig.Submit("arm_move");
  rig.Assessment(arm, "stopped", "runtime_collision");
  rig.Result(arm, {{"outcome", Text("interrupted")},
                   {"terminal_error", Obj({{"code", Text("execution_aborted")},
                                           {"reason", Text("runtime_collision_fault")},
                                           {"details", Obj({{"caused_by", CanonicalValue()}})},
                                           {"producer", Text("kernel")}})}});
  EXPECT_EQ(OutcomesOf(rig, "arm_move"), std::vector<std::string>{"interrupted"});
  EXPECT_EQ(rig.Submits("tool_move"), 0U);
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  const auto *record = AttemptOf(rig, "arm_move");
  ASSERT_NE(record, nullptr);
  ExpectOnlyArmWarning(rig, Member(record->as_object(), "node_attempt_id"), "execution_aborted");
}

// D35: a motion's record lists every trigger, fired or not; an answer that
// follows the result (F15) is History's `motion_trigger_answered` event, and the
// motion's route ends once nothing more can arrive on it.
TEST(LateAnswers, ATriggerAnswerAfterTheResultCompletesTheRecordAndEndsTheRoute) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, {{"outcome", Text("succeeded")},
                   {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}}),
                                     Obj({{"index", IntegerValue(1)}, {"fired", CanonicalValue(false)}})})}});
  const CanonicalValue *record = AttemptOf(rig, "arm_move");
  ASSERT_NE(record, nullptr);
  const auto &triggers = record->find_object_member("triggers")->as_array();
  ASSERT_EQ(triggers.size(), 2U);
  EXPECT_EQ(*triggers[0].find_object_member("fired"), CanonicalValue(true));
  EXPECT_TRUE(triggers[0].find_object_member("outcome")->is_null());
  EXPECT_EQ(*triggers[1].find_object_member("fired"), CanonicalValue(false));
  EXPECT_TRUE(rig.records.trigger_answers.empty());
  // The tree went on (D35: nothing waits for the answer).
  EXPECT_EQ(rig.Submits("tool_move"), 1U);

  PostFact(rig.engine, "trigger_result",
           {{"request_id", IntegerValue(static_cast<std::int64_t>(arm))}, {"index", IntegerValue(0)}},
           {{"outcome", Text("succeeded")}});
  rig.engine.Settle();
  ASSERT_EQ(rig.records.trigger_answers.size(), 1U);
  const CanonicalValue &answer = rig.records.trigger_answers.front();
  EXPECT_EQ(*answer.find_object_member("event"), Text("motion_trigger_answered"));
  const CanonicalValue &facts = *answer.find_object_member("facts");
  EXPECT_EQ(*facts.find_object_member("node_instance_id"), Text("arm_move"));
  EXPECT_EQ(*facts.find_object_member("node_attempt_id"), *record->find_object_member("node_attempt_id"));
  EXPECT_EQ(*facts.find_object_member("index"), CanonicalValue(0.0));
  EXPECT_EQ(*answer.find_object_member("outcome"), Text("succeeded"));
  // Nothing follows a succeeded write: the route ended, a later F4 of it
  // reaches nothing.
  const std::size_t changes = rig.sink.changes;
  rig.Assessment(arm, "completed", "none", false);
  EXPECT_EQ(rig.sink.changes, changes);
}

// D26, D33, R5 (§2.10 exception 3: a trigger's late failure): `arm_move`'s
// trigger write fails after its result, while `tool_move` runs. F15, then
// F16 (the running motion stopped), then the stopped motion's result:
// `tool_move` is recorded `stopped_by_earlier_failure` caused by
// `arm_move`, which fails in its place; the Sequence fails and the Fallback
// takes `free_move`. `arm_move`'s own record is not rewritten (a committed
// row never changes); its trigger's failure is its `motion_trigger_answered` event.
TEST(LateAnswers, ALateTriggerFailureFailsItsMotionInPlaceAndTheFallbackGoesOn) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, {{"outcome", Text("succeeded")},
                   {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}})})}});
  const std::uint64_t tool = rig.Submit("tool_move");
  const CanonicalValue *armed = AttemptOf(rig, "arm_move");
  ASSERT_NE(armed, nullptr);
  const CanonicalValue arm_attempt = *armed->find_object_member("node_attempt_id");

  const Object subject{{"request_id", IntegerValue(static_cast<std::int64_t>(arm))}, {"index", IntegerValue(0)}};
  PostFact(rig.engine, "trigger_result", subject, {{"outcome", Text("failed")}, {"error", TriggerWriteFailed()}});
  PostFact(rig.engine, "late_failure", subject,
           {{"error", TriggerWriteFailed()}, {"stopped_request_id", IntegerValue(static_cast<std::int64_t>(tool))}});
  rig.engine.Settle();
  ASSERT_EQ(rig.records.trigger_answers.size(), 1U);
  EXPECT_EQ(*rig.records.trigger_answers.front().find_object_member("outcome"), Text("failed"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");  // nothing fails before the stopped result

  rig.Result(tool, {{"outcome", Text("stopped_by_earlier_failure")},
                    {"caused_by", Obj({{"node_instance_id", Text("arm_move")}, {"node_attempt_id", arm_attempt}})}});
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), std::vector<std::string>{"stopped_by_earlier_failure"});
  const CanonicalValue *stopped = AttemptOf(rig, "tool_move");
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(*stopped->find_object_member("caused_by")->find_object_member("node_instance_id"), Text("arm_move"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "stopped");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(OutcomesOf(rig, "arm_move"), std::vector<std::string>{"succeeded"});
  ExpectOnlyArmWarning(rig, arm_attempt, "motion_trigger_write_failed");
  // The Sequence failed with it; the Fallback's next child runs.
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

/// `node`'s result after its motion fired trigger 0 and its write is not
/// answered yet (D35).
[[nodiscard]] Object FiredUnanswered(const char *outcome = "succeeded") {
  return {{"outcome", Text(outcome)},
          {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}})})}};
}

/// F15 (`outcome`) and, for a failed write, F16 for trigger 0 of `motion`'s
/// request; `stopped`: the running motion it stopped (0: none, OD-621 (1)).
void LateTriggerAnswer(OwnerRig &rig, const std::uint64_t motion, const std::string &outcome,
                       const std::uint64_t stopped = 0U) {
  const Object subject{{"request_id", IntegerValue(static_cast<std::int64_t>(motion))}, {"index", IntegerValue(0)}};
  if (outcome == "succeeded") {
    PostFact(rig.engine, "trigger_result", subject, {{"outcome", Text("succeeded")}});
  } else {
    PostFact(rig.engine, "trigger_result", subject, {{"outcome", Text(outcome)}, {"error", TriggerWriteFailed()}});
    PostFact(rig.engine, "late_failure", subject,
             {{"error", TriggerWriteFailed()}, {"stopped_request_id", IntegerValue(static_cast<std::int64_t>(stopped))}});
  }
  rig.engine.Settle();
}

[[nodiscard]] Object StoppedBy(const OwnerRig &rig, const std::string &cause) {
  return {{"outcome", Text("stopped_by_earlier_failure")},
          {"caused_by", Obj({{"node_instance_id", Text(cause)},
                             {"node_attempt_id", *AttemptOf(rig, cause)->find_object_member("node_attempt_id")}})}};
}

/// The settled F4 of a motion the host stopped for a late failure: classed as
/// an operator's Stop, its operation resident and closable.
void LateStopAssessment(OwnerRig &rig, const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  rig.Accept(request);
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           {{"operation_id", id},
            {"resident", CanonicalValue(true)},
            {"operation", Obj({{"operation_id", id}, {"operation_revision", IntegerValue(4)},
                               {"state", Text("stopped")}, {"stop_event_id", IntegerValue(2)}})},
            {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                         {"execution_state", Text("Stopped")},
                                         {"status", Text("action_required")},
                                         {"stop_event_id", IntegerValue(2)},
                                         {"eligible_close", CanonicalValue(true)},
                                         {"assessment_revision", IntegerValue(6)},
                                         {"control_command_epoch", IntegerValue(3)},
                                         {"execution_id", IntegerValue(19)}})}});
  rig.engine.Settle();
}

// The stopped motion is no operator hold, whatever the class of its Stop, the
// order of its assessment and the late failure, and its own recovery policy:
// nothing to resume, its operation is closed, then the Fallback goes on.
TEST(LateAnswers, AStoppedMotionsOperationIsClosedBeforeTheFallbackGoesOn) {
  for (const auto policy : {RecoveryPolicy::kFail, RecoveryPolicy::kPauseForOperator})
    for (const bool assessed_first : {false, true}) {
      SCOPED_TRACE(std::string(policy == RecoveryPolicy::kFail ? "fail" : "pause") +
                   (assessed_first ? ", assessed first" : ", failure first"));
      OwnerRig rig(policy, false, {}, false, LateRigOptions());
      const std::uint64_t arm = rig.Submit("arm_move");
      rig.Result(arm, FiredUnanswered());
      const std::uint64_t tool = rig.Submit("tool_move");
      if (assessed_first)
        LateStopAssessment(rig, tool);
      LateTriggerAnswer(rig, arm, "failed", tool);
      if (!assessed_first)
        LateStopAssessment(rig, tool);
      EXPECT_EQ(rig.Hold("tool_move"), nullptr);
      EXPECT_TRUE(rig.owner->Offers().empty());
      EXPECT_EQ(rig.owner->state(), RunState::kRunning);

      rig.Result(tool, StoppedBy(rig, "arm_move"));
      const auto closes = rig.Sent("close_operation");
      ASSERT_EQ(closes.size(), 1U);
      EXPECT_EQ(rig.Submits("free_move"), 0U);
      EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
      rig.Result(closes.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
      EXPECT_EQ(OutcomesOf(rig, "tool_move"), std::vector<std::string>{"stopped_by_earlier_failure"});
      EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "stopped");
      EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
      EXPECT_EQ(rig.Hold("tool_move"), nullptr);
      ASSERT_EQ(rig.Submits("free_move"), 1U);
      rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
      EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
    }
}

// Two of `arm_move`'s triggers fail and stop `tool_move` once: the first is
// the failure, both answers are settled and the run ends.
TEST(LateAnswers, TheFirstOfTwoLateFailuresOfOneStoppedMotionCounts) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, {{"outcome", Text("succeeded")},
                   {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}}),
                                     Obj({{"index", IntegerValue(1)}, {"fired", CanonicalValue(true)}})})}});
  const std::uint64_t tool = rig.Submit("tool_move");
  const CanonicalValue *armed = AttemptOf(rig, "arm_move");
  ASSERT_NE(armed, nullptr);
  const CanonicalValue arm_attempt = *armed->find_object_member("node_attempt_id");
  const auto fail = [&](const std::int64_t index, const CanonicalValue &error) {
    const Object subject{{"request_id", IntegerValue(static_cast<std::int64_t>(arm))}, {"index", IntegerValue(index)}};
    PostFact(rig.engine, "trigger_result", subject, {{"outcome", Text("failed")}, {"error", error}});
    PostFact(rig.engine, "late_failure", subject,
             {{"error", error}, {"stopped_request_id", IntegerValue(static_cast<std::int64_t>(tool))}});
    rig.engine.Settle();
  };
  fail(1, Obj({{"code", Text("io_device_write_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}}));
  fail(0, TriggerWriteFailed());
  EXPECT_EQ(rig.records.trigger_answers.size(), 2U);

  rig.Result(tool, StoppedBy(rig, "arm_move"));
  ExpectOnlyArmWarning(rig, arm_attempt, "io_device_write_failed");
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// An operator Stop of the robot had `tool_move` before the failure came, so no
// motion was stopped for it. `arm_move` fails in its place at once; Resume
// recovers the stopped operation and goes on with the Fallback's motion, never
// with `tool_move`.
TEST(LateAnswers, ALateFailureUnderAnOperatorStopKeepsTheStoppedMotionFromGoingOn) {
  auto options = LateRigOptions();
  options.builtin_all = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  const std::uint64_t tool = rig.Submit("tool_move");
  const std::set<std::string> held{"tool_move", "free_move"};
  rig.Scope(held, {"tool_move"}, 2U);
  rig.Assessment(tool, "stopped", "ordinary_operator_stop");
  rig.Result(tool, {{"outcome", Text("interrupted")}});
  rig.Scope(held, {}, 2U);
  ASSERT_NE(rig.Hold("tool_move"), nullptr);

  LateTriggerAnswer(rig, arm, "failed");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.Submits("free_move"), 0U);  // held
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
  rig.AnswerAttention();
  const auto recoveries = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(recoveries.size(), 1U);
  rig.Result(recoveries.front()->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  const auto releases = rig.Sent("release_program_selection");
  ASSERT_EQ(releases.size(), 1U);
  rig.engine.Answer(releases.front()->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  EXPECT_EQ(rig.Submits("free_move"), 1U);
}

// The failure comes when the motion it belonged to has ended and a Parallel
// after it runs: no motion was stopped for it, and the tree ends the whole
// Parallel, both its motions, as a parent does.
TEST(LateAnswers, ALateFailureEndsAParallelThatRunsAfterItsMotion) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kThenParallel;
  options.free_move = true;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  LateTriggerAnswer(rig, arm, "failed");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  ASSERT_EQ(rig.Sent("cancel").size(), 2U);
  for (std::size_t i = 0U; i < 2U; ++i)
    rig.Result(SentAt(rig, "cancel", i)->request_id, {{"outcome", Text("cancelling")}});
  for (const auto *node : {"tool_move", "free_move"}) {
    rig.Result(rig.Submit(node), {{"outcome", Text("interrupted")}});
    rig.SettleInterrupted(node);
    EXPECT_EQ(OutcomesOf(rig, node), std::vector<std::string>{"interrupted"});
  }
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
}

// A late failure ends its own branch first. Only a failure propagated to
// Parallel ends its sibling. A held cause leaves that sibling running.
void CheckLateFailureBesideMotion(const bool pause) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kBesideMotion;
  options.free_move = true;
  if (pause) options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  const std::uint64_t free = rig.Submit("free_move");
  rig.Result(arm, FiredUnanswered());
  const std::uint64_t tool = rig.Submit("tool_move");
  ASSERT_NE(tool, 0U);
  LateTriggerAnswer(rig, arm, "failed");
  ASSERT_EQ(rig.Sent("cancel").size(), 1U);
  EXPECT_EQ(Member(rig.Sent("cancel").front()->members, "target_request_id"),
            IntegerValue(static_cast<std::int64_t>(tool)));
  rig.Result(SentAt(rig, "cancel", 0)->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(tool, {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  EXPECT_EQ(rig.owner->NodeStatuses().at("free_move"), "running");
  if (pause) {
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
    EXPECT_EQ(rig.Sent("cancel").size(), 1U);
    return;
  }
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  ASSERT_EQ(rig.Sent("cancel").size(), 2U);
  const auto *cancel = SentAt(rig, "cancel", 1);
  EXPECT_EQ(Member(cancel->members, "target_request_id"), IntegerValue(static_cast<std::int64_t>(free)));
  rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(free, {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("free_move");
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
}

TEST(LateAnswers, ALateFailureLeavesTheMotionOfAnotherBranchRunningWhileHeld) {
  CheckLateFailureBesideMotion(true);
}

TEST(LateAnswers, ALateFailurePropagatedToParallelEndsTheOtherBranch) {
  CheckLateFailureBesideMotion(false);
}

TEST(MotionWarnings, PausedLateFailureWarnsOnlyForTheCausingAttempt) {
  auto options = LateRigOptions();
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  const auto tool = rig.Submit("tool_move");
  const auto *record = AttemptOf(rig, "arm_move");
  ASSERT_NE(record, nullptr);
  const CanonicalValue arm_attempt = Member(record->as_object(), "node_attempt_id");
  LateTriggerAnswer(rig, arm, "failed", tool);
  rig.Result(tool, StoppedBy(rig, "arm_move"));
  EXPECT_EQ(rig.owner->state(), RunState::kInterventionRequired);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), std::vector<std::string>{"stopped_by_earlier_failure"});
  EXPECT_EQ(rig.Submits("free_move"), 0U);
  ExpectOnlyArmWarning(rig, arm_attempt, "motion_trigger_write_failed");
}

// D33, model §2.5 (only effects sent and the robot's position differ): a
// late failure across a loop boundary fails its cause with the Retry's count
// as it stood when the cause ran. Retry(2) over [arm_move, tool_move]: the
// first pass's `tool_move` fails (count 1); in the second pass `arm_move`'s
// first attempt's trigger fails late and stops its second attempt. As if
// blocking, that failure was the first pass's: the Retry has one try left,
// and `arm_move` runs a third time (with the count at 1 it would fail).
TEST(LateAnswers, ALateFailureAcrossARetryBoundaryCountsAsTheCausesPass) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kRetrySequence;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t first = rig.Submit("arm_move");
  rig.Result(first, FiredUnanswered());
  const Object first_attempt = StoppedBy(rig, "arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("failed")},
                                       {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})}});
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  const std::uint64_t second = rig.Submit("arm_move");
  LateTriggerAnswer(rig, first, "failed", second);
  rig.Result(second, first_attempt);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "running");
  EXPECT_EQ(rig.Submits("arm_move"), 3U);
  EXPECT_NE(rig.owner->state(), RunState::kFailed);
}

// OD-621 (1): a trigger of `arm_move` fails after `arm_move` ended and with
// no motion of its own stopped for it (F16 names none) while `tool_move`
// runs. D33 at once: the tree ends `tool_move` as a parent does (its
// cancel), `arm_move` fails in its place, the Sequence fails and the
// Fallback takes `free_move`.
TEST(LateAnswers, ALateFailureWithNoMotionStoppedEndsTheRunningNodeAndFailsTheCause) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  const std::uint64_t tool = rig.Submit("tool_move");
  LateTriggerAnswer(rig, arm, "failed");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  ASSERT_EQ(rig.Sent("cancel").size(), 1U);  // tool_move, ended by its parent
  rig.Result(SentAt(rig, "cancel", 0)->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(tool, {{"outcome", Text("interrupted")}});
  // An ended motion ends once the Kernel's assessment of its stopped
  // operation decides its close (FinishInterruption), as every parent end.
  rig.SettleInterrupted("tool_move");
  EXPECT_EQ(OutcomesOf(rig, "tool_move"), std::vector<std::string>{"interrupted"});
  EXPECT_EQ(OutcomesOf(rig, "arm_move"), std::vector<std::string>{"succeeded"});
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  const auto *record = AttemptOf(rig, "arm_move");
  ASSERT_NE(record, nullptr);
  ExpectOnlyArmWarning(rig, Member(record->as_object(), "node_attempt_id"), "motion_trigger_write_failed");
}

// The parent already took the first child's failure. A later write failure
// completes History but must not end the Fallback's next child.
TEST(LateAnswers, AFailedOrInterruptedMotionDoesNotRestartItsFallback) {
  for (const auto *outcome : {"failed", "interrupted"}) {
    SCOPED_TRACE(outcome);
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
    const auto arm = rig.Submit("arm_move");
    rig.Result(arm, FiredUnanswered(outcome));
    ASSERT_EQ(rig.Submits("free_move"), 1U);
    const auto next = rig.Submit("free_move");
    LateTriggerAnswer(rig, arm, "failed");
    ASSERT_EQ(rig.records.trigger_answers.size(), 1U);
    EXPECT_EQ(Member(rig.records.trigger_answers.front().as_object(), "outcome"), Text("failed"));
    EXPECT_TRUE(rig.Sent("cancel").empty());
    rig.Result(next, {{"outcome", Text("succeeded")}});
    EXPECT_EQ(rig.Submits("free_move"), 1U);
    EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
  }
}

// A Halt lets the owner receive the motion result and both trigger facts
// before the tree takes another step. Each delivery advances the event
// loop, but the tree judges the successful pass at Execute.
TEST(LateAnswers, AFailureInTheResultsTurnSurvivesUntilTheMotionIsDecided) {
  for (const bool history : {false, true}) {
    SCOPED_TRACE(history);
    auto options = LateRigOptions();
    options.history = history;
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
    const auto arm = rig.Submit("arm_move");
    rig.Scope(std::set<std::string>(rig.nodes.begin(), rig.nodes.end()), {}, 2U, "halt");
    ASSERT_TRUE(rig.run->halted());
    rig.Arrive(arm, FiredUnanswered());
    LateTriggerAnswer(rig, arm, "failed");
    EXPECT_EQ(rig.Submits("tool_move"), 0U);
    EXPECT_EQ(rig.Submits("free_move"), 0U);
    rig.Scope({}, {}, 3U, "none");
    ASSERT_FALSE(rig.run->halted());
    EXPECT_EQ(rig.Submits("tool_move"), 0U);
    ASSERT_EQ(rig.Submits("free_move"), 1U);
    rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
    EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
  }
}

void FailHeldTriggerAndResume(OwnerRig &rig) {
  const auto arm = rig.Submit("arm_move");
  const std::set<std::string> held(rig.nodes.begin(), rig.nodes.end());
  rig.Scope(held, {"arm_move"}, 2U);
  rig.Assessment(arm, "stopped", "ordinary_operator_stop");
  auto stopped = FiredUnanswered("interrupted");
  stopped.emplace_back("travelled", Obj({{"distance_m", Num(0.2)}, {"time_s", Num(0.5)}}));
  rig.Result(arm, std::move(stopped));
  rig.Scope(held, {}, 2U);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  LateTriggerAnswer(rig, arm, "failed");
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_EQ(rig.Submits("free_move"), 0U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(SentAt(rig, "apply_operation_recovery")->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.engine.Answer(SentAt(rig, "release_program_selection")->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
}

// An operator-held interruption has not yet been given to the parent.
// Resume must not continue an arm move whose output was never set.
TEST(LateAnswers, AFailedTriggerWhileHeldSendsResumeToTheFallback) {
  auto options = LateRigOptions();
  options.builtin_all = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  ASSERT_NO_FATAL_FAILURE(FailHeldTriggerAndResume(rig));
  EXPECT_EQ(rig.Submits("arm_move"), 1U);
  EXPECT_EQ(rig.Submits("tool_move"), 0U);
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
}

// Two writes fail on the same successful pass. Each owes a late failure,
// but only the first one can send the tree down the fallback branch.
TEST(LateAnswers, TwoFailedWritesRewindOnceAndBothLateFailuresAreOwed) {
  for (const bool both_answers_first : {false, true}) {
    SCOPED_TRACE(both_answers_first);
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
    const auto arm = rig.Submit("arm_move");
    rig.Result(arm, {{"outcome", Text("succeeded")},
                     {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}}),
                                       Obj({{"index", IntegerValue(1)}, {"fired", CanonicalValue(true)}})})}});
    const auto tool = rig.Submit("tool_move");
    const auto answer = [&](const std::int64_t index, const bool failure) {
      const Object subject{{"request_id", IntegerValue(static_cast<std::int64_t>(arm))}, {"index", IntegerValue(index)}};
      if (failure)
        PostFact(rig.engine, "late_failure", subject, {{"error", TriggerWriteFailed()}, {"stopped_request_id", IntegerValue(0)}});
      else
        PostFact(rig.engine, "trigger_result", subject, {{"outcome", Text("failed")}, {"error", TriggerWriteFailed()}});
      rig.engine.Settle();
    };
    answer(0, false);
    if (both_answers_first) answer(1, false);
    answer(0, true);
    ASSERT_EQ(rig.Sent("cancel").size(), 1U);
    rig.Result(SentAt(rig, "cancel")->request_id, {{"outcome", Text("cancelling")}});
    rig.Result(tool, {{"outcome", Text("interrupted")}});
    rig.SettleInterrupted("tool_move");
    ASSERT_EQ(rig.Submits("free_move"), 1U);
    if (both_answers_first) {
      rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
      EXPECT_FALSE(rig.sink.ended.has_value());
      answer(1, true);
    } else {
      answer(1, false);
      answer(1, true);
      EXPECT_EQ(rig.Sent("cancel").size(), 1U);
      rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
    }
    EXPECT_EQ(rig.records.trigger_answers.size(), 2U);
    EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
  }
}

/// Trigger 0 fired and its write is known to have failed when the result goes.
[[nodiscard]] CanonicalValue FailedTriggers() {
  return Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(true)}, {"outcome", Text("failed")},
                   {"error", TriggerWriteFailed()}})});
}

// The motion's own result lists the trigger's write as failed already, so no
// answer follows it, but the late failure does (the motion had ended when the
// write failed): it fails `arm_move` in its place.
TEST(LateAnswers, AWriteListedAsFailedStillFailsItsMotionWhenItsLateFailureFollows) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, LateRigOptions());
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, {{"outcome", Text("succeeded")}, {"triggers", FailedTriggers()}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
  ASSERT_EQ(rig.Submits("tool_move"), 1U);
  PostFact(rig.engine, "late_failure",
           {{"request_id", IntegerValue(static_cast<std::int64_t>(arm))}, {"index", IntegerValue(0)}},
           {{"error", TriggerWriteFailed()}, {"stopped_request_id", IntegerValue(0)}});
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.Sent("cancel").size(), 1U);  // tool_move, ended by its parent
  EXPECT_TRUE(rig.records.trigger_answers.empty());
}

// The motion was stopped for its own trigger: the late failure came before
// the result, and nothing follows it. The run ends without waiting.
TEST(LateAnswers, AMotionStoppedForItsOwnTriggerOwesNothingAfterItsResult) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kSequence;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Accept(arm);
  const auto request = IntegerValue(static_cast<std::int64_t>(arm));
  PostFact(rig.engine, "late_failure", {{"request_id", request}, {"index", IntegerValue(0)}},
           {{"error", TriggerWriteFailed()}, {"stopped_request_id", request}});
  rig.engine.Settle();
  const auto attempt = static_cast<std::int64_t>(rig.engine.host.Find(arm)->node->node_attempt_id);
  rig.Result(arm, {{"outcome", Text("stopped_by_earlier_failure")},
                   {"triggers", FailedTriggers()},
                   {"caused_by", Obj({{"node_instance_id", Text("arm_move")}, {"node_attempt_id", IntegerValue(attempt)}})}});
  EXPECT_EQ(OutcomesOf(rig, "arm_move"), std::vector<std::string>{"stopped_by_earlier_failure"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.Submits("tool_move"), 0U);
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kFailed));
}

// OD-621 (2): the cause ran in a Parallel that has joined since. The
// motion after the Parallel is stopped for it; the Parallel fails (its own
// policy: a child's failure fails it), and with it the root Sequence.
TEST(LateAnswers, ALateFailureInsideAJoinedParallelFailsTheParallel) {
  OwnerRigOptions options;
  options.free_move = true;
  options.nested = true;  // Sequence root [Parallel pair (arm_move, tool_move), free_move]
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.Submits("free_move"), 1U);
  const std::uint64_t free = rig.Submit("free_move");
  LateTriggerAnswer(rig, arm, "failed", free);
  rig.Result(free, StoppedBy(rig, "arm_move"));
  EXPECT_EQ(OutcomesOf(rig, "free_move"), std::vector<std::string>{"stopped_by_earlier_failure"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
}

// OD-621 (3): the tree ended while a trigger answer is still owed: the run
// waits for it (no timer), then ends; a late failure then fails the run.
TEST(LateAnswers, TheRunEndsOnlyOnceItsOwedAnswersArrived) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kSequence;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_FALSE(rig.sink.ended.has_value());
  LateTriggerAnswer(rig, arm, "succeeded");
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
}

TEST(LateAnswers, ALateFailureWhileTheRunWaitsForItsAnswersFailsTheRun) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kSequence;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Result(arm, FiredUnanswered());
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_FALSE(rig.sink.ended.has_value());
  LateTriggerAnswer(rig, arm, "failed");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kFailed));
}

// --- A motion's triggers across a Stop and its Resume, on the execution host's
// real element tables: the test plays the Kernel's calls and the operator. ---

/// A trigger that sets `signal` at `distance_m` from the motion's start.
[[nodiscard]] CanonicalValue TriggerAt(const char *signal, const double distance_m) {
  return Obj({{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text(signal)}})},
              {"value", CanonicalValue(true)},
              {"point", Obj({{"from", Text("start")}, {"distance_m", Num(distance_m)}})}});
}

// The Retry decorator receives the held motion's failure. Its
// next pass starts a new execution, even though Resume releases the Stop.
TEST(LateAnswers, ARetryDecoratorStartsFreshAfterATriggerFailsWhileHeld) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kRetrySequence;
  options.builtin_all = true;
  options.arm_triggers = Arr({TriggerAt("early", 0.1)});
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.owner->SetPreparationFactory(*rig.rig.factory);
  ASSERT_NO_FATAL_FAILURE(FailHeldTriggerAndResume(rig));
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  EXPECT_EQ(rig.Submits("tool_move"), 0U);
  const auto &triggers = Member(SentAt(rig, "submit")->members, "triggers").as_array();
  ASSERT_EQ(triggers.size(), 1U);
  const auto &trigger = triggers.front().as_object();
  EXPECT_EQ(Member(trigger, "fired"), CanonicalValue(false));
  const auto &travelled = Member(trigger, "travelled").as_object();
  EXPECT_EQ(Member(travelled, "distance_m"), Num(0.0));
  EXPECT_EQ(Member(travelled, "time_s"), Num(0.0));
}

// A clean collision Stop closes its operation and resubmits the same node
// attempt. A trigger from the first submit still belongs to that attempt.
TEST(LateAnswers, AnAutomaticRetryKeepsTheFirstSubmitsTriggerUntilItsAnswer) {
  for (const bool history : {false, true}) {
    for (const bool early : {false, true}) {
      SCOPED_TRACE(history);
      SCOPED_TRACE(early);
      OwnerRigOptions options;
      options.tree = OwnerRigOptions::Tree::kSequence;
      options.history = history;
      options.arm_automatic_retry = true;
      options.arm_triggers = Arr({TriggerAt("early", 0.1)});
      OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
      const auto first = rig.Submit("arm_move");
      const auto id = IntegerValue(static_cast<std::int64_t>(first));
      const auto operation = Obj({{"operation_id", id}, {"operation_revision", IntegerValue(4)},
                                  {"state", Text("stopped")}, {"stop_event_id", IntegerValue(2)}});
      rig.Accept(first);
      PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
               {{"operation_id", id}, {"resident", CanonicalValue(true)}, {"operation", operation},
                {"recovery_assessment", Obj({{"recovery_class", Text("runtime_collision")},
                                             {"execution_state", Text("Stopped")},
                                             {"status", Text("retry_ready")},
                                             {"stop_event_id", IntegerValue(2)},
                                             {"eligible_close", CanonicalValue(true)},
                                             {"assessment_revision", IntegerValue(6)},
                                             {"control_command_epoch", IntegerValue(3)},
                                             {"execution_id", IntegerValue(19)},
                                             {"retry_eligibility", Obj({{"eligible", CanonicalValue(true)},
                                                                         {"cause", Text("collision_stop_nominal")},
                                                                         {"effect", Text("effect_observed")}})}})}});
      rig.engine.Settle();
      auto stopped = FiredUnanswered("interrupted");
      stopped.emplace_back("operation", operation);
      stopped.emplace_back("resident", CanonicalValue(true));
      rig.Result(first, std::move(stopped));
      ASSERT_EQ(rig.Sent("close_operation").size(), 1U);
      rig.Result(SentAt(rig, "close_operation")->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
      rig.AnswerAttention();
      ASSERT_EQ(rig.Submits("arm_move"), 2U);
      if (early) LateTriggerAnswer(rig, first, "succeeded");
      rig.Result(rig.Submit("arm_move"),
                 {{"outcome", Text("succeeded")},
                  {"triggers", Arr({Obj({{"index", IntegerValue(0)}, {"fired", CanonicalValue(false)}})})}});
      rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
      if (!early) {
        EXPECT_FALSE(rig.sink.ended.has_value());
        LateTriggerAnswer(rig, first, "succeeded");
      }
      EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
      if (!history) continue;
      ASSERT_EQ(OutcomesOf(rig, "arm_move"), std::vector<std::string>{"succeeded"});
      const auto &attempt = AttemptOf(rig, "arm_move")->as_object();
      const auto &rows = Member(attempt, "triggers").as_array();
      ASSERT_EQ(rows.size(), 1U);
      EXPECT_EQ(Member(rows.front().as_object(), "fired"), CanonicalValue(true));
      const auto &outcome = Member(rows.front().as_object(), "outcome");
      if (early) {
        EXPECT_EQ(outcome, Text("succeeded"));
        EXPECT_TRUE(rig.records.trigger_answers.empty());
      } else {
        EXPECT_TRUE(outcome.is_null());
        ASSERT_EQ(rig.records.trigger_answers.size(), 1U);
        const auto &answer = rig.records.trigger_answers.front().as_object();
        const auto &facts = Member(answer, "facts").as_object();
        EXPECT_EQ(Member(facts, "node_attempt_id"), Member(attempt, "node_attempt_id"));
        EXPECT_EQ(Member(facts, "index"), CanonicalValue(0.0));
        EXPECT_EQ(Member(answer, "outcome"), Text("succeeded"));
      }
    }
  }
}

[[nodiscard]] bool AcceptedByHost(const RealHost &host, const std::uint64_t request) {
  return host.Position("accepted " + std::to_string(request)) >= 0;
}

// Stopped at 0.3 m of 0.5 m, after the first of two triggers: the resumed
// motion fires only the other one, at its distance from where the first
// Start began.
TEST(MotionTriggersRun, AResumedMotionFiresOnlyWhatIsLeft) {
  using Used = core::ExecutionTriggerPointUsed;
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kSequence;
  options.arm_triggers = Arr({TriggerAt("early", 0.1), TriggerAt("late", 0.4)});
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  RealHost host(rig.engine, 7U);
  host.carried = {"submit"};
  const std::uint64_t first = rig.Submit("arm_move");
  ASSERT_TRUE(host.Until([&] { return AcceptedByHost(host, first); }));
  const auto before = host.kernel.EffectsOf(1U);
  ASSERT_TRUE(before);
  ASSERT_EQ(before->ResolveTriggers({{0.0, 1.0}, {0.0, 0.5}, std::nullopt}).count, 2U);
  before->OnTriggerDue({0U, Used::kPoint, 700, false});
  ASSERT_TRUE(host.Until([&] { return host.kernel.Writes().size() == 1U; }));

  // The operator stops the motion.
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  before->OnMotionEnded(0.6);
  host.kernel.End(1U, core::OperationStateKind::kStopped, core::StopEventId(3U));
  ASSERT_TRUE(host.Until([&] { return host.Position("result " + std::to_string(first)) >= 0; }));
  rig.no_accepted_owed.insert(first);  // the host sent it
  rig.operation_ids[first] = 1U;
  rig.Assessment(first, "stopped", "ordinary_operator_stop");
  rig.Scope({"arm_move"}, {}, 2U);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");

  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  rig.AnswerAttention();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.engine.Answer(SentAt(rig, "release_program_selection", 0)->request_id);
  rig.engine.Settle();
  rig.Scope({}, {}, 3U);
  ASSERT_EQ(rig.Submits("arm_move"), 2U);

  const std::uint64_t second = rig.Submit("arm_move");
  ASSERT_TRUE(host.Until([&] { return AcceptedByHost(host, second); }));
  const auto after = host.kernel.EffectsOf(2U);
  ASSERT_TRUE(after);
  const auto left = after->ResolveTriggers({{0.0, 1.0}, {0.0, 0.2}, std::nullopt});
  ASSERT_EQ(left.count, 1U);
  EXPECT_EQ(left.points[0].index, 1U);
  EXPECT_NEAR(left.points[0].path_s, 0.5, 1e-9);  // 0.4 m from the first start
  after->OnTriggerDue({1U, Used::kPoint, 900, false});
  after->OnMotionEnded(1.0);
  host.kernel.End(2U, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(host.Until([&] { return rig.Submits("tool_move") == 1U && host.kernel.Writes().size() == 2U; }));
  EXPECT_EQ(host.kernel.Writes(), (std::vector<std::string>{"plc/early", "plc/late"}));
}

// D: the O5 attention check is made again on Resume, before the release.
TEST(Selections, AResumeChecksMotionAttentionBeforeItsRelease) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id);
  rig.engine.Settle();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
}

TEST(Selections, AResumeWhoseAttentionCheckIsRefusedReleasesNothing) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id, false);
  rig.engine.Settle();
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "test_refused");
}

// B (D23, S2.2): an operator write's reply waits for its frames' answers;
// the owner is the store's OwnerFrameSender and hands each answer back to
// the publisher. The loop never waits: the reply goes with the last answer.
TEST(OperatorWrite, TheReplyWaitsForThePublicationFramesAnswers) {
  OwnerRig rig;
  RecordingEvents events;
  ValuePublisher publisher(RunScope(), 1U, rig.owner.get());  // outlives the store
  auto opened = ValueStore::Open(Program({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}), RunId{7},
                                 nullptr, {}, &events, rig.owner.get());
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ValueStore>>(opened));
  auto store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  rig.owner->AttachStore(*store);
  ASSERT_FALSE(store->Subscribe({"count"}, publisher).has_value());
  const std::size_t baseline = rig.engine.host.sent.size() - 1U;  // the baseline frame
  // value_test_support.hpp `Accepted()`'s reply.
  const Object accepted{{"status", Text("accepted")}, {"program_binding_id", Text("binding-1")},
                        {"source_epoch", Text("epoch-1")}, {"accepted_sequence", Text("1")}};
  rig.Result(rig.engine.host.sent[baseline].request_id, accepted);
  ASSERT_EQ(publisher.state(), PublisherState::kInstalled);
  rig.Command(1U, "write_runtime_blackboard", {{"key", Text("count")}, {"value", Int(3)}});
  EXPECT_FALSE(rig.progress.ended.contains(1U));  // accepted, publishing
  ASSERT_EQ(rig.engine.host.sent.size(), baseline + 2U);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(3));  // committed at once (OD-406)
  rig.Result(rig.engine.host.sent.back().request_id, accepted);
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  rig.owner->AttachStore(*rig.rig.store);  // the store above goes first
}

// S1.6's F7 `grasp_lost` (subject {kind, target {component_id,
// command_target_id}}, value {object, sequence}): the captured key is set
// once per loss, in arrival order (OD-422 (2), D38).
TEST(SystemValues, AGraspLossSetsItsCapturedKeyOncePerLoss) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {{"arm/gripper", "part_lost"}});
  const auto post = [&](const std::int64_t sequence) {
    PostFact(rig.engine, "system_value",
                        {{"kind", Text("grasp_lost")},
                         {"target", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("gripper")}})}},
                        {{"object", Text("part")},
                         // GraspLostValue.sequence is a string (l1_values.fbs).
                         {"sequence", Text(std::to_string(sequence))}});
    rig.engine.Settle();
  };
  post(1);
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("part_lost")), CanonicalValue(true));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("part_lost", CanonicalValue(false), OperatorOrigin())));
  post(1);  // the same loss again: not written twice
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("part_lost")), CanonicalValue(false));
  post(2);
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("part_lost")), CanonicalValue(true));
}

// F7 `io_anomaly` (subject {kind, target {component_id}}, value {the three
// counters}): the Program's read-only keys follow every change, in arrival
// order.
TEST(SystemValues, AnIoDevicesCountersAreMirroredIntoItsDeclaredKeys) {
  OwnerRigOptions options;
  options.io_anomaly_device = "plc_io";
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto read = [&](const std::string_view name) {
    return rig.rig.store->Read(IoAnomalyKey("plc_io", name));
  };
  const auto post = [&](const std::int64_t rejected) {
    Object value{{"output_overwritten", IntegerValue(0)},
                 {"wrong_io_seq_number", IntegerValue(rejected)},
                 {"output_externally_set", IntegerValue(0)}};
    PostFact(rig.engine, "system_value",
             {{"kind", Text("io_anomaly")}, {"target", Obj({{"component_id", Text("plc_io")}})}}, std::move(value));
    rig.engine.Settle();
  };
  post(2);
  EXPECT_EQ(std::get<CanonicalValue>(read("wrong_io_seq_number")), IntegerValue(2));
  EXPECT_EQ(std::get<CanonicalValue>(read("output_overwritten")), IntegerValue(0));
  post(3);
  EXPECT_EQ(std::get<CanonicalValue>(read("wrong_io_seq_number")), IntegerValue(3));
  // The run-open reset: zero again.
  post(0);
  EXPECT_EQ(std::get<CanonicalValue>(read("wrong_io_seq_number")), IntegerValue(0));
  // The operator cannot write a system-owned key.
  EXPECT_TRUE(std::holds_alternative<TypedError>(rig.rig.store->WriteInput(
      IoAnomalyKey("plc_io", "wrong_io_seq_number"), IntegerValue(7), OperatorOrigin())));
}

TEST(HeldTime, TheHoldScopeCountsProgramTimeWhileHeld) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  rig.engine.clock.Advance(3 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 3 * kSecond);
  rig.Scope({}, {}, 3U);
  rig.engine.clock.Advance(kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("arm_move"), 3 * kSecond);
  EXPECT_EQ(rig.owner->HeldNanoseconds("tool_move"), 0);
}

// --- Reproductions: the dual-robot "Stopping" defect class (L4627, L4808,
// L4926, L7665): after a Stop of every group, each robot's node is
// recorded and neither group stays "stopping" once the facts settled. ---

TEST(Reproductions, AfterAStopOfAllGroupsNeitherRobotStaysStopping) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move", "tool_move"}, 2U);
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.Hold("tool_move"), nullptr);
  for (const auto &[group, row] : rig.owner->Groups())
    EXPECT_EQ(row.state, "held") << group;
}

TEST(Reproductions, TheSecondRobotsFactsArrivingFirstAreRecordedAsWell) {
  OwnerRig rig;
  rig.Scope({"arm_move", "tool_move"}, {"arm_move", "tool_move"}, 2U);
  rig.Assessment(rig.Submit("tool_move"), "stopped", "ordinary_operator_stop");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move", "tool_move"}, {"arm_move"}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.Hold("tool_move"), nullptr);
}

TEST(Reproductions, ADormantRunStillRecordsItsStops) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");  // dormant
  rig.Scope({"arm_move"}, {}, 2U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  EXPECT_NE(rig.Hold("arm_move"), nullptr);  // OnEvent sees facts while dormant
}

// L7665 test_own_groups_pause_settles_the_other_groups_node_on_its_first_tick.
TEST(Reproductions, OwnGroupsPauseSettlesTheOtherGroupsNodeOnItsFirstFacts) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  rig.Scope({"arm_move", "tool_move"}, {"arm_move"}, 3U);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  EXPECT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_EQ(rig.owner->Groups().at("arm").state, "stopping");
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);
  EXPECT_EQ(rig.owner->Groups().at("arm").state, "held");
}

// --- B's outcome table, the 20 retired-newcomer cases (motion.json
// `{in_flight,stopping}-{all,arm,tools}-retired:{effect_settled,no_effect}`;
// owner_tasks.json `interrupt-{in_flight,stopping}-{all,tools}-retired:*`).
// Base: the newcomer the Stop ended and the Kernel retired, every terminal
// fact no_effect or effect_settled, is held before admission while held
// (B `stopped_unstarted`); the run succeeds after Resume. The host now
// carries `resident` in the motion result and the operation's last F4. ---

struct RetiredCase {
  std::string table;   // motion | interrupt
  std::string timing;  // in_flight | stopping
  std::string scope;   // all | arm | tools
  std::string effect;  // effect_settled | no_effect
};

[[nodiscard]] std::vector<RetiredCase> RetiredCases() {
  std::vector<RetiredCase> cases;
  for (const char *timing : {"in_flight", "stopping"})
    for (const char *effect : {"effect_settled", "no_effect"}) {
      for (const char *scope : {"all", "arm", "tools"})
        cases.push_back({"motion", timing, scope, effect});
      for (const char *scope : {"all", "tools"})
        cases.push_back({"interrupt", timing, scope, effect});
    }
  return cases;
}

TEST(OutcomeTableRetired, ARetiredNewcomerIsHeldBeforeAdmissionAndTheRunSucceedsAfterResume) {
  const auto cases = RetiredCases();
  ASSERT_EQ(cases.size(), 20U);
  for (const auto &c : cases) {
    SCOPED_TRACE(c.table + "-" + c.timing + "-" + c.scope + "-retired:" + c.effect);
    OwnerRig rig(RecoveryPolicy::kFail, false, {}, c.table == "interrupt");
    std::set<std::string> stopped;
    if (c.scope != "tools")
      stopped.insert("arm_move");
    if (c.scope != "arm")
      stopped.insert("tool_move");
    // The retired newcomer: in the motion table every stopped node; in the
    // interrupt table tool_kind (the arm keeps the motion table's ordinary
    // operator Stop).
    const auto retired = [&](const std::string &node) {
      return c.table == "motion" || node == "tool_move";
    };
    if (c.timing == "stopping") {
      rig.Scope(stopped, stopped, 2U);
      for (const auto &node : stopped)
        rig.Assessment(rig.Submit(node), "stopping", "unknown_fault", true);
    }
    rig.Scope(stopped, {}, 2U);
    for (const auto &node : stopped) {
      if (retired(node)) {
        // The Kernel retired the newcomer as the Stop ended it: its last F4.
        rig.Assessment(rig.Submit(node), "stopped", "unknown_fault", false, 3, c.effect, "", false);
        rig.Result(rig.Submit(node), {{"outcome", Text("interrupted")},
                                      {"resident", CanonicalValue(false)},
                                      {"operation", Obj({{"state", Text("stopped")},
                                                         {"stop_event_id", IntegerValue(3)},
                                                         {"operation_revision", IntegerValue(2)},
                                                         {"participants", CanonicalValue(CanonicalValue::Array{Obj(
                                                             {{"state", Text("stopped")},
                                                              {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                                                              {"terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                                                     {"effect", Text(c.effect)}})}})})}})}});
      } else {
        rig.Assessment(rig.Submit(node), "stopped", "ordinary_operator_stop");
        rig.Result(rig.Submit(node), {{"outcome", Text("interrupted")}});
      }
    }
    for (const auto &node : stopped) {
      const auto *hold = rig.Hold(node);
      ASSERT_NE(hold, nullptr) << node;
      EXPECT_EQ(rig.owner->NodeStatuses().at(node), "held") << node;
      if (retired(node)) {
        EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldAdmission) << node;
      }
    }
    for (const auto &node : kNodes)
      if (!stopped.contains(node)) {
        EXPECT_EQ(rig.owner->NodeStatuses().at(node), "running") << node;
        rig.Result(rig.Submit(node), {{"outcome", Text("succeeded")}});
      }
    rig.Command(1U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
    rig.AnswerAttention();
    std::size_t expected_recoveries = 0U;
    for (const auto &node : stopped)
      if (!retired(node))
        ++expected_recoveries;
    const auto recoveries = rig.Sent("apply_operation_recovery");
    ASSERT_EQ(recoveries.size(), expected_recoveries);
    for (const auto *rec : recoveries)
      rig.Result(rec->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    const auto releases = rig.Sent("release_program_selection");
    ASSERT_EQ(releases.size(), 1U);
    rig.engine.Answer(releases[0]->request_id);
    rig.engine.Settle();
    rig.Scope({}, {}, 3U);
    for (const auto &node : stopped)
      rig.Result(rig.Submit(node), {{"outcome", Text("succeeded")}});
    EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  }
}

// --- The seeded harness (test_program_run_owner.py L5059-5271; plan §5
// row 2): 400 seeded cases of scope x recovery class x cleanup x the
// arrival order of the facts. Invariants: every stopped node's outcome is
// recorded exactly once; held groups never advance; Resume is accepted; the
// run completes. ---

TEST(SeededHarness, EveryOutcomeIsRecordedHeldGroupsNeverAdvanceResumeIsAcceptedTheRunCompletes) {
  const std::vector<std::set<std::string>> scopes{{"arm_move"}, {"tool_move"}, {"arm_move", "tool_move"}};
  for (std::uint32_t seed = 1U; seed <= 400U; ++seed) {
    SCOPED_TRACE(seed);
    std::mt19937 random(seed);
    OwnerRig rig;
    const auto &stopped = scopes[random() % scopes.size()];
    const bool pending = random() % 2U == 0U;
    const std::uint64_t revision = 2U;
    // The facts of the Stop, in a random arrival order that keeps R1 per
    // request (facts before the result) and the scope first (R3).
    rig.Scope(stopped, stopped, revision);
    struct Arrival {
      std::string node;
      int kind;  // 0: F4, 1: result
    };
    std::vector<Arrival> arrivals;
    for (const auto &node : stopped) {
      arrivals.push_back({node, 0});
      arrivals.push_back({node, 1});
    }
    std::shuffle(arrivals.begin(), arrivals.end(), random);
    std::map<std::string, bool> assessed;
    std::vector<Arrival> ordered;
    for (const auto &arrival : arrivals)  // a result waits for its F4 (R1)
      if (arrival.kind == 0 || assessed[arrival.node]) {
        ordered.push_back(arrival);
        assessed[arrival.node] = true;
      }
    for (const auto &node : stopped)
      if (std::none_of(ordered.begin(), ordered.end(),
                       [&](const Arrival &a) { return a.node == node && a.kind == 1; }))
        ordered.push_back({node, 1});
    for (const auto &arrival : ordered) {
      if (arrival.kind == 0)
        rig.Assessment(rig.Submit(arrival.node), "stopped", "ordinary_operator_stop", pending);
      else
        rig.Result(rig.Submit(arrival.node), {{"outcome", Text("interrupted")}});
    }
    rig.Scope(stopped, {}, revision);
    for (const auto &node : stopped)
      ASSERT_EQ(rig.Hold(node) == nullptr, pending) << node;
    // The others finish; held groups never advance.
    for (const auto &node : kNodes)
      if (!stopped.contains(node))
        rig.Result(rig.Submit(node), {{"outcome", Text("succeeded")}});
    for (const auto &node : stopped)
      ASSERT_EQ(rig.Submits(node), 1U) << node;
    // Resume of every stopped group, accepted (waiting first when pending).
    rig.Command(1U, "resume_motion",
              {{"group_id", Text("all")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd02")}});
    if (pending) {
      ASSERT_FALSE(rig.progress.steps[1U].empty());
      ASSERT_EQ(rig.progress.steps[1U].front(), std::string(kWaitingForStopToSettle));
      for (const auto &node : stopped)
        rig.Assessment(rig.Submit(node), "stopped", "ordinary_operator_stop", false);
    }
    ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), stopped.size());
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), stopped.size());
    for (const auto *rec : rig.Sent("apply_operation_recovery"))
      rig.Result(rec->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    const auto releases = rig.Sent("release_program_selection");
    ASSERT_EQ(releases.size(), 1U);
    rig.engine.Answer(releases[0]->request_id);
    rig.engine.Settle();
    ASSERT_TRUE(rig.progress.ended.contains(1U));
    ASSERT_FALSE(rig.progress.ended[1U].has_value());
    rig.Scope({}, {}, revision + 1U);
    for (const auto &node : stopped) {
      ASSERT_EQ(rig.Submits(node), 2U) << node;  // replanned from the stopped state
      rig.Result(rig.Submit(node), {{"outcome", Text("succeeded")}});
    }
    ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
    // The holds ended with the Resume; nothing was recorded again.
    for (const auto &node : stopped) {
      EXPECT_EQ(rig.Hold(node), nullptr) << node;
      EXPECT_EQ(rig.owner->NodeStatuses().at(node), "succeeded") << node;
    }
  }
}

// --- S2.7 A: the run status v8 and the runtime controls. ---

[[nodiscard]] bool Has(const Object &object, const std::string_view name) {
  return std::any_of(object.begin(), object.end(), [name](const auto &member) { return member.first == name; });
}

// The node statuses are run status v6's set (manyforge_headless_api/
// service.py:2348-2356, programRuntime.ts:676-683), not the engine's names;
// `node_status_revision` moves with them; no look-ahead yet (part B).
TEST(RunStatus, TheNodeStatusesAreRunStatusV6sNames) {
  OwnerRig rig;
  const Object first = rig.owner->StatusObject();
  EXPECT_EQ(Member(Member(first, "node_statuses").as_object(), "arm_move"), Text("running"));
  EXPECT_EQ(Member(first, "tree_status"), Text("running"));
  EXPECT_EQ(Member(first, "look_ahead"), CanonicalValue(CanonicalValue::Array{}));
  EXPECT_EQ(Member(first, "motion_marks"), CanonicalValue(Object{}));
  EXPECT_TRUE(Member(first, "run_end").is_null());
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  rig.OperatorStop({"arm_move"}, 2U);
  ASSERT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  ASSERT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  const Object later = rig.owner->StatusObject();
  const Object &statuses = Member(later, "node_statuses").as_object();
  EXPECT_EQ(Member(statuses, "tool_move"), Text("success"));
  EXPECT_EQ(Member(statuses, "arm_move"), Text("held"));
  EXPECT_GT(Member(later, "node_status_revision").as_number(), Member(first, "node_status_revision").as_number());
  const std::set<std::string> v6{"idle", "running", "stopping", "held", "success", "failure", "interrupted"};
  for (const auto &[node, status] : statuses)
    EXPECT_TRUE(v6.contains(status.as_string())) << node;
}

/// The runtime controls' row of one motion group.
[[nodiscard]] Object GroupRow(const OwnerRig &rig, const std::string &group) {
  const Object controls = rig.owner->RuntimeControlsObject();
  for (const auto &row : Member(Member(controls, "execution_selections").as_object(), "groups").as_array())
    if (Member(row.as_object(), "group_id") == Text(group))
      return row.as_object();
  return {};
}

TEST(RunStatus, ANewPendingAssessmentWithholdsResumeOnTheRecordedHold) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop", true, 3,
                 "effect_settled", "", std::nullopt, "stronger_authority_active");
  const auto arm = GroupRow(rig, "arm");
  EXPECT_EQ(Member(arm, "resume_allowed"), CanonicalValue(false));
  EXPECT_EQ(Member(arm, "resume_unavailable_reason"), Text("assessment_pending"));
}

TEST(RunStatus, ASecondOperatorStopBecomesResumableInEverySettlementOrder) {
  // After the first pending assessment, the final scope (S), settled
  // assessment (A) and submit result (R) can arrive on different turns.
  for (const std::string_view order : {"SAR", "SRA", "ASR", "ARS", "RSA", "RAS"}) {
    SCOPED_TRACE(std::string(order));
    OwnerRig rig;
    const auto first = rig.Submit("arm_move");
    rig.OperatorStop({"arm_move"}, 2U);
    ASSERT_EQ(Member(GroupRow(rig, "arm"), "resume_allowed"), CanonicalValue(true));
    rig.Command(1U, "resume_motion",
                {{"group_id", Text("arm")},
                 {"expected_hold_revision", IntegerValue(2)},
                 {"request_key", Text("0123456789abcdef0123456789abcd01")}});
    rig.AnswerAttention();
    ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
    rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
               {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
    ASSERT_EQ(rig.Sent("release_program_selection").size(), 1U);
    rig.engine.Answer(SentAt(rig, "release_program_selection", 0)->request_id);
    rig.engine.Settle();
    ASSERT_TRUE(rig.progress.ended.contains(1U));
    ASSERT_FALSE(rig.progress.ended[1U].has_value());
    rig.Scope({}, {}, 3U);
    ASSERT_EQ(rig.Submits("arm_move"), 2U);
    const auto second = rig.Submit("arm_move");
    ASSERT_NE(second, first);
    rig.Accept(second);
    rig.engine.Settle();

    rig.Scope({"arm_move"}, {"arm_move"}, 4U, "none", {}, {}, {}, 4);
    rig.Assessment(second, "stopped", "ordinary_operator_stop", true, 4);
    EXPECT_EQ(Member(GroupRow(rig, "arm"), "resume_allowed"), CanonicalValue(false));
    for (const char step : order) {
      if (step == 'S')
        rig.Scope({"arm_move"}, {}, 4U, "none", {}, {}, {}, 4);
      else if (step == 'A')
        rig.Assessment(second, "stopped", "ordinary_operator_stop", false, 4);
      else
        rig.Result(second, {{"outcome", Text("interrupted")}});
    }

    ASSERT_NE(rig.Hold("arm_move"), nullptr);
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
    const auto arm = GroupRow(rig, "arm");
    EXPECT_EQ(Member(arm, "state"), Text("held"));
    EXPECT_EQ(Member(arm, "resume_allowed"), CanonicalValue(true));
    EXPECT_TRUE(Member(arm, "resume_unavailable_reason").is_null());
    EXPECT_EQ(rig.Submits("arm_move"), 2U);
  }
}


// A group's row carries its own Kernel release block (F3
// `group_release_block_reasons`): an admission pending for the arm's node
// withholds the arm's and `all`'s Resume, never the tools' Resume.
TEST(RunStatus, AGroupsResumeIsWithheldOnlyByItsOwnReleaseBlock) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move", "tool_move"}, 2U);
  const auto index = [&rig](const std::string &node) {
    return IntegerValue(static_cast<std::int64_t>(
        std::find(rig.nodes.begin(), rig.nodes.end(), node) - rig.nodes.begin()));
  };
  const CanonicalValue pending = Text("program_run_admission_pending");
  PostFact(rig.engine,
      "run_scope", {{"program_run_id", IntegerValue(7)}},
      {{"scope", Obj({{"hold_revision", IntegerValue(2)},
                      {"held_node_indices", Arr({index("arm_move"), index("tool_move")})},
                      {"stopping_node_indices", Arr({})},
                      {"faulted_node_indices", Arr({})},
                      {"ready_node_indices", Arr({})},
                      {"program_held_nodes", Arr({})},
                      {"selection_release_block_reason", pending},
                      {"group_release_block_reasons",
                       Arr({Obj({{"group_id", Text("arm")}, {"reason", pending}}),
                            Obj({{"group_id", Text("tools")}, {"reason", CanonicalValue()}})})}})},
       {"program_run_hold", Obj({{"frozen", Text("none")}})},
       {"last_stop_event_id", CanonicalValue()}});
  rig.engine.Settle();
  const Object tools = GroupRow(rig, "tools");
  EXPECT_EQ(Member(tools, "state"), Text("held"));
  EXPECT_EQ(Member(tools, "resume_allowed"), CanonicalValue(true));
  EXPECT_TRUE(Member(tools, "resume_unavailable_reason").is_null());
  for (const char *group : {"arm", "all"}) {
    const Object row = GroupRow(rig, group);
    EXPECT_EQ(Member(row, "resume_allowed"), CanonicalValue(false)) << group;
    EXPECT_EQ(Member(row, "resume_unavailable_reason"), pending) << group;
  }
}

// OD-447 (live: Stop during planning, stopmatrix-stop-dispatch.json): from
// the Stop's acceptance (F3 holds the node, the Kernel no longer stopping)
// until its stopped operation is reported, the node is `stopping` and its
// group offers no Resume (typed reason); a Resume sent anyway waits as the
// visible step; the report makes the node `held` and the Resume goes on.
TEST(RunStatus, ANodeAStopIsEndingIsStoppingUntilItsStoppedOperationIsReported) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  EXPECT_EQ(Member(Member(rig.owner->StatusObject(), "node_statuses").as_object(), "arm_move"), Text("stopping"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "running");  // not held
  Object arm = GroupRow(rig, "arm");
  EXPECT_EQ(Member(arm, "state"), Text("stopping"));
  EXPECT_EQ(Member(arm, "resume_allowed"), CanonicalValue(false));
  EXPECT_EQ(Member(arm, "resume_unavailable_reason"), Text("selected_motion_is_stopping"));
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  EXPECT_EQ(rig.progress.steps[1U], std::vector<std::string>{std::string(kWaitingForStopToSettle)});
  EXPECT_TRUE(rig.Sent("check_program_node_motion_attention").empty());
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
  rig.Assessment(rig.Submit("arm_move"), "stopped", "ordinary_operator_stop");
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  arm = GroupRow(rig, "arm");
  EXPECT_EQ(Member(arm, "state"), Text("held"));
  EXPECT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);  // the Resume went on
}

// A move that only ends normally (on its own signal, or giving way to another
// motion) is shown as running, its groups too; a Stop that covers it shows
// `stopping` at once, with the same nodes stopping.
TEST(RunStatus, AMoveEndingNormallyIsShownRunningUntilAStopCoversIt) {
  OwnerRig rig;
  const auto ends = [&rig](const bool normally, const std::uint64_t revision) {
    rig.Scope({}, {"arm_move"}, revision, "none", {}, {}, {}, std::nullopt,
              normally ? std::set<std::string>{"arm_move"} : std::set<std::string>{});
  };
  const auto shows = [&rig](const std::string &shown) {
    EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), shown);
    EXPECT_EQ(Member(Member(rig.owner->StatusObject(), "node_statuses").as_object(), "arm_move"), Text(shown));
    EXPECT_EQ(rig.owner->Groups().at("arm").state, shown);
    for (const char *group : {"arm", "all"}) {
      const Object row = GroupRow(rig, group);
      EXPECT_EQ(Member(row, "state"), Text(shown)) << group;
      EXPECT_EQ(Member(row, "stop_allowed"), CanonicalValue(true)) << group;
      EXPECT_EQ(Member(row, "resume_allowed"), CanonicalValue(false)) << group;
    }
  };
  ends(true, 2U);
  shows("running");
  EXPECT_EQ(Member(GroupRow(rig, "arm"), "held_node_count"), IntegerValue(0));
  ends(false, 2U);
  shows("stopping");
}

// OD-447: a stopping node's own result ends `stopping` too (it completed
// before the Stop reached it): a waiting Resume goes on; the node shows its
// result, not `stopping`.
TEST(RunStatus, AStoppingNodesResultEndsItsStoppingAndWakesAWaitingResume) {
  OwnerRig rig;
  rig.Scope({"arm_move"}, {}, 2U);
  ASSERT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopping");
  rig.Command(1U, "resume_motion",
              {{"group_id", Text("arm")},
               {"expected_hold_revision", IntegerValue(2)},
               {"request_key", Text("0123456789abcdef0123456789abcd01")}});
  ASSERT_EQ(rig.progress.steps[1U], std::vector<std::string>{std::string(kWaitingForStopToSettle)});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "succeeded");
  EXPECT_NE(Member(GroupRow(rig, "arm"), "state"), Text("stopping"));
  EXPECT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);  // the Resume went on
}

// OD-447: a node held for Run (Ready) and a node whose policy is `continue`
// (its operation runs on) are not `stopping`.
TEST(RunStatus, ReadyAndContinueNodesAreNotStopping) {
  OwnerRigOptions options;
  options.continue_nodes = {"tool_move"};
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "none", {}, {}, {"arm_move"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "running");  // Ready: held for Run
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "running");  // `continue` runs on
}

// A failure hold's offer, the groups and the questions are where v6 and v11
// put them: in the runtime controls (runtime.py `_runtime_controls_projection`),
// never as run status members.
TEST(RunStatus, AFailureHoldsOfferIsInTheRuntimeControlsNotInTheRunStatus) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const Object controls = rig.owner->RuntimeControlsObject();
  const auto &holds = Member(controls, "recovery_offers").as_array();
  ASSERT_EQ(holds.size(), 1U);
  EXPECT_EQ(Member(holds[0].as_object(), "motion_group_ids"), Arr({Text("tools")}));
  EXPECT_EQ(Member(Member(controls, "recovery_offer").as_object(), "node_instance_id"), Text("tool_move"));
  const Object status = rig.owner->StatusObject();
  for (const char *moved : {"groups", "recovery_offers", "operator_questions", "hold_revision", "reason",
                            "program_run_id"})
    EXPECT_FALSE(Has(status, moved)) << moved;
  EXPECT_EQ(Member(Member(status, "node_statuses").as_object(), "tool_move"), Text("held"));
}

// F3's Halt cause is the status's `halt`; a halted run holds every
// selection and releases none (B `read_selection_controls`; the row rules of
// programRuntime.ts:1371-1385), the built-in `all` among them.
TEST(RunStatus, AHaltedRunShowsItsHaltAndHoldsEverySelection) {
  OwnerRig rig;
  PostFact(rig.engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                      {{"scope", Obj({{"hold_revision", IntegerValue(3)},
                                      {"held_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"stopping_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                      {"ready_node_indices", CanonicalValue(CanonicalValue::Array{})}})},
                       {"program_run_hold", Obj({{"frozen", Text("halt")},
                                                 {"frozen_kind", Text("halt")},
                                                 {"frozen_source_label", Text("pendant")}})}});
  rig.engine.Settle();
  ASSERT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "halt"),
            Obj({{"kind", Text("halt")}, {"source_label", Text("pendant")}}));
  const Object controls = rig.owner->RuntimeControlsObject();
  const Object &selections = Member(controls, "execution_selections").as_object();
  EXPECT_EQ(Member(selections, "hold_revision"), IntegerValue(3));
  EXPECT_EQ(Member(selections, "motion_held"), CanonicalValue(false));
  std::set<std::string> ids;
  for (const auto &group : Member(selections, "groups").as_array()) {
    const Object &row = group.as_object();
    ids.insert(Member(row, "group_id").as_string());
    EXPECT_EQ(Member(row, "state"), Text("held"));
    EXPECT_EQ(Member(row, "held_node_count"), Member(row, "node_count"));
    EXPECT_TRUE(Member(row, "ordinary_held_node_count").is_null());
    EXPECT_EQ(Member(row, "start_allowed"), CanonicalValue(false));
    EXPECT_EQ(Member(row, "resume_allowed"), CanonicalValue(false));
    EXPECT_EQ(Member(row, "start_unavailable_reason"), Text("program_run_not_running"));  // the runner's
    EXPECT_EQ(Member(row, "stop_allowed"), CanonicalValue(false));
  }
  EXPECT_EQ(ids, (std::set<std::string>{"all", "arm", "tools"}));
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- S2.8 step 1 (plan §4 "Open in B", §6 "One B test first"). ---

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_executable_node_runtime.py::
// test_operator_stop_held_task_stopped_by_program_stop_reports_interrupted
// CHANGED-BY D4
// (E4, E12): an operator Stop holds the node for Resume (its intervention is
// recorded once); a Program Stop then ends the hold and the node reports
// interrupted, not held. (A Halt would freeze the hold instead.)
TEST(ProgramEnd, AnOperatorStopHeldNodeEndedByAProgramStopReportsInterrupted) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  ASSERT_NE(rig.Hold("arm_move"), nullptr);
  EXPECT_EQ(rig.Hold("arm_move")->outcome.kind, StopOutcomeKind::kHoldIntervention);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  ASSERT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  rig.Scope({"arm_move"}, {}, 2U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_EQ(Member(Member(rig.owner->StatusObject(), "node_statuses").as_object(), "arm_move"),
            Text("interrupted"));
  EXPECT_EQ(rig.Submits("arm_move"), 1U);  // the held node is not entered again
}

// --- Offers and questions in their formats (S2.7 conformance). ---

[[nodiscard]] std::set<std::string> Names(const Object &object) {
  std::set<std::string> names;
  for (const auto &[name, value] : object)
    names.insert(name);
  return names;
}

// runtime_controls.py `recovery_offer`: `manyforge.cycle_recovery_offer.v7`
// member for member (Composer parseCycleRecoveryOffer); its id is the
// digest of its semantic material and stays while the material does.
TEST(Offers, AFailureHoldsOfferIsCycleRecoveryOfferV7MemberForMember) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const RecoveryOffer offer = rig.owner->Offers()[0];
  EXPECT_EQ(Names(offer.wire),
            (std::set<std::string>{"schema_version", "offer_id", "offer_revision", "generated_at_ns",
                                   "kernel_assessment_revision", "control_command_epoch", "operation_id",
                                   "operation_revision", "program_run_id", "program_binding_id", "node_instance_id",
                                   "node_attempt_id", "participants", "graph_revision", "retained_bundle_id",
                                   "cycle_generation", "program_generation", "deployment_generation",
                                   "scene_admission_epoch", "pose_source_apply_generation", "status",
                                   "recovery_class", "actions", "reason_code", "reason", "details", "origin",
                                   "evidence_refs", "manual_result", "policy", "retries_used"}));
  EXPECT_EQ(Member(offer.wire, "schema_version"), Text("manyforge.cycle_recovery_offer.v7"));
  EXPECT_TRUE(content_identity::is_sha256_digest(offer.offer_id));
  // A refused submit is the runner's `owner_request_failed` with the host's
  // details (none here): v2_owner.py 1729-1730, 299-306.
  EXPECT_EQ(Member(offer.wire, "reason_code"), Text("owner_request_failed"));
  EXPECT_EQ(Member(offer.wire, "reason"), Text("owner_refused"));
  EXPECT_TRUE(Member(offer.wire, "details").is_null());
  EXPECT_EQ(Member(Member(offer.wire, "origin").as_object(), "node_instance_id"), Text("tool_move"));
  EXPECT_EQ(Member(offer.wire, "recovery_class"), Text("unknown_fault"));
  // The pause's Stop is not confirmed yet: only the non-moving actions.
  for (const auto &action : Member(offer.wire, "actions").as_array()) {
    const Object &row = action.as_object();
    EXPECT_EQ(Names(row), (std::set<std::string>{"action_id", "requires_confirmation", "performs_backend_reset",
                                                 "enabled", "disabled_reason_code"}));
    if (Member(row, "action_id") == Text("retry_runtime_step") ||
        Member(row, "action_id") == Text("continue_with_failure")) {
      EXPECT_EQ(Member(row, "disabled_reason_code"), Text("failure_pause_containment_unconfirmed"));
    }
  }
  // The same material keeps the same offer.
  EXPECT_EQ(rig.owner->Offers()[0].offer_id, offer.offer_id);
  EXPECT_EQ(rig.owner->Offers()[0].offer_revision, offer.offer_revision);
  // The Stop confirmed: Retry and Continue are offered, a new revision.
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const RecoveryOffer contained = rig.owner->Offers()[0];
  EXPECT_NE(contained.offer_id, offer.offer_id);
  EXPECT_GT(contained.offer_revision, offer.offer_revision);
  EXPECT_NE(std::find(contained.actions.begin(), contained.actions.end(), "retry_runtime_step"),
            contained.actions.end());
  // The runtime controls carry it as the focused offer and as the hold.
  const Object controls = rig.owner->RuntimeControlsObject();
  EXPECT_EQ(Member(controls, "recovery_offer"), CanonicalValue(contained.wire));
  const Object &hold = Member(controls, "recovery_offers").as_array().at(0).as_object();
  EXPECT_EQ(Names(hold), (std::set<std::string>{"motion_group_ids", "intervention_stop_scope", "offer"}));
  EXPECT_EQ(Member(hold, "intervention_stop_scope"), Text("all"));
  // No offer outside a running cycle.
  EXPECT_TRUE(Member(rig.owner->RuntimeControlsObject(false), "recovery_offer").is_null());
}

// A Retry is the runner's command shape; it is counted and audited.
TEST(Offers, ARetryOfTheOfferIsCountedAndAuditedInTheRuntimeControls) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  rig.Command(1U, "apply_recovery_action", RecoveryAction(rig.owner->Offers()[0], "retry_runtime_step"));
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id);
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_EQ(Member(controls, "runtime_control_revision"), IntegerValue(4));
  EXPECT_EQ(Member(Member(controls, "retry_counts").as_object(), "tool_move"), IntegerValue(1));
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 3U);
  EXPECT_EQ(Member(audit[0].as_object(), "kind"), Text("program_motion_failed"));
  EXPECT_EQ(Member(audit[0].as_object(), "node_instance_id"), Text("tool_move"));
  EXPECT_EQ(Member(audit[0].as_object(), "event_revision"), IntegerValue(1));
  EXPECT_EQ(Member(audit[1].as_object(), "kind"), Text("program_node_retry"));
  EXPECT_EQ(Member(audit[1].as_object(), "event_revision"), IntegerValue(2));
  EXPECT_EQ(Member(audit[2].as_object(), "kind"), Text("cycle_recovery_action_applied"));
  EXPECT_EQ(Member(audit[2].as_object(), "event_revision"), IntegerValue(3));
}

// runtime_controls.py `operator_question_offer`: one
// `manyforge.program_operator_question.v1` per asking node, answered through
// `apply_recovery_action` with its option id as the action.
TEST(Questions, AnOpenQuestionIsAnOfferAnsweredByItsOptionId) {
  OwnerRigOptions options;
  options.tool_asks = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  // The question's own Stop of `arm` is accepted.
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const auto questions = rig.owner->QuestionOffers();
  ASSERT_EQ(questions.size(), 1U);
  const Object &question = questions[0];
  EXPECT_EQ(Names(question), (std::set<std::string>{"schema_version", "offer_id", "offer_revision", "program_run_id",
                                                    "node_instance_id", "node_attempt_id", "message", "severity",
                                                    "options", "hold_motion_group_ids"}));
  EXPECT_EQ(Member(question, "schema_version"), Text("manyforge.program_operator_question.v1"));
  EXPECT_EQ(Member(question, "node_instance_id"), Text("tool_move"));
  EXPECT_EQ(Member(question, "hold_motion_group_ids"), CanonicalValue(CanonicalValue::Array{Text("arm")}));
  EXPECT_TRUE(content_identity::is_sha256_digest(Member(question, "offer_id").as_string()));
  const auto answer = [&](const std::uint64_t row, const std::string &option, const std::int64_t revision) {
    rig.Command(row, "apply_recovery_action",
                {{"request_key", Text("0123456789abcdef0123456789abcdef")},
                 {"offer_id", Member(question, "offer_id")},
                 {"offer_revision", IntegerValue(revision)},
                 {"action_id", Text(option)}});
  };
  const auto revision = static_cast<std::int64_t>(Member(question, "offer_revision").as_number());
  answer(1U, "maybe", revision);
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "cycle_recovery_offer_stale");
  answer(2U, "again", revision);
  ASSERT_TRUE(rig.progress.ended.contains(2U));
  EXPECT_FALSE(rig.progress.ended[2U].has_value());
  rig.engine.Settle();
  EXPECT_TRUE(rig.owner->QuestionOffers().empty());  // the node took the answer
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  const Object controls = rig.owner->RuntimeControlsObject();
  const CanonicalValue &audit = Member(Member(controls, "runtime_controls").as_object(), "audit");
  EXPECT_EQ(Member(audit.as_array().back().as_object(), "kind"), Text("program_operator_choice_answered"));
}

// runtime.py `stage_manual_result`: the focused hold's attempt, as
// ManualResultStageRequest names it; an operator Stop is refused.
TEST(Offers, AManualResultNamesTheFocusedHoldsAttempt) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  const RecoveryOffer offer = rig.owner->Offers()[0];
  rig.Command(1U, "manual_result",
              {{"node_instance_id", Text("tool_move")},
               {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(offer.node_attempt_id + 1U))},
               {"outcome", Text("succeeded")}});
  EXPECT_EQ(rig.progress.ended[1U]->code(), "program_runtime_control_stale");
  rig.Command(2U, "manual_result",
              {{"node_instance_id", Text("tool_move")},
               {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(offer.node_attempt_id))},
               {"outcome", Text("succeeded")},
               {"output", CanonicalValue()}});
  ASSERT_TRUE(rig.progress.ended.contains(2U));
  EXPECT_FALSE(rig.progress.ended[2U].has_value());
  EXPECT_TRUE(rig.owner->Offers().empty());
}

// --- Round 3: owner recovery, wait values, selector and resources, active count. ---

/// F4 of a failed operation whose owner offers these actions (the Kernel's
/// recovery assessment, as `operation_assessment` pushes it).
Object OwnedFailure(const std::uint64_t request, CanonicalValue::Array allowed) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  return {{"operation", Obj({{"state", Text("failed")},
                             {"stop_event_id", IntegerValue(0)},
                             {"operation_id", id},
                             {"operation_revision", IntegerValue(2)},
                             {"participants", CanonicalValue(CanonicalValue::Array{Obj(
                                                  {{"state", Text("failed")},
                                                   {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                                                   {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                          {"effect", Text("no_effect")}})}})})}})},
          {"operation_id", id},
          {"recovery_assessment",
           Obj({{"recovery_class", Text("none")},
                {"status", Text("action_required")},
                {"execution_state", Text("Failed")},
                {"eligible_close", CanonicalValue(true)},
                {"retry_eligibility", Obj({{"eligible", CanonicalValue(false)}, {"cause", Text("not_eligible")},
                                           {"effect", Text("known_no_effect")}})},
                {"assessment_revision", IntegerValue(4)},
                {"control_command_epoch", IntegerValue(1)},
                {"execution_id", IntegerValue(9)},
                {"allowed_actions", CanonicalValue(std::move(allowed))}})},
          {"recovery_participants", CanonicalValue(CanonicalValue::Array{
                                        Obj({{"control_domain_id", Text("arm_domain")},
                                             {"command_target_id", Text("arm")},
                                             {"resource_ids", CanonicalValue(CanonicalValue::Array{Text("arm")})}})})},
          {"resident", CanonicalValue(true)}};
}

/// A failure hold of `tool_move` whose operation the owner can recover.
void HoldAnOwnedFailure(OwnerRig &rig) {
  const std::uint64_t submit = rig.Submit("tool_move");
  rig.Accept(submit);
  PostFact(rig.engine, "operation_assessment",
                      {{"request_id", IntegerValue(static_cast<std::int64_t>(submit))}},
                      OwnedFailure(submit, {Text("acknowledge_and_continue"), Text("retry_motion_from_current_state"),
                                           Text("retry_after_scene_repair")}));
  rig.engine.Settle();
  rig.Result(submit, {{"outcome", Text("failed")},
                      {"terminal_error", Obj({{"code", Text("planning_failed")},
                                              {"details", Obj({})}})}});
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
}

TEST(OwnerRecovery, AcknowledgmentCannotSettleAWaitingAssessmentOrEnableRetryOrContinue) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldAnOwnedFailure(rig);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  rig.Command(1U, "apply_recovery_action", RecoveryAction(rig.owner->Offers().front(), "acknowledge_and_continue"));
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)},
                              {"resulting_assessment", Obj({{"recovery_class", Text("none")},
                                                           {"status", Text("waiting")},
                                                           {"reason_code", Text("operation_close_unavailable")},
                                                           {"assessment_revision", IntegerValue(5)},
                                                           {"control_command_epoch", IntegerValue(1)},
                                                           {"execution_id", IntegerValue(9)},
                                                           {"allowed_actions", CanonicalValue(CanonicalValue::Array{})}})}})}});
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const RecoveryOffer offer = rig.owner->Offers().front();
  ASSERT_TRUE(offer.acknowledged_non_moving);
  EXPECT_EQ(offer.status, "waiting");
  EXPECT_EQ(std::find(offer.actions.begin(), offer.actions.end(), "retry_runtime_step"), offer.actions.end());
  EXPECT_EQ(std::find(offer.actions.begin(), offer.actions.end(), "continue_with_failure"), offer.actions.end());
}

// runtime.py 6286-6366, production_ports.py 3263-3340: Acknowledge is the
// owner's `apply_operation_recovery`; accepted, the hold stays with the
// acknowledged assessment; a no-effect refusal refuses the action.
TEST(OwnerRecovery, AcknowledgeAsksTheOwnerKeepsTheHoldAndARefusalRefusesTheAction) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldAnOwnedFailure(rig);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  const std::uint64_t submit = rig.Submit("tool_move");
  const auto offer = rig.owner->Offers().front();
  EXPECT_EQ(Member(offer.wire, "operation_revision"), IntegerValue(2));
  const auto participants = Member(offer.wire, "participants");
  ASSERT_TRUE(participants.is_array());
  ASSERT_EQ(participants.as_array().size(), 1U);
  EXPECT_EQ(Member(participants.as_array().front().as_object(), "command_target_id"), Text("arm"));
  rig.Command(1U, "apply_recovery_action", RecoveryAction(offer, "acknowledge_and_continue"));
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  const SentRequest &sent = *SentAt(rig, "apply_operation_recovery", 0);
  EXPECT_EQ(Member(sent.members, "operation_id"), IntegerValue(static_cast<std::int64_t>(submit)));
  EXPECT_EQ(Member(sent.members, "expected_operation_revision"), IntegerValue(2));
  const Object &request = Member(sent.members, "request").as_object();
  EXPECT_EQ(Member(request, "action"), Text("acknowledge_and_continue"));
  EXPECT_EQ(Member(request, "principal_id"), Text("program_runner"));
  EXPECT_EQ(Member(request, "expected_assessment_revision"), IntegerValue(4));
  EXPECT_EQ(Member(request, "expected_control_command_epoch"), IntegerValue(1));
  EXPECT_EQ(Member(request, "expected_execution_id"), IntegerValue(9));
  EXPECT_EQ(Member(request, "request_key"), Text("0123456789abcdef0123456789abcdef"));
  rig.Result(sent.request_id,
             {{"result",
               Obj({{"accepted", CanonicalValue(true)},
                    {"resulting_assessment",
                     Obj({{"recovery_class", Text("none")},
                          {"status", Text("action_required")},
                          {"assessment_revision", IntegerValue(5)},
                          {"control_command_epoch", IntegerValue(1)},
                          {"execution_id", IntegerValue(9)},
                          {"allowed_actions", CanonicalValue(CanonicalValue::Array{
                                                  Text("acknowledge_and_continue")})}})}})}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  ASSERT_EQ(rig.owner->Offers().size(), 1U);  // the hold stays
  const RecoveryOffer acknowledged = rig.owner->Offers()[0];
  EXPECT_EQ(acknowledged.status, "retry_ready");  // acknowledged_non_moving
  EXPECT_EQ(Member(Member(acknowledged.wire, "manual_result").as_object(), "enabled"), CanonicalValue(true));
  EXPECT_EQ(rig.Submits("tool_move"), 1U);
  // Refused with no effect: the action is refused with the owner's error.
  rig.Command(2U, "apply_recovery_action", RecoveryAction(acknowledged, "acknowledge_and_continue"));
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 2U);
  rig.Result(SentAt(rig, "apply_operation_recovery", 1)->request_id,
             {{"result",
              Obj({{"accepted", CanonicalValue(false)},
                   {"error", Obj({{"code", Text("operation_recovery_stale")}, {"details", Obj({})}})}})}});
  ASSERT_TRUE(rig.progress.ended[2U].has_value());
  EXPECT_EQ(rig.progress.ended[2U]->code(), "operation_recovery_stale");
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
}

// program_run_owner.py 3005-3031: an owner retry of the failed step is
// recovered by the owner first; accepted, the hold is released and the node
// entered again, and the Retry counts.
TEST(OwnerRecovery, AnOwnerRetryRecoversTheFailedStepThenEntersTheNodeAgain) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldAnOwnedFailure(rig);
  rig.Scope({"arm_move", "tool_move"}, {}, 3U);  // the pause's Stop holds both groups (its release follows)
  rig.Command(1U, "apply_recovery_action",
              RecoveryAction(rig.owner->Offers()[0], "retry_motion_from_current_state"));
  // runtime.py 5990-6024: the O5 attention check comes first.
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  EXPECT_EQ(rig.Sent("apply_operation_recovery").size(), 0U);
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id);
  rig.engine.Settle();
  ASSERT_EQ(rig.Sent("apply_operation_recovery").size(), 1U);
  EXPECT_EQ(Member(Member(SentAt(rig, "apply_operation_recovery", 0)->members, "request").as_object(), "action"),
            Text("retry_motion_from_current_state"));
  EXPECT_FALSE(rig.owner->Offers().empty());  // nothing released before the answer
  rig.Result(SentAt(rig, "apply_operation_recovery", 0)->request_id,
             {{"result", Obj({{"accepted", CanonicalValue(true)},
                              {"resulting_assessment", Obj({{"status", Text("retry_ready")}})}})}});
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  EXPECT_FALSE(rig.progress.ended[1U].has_value());
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_EQ(rig.Sent("release_program_selection").size(), 1U);
  rig.Scope({}, {}, 4U);
  EXPECT_EQ(rig.Submits("tool_move"), 2U);
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_EQ(Member(Member(controls, "retry_counts").as_object(), "tool_move"), IntegerValue(1));
}

// runtime.py 5990-6024: a refused attention check refuses the owner retry
// before any owner effect; the hold and the retry count are unchanged.
TEST(OwnerRecovery, ARefusedAttentionCheckSendsNoOwnerRecovery) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldAnOwnedFailure(rig);
  rig.Command(1U, "apply_recovery_action", RecoveryAction(rig.owner->Offers()[0], "retry_after_scene_repair"));
  ASSERT_EQ(rig.Sent("check_program_node_motion_attention").size(), 1U);
  rig.engine.Answer(SentAt(rig, "check_program_node_motion_attention", 0)->request_id, false);
  rig.engine.Settle();
  ASSERT_TRUE(rig.progress.ended[1U].has_value());
  EXPECT_EQ(rig.progress.ended[1U]->code(), "test_refused");
  EXPECT_EQ(rig.Sent("apply_operation_recovery").size(), 0U);
  EXPECT_EQ(rig.owner->Offers().size(), 1U);
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_TRUE(Member(controls, "retry_counts").as_object().empty());
}

// runtime_controls.py `mark_reset`: once per Reset.
TEST(OwnerRecovery, AResetIsMarkedInTheRuntimeControlsOnce) {
  OwnerRig rig;
  rig.owner->MarkReset("43000000000000040000000000000009", Text("pendant"));
  rig.owner->MarkReset("43000000000000040000000000000009", Text("pendant"));
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 1U);
  EXPECT_EQ(audit[0], Obj({{"event_revision", IntegerValue(1)},
                           {"kind", Text("program_runtime_controls_reset")},
                           {"request_key", Text("43000000000000040000000000000009")},
                           {"source_label", Text("pendant")},
                           {"action_id", Text("reset_cycle")}}));
}

/// A run owner without a tree: its records are entered by hand.
struct BareOwner {
  explicit BareOwner(RunOwnerSetup setup) : requests(engine.loop), owner(std::move(setup), requests, keys, progress, sink) {
    owner.ReserveRows(RigCapacities());
  }
  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  RunnerKeyMinter keys;
  RunOwner owner;
};

TEST(MotionWarnings, HandledPickFailureNamesTheResolvedSelectionOnce) {
  RunOwnerSetup setup;
  setup.program_run_id = 9U;
  setup.node_ids = {"plan"};
  OwnedLeaf leaf;
  leaf.node_id = "planning.plan_pick_sequence";
  setup.leaves.emplace("plan", std::move(leaf));
  BareOwner bare(std::move(setup));
  bare.engine.leaves.scripts["plan"] = Waits(LeafScript::Kind::kWaitCommand);
  auto &run = bare.engine.Open(9U, Leaf("plan"));
  bare.owner.Attach(run);
  const NodeAttempt attempt{9U, "plan", 1U, 0U};
  bare.owner.OnLeafEntered(attempt);
  params::PlanningPlanPickSequenceParameters authored;
  authored.selected_object_id = "marker_3";
  AttemptInputs inputs{std::move(authored), {}, {}};
  link::ErrorDetailsOperationStopIn details;
  details.sequence_id = "pick";
  const auto failure = TypedError::Encode("no_feasible_candidate", details);
  bare.owner.OnLeafFinished(attempt, LeafEnd::kFailed, false, &failure, &inputs);
  const Object controls = Member(bare.owner.RuntimeControlsObject(), "runtime_controls").as_object();
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 1U);
  const auto &event = audit.front().as_object();
  EXPECT_EQ(Member(event, "kind"), Text("program_motion_failed"));
  EXPECT_EQ(Member(event, "scene_resource_id"), Text("marker_3"));
  EXPECT_EQ(Member(event, "node_attempt_id"), IntegerValue(1));
  EXPECT_EQ(Member(Member(event, "error").as_object(), "code"), Text("no_feasible_candidate"));
  EXPECT_TRUE(Member(event, "retry_number").is_null());
  EXPECT_TRUE(Member(event, "retry_limit").is_null());
}

TEST(FailurePause, SceneSelectionUnavailableUsesOnlyItsAuthoredUnavailablePolicy) {
  for (const std::string_view code : {"selection_candidates_unavailable",
                                     "selection_object_pose_unavailable",
                                     "selection_scene_unavailable",
                                     "selection_ambiguous"}) {
    for (const auto policy : {std::optional<link::ConditionFailurePolicy>{},
                              std::optional(link::ConditionFailurePolicy::condition_failure),
                              std::optional(link::ConditionFailurePolicy::pause_for_operator)}) {
      RunOwnerSetup setup;
      setup.program_run_id = 9U;
      setup.node_ids = {"select"};
      OwnedLeaf leaf;
      leaf.node_id = "assistant.build_scene_selection";
      const bool otherwise_pauses = policy == link::ConditionFailurePolicy::condition_failure;
      if (otherwise_pauses)
        leaf.recovery_policy = RecoveryPolicy::kPauseForOperator;
      setup.leaves.emplace("select", std::move(leaf));
      BareOwner bare(std::move(setup));
      bare.engine.leaves.scripts["select"] = Waits(LeafScript::Kind::kWaitCommand);
      auto& run = bare.engine.Open(9U, Leaf("select"));
      bare.owner.Attach(run);
      const NodeAttempt attempt{9U, "select", 1U, 0U};
      bare.owner.OnLeafEntered(attempt);

      params::AssistantBuildSceneSelectionParameters authored;
      authored.unavailable_policy = policy;
      AttemptInputs inputs{std::move(authored), {}, {}};
      const auto failure = [&] {
        if (code == "selection_object_pose_unavailable") {
          link::ErrorDetailsSceneSelectionIn details;
          details.object_id = "part";
          return TypedError::Encode(code, details);
        }
        return TypedError::Make(code);
      }();
      bare.owner.OnLeafFinished(attempt, LeafEnd::kFailed, false, &failure, &inputs);
      const bool held = code == "selection_ambiguous"
          ? otherwise_pauses : policy != link::ConditionFailurePolicy::condition_failure;
      EXPECT_EQ(bare.owner.NodeStatuses().at("select"), held ? "held" : "failed") << code;
      EXPECT_EQ(bare.owner.state() == RunState::kInterventionRequired, held) << code;
    }
  }
}

// runtime.py `_running_node_facts` / `_wait_value`: the first-seen UTC time,
// the same read again keeps it, text cut to 256 bytes, a non-scalar as JSON
// text, at most 32 waits (and 64 running-since stamps).
TEST(WaitValues, EachRunningWaitShowsItsLastReadWithItsFirstSeenTime) {
  auto now = std::make_shared<std::int64_t>(1'700'000'000'000'000'000);
  RunOwnerSetup setup;
  setup.program_run_id = 9U;
  for (int i = 0; i < 70; ++i) {
    const std::string id = "n" + std::to_string(100 + i);
    setup.node_ids.push_back(id);
    OwnedLeaf leaf;
    leaf.node_id = "logic.wait_for_value";
    setup.leaves.emplace(id, leaf);
  }
  // OD-443: a UTC ns goes out exact (nonnegative_int64_value: text above
  // 2^53), so readings one nanosecond apart are told apart.
  setup.utc = [now] { return *now += 1; };
  BareOwner bare(std::move(setup));
  RunOwner &owner = bare.owner;
  // OD-470 (m), C6: the owner finds a node's record by its index in the
  // attached run's image, so the 70 waits run in a run (waiting leaves, no
  // observer: the test reports their entries itself).
  std::vector<NodeSpec> waits;
  for (int i = 0; i < 70; ++i) {
    const std::string id = "n" + std::to_string(100 + i);
    bare.engine.leaves.scripts[id] = Waits(LeafScript::Kind::kWaitCommand);
    waits.push_back(Leaf(id));
  }
  EngineRun &run = bare.engine.Open(9U, Parallel("root", "all", std::move(waits)));
  owner.Attach(run);
  const auto attempt = [&run](const std::string &node) {
    NodeAttempt out{9U, node, 1U};
    for (NodeIndex index = 0U; index < run.image().size(); ++index)
      if (run.image().spec(index).node_instance_id == node)
        out.node_index = index;
    return out;
  };
  for (int i = 0; i < 70; ++i)
    owner.OnLeafEntered(attempt("n" + std::to_string(100 + i)));
  const NodeAttempt first = attempt("n100");
  const auto observe_key = [&](CanonicalValue value) {
    owner.Observed(first, WaitObservation{WaitObservation::Kind::kKey, "count", std::move(value), {}, std::nullopt, {}});
  };
  observe_key(IntegerValue(1));
  const auto wait = [&owner](const std::string &node) {
    const Object status = owner.StatusObject();
    return Member(Member(status, "node_wait_values").as_object(), node);
  };
  const CanonicalValue seen = wait("n100");
  const CanonicalValue at = Member(seen.as_object(), "observed_at_utc_ns");
  ASSERT_TRUE(at.is_string());
  observe_key(IntegerValue(1));
  EXPECT_EQ(Member(wait("n100").as_object(), "observed_at_utc_ns"), at);  // the same read
  observe_key(IntegerValue(2));
  EXPECT_NE(Member(wait("n100").as_object(), "observed_at_utc_ns"), at);
  std::string long_text;
  for (int i = 0; i < 200; ++i)
    long_text += "\xc3\xa9";  // é, two bytes
  observe_key(Text(long_text));
  EXPECT_EQ(Member(wait("n100").as_object(), "value").as_string(), long_text.substr(0U, 256U));
  observe_key(Obj({{"b", IntegerValue(1)}, {"a", CanonicalValue(true)}}));
  EXPECT_EQ(Member(wait("n100").as_object(), "value"), Text("{\"a\":true,\"b\":1}"));
  for (int i = 1; i < 70; ++i)
    owner.Observed(attempt("n" + std::to_string(100 + i)),
                   WaitObservation{WaitObservation::Kind::kGripper, {}, std::nullopt,
                                   link::GripperCommandState::executing, std::nullopt, {}});
  const Object status = owner.StatusObject();
  EXPECT_EQ(Member(status, "node_wait_values").as_object().size(), 32U);
  const Object &since = Member(status, "node_running_since_utc_ns").as_object();
  EXPECT_EQ(since.size(), 64U);
  EXPECT_TRUE(Member(since, "n100").is_string());  // above 2^53: exact text
}

// program_run_owner.py 287-320 and 418-446: a group's runtime-scale
// selector from its motion targets, its resources from every effectful
// target of its nodes, both through the binding.
TEST(Selections, AGroupsSelectorAndResourcesComeFromItsTargetsThroughTheBinding) {
  auto program = std::make_shared<CapturedProgram>();
  CapturedNode io;
  io.instance_id = "io1";
  CapturedNode move;
  move.instance_id = "m1";
  move.motion = true;
  move.robot_component_id = "arm";
  move.robot_command_target_id = "tcp";
  program->nodes = {io, move};  // sorted
  RunOwnerSetup setup;
  setup.program_run_id = 9U;
  setup.node_ids = {"io1", "m1"};
  setup.leaves = {{"io1", OwnedLeaf{}}, {"m1", OwnedLeaf{}}};
  setup.groups = {{"cell", {"io1", "m1"}}, {"tools", {"io1"}}};
  setup.program = program;
  setup.capture = {{"program_binding_id", Text("sha256:" + std::string(64U, 'b'))}};
  const auto binding = [](const std::string &component, const std::string &target, const std::string &resource) {
    return Obj({{"target", Obj({{"component_id", Text(component)}, {"command_target_id", Text(target)}})},
                {"resource_role_bindings", CanonicalValue(CanonicalValue::Array{Obj(
                                               {{"resource_ids", CanonicalValue(CanonicalValue::Array{Text(resource)})}})})}});
  };
  const OwnedTable document = OwnedTable::Complete(
      "ProgramBindingDocument",
      Obj({{"target_bindings", Arr({binding("arm", "tcp", "arm.motion"), binding("io", "do1", "io.do1")})}}));
  setup.target_bindings = document.as<link::ProgramBindingDocument>()->target_bindings();
  setup.effect_targets = {{"m1", {{"arm", "tcp"}}}, {"io1", {{"io", "do1"}}}};
  BareOwner bare(std::move(setup));
  const Object controls = bare.owner.RuntimeControlsObject();
  std::map<std::string, Object> rows;
  for (const auto &group : Member(Member(controls, "execution_selections").as_object(), "groups").as_array())
    rows.emplace(Member(group.as_object(), "group_id").as_string(), group.as_object());
  const Object &cell = rows.at("cell");
  EXPECT_EQ(Member(cell, "runtime_scale_selector"),
            Obj({{"program_binding_id", Text("sha256:" + std::string(64U, 'b'))},
                 {"component_id", Text("arm")},
                 {"command_target_id", Text("tcp")}}));
  EXPECT_TRUE(Member(cell, "runtime_scale_unavailable_reason").is_null());
  EXPECT_EQ(Member(cell, "resource_ids"), CanonicalValue(CanonicalValue::Array{Text("arm.motion"), Text("io.do1")}));
  const Object &tools = rows.at("tools");
  EXPECT_TRUE(Member(tools, "runtime_scale_selector").is_null());
  EXPECT_EQ(Member(tools, "runtime_scale_unavailable_reason"), Text("selection_has_no_motion_targets"));
  EXPECT_EQ(Member(tools, "resource_ids"), CanonicalValue(CanonicalValue::Array{Text("io.do1")}));
}

// CHANGED-BY D4
// program_run_owner.py `_snapshot`: no count while the run goes on; the
// settlement count of its still-active operations once it stops.
TEST(ActiveOperations, TheCountIsUnknownWhileRunningAndCountsTheActiveOnesOnceStopping) {
  OwnerRig rig;
  EXPECT_TRUE(Member(rig.owner->StatusObject(), "active_operation_count").is_null());
  rig.Scope({"arm_move", "tool_move"}, {}, 2U, "program_end");
  ASSERT_EQ(rig.owner->state(), RunState::kStopping);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "active_operation_count"), IntegerValue(2));
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("arm_move");
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("tool_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "active_operation_count"), IntegerValue(0));
}

// The run status shows every authored node, composites and the root
// included, as the 0.3.1 runner did (program_runtime.py `node_statuses`):
// a composite its own status, idle before it is entered; the revision moves
// when only a composite's status changed.
TEST(RunOwnerStatus, NodeStatusesShowTheCompositesAndTheRoot) {
  OwnerRigOptions options;
  options.free_move = true;
  options.nested = true;  // root: Sequence {pair: Parallel all {arm, tool}, free_move}
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto statuses = [&rig] { return Member(rig.owner->StatusObject(), "node_statuses").as_object(); };
  const auto revision = [&rig] { return Member(rig.owner->StatusObject(), "node_status_revision"); };
  EXPECT_EQ(Member(statuses(), "root"), Text("running"));
  EXPECT_EQ(Member(statuses(), "pair"), Text("running"));
  EXPECT_EQ(Member(statuses(), "free_move"), Text("idle"));
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(Member(statuses(), "pair"), Text("running"));
  const CanonicalValue before = revision();
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(Member(statuses(), "pair"), Text("success"));
  EXPECT_EQ(Member(statuses(), "root"), Text("running"));
  EXPECT_EQ(Member(statuses(), "free_move"), Text("running"));
  EXPECT_NE(revision(), before);
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(Member(statuses(), "root"), Text("success"));
  EXPECT_EQ(Member(statuses(), "pair"), Text("success"));
  // Every authored node: the root, the Parallel and the three motions.
  EXPECT_EQ(rig.owner->NodeStatuses().size(), 5U);
}

// The revision moves with a composite's status changed after the last leaf
// change of a tick: the Parallel returns in the tick its last child
// finished. The arrival's handling ticks the run until quiescent
// (EventLoop::Arrive), so the
// next node is entered within it: three changes, the Parallel's among them.
TEST(RunOwnerStatus, ACompositeChangeAloneMovesTheNodeStatusRevision) {
  OwnerRigOptions options;
  options.free_move = true;
  options.nested = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const auto revision = [&rig] { return Member(rig.owner->StatusObject(), "node_status_revision").as_number(); };
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  const double before = revision();
  rig.Arrive(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  EXPECT_FALSE(rig.engine.loop.RunReady());  // quiescent within the arrival
  const Object statuses = Member(rig.owner->StatusObject(), "node_statuses").as_object();
  EXPECT_EQ(Member(statuses, "tool_move"), Text("success"));
  EXPECT_EQ(Member(statuses, "pair"), Text("success"));
  EXPECT_EQ(Member(statuses, "free_move"), Text("running"));
  // tool_move's success, the Parallel's, then free_move entered.
  EXPECT_EQ(revision(), before + 3.0);
  rig.engine.Settle();
}

// OD-458: a composite entered again shows every node inside it idle until it
// runs in that pass (0.3.1: py_trees resets a re-entered composite's
// children); display only.
[[nodiscard]] Object ShownStatuses(OwnerRig &rig) {
  return Member(rig.owner->StatusObject(), "node_statuses").as_object();
}

void PostResult(OwnerRig &rig, const std::string &node, const bool ok) {
  if (ok)
    rig.Arrive(rig.Submit(node), {{"outcome", Text("succeeded")}});
  else
    Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, rig.Submit(node), "planning_no_feasible_plan"));
}

TEST(RunOwnerStatus, ARepeatedSequenceShowsItsNodesIdleUntilTheyRunInTheNextPass) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kRepeatSequence;  // root: Repeat 2 {pass: Sequence {arm, tool}}
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(Member(ShownStatuses(rig), "tool_move"), Text("running"));
  const double before = Member(rig.owner->StatusObject(), "node_status_revision").as_number();
  // Pass 1 ends and pass 2 is entered within the arrival's handling (ticked
  // until quiescent).
  PostResult(rig, "tool_move", true);
  EXPECT_FALSE(rig.engine.loop.RunReady());
  Object shown = ShownStatuses(rig);
  EXPECT_EQ(Member(shown, "root"), Text("running"));
  EXPECT_EQ(Member(shown, "pass"), Text("running"));
  EXPECT_EQ(Member(shown, "arm_move"), Text("running"));
  EXPECT_EQ(Member(shown, "tool_move"), Text("idle"));
  EXPECT_GT(Member(rig.owner->StatusObject(), "node_status_revision").as_number(), before);
  rig.engine.Settle();
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  shown = ShownStatuses(rig);
  EXPECT_EQ(Member(shown, "arm_move"), Text("success"));
  EXPECT_EQ(Member(shown, "tool_move"), Text("running"));
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  shown = ShownStatuses(rig);
  EXPECT_EQ(Member(shown, "root"), Text("success"));
  EXPECT_EQ(Member(shown, "tool_move"), Text("success"));
}

TEST(RunOwnerStatus, ARetryShowsTheNodesNotYetRunAgainIdle) {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kRetrySequence;  // root: Retry 2 {pass: Sequence {arm, tool}}
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");  // pass 1 fails: retried
  Object shown = ShownStatuses(rig);
  EXPECT_EQ(Member(shown, "pass"), Text("running"));
  EXPECT_EQ(Member(shown, "arm_move"), Text("running"));
  EXPECT_EQ(Member(shown, "tool_move"), Text("idle"));
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  EXPECT_EQ(Member(ShownStatuses(rig), "tool_move"), Text("running"));
}

TEST(RunOwnerStatus, AProgramStopKeepsTheFinishedNodesResults) {
  OwnerRigOptions options;
  options.free_move = true;
  options.nested = true;  // root: Sequence {pair: Parallel all {arm, tool}, free_move}
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  rig.Scope({"free_move"}, {}, 2U, "program_end");
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  rig.Result(rig.Submit("free_move"), {{"outcome", Text("interrupted")}});
  rig.SettleInterrupted("free_move");
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const Object shown = ShownStatuses(rig);
  EXPECT_EQ(Member(shown, "pair"), Text("success"));
  EXPECT_EQ(Member(shown, "arm_move"), Text("success"));
  EXPECT_EQ(Member(shown, "tool_move"), Text("success"));
  EXPECT_EQ(Member(shown, "free_move"), Text("interrupted"));
  EXPECT_EQ(Member(shown, "root"), Text("idle"));
}

// OD-596 Q4: only a request that opens an operation has an owner recovery row.
TEST(RunOwnerRecoveryRow, OnlyTheOpeningRowsHaveOne) {
  using link::L1Request;
  EXPECT_EQ(RecoveryRowOf(L1Request::target_submit), L1Request::target_apply_operation_recovery);
  EXPECT_EQ(RecoveryRowOf(L1Request::target_gripper_command), L1Request::target_apply_operation_recovery);
  for (const L1Request other :
       {L1Request::target_cancel, L1Request::target_query_target, L1Request::target_stop, L1Request::target_reset,
        L1Request::target_apply_operation_recovery, L1Request::target_apply_operation_recovery_query,
        L1Request::target_close_operation,
        L1Request::run_stop_program_run, L1Request::cell_cell_stop, L1Request::NONE})
    EXPECT_EQ(RecoveryRowOf(other), L1Request::NONE);
}

}  // namespace
}  // namespace manyforge::program_engine::test
