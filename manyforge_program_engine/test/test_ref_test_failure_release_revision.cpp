// S2.8: reference tests of manyforge_program_runner/tests/test_failure_release_revision.py
// ported on the cycle owner and its run (S2.4), with the cycle rig's
// failure-paused run: one leaf whose operation fails (its F4 facts, then the
// host's refusal), under the pause-for-operator policy with intervention
// allowed. As in the runner, only a release that resolves an
// operation-failure row advances the revision (runtime.py 242-248). Expected results kept;
// the Headless observer of the operation-failure condition is outside the
// engine (its input, the cycle's execution-control revision, is checked).

#include "cycle_rig_support.hpp"

#include <algorithm>
#include <optional>
#include <string>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Policy(const std::string &node) {
  return CanonicalValue(Object{{"instance_id", Text(node)},
                               {"operator_stop_policy", Text("inherit")},  // ProgramNodePolicy: every member
                               {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                                        {"max_retries", IntegerValue(3)}})}});
}

struct PausedCycle {
  /// `two`: the rig's second hold (`b` after `a` in a Fallback).
  /// `resident`: the first failed operation stays with the Kernel (see
  /// FailTheLeaf).
  explicit PausedCycle(const bool two = false, const bool resident = false) {
    rig.starter.policy = RecoveryPolicy::kPauseForOperator;
    rig.starter.two_leaves = two;
    rig.starter.capture = {{"node_policies", CanonicalValue(CanonicalValue::Array{Policy("a"), Policy("b")})}};
    LeafScript script;
    // OD-499 (63) R1: each leaf's motion is a complete target_submit (its F4
    // may follow its result), as a motion node's.
    script.kind = LeafScript::Kind::kWaitSubmit;
    rig.engine.leaves.scripts["a"] = script;
    rig.engine.leaves.scripts["b"] = script;
    rig.Start();
    FailTheLeaf(resident);
  }
  /// The host pushes the failed operation's facts (F4: an operation-failure
  /// row, as the runner's harness rows), then refuses the leaf's request:
  /// the failure pause.
  /// OD-499 (63) R1: with `resident` the Kernel still holds the failed
  /// operation, so Continue closes it (`apply_operation_recovery`) and Retry
  /// waits for an acknowledge (run_owner.cpp:3740-3744); without it the
  /// operation is retired and Retry is offered at once.
  void FailTheLeaf(const bool resident = false) {
    // The host refuses the request, then pushes its failed operation's F4
    // (CycleRig::FailOperations: an F4 of an open request before its
    // `accepted` breaks the link rules, event_loop.cpp Admit). The closed
    // RecoveryAssessment has no `acknowledged_non_moving` (test input).
    rig.FailOperations({rig.Last("submit")->request_id}, "planning_failed", resident);
  }
  /// The cycle's `execution_control_revision`, as the frame publishes it
  /// (no cycle journal: OD-498 (b)).
  [[nodiscard]] std::uint64_t Revision() const {
    return static_cast<std::uint64_t>(Member(FrameOf(rig.owner), "execution_control_revision").as_number());
  }
  [[nodiscard]] RunOwner &Run() { return *rig.owner.run_owner(); }
  void Apply(const std::uint64_t reply, const std::string &action, const std::string &key,
             const std::uint64_t stale = 0U) {
    const RecoveryOffer offer = Run().Offers().at(0);
    rig.Post(reply, "apply_recovery_action",
             {{"request_key", Text(key)},
              {"source_label", Text("test")},
              {"offer_id", Text(offer.offer_id)},
              {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision + stale))},
              {"action_id", Text(action)}},
             key);
  }
  CycleRig rig;
};

// KEEP-AS-REFERENCE test_each_release_advances_the_revision_once_and_the_cycle_stays_running
// (the Retry release): each accepted release advances the cycle's
// execution-control revision once, and the cycle stays running.
TEST(FailureReleaseRevisionReference, EachReleaseAdvancesTheRevisionOnceAndTheCycleStaysRunning) {
  PausedCycle cycle;
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  ASSERT_EQ(cycle.rig.owner.state(), CycleState::kRunning);
  const std::uint64_t before = cycle.Revision();
  cycle.Apply(2U, "retry_runtime_step", "0123456789abcdef0123456789abcd01");
  ASSERT_TRUE(cycle.rig.replies.refused.empty());
  EXPECT_EQ(cycle.Revision(), before + 1U);
  EXPECT_EQ(cycle.rig.owner.state(), CycleState::kRunning);
  // The retried attempt fails again; its release advances the revision once more.
  cycle.FailTheLeaf();
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  cycle.Apply(3U, "retry_runtime_step", "0123456789abcdef0123456789abcd02");
  EXPECT_EQ(cycle.Revision(), before + 2U);
  EXPECT_EQ(cycle.rig.owner.state(), CycleState::kRunning);
}

