// S2.8 pass 6 (batch B2): reference tests of
// manyforge_program_runner/tests/test_runtime.py on the cycle owner rig
// (cycle_rig_support.hpp). The RunOwner+ValueStore case is kept apart in
// test_ref6_test_runtime_b2_owner.cpp (the two rigs' helpers collide in one
// translation unit).

#include "cycle_rig_support.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] bool HasKey(const Object &object, const std::string &name) {
  return std::any_of(object.begin(), object.end(), [&](const auto &entry) { return entry.first == name; });
}

[[nodiscard]] const Object *AllowedCommandRow(const Object &frame, const std::string &command_kind) {
  const CanonicalValue &allowed = Member(frame, "allowed_commands");
  if (!allowed.is_array())
    return nullptr;
  for (const auto &row : allowed.as_array())
    if (row.is_object() && Member(row.as_object(), "command_kind") == Text(command_kind))
      return &row.as_object();
  return nullptr;
}

[[nodiscard]] std::set<std::string> PendingInflightKeys(const std::vector<JournalCommit> &commits) {
  std::set<std::string> pending;
  for (const auto &commit : commits)
    for (const auto &edit : commit.edits) {
      if (const auto *put = std::get_if<InflightPut>(&edit))
        pending.insert(put->request_key);
      else if (const auto *del = std::get_if<InflightDelete>(&edit))
        pending.erase(del->request_key);
    }
  return pending;
}

// KEEP-AS-REFERENCE test_runtime.py::test_program_runtime_reset_from_terminal_partial_stop_releases_cycle_claim
// Resetting from a terminal stopped cycle moves to idle_after_reset at generation 2,
// retires the run without pending inflight commands, and releases the cycle claim with explicit_reset.
TEST(RuntimeB2Reference, ResetFromTerminalStopReleasesCycleClaim) {
  CycleRig rig;
  rig.Start();
  rig.ProgramEnd();
  ASSERT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  ASSERT_EQ(rig.owner.run_owner()->state(), RunState::kStopped);
  const std::string terminal_ref = rig.journal.cycle().terminal_reference.value_or(std::string());
  ASSERT_FALSE(terminal_ref.empty());

  const std::string reset_key = "40000000000000020000000000000002";
  rig.Post(2U, "reset_cycle",
           {{"request_key", Text(reset_key)},
            {"source_label", Text("operator_ui")},
            {"program_run_id", IntegerValue(1)},
            {"expected_cycle_generation", IntegerValue(1)},
            {"expected_claim_generation", IntegerValue(5)},
            {"terminal_reference", Text(terminal_ref)},
            {"settlement_evidence_digest", Text(terminal_ref)}},
           reset_key);
  ASSERT_EQ(rig.Sent("stop_program_run").size(), 1U);
  rig.AnswerHost("stop_program_run", {});
  rig.AnswerReleases();

  EXPECT_EQ(rig.owner.cycle_generation(), 2U);
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  const Object frame = FrameOf(rig.owner);
  EXPECT_EQ(Member(frame, "cycle_generation"), IntegerValue(2));
  EXPECT_EQ(Member(frame, "state"), Text("idle_after_reset"));
  EXPECT_TRUE(Member(Member(frame, "runner_commands").as_object(), "in_progress").is_null());

  EXPECT_EQ(rig.Sent("stop_program_run").size(), 1U);
  const auto releases = rig.Sent("cell_admission_release");
  ASSERT_EQ(releases.size(), 1U);
  const Object &release = Member(releases[0]->members, "request").as_object();
  EXPECT_EQ(Member(Member(release, "settlement").as_object(), "settlement_kind"), Text("explicit_reset"));
  EXPECT_EQ(Member(Member(release, "settlement").as_object(), "evidence_digest"), Text(terminal_ref));
  EXPECT_EQ(Member(release, "owner_transaction_id"), IntegerValue(1));
  EXPECT_EQ(Member(release, "request_key"), Text(reset_key));
  EXPECT_FALSE(HasKey(release, "request_payload_digest"));

  const auto closes = rig.Sent("close_run");
  ASSERT_EQ(closes.size(), 1U);
  EXPECT_EQ(Member(closes[0]->members, "program_run_id"), IntegerValue(1));
  EXPECT_EQ(std::count_if(rig.manager.sent.begin(), rig.manager.sent.end(),
                          [](const el::Request &request) { return request.command == "close_run"; }),
            std::ptrdiff_t{1});
  EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 2U);
  // kernel_client.py `reset_rule_activation`: no members (the host's
  // decoder takes exactly the envelope).
  for (const auto *sent : rig.Sent("reset_rule_activation"))
    EXPECT_TRUE(sent->members.empty());
  EXPECT_EQ(rig.starter.released, 1);
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
  EXPECT_EQ(rig.owner.run_owner(), nullptr);

  rig.journal.Close();
  EXPECT_TRUE(PendingInflightKeys(rig.file.commits).empty());
}

