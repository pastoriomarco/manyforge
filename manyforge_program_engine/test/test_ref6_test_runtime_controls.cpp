// S2.8 pass 6: reference tests of manyforge_program_runner/tests/test_runtime_controls.py
// ported on the engine's run owner (run_owner.cpp) with owner_rig_support.hpp.

#include "owner_rig_support.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

/// The action row of `action` in an offer's `actions` array, or nullptr.
[[nodiscard]] const Object *ActionRow(const Object &wire, const std::string &action) {
  for (const auto &row : Member(wire, "actions").as_array())
    if (row.is_object() && Member(row.as_object(), "action_id") == Text(action))
      return &row.as_object();
  return nullptr;
}

/// Whether `object` contains a member named `name` (avoids Member()'s ADD_FAILURE).
[[nodiscard]] bool HasKey(const Object &object, const std::string &name) {
  return std::any_of(object.begin(), object.end(), [&](const auto &entry) { return entry.first == name; });
}

/// Copy of `object` without the member named `omitted`.
[[nodiscard]] Object ObjectWithout(const Object &object, const std::string &omitted) {
  Object out;
  out.reserve(object.size());
  for (const auto &[key, value] : object)
    if (key != omitted)
      out.emplace_back(key, value);
  return out;
}

/// Posts F4 `operation_assessment` for an ordinary operator-Stop node.
void PostStopAssessment(OwnerRig &rig, const std::uint64_t submit, const std::string &state,
                        Object recovery_assessment, const std::int64_t stop_event = 1) {
  const CanonicalValue id = Int(static_cast<std::int64_t>(submit));
  rig.engine.PostFact(
      std::string(el::kFactOperationAssessment), {{"request_id", id}},
      {{"operation", Obj({{"state", Text(state)},
                          {"stop_event_id", Int(stop_event)},
                          {"operation_id", id},
                          {"operation_revision", Int(10)},
                          {"participants",
                           Arr({Obj({{"state", Text(state)},
                                     {"resources", Arr({Text("arm")})},
                                     {"terminal_fact",
                                      Obj({{"kind", Text("stopped")}, {"effect", Text("effect_settled")}})}})})}})},
       {"operation_id", id},
       {"recovery_assessment", CanonicalValue(std::move(recovery_assessment))},
       {"recovery_participants", Arr({})}});
  rig.engine.Settle();
}

// KEEP-AS-REFERENCE test_recent_control_trace_rotates_without_a_lifetime_command_ceiling:
// 10,000 audit events rotate the 256-entry ring without a ceiling (revision
// 10,001, oldest kept event 9,745) and one more audit keeps the tail at 10,001.
TEST(RuntimeControlsRef6, RecentControlTraceRotatesWithoutALifetimeCommandCeiling) {
  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  Progress progress;
  StateSink sink;
  engine.leaves.scripts["n"] = Fails();

  RunOwnerSetup setup;
  setup.program_run_id = 1U;
  setup.node_ids = {"n"};
  OwnedLeaf leaf;
  leaf.node_id = "test.fail";
  leaf.recovery_policy = RecoveryPolicy::kPauseForOperator;
  leaf.motion = false;
  setup.leaves = {{"n", leaf}};

  RunOwner owner(std::move(setup), requests, progress, sink);
  RunSetup run_setup;
  run_setup.program_run_id = 1U;
  run_setup.root = Leaf("n");
  run_setup.leaves = &engine.leaves;
  run_setup.observer = &owner;
  run_setup.holds = &owner;
  auto opened = engine.loop.OpenRun(std::move(run_setup));
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened));
  owner.Attach(*std::get<EngineRun *>(opened));
  engine.Settle();

  // Each retry emits two audit events (program_node_retry + cycle_recovery_action_applied).
  for (int i = 0; i < 5000; ++i) {
    const auto offers = owner.Offers();
    ASSERT_EQ(offers.size(), 1U) << i;
    owner.Post(RunCommand{static_cast<std::uint64_t>(i + 1),
                          "apply_recovery_action",
                          {{"request_key", Text("0123456789abcdef0123456789abcdef")},
                           {"offer_id", Text(offers[0].offer_id)},
                           {"offer_revision", Int(static_cast<std::int64_t>(offers[0].offer_revision))},
                           {"action_id", Text("retry_runtime_step")}}});
    engine.Settle();
  }

  const Object projection = owner.RuntimeControlsObject();
  const Object &controls = Member(projection, "runtime_controls").as_object();
  EXPECT_EQ(Member(controls, "schema_version"), Text("manyforge.program_runtime_controls.v4"));
  EXPECT_EQ(Member(controls, "runtime_control_revision"), Int(10001));
  const auto &audit = Member(controls, "audit").as_array();
  ASSERT_EQ(audit.size(), 256U);
  EXPECT_EQ(Member(audit[0].as_object(), "event_revision"), Int(9745));

  owner.MarkReset("0123456789abcdef0123456789abcdef", Text("operator"));
  const Object after_projection = owner.RuntimeControlsObject();
  const Object &after_controls = Member(after_projection, "runtime_controls").as_object();
  const auto &after_audit = Member(after_controls, "audit").as_array();
  ASSERT_EQ(after_audit.size(), 256U);
  EXPECT_EQ(Member(after_audit.back().as_object(), "event_revision"), Int(10001));
}