// KEEP-AS-REFERENCE test_refused_release_neither_advances_nor_clears: a
// stale offer revision is refused before any effect; the revision stays and
// the hold stays.
TEST(FailureReleaseRevisionReference, ARefusedReleaseNeitherAdvancesNorClears) {
  PausedCycle cycle;
  const std::uint64_t before = cycle.Revision();
  cycle.Apply(2U, "continue_with_failure", "0123456789abcdef0123456789abcd03", 1U);
  ASSERT_FALSE(cycle.rig.replies.refused.empty());
  EXPECT_EQ(cycle.rig.replies.refused.back().second.code(), "cycle_recovery_offer_stale");
  EXPECT_EQ(cycle.Revision(), before);
  EXPECT_EQ(cycle.Run().Offers().size(), 1U);
  EXPECT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
}

// KEEP-AS-REFERENCE test_continue_then_retry_each_advance_once: Continue
// of one hold, then Retry of the next, each advance the revision once; the
// cycle stays running.
TEST(FailureReleaseRevisionReference, ContinueThenRetryEachAdvanceOnce) {
  PausedCycle cycle(true, true);  // `a` resident: its Continue closes it (R1)
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  const std::uint64_t before = cycle.Revision();
  cycle.Apply(2U, "continue_with_failure", "0123456789abcdef0123456789abcd04");
  EXPECT_EQ(cycle.Revision(), before);
  cycle.rig.AnswerHost("apply_operation_recovery", {{"result", CanonicalValue(Object{{"accepted", CanonicalValue(true)}})}});
  EXPECT_EQ(cycle.Revision(), before + 1U);
  cycle.FailTheLeaf();  // `b`, entered after `a` failed
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  cycle.Apply(3U, "retry_runtime_step", "0123456789abcdef0123456789abcd05");
  EXPECT_EQ(cycle.Revision(), before + 2U);
  EXPECT_EQ(cycle.rig.owner.state(), CycleState::kRunning);
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8): two holds at once (the cycle rig's Parallel). ---

namespace manyforge::program_engine::test {
namespace {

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

// KEEP-AS-REFERENCE test_real_runner_release_clears_the_exact_occurrence_and_keeps_the_sibling
// (Continue, Retry): two operations fail at once, two holds each with its
// operation-failure row; releasing one clears only its row and advances the
// revision once; the sibling stays held. (The owner-action Retries are
// OwnerRecovery's in test_run_owner.cpp; the Headless observer is outside
// the engine.)
TEST(FailureReleaseRevisionReference, ARealReleaseClearsTheExactOccurrenceAndKeepsTheSibling) {
  for (const std::string action : {"continue_with_failure", "retry_runtime_step"}) {
    CycleRig rig;
    rig.starter.policy = RecoveryPolicy::kPauseForOperator;
    rig.starter.parallel_leaves = true;
    // The runner's harness has no tree: here Continue of `a` must not end
    // the Parallel, so `a` sits under a Fallback whose next leaf succeeds.
    rig.starter.absorb_a = true;
    rig.starter.capture = {{"node_policies", CanonicalValue(CanonicalValue::Array{Policy("a"), Policy("b")})}};
    LeafScript script;
    // OD-499 (63) R1: each leaf's motion is a complete target_submit (its F4
    // may follow its result), as a motion node's.
    script.kind = LeafScript::Kind::kWaitSubmit;
    rig.engine.leaves.scripts["a"] = script;
    rig.engine.leaves.scripts["b"] = script;
    rig.Start();
    const auto commands = rig.Sent("submit");
    ASSERT_EQ(commands.size(), 2U) << action;
    // OD-499 (63) R1: a Continue closes a resident operation; a Retry needs a
    // retired one (run_owner.cpp:3740-3744).
    rig.FailOperations({commands[0]->request_id, commands[1]->request_id}, "planning_failed",
                       action == "continue_with_failure");
    ASSERT_NE(rig.owner.run_owner(), nullptr) << action;
    RunOwner &run = *rig.owner.run_owner();
    ASSERT_EQ(run.state(), RunState::kInterventionRequired) << action;
    EXPECT_EQ(run.Offers().size(), 2U) << action;
    EXPECT_EQ(FailureRows(run), (std::vector<std::string>{"a", "b"})) << action;
    const std::uint64_t before = ControlRevision(rig);
    const auto offers = run.Offers();
    const auto a = std::find_if(offers.begin(), offers.end(),
                                [](const RecoveryOffer &offer) { return offer.node_instance_id == "a"; });
    ASSERT_NE(a, offers.end()) << action;
    rig.Post(2U, "apply_recovery_action",
             {{"request_key", Text("0123456789abcdef0123456789abcd21")},
              {"source_label", Text("test")},
              {"offer_id", Text(a->offer_id)},
              {"offer_revision", IntegerValue(static_cast<std::int64_t>(a->offer_revision))},
              {"action_id", Text(action)}},
             "0123456789abcdef0123456789abcd21");
    if (action == "continue_with_failure") {
      EXPECT_EQ(ControlRevision(rig), before);
      rig.AnswerHost("apply_operation_recovery", {{"result", CanonicalValue(Object{{"accepted", CanonicalValue(true)}})}});
    }
    EXPECT_EQ(ControlRevision(rig), before + 1U) << action;
    EXPECT_EQ(FailureRows(run), (std::vector<std::string>{"b"})) << action;
    EXPECT_EQ(run.state(), RunState::kInterventionRequired) << action;
  }
}

// OD-457: each operator release names the hold it released and the
// operator's key in the frame's `failure_releases`, newest first; a Reset
// names its run's holds without a node.
[[nodiscard]] Object Released(const std::uint64_t run, const std::optional<std::string> &node,
                              const std::uint64_t attempt, const std::string &key) {
  return Object{{"program_run_id", IntegerValue(static_cast<std::int64_t>(run))},
                {"node_instance_id", node.has_value() ? Text(*node) : CanonicalValue()},
                {"node_attempt_id",
                 node.has_value() ? IntegerValue(static_cast<std::int64_t>(attempt)) : CanonicalValue()},
                {"request_key", Text(key)}};
}

[[nodiscard]] CanonicalValue::Array FailureReleases(const CycleRig &rig) {
  return Member(FrameOf(rig.owner), "failure_releases").as_array();
}

TEST(FailureReleaseKeyOd457, RetryContinueAndManualResultNameTheirOperatorKey) {
  for (const std::string action : {"retry_runtime_step", "continue_with_failure", "manual_result"}) {
    SCOPED_TRACE(action);
    PausedCycle cycle(true, action == "continue_with_failure");  // R1: as ContinueThenRetry
    EXPECT_TRUE(FailureReleases(cycle.rig).empty());
    const RecoveryOffer offer = cycle.Run().Offers().at(0);
    const std::string key = "0123456789abcdef0123456789abcd91";
    if (action == "manual_result") {
      cycle.rig.Post(2U, "stage_manual_result",
                     {{"request_key", Text(key)},
                      {"source_label", Text("test")},
                      {"program_run_id", IntegerValue(1)},
                      {"expected_run_revision", IntegerValue(static_cast<std::int64_t>(cycle.Run().revision()))},
                      {"node_instance_id", Text(offer.node_instance_id)},
                      {"node_attempt_id", IntegerValue(static_cast<std::int64_t>(offer.node_attempt_id))},
                      {"outcome", Text("succeeded")}},
                     key);
    } else {
      cycle.Apply(2U, action, key);
      if (action == "continue_with_failure")
        cycle.rig.AnswerHost("apply_operation_recovery",
                             {{"result", CanonicalValue(Object{{"accepted", CanonicalValue(true)}})}});
    }
    ASSERT_TRUE(cycle.rig.replies.refused.empty());
    const auto releases = FailureReleases(cycle.rig);
    ASSERT_EQ(releases.size(), 1U);
    EXPECT_EQ(releases[0], CanonicalValue(Released(1U, offer.node_instance_id, offer.node_attempt_id, key)));
  }
}

TEST(FailureReleaseKeyOd457, AResetNamesItsRunAndKeyWithoutANode) {
  PausedCycle cycle;
  cycle.rig.Post(2U, "reset_cycle", {}, "0123456789abcdef0123456789abcd92");
  ASSERT_TRUE(cycle.rig.replies.refused.empty());
  const auto releases = FailureReleases(cycle.rig);
  ASSERT_EQ(releases.size(), 1U);
  EXPECT_EQ(releases[0], CanonicalValue(Released(1U, std::nullopt, 0U, "0123456789abcdef0123456789abcd92")));
}

TEST(FailureReleaseKeyOd457, ARefusedReleaseNamesNothing) {
  PausedCycle cycle;
  cycle.Apply(2U, "continue_with_failure", "0123456789abcdef0123456789abcd93", 1U);
  ASSERT_FALSE(cycle.rig.replies.refused.empty());
  EXPECT_TRUE(FailureReleases(cycle.rig).empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test
