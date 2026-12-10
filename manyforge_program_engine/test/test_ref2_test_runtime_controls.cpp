// S2.8 reference port: manyforge_program_runner/tests/test_runtime_controls.py,
// the cases whose behaviour the run owner (run_owner.cpp) carries end to end:
// the offers of held nodes, the Reset's audit event. The Python file's other
// cases test the runtime-controls ledger's own functions (retry counters, the
// 256-event ring, the revision ceiling, the recovery-offer and question
// builders with their direct inputs); the engine has no such unit surface
// (its offer builder is private to RunOwner), so those are not ported here
// (see the S2.8 report).

#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] std::set<std::string> NamesOf(const Object &object) {
  std::set<std::string> names;
  for (const auto &[name, value] : object) {
    static_cast<void>(value);
    names.insert(name);
  }
  return names;
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_recovery_offer_carries_no_stop_identity
TEST(RuntimeControls, RecoveryOfferCarriesNoStopIdentity) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const std::set<std::string> names = NamesOf(offers[0].wire);
  for (const char *removed : {"stop_event_id", "stop_id", "stop_generation", "stop_certificate_id",
                              "stop_certificate_revision"}) {
    EXPECT_EQ(names.count(removed), 0U) << removed;
  }
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_each_held_node_keeps_its_own_stable_offer
TEST(RuntimeControls, EachHeldNodeKeepsItsOwnStableOffer) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);
  // Both fail in one turn: two holds at once (R4; a later failure waits
  // while the tree is dormant).
  rig.FailTogether({"arm_move", "tool_move"});
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 2U);
  const RecoveryOffer *arm = nullptr;
  const RecoveryOffer *tool = nullptr;
  for (const auto &offer : offers) {
    const std::string node = Member(offer.wire, "node_instance_id").as_string();
    if (node == "arm_move")
      arm = &offer;
    if (node == "tool_move")
      tool = &offer;
  }
  ASSERT_NE(arm, nullptr);
  ASSERT_NE(tool, nullptr);
  EXPECT_NE(arm->offer_id, tool->offer_id);
  // Re-reading the offers keeps each hold's revision: no churn.
  const auto again = rig.owner->Offers();
  ASSERT_EQ(again.size(), 2U);
  for (const auto &offer : again) {
    const std::string node = Member(offer.wire, "node_instance_id").as_string();
    if (node == "arm_move") {
      EXPECT_EQ(offer.offer_revision, arm->offer_revision);
    }
    if (node == "tool_move") {
      EXPECT_EQ(offer.offer_revision, tool->offer_revision);
    }
  }
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_one_reset_owner_event_includes_attribution_and_deduplicates_phase_retry
// (the run owner's Reset: a repeated mark of the same Reset, and a phase
// retry under another request key, add no event).
TEST(RuntimeControls, OneResetOwnerEventIncludesAttributionAndDeduplicatesPhaseRetry) {
  OwnerRig rig;
  const std::string first_key = "43000000000000040000000000000001";
  rig.owner->MarkReset(first_key, Text("operator"));
  const Object before = rig.owner->RuntimeControlsObject();
  rig.owner->MarkReset(first_key, Text("operator"));
  EXPECT_EQ(rig.owner->RuntimeControlsObject(), before);
  rig.owner->MarkReset("43000000000000040000000000000002", Text("operator"));
  EXPECT_EQ(rig.owner->RuntimeControlsObject(), before);
  const Object controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 1U);
  const Object &event = audit.back().as_object();
  EXPECT_EQ(Member(event, "event_revision"), IntegerValue(1));
  EXPECT_EQ(Member(event, "kind"), Text("program_runtime_controls_reset"));
  EXPECT_EQ(Member(event, "action_id"), Text("reset_cycle"));
  EXPECT_EQ(Member(event, "request_key"), Text(first_key));
  EXPECT_EQ(Member(event, "source_label"), Text("operator"));
}