// KEEP-AS-REFERENCE test_operator_stop_recovery_uses_owner_fence_not_failure_retry_policy:
// an operator Stop under allow_intervention=false, max_retries=0 uses the owner
// fence (enabling replan_from_stopped_state and reset_cycle, disabling
// manual_result with operator_stop_requires_owner_recovery and null
// details/origin), and a new hold_revision produces a distinct offer revision.
TEST(RuntimeControlsRef6, OperatorStopRecoveryUsesOwnerFenceNotFailureRetryPolicy) {
  OwnerRig rig;  // default kFail: allow_intervention=false, max_retries=0
  const std::uint64_t submit = rig.Submit("arm_move");
  rig.Scope({"arm_move"}, {"arm_move"}, 3U);
  PostStopAssessment(rig, submit, "stopped",
                     {{"acknowledged_non_moving", Flag(true)},
                      {"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})},
                      {"assessment_revision", Int(7)},
                      {"control_command_epoch", Int(8)},
                      {"evidence_refs", Arr({Text("event.1")})},
                      {"execution_id", Int(9)},
                      {"operation_revision", Int(10)},
                      {"recovery_class", Text("ordinary_operator_stop")},
                      {"status", Text("retry_ready")},
                      {"backend_stop_confirmed", Flag(true)},
                      {"execution_state", Text("Stopped")},
                      {"retry_admissible", Flag(true)},
                      {"stop_event_id", Int(1)}});
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 3U);

  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const RecoveryOffer selected = offers[0];
  const Object *replan = ActionRow(selected.wire, "replan_from_stopped_state");
  ASSERT_NE(replan, nullptr);
  EXPECT_EQ(Member(*replan, "enabled"), Flag(true));
  const Object *reset = ActionRow(selected.wire, "reset_cycle");
  ASSERT_NE(reset, nullptr);
  EXPECT_EQ(CanonicalValue(*reset),
            Obj({{"action_id", Text("reset_cycle")},
                 {"requires_confirmation", Flag(true)},
                 {"performs_backend_reset", Flag(true)},
                 {"enabled", Flag(true)},
                 {"disabled_reason_code", CanonicalValue()}}));
  EXPECT_EQ(Member(selected.wire, "manual_result"),
            Obj({{"enabled", Flag(false)}, {"disabled_reason_code", Text("operator_stop_requires_owner_recovery")}}));
  EXPECT_TRUE(Member(selected.wire, "details").is_null());
  EXPECT_TRUE(Member(selected.wire, "origin").is_null());

  rig.Scope({"arm_move"}, {}, 4U);
  const auto newer_offers = rig.owner->Offers();
  ASSERT_EQ(newer_offers.size(), 1U);
  EXPECT_NE(newer_offers[0].offer_id, selected.offer_id);
  EXPECT_EQ(newer_offers[0].offer_revision, selected.offer_revision + 1U);
}