// KEEP-AS-REFERENCE test_runtime.py::test_reset_publishes_resetting_until_motion_is_terminal
// A Reset during an active run publishes resetting/stopping (disallowing program_run and
// program_reset, omitting program_stop, with no close_run or claim release yet) until the
// run becomes terminal, both when stop settles first and when completion wins before stop.
TEST(RuntimeB2Reference, ResetPublishesResettingUntilMotionIsTerminal) {
  for (const bool completion_wins_before_stop : {false, true}) {
    SCOPED_TRACE(completion_wins_before_stop);
    CycleRig rig;
    rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
    rig.Start();
    const el::Request *motion = rig.Last("test_command");
    ASSERT_NE(motion, nullptr);

    const std::string reset_key = "40000000000000030000000000000001";
    const std::string forced_end_key = "41000000000000030000000000000001";
    rig.Post(2U, "reset_cycle",
             {{"request_key", Text(reset_key)},
              {"source_label", Text("operator_ui")},
              {"program_run_id", IntegerValue(1)},
              {"expected_cycle_generation", IntegerValue(1)},
              {"expected_claim_generation", IntegerValue(5)}},
             reset_key);

    const el::Request *stop_req = rig.Last("stop_program_run");
    ASSERT_NE(stop_req, nullptr);
    EXPECT_EQ(Member(Member(Member(stop_req->members, "request").as_object(), "request_context").as_object(),
                     "request_key"),
              Text(forced_end_key));
    rig.AnswerHost("stop_program_run", {});

    if (!completion_wins_before_stop) {
      rig.engine.PostFact(
          std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
          {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                           {"held_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                           {"stopping_node_indices",
                                            CanonicalValue(CanonicalValue::Array{IntegerValue(0)})},
                                           {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                           {"ready_node_indices", CanonicalValue(CanonicalValue::Array{})}})},
           {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
      rig.engine.Settle();
    }

    const Object resetting = FrameOf(rig.owner);
    EXPECT_EQ(Member(resetting, "state"), Text("resetting"));
    EXPECT_EQ(Member(resetting, "reset_phase"), Text("stopping"));
    const Object *run_cmd = AllowedCommandRow(resetting, "program_run");
    ASSERT_NE(run_cmd, nullptr);
    EXPECT_EQ(Member(*run_cmd, "allowed"), CanonicalValue(false));
    EXPECT_EQ(AllowedCommandRow(resetting, "program_stop"), nullptr);
    const Object *reset_cmd = AllowedCommandRow(resetting, "program_reset");
    ASSERT_NE(reset_cmd, nullptr);
    EXPECT_EQ(Member(*reset_cmd, "allowed"), CanonicalValue(false));
    EXPECT_TRUE(rig.Sent("close_run").empty());
    EXPECT_TRUE(rig.Sent("cell_admission_release").empty());

    if (completion_wins_before_stop) {
      rig.engine.Answer(motion->request_id);
      rig.engine.Settle();
      ASSERT_NE(rig.owner.run_owner(), nullptr);
      EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kSucceeded);
    } else {
      rig.engine.PostFact(
          std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
          {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                           {"held_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                           {"stopping_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                           {"faulted_node_indices", CanonicalValue(CanonicalValue::Array{})},
                                           {"ready_node_indices", CanonicalValue(CanonicalValue::Array{})}})},
           {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
      rig.engine.Settle();
      ASSERT_NE(rig.owner.run_owner(), nullptr);
      EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kStopped);
    }

    rig.AnswerReleases();
    EXPECT_EQ(rig.owner.cycle_generation(), 2U);
    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
    EXPECT_EQ(rig.Sent("close_run").size(), 1U);
    EXPECT_EQ(rig.Sent("cell_admission_release").size(), 1U);
    EXPECT_EQ(rig.owner.run_owner(), nullptr);
    EXPECT_EQ(rig.starter.released, 1);
  }
}