/// The host's `accepted` of the rig's request `request` (its arm's value
/// completed to the schema): the operation's F4 follows it (EventLoop::Admit).
void Accept(OwnerRig &rig, const std::uint64_t request) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  const std::string arm = AnswerArm(sent->arm);
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, request}, arm,
                     completion::Completed(completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Accepted", arm),
                                           {})));
  rig.engine.Settle();
}

/// The result `value` of the rig's request `request`, completed to its arm's
/// schema shape, delivered and settled.
void Answer(OwnerRig &rig, const std::uint64_t request, Object value) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  rig.Result(request, completion::Completed(
                          completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Result", AnswerArm(sent->arm)),
                          std::move(value)));
}

/// A failure hold of one node: the spec's owner assessment (F4 of a local
/// failure with no effect) and its failed result; the pause's Stop is
/// answered only when `answer_stop` (a containment still pending otherwise).
/// `acknowledged`: the owner then acknowledged the operation as non-moving
/// (the owner's answer to `acknowledge_and_continue`, whose resulting
/// assessment the hold keeps; the Kernel's F4 has no such member).
struct HoldSpec {
  std::string node{"tool_move"};
  CanonicalValue::Array allowed;
  // A local planning failure with no effect: class `none` (shared.fbs
  // RecoveryClass has no `planning_failed`).
  std::string recovery_class{"none"};
  std::string status{"action_required"};
  bool eligible_close{true};
  bool acknowledged{false};
  std::optional<std::int64_t> observed_until;
  bool answer_stop{true};
};

/// The owner's recovery assessment of the spec.
[[nodiscard]] Object AssessmentOf(const HoldSpec &spec) {
  Object assessment{{"recovery_class", Text(spec.recovery_class)},
                    {"status", Text(spec.status)},
                    {"execution_state", Text("Failed")},
                    {"eligible_close", Flag(spec.eligible_close)},
                    {"assessment_revision", IntegerValue(4)},
                    {"control_command_epoch", IntegerValue(1)},
                    {"execution_id", IntegerValue(9)},
                    {"allowed_actions", CanonicalValue(spec.allowed)}};
  if (spec.observed_until.has_value())
    assessment.emplace_back("observed_state_valid_until_ns", IntegerValue(*spec.observed_until));
  return assessment;
}

/// The owner assessment of a held operation, posted as the host posts it
/// (the operation still bound: `resident`).
void PostAssessment(OwnerRig &rig, const std::uint64_t submit, const HoldSpec &spec) {
  const auto id = IntegerValue(static_cast<std::int64_t>(submit));
  Object assessment = AssessmentOf(spec);
  PostFact(rig.engine,
      "operation_assessment", {{"request_id", id}},
      {{"operation", Obj({{"state", Text("failed")},
                          {"stop_event_id", IntegerValue(0)},
                          {"operation_id", id},
                          {"operation_revision", IntegerValue(2)},
                          {"participants", Arr({Obj({{"state", Text("failed")}, {"resources", Arr({Text("arm")})},
                                                     {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                            {"effect", Text("no_effect")}})}})})}})},
       {"operation_id", id},
       {"recovery_assessment", CanonicalValue(std::move(assessment))},
       {"recovery_participants", Arr({})},
       {"resident", Flag(true)}});
  rig.engine.Settle();
}

/// The operator's `acknowledge_and_continue` on the node's current offer and
/// the owner's accepted answer, whose resulting assessment is the spec's.
void Acknowledge(OwnerRig &rig, const HoldSpec &spec) {
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const std::size_t before = rig.Sent("apply_operation_recovery").size();
  // The real producer's request (P1 fixture) for this offer and action.
  rig.Command(90U + before, "apply_recovery_action",
              test_fixtures::P1FixtureMembers(
                  "apply_recovery_action",
                  {{"source_label", Text("operator_ui")},
                   {"offer_id", Text(offers[0].offer_id)},
                   {"offer_revision", IntegerValue(static_cast<std::int64_t>(offers[0].offer_revision))},
                   {"action_id", Text("acknowledge_and_continue")},
                   {"reason", Text("operator acknowledges")}}));
  const auto sent = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(sent.size(), before + 1U);
  Answer(rig, sent.back()->request_id,
         {{"result", Obj({{"accepted", Flag(true)},
                          {"action", Text("acknowledge_and_continue")},
                          {"request_key", Text("0123456789abcdef0123456789abcdef")},
                          {"resulting_assessment", CanonicalValue(AssessmentOf(spec))}})}});
}

