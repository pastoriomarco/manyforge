// S2.8 pass 6: reference tests of manyforge_program_runner/tests/test_failure_release_revision.py
// ported on the cycle owner's run (cycle_rig_support.hpp) with two simultaneous
// failure-paused holds.

#include "cycle_rig_support.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Policy(const std::string &node) {
  return CanonicalValue(Object{{"instance_id", Text(node)},
                               {"operator_stop_policy", Text("inherit")},  // ProgramNodePolicy: every member
                               {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                                        {"max_retries", IntegerValue(3)}})}});
}

/// The cycle's `execution_control_revision`, as the frame publishes it (no
/// cycle journal: OD-498 (b)).
[[nodiscard]] std::uint64_t ControlRevision(const CycleRig &rig) {
  return static_cast<std::uint64_t>(Member(FrameOf(rig.owner), "execution_control_revision").as_number());
}

[[nodiscard]] std::vector<std::string> FailureRows(RunOwner &run) {
  std::vector<std::string> nodes;
  const CanonicalValue rows = Member(run.StatusObject(), "operation_failures");
  if (!rows.is_array())
    return {"<no operation_failures>"};
  for (const auto &row : rows.as_array()) {
    const CanonicalValue node = row.is_object() ? Member(row.as_object(), "node_instance_id") : CanonicalValue();
    nodes.push_back(node.is_string() ? node.as_string() : "<no node_instance_id>");
  }
  return nodes;
}

[[nodiscard]] RecoveryOffer OfferOf(RunOwner &run, const std::string &node) {
  for (auto &offer : run.Offers())
    if (offer.node_instance_id == node)
      return offer;
  ADD_FAILURE() << "no offer for " << node;
  return {};
}

void StartParallelTwoHolds(CycleRig &rig) {
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.parallel_leaves = true;
  rig.starter.absorb_a = true;
  rig.starter.capture = {{"node_policies", CanonicalValue(CanonicalValue::Array{Policy("a"), Policy("b")})}};
  LeafScript script;
  // OD-499 (63) R1: each leaf's motion is a complete target_submit (its F4
  // may follow its result), as a motion node's.
  script.kind = LeafScript::Kind::kWaitSubmit;
  rig.engine.leaves.scripts["a"] = script;
  rig.engine.leaves.scripts["b"] = script;
  rig.Start();
}

// KEEP-AS-REFERENCE test_real_runner_manual_result_advances_once_and_clears_only_its_occurrence:
// for both succeeded and failed outcomes (ignoring a caller output on failure),
// stage_manual_result advances execution_control_revision once, clears only
// the released hold's failure row while keeping the sibling held, and keeps
// the cycle running.
TEST(FailureReleaseRevisionRef6, ManualResultAdvancesOnceAndClearsOnlyItsOccurrence) {
  for (const std::string outcome : {"succeeded", "failed"}) {
    SCOPED_TRACE(outcome);
    CycleRig rig;
    StartParallelTwoHolds(rig);
    const auto commands = rig.Sent("submit");
    ASSERT_EQ(commands.size(), 2U);
    rig.FailOperations({commands[0]->request_id, commands[1]->request_id});
    ASSERT_NE(rig.owner.run_owner(), nullptr);
    RunOwner &run = *rig.owner.run_owner();
    ASSERT_EQ(run.state(), RunState::kInterventionRequired);
    ASSERT_EQ(FailureRows(run), (std::vector<std::string>{"a", "b"}));

    const std::uint64_t activation = ControlRevision(rig);
    const RecoveryOffer a = OfferOf(run, "a");
    Object members{{"request_key", Text("0123456789abcdef0123456789abcd61")},
                   {"source_label", Text("test")},
                   {"program_run_id", IntegerValue(1)},
                   {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(run.revision()))},
                   {"node_instance_id", Text("a")},
                   {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(a.node_attempt_id))},
                   {"outcome", Text(outcome)}};
    if (outcome == "failed")
      members.emplace_back("output", Text("continue_with_failure"));
    rig.Post(2U, "stage_manual_result", std::move(members), "0123456789abcdef0123456789abcd61");

    ASSERT_TRUE(rig.replies.refused.empty());
    ASSERT_GE(rig.replies.accepted.size(), 2U);
    EXPECT_EQ(rig.replies.accepted.back().first, 2U);
    EXPECT_EQ(ControlRevision(rig), activation + 1U);
    EXPECT_EQ(rig.owner.state(), CycleState::kRunning);
    EXPECT_EQ(FailureRows(run), (std::vector<std::string>{"b"}));
    EXPECT_EQ(run.state(), RunState::kInterventionRequired);

    const bool entered_c =
        std::find(rig.engine.journal.begin(), rig.engine.journal.end(), "enter:c") != rig.engine.journal.end();
    EXPECT_EQ(entered_c, outcome == "failed");

    const Object frame = FrameOf(rig.owner);
    const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
    ASSERT_FALSE(ended.empty());
    EXPECT_EQ(Member(ended[0].as_object(), "kind"), Text("manual_result_stage"));
    EXPECT_EQ(Member(Member(ended[0].as_object(), "end").as_object(), "outcome"), Text("succeeded"));

    const Object controls = Member(run.RuntimeControlsObject(), "runtime_controls").as_object();
    const auto &audit = Member(controls, "audit").as_array();
    ASSERT_EQ(audit.size(), 1U);
    EXPECT_EQ(Member(audit[0].as_object(), "kind"), Text("manual_result_staged"));
    EXPECT_EQ(Member(audit[0].as_object(), "node_instance_id"), Text("a"));
    EXPECT_EQ(Member(audit[0].as_object(), "outcome"), Text(outcome));
  }
}