// KEEP-AS-REFERENCE test_runtime.py::test_operator_motion_stop_reset_stops_tree_and_resets_cycle_once
// Applying reset_cycle from an operator-stop recovery offer drives resetting/stopping through
// stop_program_run, close_run, reset_rule_activation, and cell_admission_release to
// idle_after_reset gen 2 on one recovery_action row (0 "reset" rows) and audits
// program_runtime_controls_reset under the nested key.
TEST(RuntimeB2Reference, OperatorMotionStopResetStopsTreeAndResetsCycleOnce) {
  for (const bool pending_stop : {false, true}) {
    SCOPED_TRACE(pending_stop);
    CycleRig rig;
    rig.WithHistory();
    rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
    rig.Start();
    const el::Request *motion = rig.Last("test_command");
    ASSERT_NE(motion, nullptr);

    const CanonicalValue none(CanonicalValue::Array{});
    rig.engine.PostFact(
        std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
        {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)},
                                         {"held_node_indices", CanonicalValue(CanonicalValue::Array{IntegerValue(0)})},
                                         {"stopping_node_indices", none},
                                         {"faulted_node_indices", none},
                                         {"ready_node_indices", none}})},
         {"program_run_hold", CanonicalValue(Object{{"frozen", Text("none")}})}});
    const CanonicalValue op_id = IntegerValue(static_cast<std::int64_t>(motion->request_id));
    const Object participant{{"state", Text("stopped")},
                             {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                             {"terminal_fact", CanonicalValue(Object{{"kind", Text("stopped")},
                                                                     {"effect", Text("effect_settled")}})}};
    rig.engine.PostFact(
        std::string(el::kFactOperationAssessment), {{"request_id", op_id}},
        {{"operation", CanonicalValue(Object{{"state", Text("stopped")},
                                             {"stop_event_id", IntegerValue(3)},
                                             {"operation_id", op_id},
                                             {"operation_revision", IntegerValue(2)},
                                             {"participants", CanonicalValue(CanonicalValue::Array{
                                                                  CanonicalValue(participant)})}})},
         {"operation_id", op_id},
         {"recovery_assessment",
          CanonicalValue(Object{{"recovery_class", Text("ordinary_operator_stop")},
                                {"status", Text("retry_ready")},
                                {"reason_code", Text("")},
                                {"assessment_revision", IntegerValue(2)},
                                {"execution_state", Text("Stopped")},
                                {"backend_stop_confirmed", CanonicalValue(true)},
                                {"stop_event_id", IntegerValue(3)},
                                {"retry_admissible", CanonicalValue(true)},
                                {"allowed_actions", CanonicalValue(CanonicalValue::Array{
                                                        Text("replan_from_stopped_state"), Text("reset_cycle")})}})},
         {"recovery_participants", none}});
    rig.engine.Settle();

    ASSERT_NE(rig.owner.run_owner(), nullptr);
    const auto offers = rig.owner.run_owner()->Offers();
    ASSERT_EQ(offers.size(), 1U);
    ASSERT_NE(std::find(offers[0].actions.begin(), offers[0].actions.end(), "reset_cycle"), offers[0].actions.end());

    const std::string action_key = "40000000000000040000000000000009";
    const std::string nested_key = "43000000000000040000000000000009";
    const std::string forced_end_key = "41000000000000040000000000000009";
    rig.Post(2U, "apply_recovery_action",
             {{"request_key", Text(action_key)},
              {"source_label", Text("operator_ui")},
              {"offer_id", Text(offers[0].offer_id)},
              {"offer_revision", IntegerValue(static_cast<std::int64_t>(offers[0].offer_revision))},
              {"action_id", Text("reset_cycle")},
              {"reason", Text("operator Reset after motion Stop")}},
             action_key);

    EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
    const Object resetting_frame = FrameOf(rig.owner);
    EXPECT_EQ(Member(resetting_frame, "reset_phase"), Text("stopping"));
    EXPECT_EQ(Member(resetting_frame, "current_command_kind"), Text("program_reset"));
    EXPECT_EQ(Member(resetting_frame, "causal_request_key"), Text(nested_key));
    const Object &in_progress = Member(Member(resetting_frame, "runner_commands").as_object(), "in_progress").as_object();
    EXPECT_EQ(Member(in_progress, "kind"), Text("recovery_action"));
    EXPECT_EQ(Member(in_progress, "request_key"), Text(action_key));
    EXPECT_EQ(Member(in_progress, "step"), Text("stopping"));
    ASSERT_EQ(rig.Sent("stop_program_run").size(), 1U);
    const Object &stop_request = Member(rig.Sent("stop_program_run")[0]->members, "request").as_object();
    EXPECT_EQ(Member(Member(stop_request, "request_context").as_object(), "request_key"), Text(forced_end_key));
    EXPECT_EQ(Member(stop_request, "program_run_id"), IntegerValue(1));
    EXPECT_TRUE(rig.Sent("close_run").empty());
    EXPECT_TRUE(rig.Sent("cell_admission_release").empty());

    rig.AnswerHost("stop_program_run", {});
    if (pending_stop) {
      rig.engine.PostFact(
          std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
          {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(3)},
                                           {"held_node_indices", none},
                                           {"stopping_node_indices",
                                            CanonicalValue(CanonicalValue::Array{IntegerValue(0)})},
                                           {"faulted_node_indices", none},
                                           {"ready_node_indices", none}})},
           {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
      rig.engine.Settle();
      EXPECT_EQ(rig.owner.state(), CycleState::kResetting);
      EXPECT_EQ(Member(FrameOf(rig.owner), "reset_phase"), Text("stopping"));
      ASSERT_NE(rig.owner.run_owner(), nullptr);
      EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kStopping);
      EXPECT_TRUE(rig.Sent("close_run").empty());
      EXPECT_TRUE(rig.Sent("reset_rule_activation").empty());
      EXPECT_TRUE(rig.Sent("cell_admission_release").empty());

      rig.engine.PostFact(
          std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
          {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(3)},
                                           {"held_node_indices", none},
                                           {"stopping_node_indices", none},
                                           {"faulted_node_indices", none},
                                           {"ready_node_indices", none}})},
           {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
      rig.engine.Settle();
    } else {
      rig.ProgramEnd();
    }

    ASSERT_NE(rig.owner.run_owner(), nullptr);
    EXPECT_EQ(rig.owner.run_owner()->state(), RunState::kStopped);
    // runtime.py 7700-7707 (`reset_run`): settling closes the run on the host
    // (its terminal operations retire) before anything else; the claim is
    // released only after the host's close_run result (DX-4290).
    EXPECT_EQ(Member(FrameOf(rig.owner), "reset_phase"), Text("settling"));
    EXPECT_EQ(rig.Sent("close_run").size(), 1U);
    EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 0U);
    EXPECT_EQ(rig.Sent("cell_admission_release").size(), 0U);

    const Object controls =
        Member(rig.owner.run_owner()->RuntimeControlsObject(false), "runtime_controls").as_object();
    const auto &audit = Member(controls, "audit").as_array();
    ASSERT_FALSE(audit.empty());
    const Object &last_audit = audit.back().as_object();
    EXPECT_EQ(Member(last_audit, "kind"), Text("program_runtime_controls_reset"));
    EXPECT_EQ(Member(last_audit, "request_key"), Text(nested_key));
    EXPECT_EQ(Member(last_audit, "source_label"), Text("operator_ui"));
    EXPECT_EQ(Member(last_audit, "action_id"), Text("reset_cycle"));

    rig.AnswerReleases();

    EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
    EXPECT_EQ(rig.owner.cycle_generation(), 2U);
    EXPECT_EQ(rig.owner.run_owner(), nullptr);
    EXPECT_EQ(rig.starter.released, 1);
    EXPECT_EQ(rig.Sent("stop_program_run").size(), 1U);
    EXPECT_EQ(rig.Sent("close_run").size(), 1U);
    EXPECT_EQ(std::count_if(rig.manager.sent.begin(), rig.manager.sent.end(),
                            [](const el::Request &request) { return request.command == "close_run"; }),
              std::ptrdiff_t{1});
    EXPECT_EQ(rig.Sent("reset_rule_activation").size(), 1U);
    EXPECT_EQ(rig.Sent("cell_admission_release").size(), 1U);

    const Object idle = FrameOf(rig.owner);
    const Object &commands = Member(idle, "runner_commands").as_object();
    EXPECT_TRUE(Member(commands, "in_progress").is_null());
    const auto &ended = Member(commands, "ended").as_array();
    ASSERT_FALSE(ended.empty());
    const Object &row = ended[0].as_object();
    EXPECT_EQ(Member(row, "kind"), Text("recovery_action"));
    EXPECT_EQ(Member(row, "request_key"), Text(action_key));
    EXPECT_EQ(Member(row, "step"), Text("releasing"));
    EXPECT_EQ(Member(Member(row, "end").as_object(), "outcome"), Text("succeeded"));
    const auto reset_rows = std::count_if(ended.begin(), ended.end(), [](const CanonicalValue &entry) {
      return entry.is_object() && Member(entry.as_object(), "kind") == Text("reset");
    });
    EXPECT_EQ(reset_rows, std::ptrdiff_t{0});
    EXPECT_TRUE(Member(idle, "recovery_offer").is_null());
    EXPECT_TRUE(Member(idle, "runtime_controls").is_null());
    EXPECT_TRUE(Member(idle, "run").is_null());

    const auto reset_event =
        std::find_if(rig.records.events.begin(), rig.records.events.end(), [](const CanonicalValue &entry) {
          return entry.is_object() && Member(entry.as_object(), "event") == Text("program_runtime_controls_reset");
        });
    ASSERT_NE(reset_event, rig.records.events.end());
    const Object &event_obj = reset_event->as_object();
    EXPECT_EQ(Member(event_obj, "outcome"), Text("recorded"));
    const Object &facts = Member(event_obj, "facts").as_object();
    EXPECT_EQ(Member(facts, "request_key"), Text(nested_key));
    EXPECT_EQ(Member(facts, "source_label"), Text("operator_ui"));
    EXPECT_EQ(Member(facts, "action_id"), Text("reset_cycle"));
  }
}

