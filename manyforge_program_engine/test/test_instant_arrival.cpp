// OD-470 (aw), (au), (av): the instant-arrival engine
// (worktrees/DESIGN-042-instant-arrival.md), its edge cases.
//
// - Arrival-turn reaction (N6, B1): the next request leaves in the turn of
//   the answer that made it.
// - Every row is judged by every interested wait (au): a match and an
//   un-match back to back is seen; several runs on one subject; Parallel
//   branches judge in leaf order and act in that order (D37).
// - Halt (OD-423, B3): a paused wait's reports are disregarded at arrival;
//   request waits are judged and acted on at Execute; ended leaves act at
//   once and their parent returns at Execute (OD-439).
// - Failure pause: every row judged, acted on at the resume.
// - Link loss in the middle of a burst (OD-405): what arrived is acted on,
//   the rest is unknown; owner sinks are told in request-id order.
// - Ordering: requests leave in tree order (E2, E10), answers are taken in
//   link order (E5).

#include "engine_test_support.hpp"
#include "real_producer_fixtures.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;

/// The host's typed result of an ended leaf's `cancel` (CancelResult,
/// l1_values.fbs:397-400: `outcome` is required).
void AnswerCancel(Engine &engine, const std::uint64_t request_id) {
  const SentRequest *sent = engine.host.Find(request_id);
  ASSERT_NE(sent, nullptr);
  ASSERT_EQ(sent->command, "cancel");
  Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, request_id, sent->arm, {{"outcome", CanonicalValue(std::string("cancelling"))}}));
}
using Kind = LeafScript::Kind;

[[nodiscard]] std::size_t Count(const Journal &journal, const std::string &entry) {
  return static_cast<std::size_t>(std::count(journal.begin(), journal.end(), entry));
}

[[nodiscard]] std::ptrdiff_t Position(const Journal &journal, const std::string &entry) {
  return std::find(journal.begin(), journal.end(), entry) - journal.begin();
}

[[nodiscard]] SubjectDeclaration Rule(const std::string &rule) {
  SubjectDeclaration declaration;
  declaration.fact = manyforge::link::L1Fact::rule_state;
  declaration.first = rule;
  return declaration;
}

/// A rule_state row as the host's producer writes an installed rule's: value
/// 1 is the rule tripped (a match), 0 clear.
void PostRule(Engine &engine, const std::string &rule, const double value) {
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue(rule)}},
                  test_fixtures::L1FixtureValue(
                      "rule_state_pending", {{"installed", CanonicalValue(true)},
                                             {"state", CanonicalValue(value == 1.0 ? "tripped" : "clear")}}));
}

/// The row's value as PostRule wrote it (1 tripped, 0 otherwise).
[[nodiscard]] int RuleValue(const manyforge::link::RuleStateValue *value) {
  return value != nullptr && value->state() == manyforge::link::RuleState::tripped ? 1 : 0;
}

/// A level wait on one subject: it succeeds on a row whose value is 1 (a
/// brief match is kept); optionally it pauses with a Halt (OD-423).
class LevelWait final : public LeafAction {
 public:
  LevelWait(Journal &journal, const bool pauses) : journal_(journal), pauses_(pauses) {}
  LeafStep Enter(LeafContext &) override { return LeafStep::Running(Wait::ForFact(RuleFact("r1"))); }
  bool Judge(LeafContext &, const RunEvent &event) override {
    const auto *frame = std::get_if<LinkFrame>(&event);
    const auto *fact = frame != nullptr && frame->l1_fact() != nullptr ? frame->l1_fact()->fact_as_rule_state() : nullptr;
    if (fact == nullptr)
      return false;
    const int value = RuleValue(fact->value());
    journal_.push_back("judge:" + std::to_string(value));
    matched_ = matched_ || value == 1;
    return true;
  }
  LeafStep Act(LeafContext &) override {
    journal_.push_back("act");
    if (matched_)
      return LeafStep::Succeeded();
    return LeafStep::Running(Wait::ForFact(RuleFact("r1")));
  }
  EndResult End(LeafContext &) override { return EndResult::Ended(); }
  bool PausesWithHalt() const override { return pauses_; }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    journal_.push_back("after_halt");
    const auto *now = context.LatestFact(RuleFact("r1"));
    if (now != nullptr && RuleValue(now->as<manyforge::link::RuleStateValue>()) == 1)
      return LeafStep::Succeeded();
    return LeafStep::Running(Wait::ForFact(RuleFact("r1")));
  }

 private:
  Journal &journal_;
  bool pauses_;
  bool matched_{false};
};