// KEEP-AS-REFERENCE test_operator_stop_reset_waits_for_proven_non_moving_state:
// an unsettled operator Stop disables reset_cycle with
// operator_stop_not_physically_settled; once settled (even with an expired
// observation deadline), valid_until_ns is omitted and both reset_cycle and
// replan_from_stopped_state are enabled.
TEST(RuntimeControlsRef6, OperatorStopResetWaitsForProvenNonMovingState) {
  OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  PostStopAssessment(rig, submit, "stopped",
                     {{"acknowledged_non_moving", Flag(false)},
                      {"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})},
                      {"assessment_revision", Int(7)},
                      {"execution_state", Text("Stopped")},
                      {"recovery_class", Text("ordinary_operator_stop")},
                      {"status", Text("action_required")},
                      {"stop_event_id", Int(1)}});
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 2U);

  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const Object *reset = ActionRow(offers[0].wire, "reset_cycle");
  ASSERT_NE(reset, nullptr);
  EXPECT_EQ(Member(*reset, "enabled"), Flag(false));
  EXPECT_EQ(Member(*reset, "disabled_reason_code"), Text("operator_stop_not_physically_settled"));

  PostStopAssessment(rig, submit, "stopped",
                     {{"acknowledged_non_moving", Flag(false)},
                      {"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})},
                      {"assessment_revision", Int(8)},
                      {"backend_stop_confirmed", Flag(true)},
                      {"execution_state", Text("Stopped")},
                      {"recovery_class", Text("ordinary_operator_stop")},
                      {"retry_admissible", Flag(true)},
                      {"status", Text("retry_ready")},
                      {"stop_event_id", Int(1)},
                      {"observed_state_valid_until_ns", Int(rig.engine.clock.Now() - 1)}});
  const auto settled = rig.owner->Offers();
  ASSERT_EQ(settled.size(), 1U);
  EXPECT_FALSE(HasKey(settled[0].wire, "valid_until_ns"));
  const Object *settled_reset = ActionRow(settled[0].wire, "reset_cycle");
  ASSERT_NE(settled_reset, nullptr);
  EXPECT_EQ(Member(*settled_reset, "enabled"), Flag(true));
  EXPECT_TRUE(Member(*settled_reset, "disabled_reason_code").is_null());
  const Object *replan = ActionRow(settled[0].wire, "replan_from_stopped_state");
  ASSERT_NE(replan, nullptr);
  EXPECT_EQ(Member(*replan, "enabled"), Flag(true));
}

// KEEP-AS-REFERENCE test_released_operator_stop_projects_no_stale_offer:
// when the owner assessment becomes recovery_class="none" and
// status="unavailable", no stale operator-Stop offer is projected.
TEST(RuntimeControlsRef6, ReleasedOperatorStopProjectsNoStaleOffer) {
  OwnerRig rig;
  rig.OperatorStop({"arm_move"}, 2U);
  ASSERT_EQ(rig.owner->Offers().size(), 1U);
  PostStopAssessment(rig, rig.Submit("arm_move"), "stopped",
                     {{"allowed_actions", Arr({})},
                      {"recovery_class", Text("none")},
                      {"status", Text("unavailable")},
                      {"stop_event_id", Int(0)}});
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_TRUE(Member(rig.owner->RuntimeControlsObject(), "recovery_offer").is_null());
}

// KEEP-AS-REFERENCE test_operator_stop_reset_requires_the_operation_stop_event:
// reset_cycle requires both stop_event_id > 0 and backend_stop_confirmed == true
// on the assessment.
TEST(RuntimeControlsRef6, OperatorStopResetRequiresTheOperationStopEvent) {
  OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  rig.Scope({"arm_move"}, {"arm_move"}, 2U);
  const auto post = [&](const std::int64_t stop_event_id, const bool confirmed) {
    PostStopAssessment(rig, submit, "stopped",
                       {{"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})},
                        {"backend_stop_confirmed", Flag(confirmed)},
                        {"execution_state", Text("Stopped")},
                        {"recovery_class", Text("ordinary_operator_stop")},
                        {"retry_admissible", Flag(true)},
                        {"status", Text("retry_ready")},
                        {"stop_event_id", Int(stop_event_id)}},
                       4);
  };
  const auto reset_enabled = [&]() -> bool {
    const auto offers = rig.owner->Offers();
    EXPECT_EQ(offers.size(), 1U);
    const Object *row = offers.empty() ? nullptr : ActionRow(offers[0].wire, "reset_cycle");
    EXPECT_NE(row, nullptr);
    return row != nullptr && Member(*row, "enabled").as_bool();
  };

  post(4, false);  // Record the exact Stop before testing diminished Reset evidence.
  rig.Result(submit, {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 2U);
  post(0, true);
  EXPECT_FALSE(reset_enabled());
  post(4, true);
  EXPECT_TRUE(reset_enabled());
  post(4, false);
  EXPECT_FALSE(reset_enabled());
}

// KEEP-AS-REFERENCE test_owner_backed_retry_requires_confirmed_non_moving_state:
// an owner-backed failure hold without a recovery_assessment omits
// retry_runtime_step, while an ownerless failure hold enables it.
TEST(RuntimeControlsRef6, OwnerBackedRetryRequiresConfirmedNonMovingState) {
  {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    const std::uint64_t submit = rig.Submit("tool_move");
    const CanonicalValue id = Int(static_cast<std::int64_t>(submit));
    rig.engine.PostFact(
        std::string(el::kFactOperationAssessment), {{"request_id", id}},
        {{"operation", Obj({{"state", Text("failed")},
                            {"stop_event_id", Int(0)},
                            {"operation_id", id},
                            {"operation_revision", Int(2)},
                            {"participants",
                             Arr({Obj({{"state", Text("failed")},
                                       {"resources", Arr({Text("arm")})},
                                       {"terminal_fact",
                                        Obj({{"kind", Text("local_failure")}, {"effect", Text("known_no_effect")}})}})})}})},
         {"operation_id", id},
         {"recovery_assessment", CanonicalValue()},
         {"recovery_participants", Arr({})}});
    rig.engine.Settle();
    rig.Result(submit, {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                {"message", Text("no path")},
                                                {"details", Obj({})}})}});
    for (const auto *stop : rig.Sent("stop_program_selection"))
      rig.engine.Answer(stop->request_id);
    rig.engine.Settle();

    const auto offers = rig.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    EXPECT_EQ(ActionRow(offers[0].wire, "retry_runtime_step"), nullptr);
  }
  {
    OwnerRig ownerless(RecoveryPolicy::kPauseForOperator);
    ownerless.Refuse(ownerless.Submit("tool_move"), "planning_no_feasible_plan");
    for (const auto *stop : ownerless.Sent("stop_program_selection"))
      ownerless.engine.Answer(stop->request_id);
    ownerless.engine.Settle();

    const auto offers = ownerless.owner->Offers();
    ASSERT_EQ(offers.size(), 1U);
    const Object *retry = ActionRow(offers[0].wire, "retry_runtime_step");
    ASSERT_NE(retry, nullptr);
    EXPECT_EQ(Member(*retry, "enabled"), Flag(true));
  }
}