// KEEP-AS-REFERENCE test_manual_result_with_a_fresh_at_rest_owner_releases_the_hold:
// a manual success with acknowledged_non_moving and a fresh at-rest owner
// assessment is accepted, advances the revision once, and releases the hold.
TEST(FailureReleaseRevisionRef6, ManualResultWithAFreshAtRestOwnerReleasesTheHold) {
  CycleRig rig;
  StartParallelTwoHolds(rig);
  const auto commands = rig.Sent("submit");
  ASSERT_EQ(commands.size(), 2U);
  rig.FailOperations({commands[0]->request_id, commands[1]->request_id});
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  RunOwner &run = *rig.owner.run_owner();

  const std::uint64_t request = commands[0]->request_id;
  Object participant{{"state", Text("failed")},
                     {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                     {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                             {"effect", Text("no_effect")}})}};
  rig.PostFact(
      "operation_assessment",
      {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
      {{"operation", CanonicalValue(Object{{"state", Text("failed")},
                                           {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                                           {"operation_revision", IntegerValue(1)},
                                           {"participants", CanonicalValue(CanonicalValue::Array{
                                                                CanonicalValue(std::move(participant))})}})},
       {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
       {"recovery_assessment", CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                                     {"status", Text("action_required")},
                                                     {"eligible_close", CanonicalValue(true)},
                                                     {"observed_state_available", CanonicalValue(true)},
                                                     {"observed_state_fresh", CanonicalValue(true)},
                                                     {"observed_state_at_rest", CanonicalValue(true)},
                                                     {"observed_state_valid_until_ns", IntegerValue(0)},
                                                     {"assessment_revision", IntegerValue(2)}})},
       {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}});
  rig.engine.Settle();

  ASSERT_EQ(FailureRows(run), (std::vector<std::string>{"a", "b"}));
  const std::uint64_t before = ControlRevision(rig);
  const RecoveryOffer a = OfferOf(run, "a");
  rig.Post(2U, "stage_manual_result",
           {{"request_key", Text("0123456789abcdef0123456789abcd62")},
            {"source_label", Text("test")},
            {"program_run_id", IntegerValue(1)},
            {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(run.revision()))},
            {"node_instance_id", Text("a")},
            {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(a.node_attempt_id))},
            {"outcome", Text("succeeded")}},
           "0123456789abcdef0123456789abcd62");

  ASSERT_TRUE(rig.replies.refused.empty());
  ASSERT_GE(rig.replies.accepted.size(), 2U);
  EXPECT_EQ(rig.replies.accepted.back().first, 2U);
  EXPECT_EQ(ControlRevision(rig), before + 1U);
  EXPECT_EQ(FailureRows(run), (std::vector<std::string>{"b"}));
}