class LevelWaits final : public LeafFactory {
 public:
  explicit LevelWaits(Journal &journal, const bool pauses) : journal_(journal), pauses_(pauses) {}
  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(const NodeSpec &, const NodeAttempt &) override {
    return std::unique_ptr<LeafAction>(std::make_unique<LevelWait>(journal_, pauses_));
  }

 private:
  Journal &journal_;
  bool pauses_;
};

Run &OpenWith(Engine &engine, const RunId id, NodeSpec root, LeafFactory &leaves) {
  RunSetup setup;
  setup.program_run_id = id;
  setup.root = std::move(root);
  setup.leaves = &leaves;
  auto opened = engine.loop.OpenRun(std::move(setup));
  if (std::holds_alternative<TypedError>(opened))
    std::abort();
  return *std::get<Run *>(opened);
}

// ---------------------------------------------------------------------------
// N6, B1: the reaction in the arrival's turn.
// ---------------------------------------------------------------------------

TEST(InstantArrival, TheNextRequestLeavesInTheAnswersTurn_B1) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Sequence("s", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  ASSERT_EQ(engine.host.sent.size(), 1U);
  engine.Answer(1);
  // No turn in between: b's request left while the answer was handled.
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(engine.host.sent[1].node->node_instance_id, "b");
  EXPECT_FALSE(engine.loop.RunReady());
  engine.Answer(2);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// ---------------------------------------------------------------------------
// (au): every row reaches every interested wait.
// ---------------------------------------------------------------------------

TEST(InstantArrival, AMatchThenAnUnmatchBackToBackIsSeen_OD470au) {
  Engine engine;
  engine.Declare({Rule("r1")});
  LevelWaits leaves(engine.journal, false);
  ::manyforge::program_engine::Run &run = OpenWith(engine, 1, Leaf("w"), leaves);
  engine.Settle();
  PostRule(engine, "r1", 1.0);  // a match ...
  PostRule(engine, "r1", 0.0);  // ... gone again at once
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(Count(engine.journal, "judge:1"), 1U);
}

// OD-499 (61) (E1, E11): while the tree is stopped by a failure pause, a
// branch already holding a judged result still steps, as in the round that
// stopped it: the brief match is acted on at once and ends the one-leaf tree;
// the row after it reaches no wait. (Before: kept until the resume.) A Halt
// keeps OD-439/OD-423: AHaltDisregardsAPausedWaitsReportsAtArrival_OD423_B3.
TEST(InstantArrival, DuringAFailurePauseAJudgedMatchStepsAtOnce_OD470au) {
  Engine engine;
  engine.Declare({Rule("r1")});
  LevelWaits leaves(engine.journal, true);
  ::manyforge::program_engine::Run &run = OpenWith(engine, 1, Leaf("w"), leaves);
  engine.Settle();
  run.SetTreeScheduled(false);  // a failure pause: not a Halt (no OD-423 disregard)
  engine.Settle();
  PostRule(engine, "r1", 1.0);
  PostRule(engine, "r1", 0.0);
  EXPECT_EQ(Count(engine.journal, "judge:1"), 1U);
  EXPECT_EQ(Count(engine.journal, "act"), 1U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);  // the brief match was kept
  EXPECT_EQ(Count(engine.journal, "judge:0"), 0U);  // the wait had ended
}

TEST(InstantArrival, SeveralRunsOnOneSubjectJudgeInRunAndLeafOrder) {
  Engine engine;
  engine.Declare({Rule("r1")});
  for (const char *id : {"a1", "a2", "b2", "a3"}) {
    LeafScript script = Waits(Kind::kWaitFact);
    script.fact = RuleFact("r1");
    engine.leaves.scripts[id] = script;
  }
  // Opened out of id order: the order is the runs' ids, not their opening.
  ::manyforge::program_engine::Run &three = engine.Open(3, Leaf("a3"));
  ::manyforge::program_engine::Run &one = engine.Open(1, Leaf("a1"));
  ::manyforge::program_engine::Run &two = engine.Open(2, Parallel("p", "all", {Leaf("a2"), Leaf("b2")}));
  engine.Settle();
  PostRule(engine, "r1", 1.0);
  for (const auto *run : {&one, &two, &three})
    EXPECT_EQ(run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_LT(Position(engine.journal, "resume:a1"), Position(engine.journal, "resume:a2"));
  EXPECT_LT(Position(engine.journal, "resume:a2"), Position(engine.journal, "resume:b2"));
  EXPECT_LT(Position(engine.journal, "resume:b2"), Position(engine.journal, "resume:a3"));
}

TEST(InstantArrival, ParallelBranchesJudgeAndActInLeafOrder_D37) {
  Engine engine;
  engine.Declare({Rule("r1")});
  for (const char *id : {"a", "b", "c"}) {
    LeafScript script = Waits(Kind::kWaitFact);
    script.fact = RuleFact("r1");
    engine.leaves.scripts[id] = script;
  }
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Parallel("p", "all", {Leaf("a"), Leaf("b"), Leaf("c")}));
  engine.Settle();
  PostRule(engine, "r1", 1.0);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_LT(Position(engine.journal, "resume:a"), Position(engine.journal, "resume:b"));
  EXPECT_LT(Position(engine.journal, "resume:b"), Position(engine.journal, "resume:c"));
}

// ---------------------------------------------------------------------------
// Halt (OD-423, OD-439, B3).
// ---------------------------------------------------------------------------

TEST(InstantArrival, AHaltDisregardsAPausedWaitsReportsAtArrival_OD423_B3) {
  Engine engine;
  engine.Declare({Rule("r1")});
  LevelWaits leaves(engine.journal, true);
  ::manyforge::program_engine::Run &run = OpenWith(engine, 1, Leaf("w"), leaves);
  engine.Settle();
  run.SetHalted(true);
  engine.Settle();
  PostRule(engine, "r1", 1.0);
  PostRule(engine, "r1", 0.0);
  EXPECT_EQ(Count(engine.journal, "judge:1"), 0U);  // disregarded
  EXPECT_EQ(Count(engine.journal, "judge:0"), 0U);
  run.SetHalted(false);
  engine.Settle();
  // Evaluated again on the current value (0): still waiting.
  EXPECT_EQ(Count(engine.journal, "after_halt"), 1U);
  EXPECT_FALSE(run.tree_end().has_value());
  PostRule(engine, "r1", 1.0);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(InstantArrival, AHaltLatchesARequestWaitsAnswerAndExecuteActsOnIt) {
  Engine engine;
  RecordingObserver observer;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"), &observer);
  engine.Settle();
  run.SetHalted(true);
  engine.Settle();
  // An `accepted` is routed by its request id alone: the probe's
  // clear_outside_change has no accepted arm, so one is borrowed.
  Deliver(engine.loop, AcceptedOf(RequestRef{LinkId::kExecutionHost, 1U}, "gripper_gripper_command",
                                  {{"valves", Int(0)}}));
  engine.Answer(1);
  EXPECT_EQ(Count(engine.journal, "resume:a"), 0U);  // judged, not acted on
  EXPECT_FALSE(run.tree_end().has_value());
  run.SetHalted(false);
  engine.Settle();
  EXPECT_EQ(Count(engine.journal, "resume:a"), 2U);  // in the order judged
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(InstantArrival, AnEndedLeafActsDuringAHaltAndItsParentReturnsAtExecute_OD439) {
  Engine engine;
  RecordingObserver observer;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitCommand);
  LeafScript b = Waits(Kind::kWaitRequest);
  b.cancel_on_end = true;
  engine.leaves.scripts["b"] = b;
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Parallel("p", "one", {Leaf("a"), Leaf("b")}), &observer);
  engine.Settle();
  engine.Poke(1, "a", 1);
  engine.Settle();  // a succeeded: b is ended, its cancel (request 2) sent
  ASSERT_EQ(engine.host.sent.size(), 2U);
  run.SetHalted(true);
  engine.Settle();
  AnswerCancel(engine, 2);  // the cancel's confirmation, during the Halt
  EXPECT_EQ(Count(engine.journal, "cancelled:b"), 1U);
  ASSERT_EQ(observer.finished.size(), 2U);
  EXPECT_TRUE(observer.finished[1].ended_by_parent);
  EXPECT_FALSE(run.tree_end().has_value());  // the parent waits for Execute
  run.SetHalted(false);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// ---------------------------------------------------------------------------
// Link loss in the middle of a burst (OD-405).
// ---------------------------------------------------------------------------

class LostSink final : public OwnerAnswerSink {
 public:
  void OnAnswer(RequestRef, const LinkFrame &) override {}
  void OnLinkLost(RequestRef request, const LinkLost &) override { lost.push_back(request.request_id); }
  std::vector<std::uint64_t> lost;
};

TEST(InstantArrival, ALinkLostMidBurstActsOnWhatArrivedAndTheRestIsUnknown_OD405) {
  Engine engine;
  RecordingObserver observer;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Sequence("s", {Leaf("a"), Leaf("b")}), &observer);
  engine.Settle();
  LostSink sink;
  static const manyforge::link::ClearOutsideChangeCommandIn kProbe{"io", "test_signal", {}};
  OutgoingRequest probe;
  probe.frame = OutgoingRequest::L1{{}, {manyforge::link::L1Request::io_clear_outside_change, &kProbe}};
  for (int n = 0; n < 3; ++n)
    ASSERT_TRUE(std::holds_alternative<RequestRef>(
        engine.loop.SendOwnerRequest(std::nullopt, probe, sink)));
  engine.Answer(1);  // a's answer arrived: b's request left in its turn
  ASSERT_EQ(engine.host.sent.size(), 5U);
  manyforge::engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = manyforge::engine_link::CloseCause::kPeerClosed;
  engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  ASSERT_EQ(observer.finished.size(), 2U);
  EXPECT_EQ(observer.finished[0].end, LeafEnd::kSucceeded);
  EXPECT_EQ(observer.finished[1].code, "execution_owner_connection_lost");
  EXPECT_EQ(sink.lost, (std::vector<std::uint64_t>{2U, 3U, 4U}));  // request-id order
}

// ---------------------------------------------------------------------------
// Ordering (E2, E5, E10).
// ---------------------------------------------------------------------------

TEST(InstantArrival, RequestsLeaveInTreeOrderAndAnswersAreTakenInLinkOrder_E2_E5_E10) {
  Engine engine;
  for (const char *id : {"a", "b", "c", "d"})
    engine.leaves.scripts[id] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Parallel("p", "all", {Sequence("s1", {Leaf("a"), Leaf("b")}), Sequence("s2", {Leaf("c"), Leaf("d")})}));
  engine.Settle();
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(engine.host.sent[0].node->node_instance_id, "a");  // child order (D37)
  EXPECT_EQ(engine.host.sent[1].node->node_instance_id, "c");
  engine.Answer(2);  // c first: d leaves before b (link order, E5)
  engine.Answer(1);
  ASSERT_EQ(engine.host.sent.size(), 4U);
  EXPECT_EQ(engine.host.sent[2].node->node_instance_id, "d");
  EXPECT_EQ(engine.host.sent[3].node->node_instance_id, "b");
  engine.Answer(4);
  engine.Answer(3);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

}  // namespace