// KEEP-AS-REFERENCE test_operator_question_offer_is_stable_and_shares_the_offer_revision:
// operator question offers keep stable sha256 ids, do not alias returned
// copies, advance offer_revision on message/attempt changes, share the revision
// counter with recovery offers without churning other questions, and fence
// offer_id on cycle_generation (on a cycle with generation 7, whose own
// RunOwner starts its per-run offer_revision at 1).
TEST(RuntimeControlsRef6, OperatorQuestionOfferIsStableAndSharesTheOfferRevision) {
  auto make_setup = [](const std::uint64_t cycle_generation) {
    RunOwnerSetup setup;
    setup.program_run_id = 1U;
    setup.cycle_generation = cycle_generation;
    setup.recovery_fences = {{"program_generation", Int(11)},
                             {"deployment_generation", Int(12)},
                             {"scene_admission_epoch", Int(13)},
                             {"pose_source_apply_generation", Int(14)}};
    setup.capture = {
        {"program_binding_id", Text("sha256:" + std::string(64U, 'b'))},
        {"retained_bundle_id", Text("sha256:" + std::string(64U, 'a'))},
        {"graph_revision", Text("sha256:" + std::string(64U, 'b'))},
        {"owner_identities", Arr({Obj({{"role", Text("program_runner")},
                                       {"application_start_id", Text("3f9a000000000001")}})})}};
    setup.node_ids = {"ask_bin_full", "ask_tools", "move_1"};
    OwnedLeaf q_leaf;
    q_leaf.node_id = "operator.request_choice";
    OwnedLeaf m_leaf;
    m_leaf.node_id = "motion.move_to_pose";
    m_leaf.recovery_policy = RecoveryPolicy::kPauseForOperator;
    setup.leaves = {{"ask_bin_full", q_leaf}, {"ask_tools", q_leaf}, {"move_1", m_leaf}};
    return setup;
  };

  auto question_payload = [](const std::string &message) {
    return Object{{"message", Text(message)},
                  {"severity", Text("warning")},
                  {"options", Arr({Obj({{"option_id", Text("continue")},
                                        {"label", Text("Bin emptied, continue")},
                                        {"result", Text("success")}}),
                                   Obj({{"option_id", Text("abort")},
                                        {"label", Text("Abort this cycle")},
                                        {"result", Text("failure")}})})},
                  {"hold_motion_group_ids", Arr({Text("left_arm")})}};
  };

  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  Progress progress;
  StateSink sink;
  RunOwner owner(make_setup(6U), requests, progress, sink);

  owner.OnLeafEntered(NodeAttempt{1U, "ask_bin_full", 41U});
  owner.Open(NodeAttempt{1U, "ask_bin_full", 41U}, question_payload("Bin is full. Empty it, then choose."));
  auto initial = owner.QuestionOffers();
  ASSERT_EQ(initial.size(), 1U);
  Object offer = initial[0];
  const std::string offer_id = Member(offer, "offer_id").as_string();
  EXPECT_TRUE(offer_id.starts_with("sha256:") && offer_id.size() == 71U);
  EXPECT_EQ(offer,
            (Object{{"schema_version", Text("manyforge.program_operator_question.v1")},
                    {"offer_id", Text(offer_id)},
                    {"offer_revision", Int(1)},
                    {"program_run_id", Int(1)},
                    {"node_instance_id", Text("ask_bin_full")},
                    {"node_attempt_id", Int(41)},
                    {"message", Text("Bin is full. Empty it, then choose.")},
                    {"severity", Text("warning")},
                    {"options", Arr({Obj({{"option_id", Text("continue")},
                                          {"label", Text("Bin emptied, continue")},
                                          {"result", Text("success")}}),
                                     Obj({{"option_id", Text("abort")},
                                          {"label", Text("Abort this cycle")},
                                          {"result", Text("failure")}})})},
                    {"hold_motion_group_ids", Arr({Text("left_arm")})}}));

  EXPECT_EQ(owner.QuestionOffers().at(0), offer);
  for (auto &[key, value] : offer)
    if (key == "options")
      value = Arr({});
  EXPECT_FALSE(Member(owner.QuestionOffers().at(0), "options").as_array().empty());

  owner.Open(NodeAttempt{1U, "ask_bin_full", 41U}, question_payload("Bin is still full."));
  const Object changed = owner.QuestionOffers().at(0);
  EXPECT_EQ(Member(changed, "offer_revision"), Int(2));
  EXPECT_NE(Member(changed, "offer_id"), Text(offer_id));

  owner.OnLeafEntered(NodeAttempt{1U, "ask_bin_full", 42U});
  owner.Open(NodeAttempt{1U, "ask_bin_full", 42U}, question_payload("Bin is still full."));
  const Object retried = owner.QuestionOffers().at(0);
  EXPECT_EQ(Member(retried, "offer_revision"), Int(3));
  EXPECT_EQ(Member(retried, "node_attempt_id"), Int(42));

  owner.OnLeafEntered(NodeAttempt{1U, "move_1", 1U});
  const NodeFailure failure{"motion_intervention", "blocked", {}, "kernel"};
  owner.OnLeafFinished(NodeAttempt{1U, "move_1", 1U}, LeafEnd::kFailed, false, &failure);
  const auto recovery = owner.Offers();
  ASSERT_EQ(recovery.size(), 1U);
  EXPECT_EQ(recovery[0].offer_revision, 4U);

  owner.OnLeafEntered(NodeAttempt{1U, "ask_tools", 10U});
  owner.Open(NodeAttempt{1U, "ask_tools", 10U}, question_payload("Bin is still full."));
  const auto both = owner.QuestionOffers();
  ASSERT_EQ(both.size(), 2U);
  const Object *first_kept = nullptr;
  const Object *other = nullptr;
  for (const auto &row : both) {
    const std::string node = Member(row, "node_instance_id").as_string();
    if (node == "ask_bin_full")
      first_kept = &row;
    else if (node == "ask_tools")
      other = &row;
  }
  ASSERT_NE(first_kept, nullptr);
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(Member(*other, "offer_revision"), Int(5));
  EXPECT_NE(Member(*other, "offer_id"), Text(offer_id));
  EXPECT_EQ(*first_kept, retried);

  RunOwner fenced_owner(make_setup(7U), requests, progress, sink);
  fenced_owner.OnLeafEntered(NodeAttempt{1U, "ask_bin_full", 42U});
  fenced_owner.Open(NodeAttempt{1U, "ask_bin_full", 42U}, question_payload("Bin is still full."));
  const Object fenced = fenced_owner.QuestionOffers().at(0);
  EXPECT_NE(Member(fenced, "offer_id"), Member(retried, "offer_id"));
}