// KEEP-AS-REFERENCE DX-4290::close_run_before_claim_release:
// Reset sends host close_run before cell_admission_release; a delayed or
// refused host close_run keeps the claim unreleased.
TEST(RuntimeB2Reference, CloseRunRefusalOrDelayKeepsClaimUntilRetirement) {
  CycleRig rig;
  rig.Start();
  rig.ProgramEnd();
  const std::string reset_key = "0123456789abcdef0123456789abcd91";
  rig.Post(2U, "reset_cycle", {{"request_key", Text(reset_key)}, {"source_label", Text("test")}}, reset_key);
  ASSERT_EQ(rig.Sent("stop_program_run").size(), 1U);
  rig.AnswerHost("stop_program_run", {});

  // Host close_run is in flight: cell_admission_release has not been sent yet.
  ASSERT_EQ(rig.Sent("close_run").size(), 1U);
  EXPECT_TRUE(rig.Sent("cell_admission_release").empty());

  // Refusing host close_run fails the Reset and keeps the claim unreleased.
  el::Result refused;
  refused.seq = ++rig.engine.seq;
  refused.request_id = rig.Sent("close_run")[0]->request_id;
  refused.outcome = el::LinkError{"program_run_cleanup_failed", "retirement failed", {}, "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, refused);
  rig.engine.Settle();

  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  EXPECT_TRUE(rig.Sent("cell_admission_release").empty());
  EXPECT_FALSE(Member(FrameOf(rig.owner), "cycle_claim_generation").is_null());
}

}  // namespace
}  // namespace manyforge::program_engine::test