/// Holds the node: the assessment, then the failed result, then (optionally)
/// the answer to the pause's Stop.
void Hold(OwnerRig &rig, const HoldSpec &spec) {
  const std::uint64_t submit = rig.Submit(spec.node);
  Accept(rig, submit);
  PostAssessment(rig, submit, spec);
  Answer(rig, submit, {{"outcome", Text("failed")},
                       {"terminal_error", Obj({{"code", Text("planning_failed")}, {"message", Text("no path")},
                                               {"details", Obj({})}})}});
  if (spec.answer_stop)
    for (const auto *stop : rig.Sent("stop_program_selection"))
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  if (spec.acknowledged)
    Acknowledge(rig, spec);
}

/// The action row of an offer's wire, or nullptr.
[[nodiscard]] const Object *ActionRow(const Object &wire, const std::string &action) {
  for (const auto &row : Member(wire, "actions").as_array())
    if (Member(row.as_object(), "action_id") == Text(action))
      return &row.as_object();
  return nullptr;
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_continue_is_offered_for_failure_holds_with_confirmation_and_close_fact
// (the not-closable, the closable, and the containment-pending offers; the
// operator-Stop and ownerless cases are not in this port: see the S2.8 report).
TEST(RuntimeControls, ContinueIsOfferedForFailureHoldsWithConfirmationAndCloseFact) {
  {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    HoldSpec spec;
    spec.eligible_close = false;
    Hold(rig, spec);
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object *continue_row = ActionRow(offers[0].wire, "continue_with_failure");
    ASSERT_NE(continue_row, nullptr);
    EXPECT_EQ(Member(*continue_row, "requires_confirmation"), Flag(true));
    EXPECT_EQ(Member(*continue_row, "performs_backend_reset"), Flag(false));
    EXPECT_EQ(Member(*continue_row, "enabled"), Flag(false));
    EXPECT_EQ(Member(*continue_row, "disabled_reason_code"), Text("recovery_close_not_eligible"));
  }
  {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    Hold(rig, HoldSpec{});
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object *continue_row = ActionRow(offers[0].wire, "continue_with_failure");
    ASSERT_NE(continue_row, nullptr);
    EXPECT_EQ(Member(*continue_row, "enabled"), Flag(true));
  }
  {
    // Continue releases motion: it waits for the confirmed containment.
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    HoldSpec spec;
    spec.answer_stop = false;
    Hold(rig, spec);
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object *continue_row = ActionRow(offers[0].wire, "continue_with_failure");
    ASSERT_NE(continue_row, nullptr);
    EXPECT_EQ(Member(*continue_row, "enabled"), Flag(false));
    EXPECT_EQ(Member(*continue_row, "disabled_reason_code"), Text("failure_pause_containment_unconfirmed"));
  }
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_f6a_program_stop_failure_hold_offers_retry_continue_and_reset
// (the Retry from the stopped state, Continue and Reset are offered, with the
// class of the Program stop; the retry-limit step needs a policy with a
// budget, which the rig does not carry, and is not in this port).
TEST(RuntimeControls, F6aProgramStopFailureHoldOffersRetryContinueAndReset) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldSpec spec;
  spec.allowed = CanonicalValue::Array({Text("replan_from_stopped_state"), Text("reset_cycle")});
  spec.recovery_class = "ordinary_program_stop";
  Hold(rig, spec);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const Object &wire = offers[0].wire;
  const Object *replan = ActionRow(wire, "replan_from_stopped_state");
  ASSERT_NE(replan, nullptr);
  EXPECT_EQ(Member(*replan, "enabled"), Flag(true));
  const Object *continue_row = ActionRow(wire, "continue_with_failure");
  ASSERT_NE(continue_row, nullptr);
  EXPECT_EQ(Member(*continue_row, "enabled"), Flag(true));
  EXPECT_NE(ActionRow(wire, "reset_cycle"), nullptr);
  EXPECT_EQ(Member(wire, "recovery_class"), Text("ordinary_program_stop"));
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_clean_collision_stop_failure_hold_offers_retry_and_continue
// (a clean collision Stop offers the replan and Continue; a Stop that was not
// clean keeps neither. The retry-limit step is not in this port.)
TEST(RuntimeControls, CleanCollisionStopFailureHoldOffersRetryAndContinue) {
  {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    HoldSpec spec;
    spec.allowed = CanonicalValue::Array({Text("replan_from_stopped_state"), Text("reset_cycle")});
    spec.recovery_class = "runtime_collision";
    Hold(rig, spec);
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object *replan = ActionRow(offers[0].wire, "replan_from_stopped_state");
    ASSERT_NE(replan, nullptr);
    EXPECT_EQ(Member(*replan, "enabled"), Flag(true));
    const Object *continue_row = ActionRow(offers[0].wire, "continue_with_failure");
    ASSERT_NE(continue_row, nullptr);
    EXPECT_EQ(Member(*continue_row, "enabled"), Flag(true));
    EXPECT_EQ(Member(offers[0].wire, "recovery_class"), Text("runtime_collision"));
  }
  {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    HoldSpec spec;
    spec.allowed = CanonicalValue::Array({Text("reset_cycle")});
    spec.recovery_class = "runtime_collision";
    spec.eligible_close = false;
    Hold(rig, spec);
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    EXPECT_EQ(ActionRow(offers[0].wire, "replan_from_stopped_state"), nullptr);
    const Object *continue_row = ActionRow(offers[0].wire, "continue_with_failure");
    ASSERT_NE(continue_row, nullptr);
    EXPECT_EQ(Member(*continue_row, "enabled"), Flag(false));
    EXPECT_EQ(Member(*continue_row, "disabled_reason_code"), Text("recovery_close_not_eligible"));
  }
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_never_dispatched_owner_failure_offers_retry_under_captured_policy
// (the captured policy's Retry is enabled and first; the forbidden-policy
// case needs a policy the rig does not carry and is not in this port).
TEST(RuntimeControls, NeverDispatchedOwnerFailureOffersRetryUnderCapturedPolicy) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldSpec spec;
  spec.allowed = CanonicalValue::Array({Text("retry_after_scene_repair"), Text("reset_cycle")});
  spec.recovery_class = "failed_validation";
  spec.status = "retry_ready";
  Hold(rig, spec);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const Object &wire = offers[0].wire;
  EXPECT_EQ(Member(wire, "status"), Text("retry_ready"));
  EXPECT_EQ(Member(wire, "recovery_class"), Text("failed_validation"));
  const auto &actions = Member(wire, "actions").as_array();
  ASSERT_FALSE(actions.empty());
  EXPECT_EQ(Member(actions[0].as_object(), "action_id"), Text("retry_after_scene_repair"));
  EXPECT_EQ(Member(actions[0].as_object(), "enabled"), Flag(true));
  EXPECT_TRUE(Member(actions[0].as_object(), "disabled_reason_code").is_null());
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_manual_result_requires_policy_and_non_moving_owner_evidence
// (the manual result waits for the owner's acknowledgement; a past
// observation deadline does not disable it).
TEST(RuntimeControls, ManualResultRequiresPolicyAndNonMovingOwnerEvidence) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldSpec spec;
  // The owner's acknowledgement is its answer to `acknowledge_and_continue`,
  // which the owner offers.
  spec.allowed = CanonicalValue::Array({Text("acknowledge_and_continue")});
  Hold(rig, spec);
  {
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object &manual = Member(offers[0].wire, "manual_result").as_object();
    EXPECT_EQ(Member(manual, "enabled"), Flag(false));
    EXPECT_EQ(Member(manual, "disabled_reason_code"), Text("manual_result_owner_not_acknowledged"));
  }
  Acknowledge(rig, spec);
  {
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object &manual = Member(offers[0].wire, "manual_result").as_object();
    EXPECT_EQ(Member(manual, "enabled"), Flag(true));
    EXPECT_TRUE(Member(manual, "disabled_reason_code").is_null());
  }
  // The owner's assessment with a past observation deadline.
  spec.observed_until = 1;
  Acknowledge(rig, spec);
  {
    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object &manual = Member(offers[0].wire, "manual_result").as_object();
    EXPECT_EQ(Member(manual, "enabled"), Flag(true));
    EXPECT_TRUE(Member(manual, "disabled_reason_code").is_null());
  }
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_past_owner_observation_deadline_keeps_every_recovery_action
// (a past observation deadline leaves the same offer: id, revision, actions).
TEST(RuntimeControls, PastOwnerObservationDeadlineKeepsEveryRecoveryAction) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldSpec spec;
  spec.allowed = CanonicalValue::Array({Text("acknowledge_and_continue"), Text("retry_motion_from_current_state")});
  spec.acknowledged = true;
  spec.observed_until = 0;
  Hold(rig, spec);
  const auto fresh = rig.owner->Offers();
  ASSERT_EQ(fresh.size(), 1U);
  // The owner's next assessment differs only in its observation deadline.
  spec.observed_until = 1;
  Acknowledge(rig, spec);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  EXPECT_EQ(NamesOf(offers[0].wire).count("valid_until_ns"), 0U);
  EXPECT_EQ(offers[0].offer_id, fresh[0].offer_id);
  EXPECT_EQ(offers[0].offer_revision, fresh[0].offer_revision);
  EXPECT_EQ(Member(offers[0].wire, "actions"), Member(fresh[0].wire, "actions"));
  const auto &actions = Member(offers[0].wire, "actions").as_array();
  ASSERT_FALSE(actions.empty());
  EXPECT_EQ(Member(actions[0].as_object(), "action_id"), Text("acknowledge_and_continue"));
  EXPECT_EQ(Member(actions[0].as_object(), "enabled"), Flag(true));
  const Object *retry = ActionRow(offers[0].wire, "retry_motion_from_current_state");
  ASSERT_NE(retry, nullptr);
  EXPECT_EQ(Member(*retry, "enabled"), Flag(true));
  EXPECT_EQ(Member(Member(offers[0].wire, "manual_result").as_object(), "enabled"), Flag(true));
}

// KEEP-AS-REFERENCE test_runtime_controls.py::test_failure_retry_waits_for_confirmed_containment
// (a pending containment disables every action but the non-moving two; the
// confirmed offer is another offer, with the Retry enabled).
TEST(RuntimeControls, FailureRetryWaitsForConfirmedContainment) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  HoldSpec spec;
  spec.allowed = CanonicalValue::Array({Text("retry_motion_from_current_state"), Text("acknowledge_and_continue")});
  spec.acknowledged = true;
  spec.answer_stop = false;
  Hold(rig, spec);
  const auto pending = rig.owner->Offers();
  ASSERT_EQ(pending.size(), 1U);
  for (const auto &row : Member(pending[0].wire, "actions").as_array()) {
    const std::string action = Member(row.as_object(), "action_id").as_string();
    if (action == "acknowledge_and_continue" || action == "reset_cycle")
      continue;
    EXPECT_EQ(Member(row.as_object(), "enabled"), Flag(false)) << action;
    EXPECT_EQ(Member(row.as_object(), "disabled_reason_code"), Text("failure_pause_containment_unconfirmed")) << action;
  }
  EXPECT_NE(Member(Member(pending[0].wire, "actions").as_array()[1].as_object(), "action_id"),
            Text("retry_runtime_step"));
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const auto confirmed = rig.owner->Offers();
  ASSERT_EQ(confirmed.size(), 1U);
  EXPECT_NE(confirmed[0].offer_id, pending[0].offer_id);
  const Object *retry = ActionRow(confirmed[0].wire, "retry_motion_from_current_state");
  ASSERT_NE(retry, nullptr);
  EXPECT_EQ(Member(*retry, "enabled"), Flag(true));
}

}  // namespace
}  // namespace manyforge::program_engine::test