// KEEP-AS-REFERENCE test_each_audit_event_goes_to_history_stamped_and_the_ring_is_unchanged:
// each audit event goes to History stamped with monotonic and UTC times and the
// same facts without `kind`; mutating the History copy never aliases the ring.
TEST(RuntimeControlsRef6, EachAuditEventGoesToHistoryStampedAndTheRingIsUnchanged) {
  OwnerRigOptions options;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kPauseForOperator, false, {}, false, options);

  const Nanoseconds before_ns = rig.engine.clock.Now();
  rig.engine.clock.Advance(10 * kMillisecond);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  for (const auto *stop : rig.Sent("stop_program_selection"))
    if (rig.answered.insert(stop->request_id).second)
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();

  const RecoveryOffer first_offer = rig.owner->Offers().at(0);
  rig.Command(1U, "apply_recovery_action",
              {{"request_key", Text("0123456789abcdef0123456789abcdef")},
               {"offer_id", Text(first_offer.offer_id)},
               {"offer_revision", Int(static_cast<std::int64_t>(first_offer.offer_revision))},
               {"action_id", Text("retry_runtime_step")}});
  rig.AnswerAttention();

  rig.engine.clock.Advance(10 * kMillisecond);
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  for (const auto *stop : rig.Sent("stop_program_selection"))
    if (rig.answered.insert(stop->request_id).second)
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();

  const RecoveryOffer second_offer = rig.owner->Offers().at(0);
  rig.Command(2U, "manual_result",
              {{"node_instance_id", Text("tool_move")},
               {"node_attempt_id", Int(static_cast<std::int64_t>(second_offer.node_attempt_id))},
               {"outcome", Text("succeeded")}});

  rig.engine.clock.Advance(10 * kMillisecond);
  rig.owner->MarkReset("0123456789abcdef0123456789abcdef", Text("composer_ui"));
  const Nanoseconds after_ns = rig.engine.clock.Now();

  const Object projection = rig.owner->RuntimeControlsObject();
  const auto &audit = Member(Member(projection, "runtime_controls").as_object(), "audit").as_array();
  ASSERT_EQ(audit.size(), 4U);
  std::vector<std::string> kinds;
  for (const auto &entry : audit)
    kinds.push_back(Member(entry.as_object(), "kind").as_string());
  EXPECT_EQ(kinds, (std::vector<std::string>{"program_node_retry", "cycle_recovery_action_applied",
                                             "manual_result_staged", "program_runtime_controls_reset"}));

  EXPECT_EQ(audit[1],
            Obj({{"event_revision", Int(2)},
                 {"kind", Text("cycle_recovery_action_applied")},
                 {"offer_id", Text(first_offer.offer_id)},
                 {"action_id", Text("retry_runtime_step")},
                 {"node_instance_id", Text("tool_move")},
                 {"node_attempt_id", Int(static_cast<std::int64_t>(first_offer.node_attempt_id))},
                 {"cycle_resumed", Flag(true)}}));

  ASSERT_EQ(rig.records.events.size(), audit.size());
  for (std::size_t i = 0U; i < audit.size(); ++i) {
    const Object &entry = audit[i].as_object();
    const Object &event = rig.records.events[i].as_object();
    EXPECT_EQ(Member(event, "program_run_id"), Int(7)) << i;
    EXPECT_EQ(Member(event, "event"), Member(entry, "kind")) << i;
    EXPECT_EQ(Member(event, "outcome"), Text("recorded")) << i;
    EXPECT_TRUE(Member(event, "error").is_null()) << i;
    EXPECT_EQ(Member(event, "facts").as_object(), ObjectWithout(entry, "kind")) << i;
    const Nanoseconds occurred = std::stoll(Member(event, "occurred_at_ns").as_string());
    EXPECT_GE(occurred, before_ns) << i;
    EXPECT_LE(occurred, after_ns) << i;
    EXPECT_TRUE(Member(event, "occurred_at_wall").as_string().ends_with("+00:00")) << i;
  }

  Object event_copy = rig.records.events[1].as_object();
  for (auto &[key, value] : event_copy) {
    if (key != "facts")
      continue;
    Object mutated = value.as_object();
    for (auto &[fact_key, fact_value] : mutated)
      if (fact_key == "offer_id")
        fact_value = Text("changed");
    value = CanonicalValue(std::move(mutated));
  }
  rig.records.events[1] = CanonicalValue(std::move(event_copy));
  const Object after_mutation = rig.owner->RuntimeControlsObject();
  const auto &ring = Member(Member(after_mutation, "runtime_controls").as_object(), "audit").as_array();
  EXPECT_EQ(Member(ring[1].as_object(), "offer_id"), Text(first_offer.offer_id));
}