// KEEP-AS-REFERENCE test_manual_result_rechecks_the_owner_at_the_press:
// pressing stage_manual_result checks the latest pushed F4 assessment's
// observed_state_available, observed_state_fresh, observed_state_valid_until_ns
// (against the engine clock), and observed_state_at_rest, refusing with
// recovery_action_rejected (reason; details {action: "manual_result"}) without releasing
// or advancing execution_control_revision. (owner_assessment_unavailable from a
// failed press-time RPC read has no equivalent under D17.)
TEST(FailureReleaseRevisionRef6, ManualResultRechecksTheObservedOwnerStateAtThePress) {
  struct Case {
    std::string expected_reason;
    bool available;
    bool fresh;
    bool at_rest;
    std::int64_t valid_until_offset_ns;  // <=0 means expired if positive_deadline is true
    bool positive_deadline;
  };
  const std::vector<Case> cases{
      {"observed_state_stale", true, false, true, 0, false},
      {"observed_state_stale", true, true, true, -1, true},
      {"observed_state_not_at_rest", true, true, false, 0, false},
      {"observed_state_unavailable", false, false, false, 0, false},
  };

  for (std::size_t idx = 0U; idx < cases.size(); ++idx) {
    const Case &c = cases[idx];
    SCOPED_TRACE(c.expected_reason + "#" + std::to_string(idx));
    CycleRig rig;
    StartParallelTwoHolds(rig);
    const auto commands = rig.Sent("submit");
    ASSERT_EQ(commands.size(), 2U);

    const std::uint64_t request = commands[0]->request_id;
    auto post_obs = [&](const bool available, const bool fresh, const bool at_rest, const std::int64_t deadline,
                        const std::int64_t rev) {
      Object participant{{"state", Text("failed")},
                         {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                         {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                                 {"effect", Text("no_effect")}})}};
      rig.engine.PostFact(
          "operation_assessment",
          {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
          cycle_rig::CompletedFact("operation_assessment", {{"operation", CanonicalValue(Object{{"state", Text("failed")},
                                               {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                                               {"operation_revision", IntegerValue(1)},
                                               {"participants", CanonicalValue(CanonicalValue::Array{
                                                                    CanonicalValue(std::move(participant))})}})},
           {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
           {"recovery_assessment",
            CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                  {"status", Text("action_required")},
                                  {"eligible_close", CanonicalValue(true)},
                                  {"observed_state_available", CanonicalValue(available)},
                                  {"observed_state_fresh", CanonicalValue(fresh)},
                                  {"observed_state_at_rest", CanonicalValue(at_rest)},
                                  {"observed_state_valid_until_ns", IntegerValue(deadline)},
                                  {"assessment_revision", IntegerValue(rev)}})},
           {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}}));
    };

    // Both requests are refused, then their F4 facts follow in the same
    // turn (as CycleRig::FailOperations: an F4 of an open request before its
    // `accepted` breaks the link rules, event_loop.cpp Admit; before S9b the
    // F4 rows came first). `a`'s hold first had observed state, then the
    // failing case's assessment.
    const std::uint64_t req_b = commands[1]->request_id;
    for (const std::uint64_t req : {request, req_b})
      Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, req, "planning_failed"));
    post_obs(true, true, true, 0, 1);
    const std::int64_t deadline = c.positive_deadline ? (rig.engine.clock.Now() + c.valid_until_offset_ns) : 0;
    post_obs(c.available, c.fresh, c.at_rest, deadline, 2);
    {
      Object participant{{"state", Text("failed")},
                         {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                         {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                                 {"effect", Text("no_effect")}})}};
      rig.engine.PostFact(
          "operation_assessment",
          {{"request_id", IntegerValue(static_cast<std::int64_t>(req_b))}},
          cycle_rig::CompletedFact(
              "operation_assessment",
              {{"operation", CanonicalValue(Object{{"state", Text("failed")},
                                                   {"operation_id", IntegerValue(static_cast<std::int64_t>(req_b))},
                                                   {"operation_revision", IntegerValue(1)},
                                                   {"participants", CanonicalValue(CanonicalValue::Array{
                                                                        CanonicalValue(std::move(participant))})}})},
               {"operation_id", IntegerValue(static_cast<std::int64_t>(req_b))},
               {"recovery_assessment", CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                                             {"status", Text("action_required")},
                                                             {"eligible_close", CanonicalValue(true)},
                                                             {"assessment_revision", IntegerValue(1)}})},
               {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}}));
    }
    rig.engine.Settle();
    ASSERT_NE(rig.owner.run_owner(), nullptr);
    RunOwner &run = *rig.owner.run_owner();

    const std::uint64_t before = ControlRevision(rig);
    const RecoveryOffer a = OfferOf(run, "a");
    rig.Post(2U, "stage_manual_result",
             {{"request_key", Text("0123456789abcdef0123456789abcd7" + std::to_string(idx))},
              {"source_label", Text("test")},
              {"program_run_id", IntegerValue(1)},
              {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(run.revision()))},
              {"node_instance_id", Text("a")},
              {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(a.node_attempt_id))},
              {"outcome", Text("succeeded")}},
             "0123456789abcdef0123456789abcd7" + std::to_string(idx));

    EXPECT_EQ(ControlRevision(rig), before);
    EXPECT_EQ(FailureRows(run), (std::vector<std::string>{"a", "b"}));
    const Object frame = FrameOf(rig.owner);
    const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
    ASSERT_FALSE(ended.empty());
    const Object &end = Member(ended[0].as_object(), "end").as_object();
    EXPECT_EQ(Member(end, "outcome"), Text("refused"));
    EXPECT_EQ(EndMember(end, "code"), Text("recovery_action_rejected"));
    const Object &details = EndMember(end, "details").as_object();
    EXPECT_EQ(Member(details, "action"), Text("manual_result"));
    // C19: the reason is the error's typed `reason`, not a details member.
    EXPECT_EQ(EndMember(end, "reason"), Text(c.expected_reason));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