// KEEP-AS-REFERENCE test_recovery_offer_is_stable_policy_filtered_and_generation_fenced:
// owner failure offers project origin {kind: "owner", node_instance_id, owner_api: "kernel.operation"},
// omit valid_until_ns, remain stable across re-reads, and enable retry_runtime_step when
// acknowledged_non_moving becomes true. (Per DX-4278 #1, per-query policy override has no equivalent.)
TEST(RuntimeControlsRef6, RecoveryOfferProjectsOwnerOriginAndIsStable) {
  OwnerRig rig(RecoveryPolicy::kPauseForOperator);
  const std::uint64_t submit = rig.Submit("tool_move");
  const CanonicalValue id = Int(static_cast<std::int64_t>(submit));
  auto post_assessment = [&](const bool non_moving, const std::string &status) {
    rig.engine.PostFact(
        std::string(el::kFactOperationAssessment), {{"request_id", id}},
        {{"operation", Obj({{"state", Text("failed")},
                            {"stop_event_id", Int(0)},
                            {"operation_id", id},
                            {"operation_revision", Int(2)},
                            {"participants",
                             Arr({Obj({{"state", Text("failed")},
                                       {"resources", Arr({Text("arm")})},
                                       {"terminal_fact",
                                        Obj({{"kind", Text("local_failure")}, {"effect", Text("known_no_effect")}})}})})}})},
         {"operation_id", id},
         {"recovery_assessment",
          Obj({{"recovery_class", Text("planning_failed")},
               {"status", Text(status)},
               {"execution_state", Text("Failed")},
               {"eligible_close", Flag(true)},
               {"acknowledged_non_moving", Flag(non_moving)},
               {"assessment_revision", Int(non_moving ? 5 : 4)},
               {"allowed_actions", Arr({Text("acknowledge_and_continue")})}})},
         {"recovery_participants", Arr({})}});
    rig.engine.Settle();
  };

  post_assessment(false, "action_required");
  rig.Result(submit, {{"outcome", Text("failed")},
                      {"terminal_error", Obj({{"code", Text("planning_failed")},
                                              {"message", Text("no path")},
                                              {"details", Obj({{"phase", Text("plan")}})}})}});
  for (const auto *stop : rig.Sent("stop_program_selection"))
    if (rig.answered.insert(stop->request_id).second)
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();

  const auto first = rig.owner->Offers();
  ASSERT_EQ(first.size(), 1U);
  const Object &wire = first[0].wire;
  EXPECT_EQ(Member(wire, "schema_version"), Text("manyforge.cycle_recovery_offer.v6"));
  EXPECT_EQ(Member(wire, "retries_used"), Int(0));
  EXPECT_EQ(Member(wire, "reason_code"), Text("planning_failed"));
  EXPECT_EQ(Member(wire, "origin"),
            Obj({{"kind", Text("owner")}, {"node_instance_id", Text("tool_move")},
                 {"owner_api", Text("kernel.operation")}}));
  EXPECT_FALSE(HasKey(wire, "valid_until_ns"));
  const Object *ack = ActionRow(wire, "acknowledge_and_continue");
  ASSERT_NE(ack, nullptr);
  EXPECT_EQ(Member(*ack, "enabled"), Flag(true));
  EXPECT_EQ(ActionRow(wire, "retry_runtime_step"), nullptr);

  // Repeated read keeps identical offer_id and offer_revision.
  const auto repeated = rig.owner->Offers();
  ASSERT_EQ(repeated.size(), 1U);
  EXPECT_EQ(repeated[0].offer_id, first[0].offer_id);
  EXPECT_EQ(repeated[0].offer_revision, first[0].offer_revision);

  // Once acknowledged_non_moving becomes true, status is retry_ready and retry_runtime_step is enabled.
  post_assessment(true, "retry_ready");
  const auto ready = rig.owner->Offers();
  ASSERT_EQ(ready.size(), 1U);
  const Object *retry = ActionRow(ready[0].wire, "retry_runtime_step");
  ASSERT_NE(retry, nullptr);
  EXPECT_EQ(Member(*retry, "enabled"), Flag(true));
}

// KEEP-AS-REFERENCE test_recovery_offer_names_only_a_kernel_operation_number:
// an owner-backed hold with an integer operation_id projects that number, while
// a non-numeric task id stays owner-backed with operation_id == null and
// identical non-volatile offer fields.
TEST(RuntimeControlsRef6, RecoveryOfferNamesOnlyAKernelOperationNumber) {
  auto offer_for = [](const CanonicalValue &task_id) -> Object {
    OwnerRig rig(RecoveryPolicy::kPauseForOperator);
    const std::uint64_t submit = rig.Submit("tool_move");
    const CanonicalValue req = Int(static_cast<std::int64_t>(submit));
    rig.engine.PostFact(
        std::string(el::kFactOperationAssessment), {{"request_id", req}},
        {{"operation", Obj({{"state", Text("failed")},
                            {"stop_event_id", Int(0)},
                            {"operation_id", task_id},
                            {"operation_revision", Int(2)},
                            {"participants", Arr({})}})},
         {"operation_id", task_id},
         {"recovery_assessment",
          Obj({{"recovery_class", Text("planning_failed")},
               {"status", Text("action_required")},
               {"eligible_close", Flag(true)},
               {"acknowledged_non_moving", Flag(false)},
               {"assessment_revision", Int(4)},
               {"allowed_actions", Arr({Text("acknowledge_and_continue")})}})},
         {"recovery_participants", Arr({})}});
    rig.engine.Settle();
    rig.Result(submit, {{"outcome", Text("failed")},
                        {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                {"message", Text("no path")},
                                                {"details", Obj({})}})}});
    for (const auto *stop : rig.Sent("stop_program_selection"))
      if (rig.answered.insert(stop->request_id).second)
        rig.engine.Answer(stop->request_id);
    rig.engine.Settle();
    const auto offers = rig.owner->Offers();
    EXPECT_EQ(offers.size(), 1U);
    return offers.empty() ? Object{} : offers[0].wire;
  };

  const Object numeric = offer_for(Int(5));
  const Object textual = offer_for(Text("0123456789abcdef0123456789abcdef"));
  EXPECT_EQ(Member(numeric, "operation_id"), Int(5));
  EXPECT_TRUE(Member(textual, "operation_id").is_null());
  EXPECT_EQ(ObjectWithout(numeric, "operation_id"), ObjectWithout(textual, "operation_id"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
