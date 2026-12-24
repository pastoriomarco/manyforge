// Composites and decorators with memory (model E2, §2.2, §2.3; D4 b; R9).
// Inventory gap 1 (Sequence and Fallback with memory, Inverter) and gap 2
// (Parallel policies `all` and `one`, the failure of one branch, a parent
// that returns only when the children it ended are recorded).

#include "engine_test_support.hpp"

#include <algorithm>
#include <map>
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

[[nodiscard]] bool Has(const Journal &journal, const std::string &entry) {
  return std::find(journal.begin(), journal.end(), entry) != journal.end();
}

[[nodiscard]] std::ptrdiff_t At(const Journal &journal, const std::string &entry) {
  return std::find(journal.begin(), journal.end(), entry) - journal.begin();
}

// --- Gap 1: Sequence, Fallback, Inverter. ---

TEST(Sequence, KeepsItsPlaceAcrossRunning) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Sequence("root", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:a"}));
  EXPECT_FALSE(run.tree_end().has_value());
  engine.Answer(1);
  engine.Settle();
  // The Sequence went on to `b`; `a` was not entered again.
  EXPECT_EQ(engine.journal, (Journal{"enter:a", "resume:a", "enter:b"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Sequence, FailsAtItsFirstFailingChild) {
  Engine engine;
  engine.leaves.scripts["a"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(1, Sequence("root", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:a"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
}

TEST(Fallback, TriesTheNextChildOnFailureAndStopsAtTheFirstSuccess) {
  Engine engine;
  engine.leaves.scripts["a"] = Fails();
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Fallback("root", {Leaf("a"), Leaf("b"), Leaf("c")}));
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:a", "enter:b"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Fallback, FailsWhenEveryChildFails) {
  Engine engine;
  engine.leaves.scripts["a"] = Fails();
  engine.leaves.scripts["b"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(1, Fallback("root", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
}

TEST(Fallback, KeepsItsPlaceAcrossRunning) {
  Engine engine;
  engine.leaves.scripts["a"] = Fails();
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Fallback("root", {Leaf("a"), Leaf("b"), Leaf("c")}));
  engine.Settle();
  engine.Answer(1);
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:a", "enter:b", "resume:b"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Inverter, SwapsSuccessAndFailureAndPassesRunning) {
  {
    Engine engine;
    ::manyforge::program_engine::Run &run = engine.Open(1, Inverter("root", Leaf("a")));
    engine.Settle();
    EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  }
  {
    Engine engine;
    engine.leaves.scripts["a"] = Fails();
    ::manyforge::program_engine::Run &run = engine.Open(1, Inverter("root", Leaf("a")));
    engine.Settle();
    EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  }
  {
    Engine engine;
    engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
    ::manyforge::program_engine::Run &run = engine.Open(1, Inverter("root", Leaf("a")));
    engine.Settle();
    EXPECT_FALSE(run.tree_end().has_value());
    engine.Answer(1);
    engine.Settle();
    EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  }
}

// --- Gap 2: Parallel. ---

TEST(Parallel, AllSucceedsWhenEveryChildSucceeded) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Parallel("root", "all", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  engine.Answer(1);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_FALSE(Has(engine.journal, "end:a"));
}

TEST(Parallel, AnyFailureFailsItAndEndsItsRunningChildren) {
  Engine engine;
  RecordingObserver observer;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(1, Parallel("root", "all", {Leaf("a"), Leaf("b")}),
                         &observer);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(engine.journal, (Journal{"enter:a", "enter:b", "end:a"}));
  ASSERT_EQ(observer.finished.size(), 2U);
  EXPECT_EQ(observer.finished[0].attempt.node_instance_id, "b");
  EXPECT_EQ(observer.finished[0].end, LeafEnd::kFailed);
  EXPECT_EQ(observer.finished[1].attempt.node_instance_id, "a");
  EXPECT_EQ(observer.finished[1].end, LeafEnd::kEnded);
  EXPECT_TRUE(observer.finished[1].ended_by_parent);
}

TEST(Parallel, OneSucceedsAtTheFirstSuccessAndEndsTheOthers) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Parallel("root", "one", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_TRUE(Has(engine.journal, "end:a"));
}

TEST(Parallel, OneStillFailsAtAnyChildsFailure) {
  Engine engine;
  engine.leaves.scripts["a"] = Fails();
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Parallel("root", "one", {Leaf("a"), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
}

TEST(Parallel, ReturnsOnlyWhenTheChildrenItEndedAreRecorded) {
  // D4 b: the ended child's cancel must be confirmed before the Parallel
  // returns and its Sequence goes on to `c`.
  Engine engine;
  LeafScript a = Waits(Kind::kWaitRequest);
  a.cancel_on_end = true;
  engine.leaves.scripts["a"] = a;
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Sequence("root", {Parallel("p", "one", {Leaf("a"), Leaf("b")}),
                           Leaf("c")}));
  engine.Settle();
  // `b` succeeded, `a` was ended: its cancel (request 2) is outstanding.
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(engine.host.sent[1].command, "cancel");
  EXPECT_FALSE(Has(engine.journal, "enter:c"));
  EXPECT_FALSE(run.tree_end().has_value());

  AnswerCancel(engine, 2);
  engine.Settle();
  EXPECT_TRUE(Has(engine.journal, "cancelled:a"));
  EXPECT_LT(At(engine.journal, "cancelled:a"), At(engine.journal, "enter:c"));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Parallel, EndingANestedParallelEndsItsChildrenFirst) {
  Engine engine;
  engine.leaves.scripts["c"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["d"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitCommand);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Parallel("p", "one",
                  {Parallel("q", "all", {Leaf("c"), Leaf("d")}), Leaf("b")}));
  engine.Settle();
  // Attempts in entry order: b (1), c (2), d (3).
  EXPECT_EQ(engine.journal, (Journal{"enter:b", "enter:c", "enter:d"}));
  engine.Poke(1, "b", 1);
  engine.Settle();
  EXPECT_TRUE(Has(engine.journal, "end:c"));
  EXPECT_TRUE(Has(engine.journal, "end:d"));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Parallel, APolicyThatCannotBeResolvedFailsBeforeAnyChildRuns) {
  Engine engine;
  RecordingObserver observer;
  QueuedParameters parameters;  // No answer: node_input_unavailable.
  NodeSpec parallel = Composite("p", NodeKind::kParallel, {Leaf("a"), Leaf("b")});
  ::manyforge::program_engine::Run &run = engine.Open(1, parallel, &observer, &parameters);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_TRUE(engine.journal.empty());
  ASSERT_EQ(observer.composite_failures.size(), 1U);
  EXPECT_EQ(observer.composite_failures[0].first, "p");
  EXPECT_EQ(observer.composite_failures[0].second.code(), "node_input_unavailable");
}

TEST(Parallel, AnInvalidResolvedPolicyIsAnInvalidInput) {
  Engine engine;
  RecordingObserver observer;
  QueuedParameters parameters;
  parameters.answers["success_policy"].push_back(
      ResolvedParameter{CanonicalValue("some"), "blackboard_key", "policy"});
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Composite("p", NodeKind::kParallel, {Leaf("a")}), &observer, &parameters);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_TRUE(engine.journal.empty());
  ASSERT_EQ(observer.composite_failures.size(), 1U);
  const NodeFailure &failure = observer.composite_failures[0].second;
  EXPECT_EQ(failure.code(), "node_input_unavailable");
  EXPECT_EQ(failure.reason(), std::nullopt);
  const CanonicalValue::Object details = PresentedDetails(failure);
  EXPECT_EQ(Member(details, "input_problem"), Text("invalid"));
  EXPECT_EQ(Member(details, "path"), Text("success_policy"));
  EXPECT_EQ(Member(details, "source_kind"), Text("blackboard_key"));
  EXPECT_EQ(Member(details, "source_reference"), Text("policy"));
  const CanonicalValue::Object &problem = Member(details, "problem").as_object();
  EXPECT_EQ(Member(problem, "path"), Text("success_policy"));
  EXPECT_EQ(Member(problem, "problem"), Text("invalid_value"));
}

TEST(Parallel, ItsPolicyIsResolvedPerAttempt) {
  // Repeat(2) over a Parallel whose policy is `one`, then `all`.
  Engine engine;
  QueuedParameters parameters;
  parameters.answers["success_policy"].push_back(
      ResolvedParameter{CanonicalValue("one"), "parameter", std::nullopt});
  parameters.answers["success_policy"].push_back(
      ResolvedParameter{CanonicalValue("all"), "parameter", std::nullopt});
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Repeat("r", 2,
                Composite("p", NodeKind::kParallel, {Leaf("a"), Leaf("b")})),
      nullptr, &parameters);
  engine.Settle();
  // First attempt `one`: `b` succeeded and `a` was ended at once. The
  // iteration waited (a's request), so the second starts at once.
  EXPECT_TRUE(Has(engine.journal, "end:a"));
  EXPECT_EQ(parameters.calls, 2U);
  // Second attempt `all`: it waits for `a` (request 2).
  EXPECT_FALSE(run.tree_end().has_value());
  engine.Answer(2);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Tree, ACapturedProgramTheEngineCannotRunIsRefused) {
  Engine engine;
  RunSetup setup;
  setup.program_run_id = 1;
  setup.root = Sequence("root", {Leaf("a"), Leaf("a")});
  setup.leaves = &engine.leaves;
  auto refused = engine.loop.OpenRun(std::move(setup));
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(),
            "program_capture_resolution_failed");

  RunSetup empty;
  empty.program_run_id = 2;
  empty.root = Composite("root", NodeKind::kSequence, {});
  empty.leaves = &engine.leaves;
  EXPECT_TRUE(
      std::holds_alternative<TypedError>(engine.loop.OpenRun(std::move(empty))));
}

// --- A composite's own status (run status `node_statuses`; the runner's
// py_trees status, program_runtime.py `_presented_node_status`). ---

using Status = CompositeStatus;
using Statuses = std::map<std::string, CompositeStatus>;

[[nodiscard]] Statuses StatusesOf(const ::manyforge::program_engine::Run &run) {
  Statuses statuses;
  // As shown: idle when not reached yet in the current pass (OD-458).
  const auto &image = run.image();
  for (NodeIndex node = 0U; node < image.size(); ++node) {
    if (image.kind(node) == NodeKind::kLeaf)
      continue;
    const NodeView view = run.View(node);
    statuses.emplace(image.spec(node).node_instance_id, view.not_reached ? CompositeStatus::kIdle : view.status);
  }
  return statuses;
}

TEST(CompositeStatus, IdleBeforeEntryRunningWhileEnteredThenItsResult) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["c"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Sequence("root", {Parallel("p", "all", {Sequence("s", {Leaf("a"), Leaf("b")}), Leaf("c")}),
                           Sequence("t", {Leaf("d")})}));
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kIdle}, {"p", Status::kIdle},
                                       {"s", Status::kIdle}, {"t", Status::kIdle}}));
  run.ClearChangedNodes();
  engine.Settle();  // a (request 1) and c (request 2) wait
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kRunning}, {"p", Status::kRunning},
                                       {"s", Status::kRunning}, {"t", Status::kIdle}}));
  // OD-470 (m) M5: the entered composites are reported changed.
  EXPECT_FALSE(run.ChangedNodes().empty());
  engine.Answer(1);  // a succeeded: b (request 3)
  engine.Settle();
  EXPECT_EQ(StatusesOf(run).at("s"), Status::kRunning);
  engine.Answer(3);  // b succeeded: `s` returns while `c` still runs
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kRunning}, {"p", Status::kRunning},
                                       {"s", Status::kSucceeded}, {"t", Status::kIdle}}));
  engine.Answer(2);  // c succeeded: `p` returns, `t` and its instant `d` follow
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kSucceeded}, {"p", Status::kSucceeded},
                                       {"s", Status::kSucceeded}, {"t", Status::kSucceeded}}));
}

TEST(CompositeStatus, AFailureFailsItsAncestorsAndAnEndedCompositeIsIdle) {
  // py_trees: a Parallel that fails stops its running children INVALID
  // (idle); the leaves it ended show their own end (run owner).
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["c"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Sequence("root", {Parallel("p", "all", {Sequence("s", {Leaf("a")}), Leaf("c")})}));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kFailed}, {"p", Status::kFailed},
                                       {"s", Status::kIdle}}));
}

TEST(CompositeStatus, AnInverterShowsItsOwnResultNotItsChilds) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Fallback("f", {Inverter("i", Leaf("a")), Leaf("b")}));
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"f", Status::kRunning}, {"i", Status::kRunning}}));
  engine.Answer(1);  // a succeeded: the Inverter failed, the Fallback goes on to b
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"f", Status::kRunning}, {"i", Status::kFailed}}));
  engine.Answer(2);
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"f", Status::kSucceeded}, {"i", Status::kFailed}}));
}

TEST(CompositeStatus, ARepeatedChildKeepsItsResultUntilItIsEnteredAgain) {
  // An iteration that waited for nothing yields (D6): its Sequence shows its
  // success until the next iteration enters it (py_trees: SUCCESS until
  // ticked again, then RUNNING; never idle between).
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("r", 2, Sequence("s", {Leaf("a")})));
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kRunning}, {"s", Status::kSucceeded}}));
  engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kSucceeded}, {"s", Status::kSucceeded}}));
}

TEST(CompositeStatus, ARetryReentersItsFailedChildAsRunning) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Retry("r", 2, Sequence("s", {Leaf("a")})));
  engine.Settle();
  engine.Answer(1, false);  // the first attempt failed; it waited: retried at once
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kRunning}, {"s", Status::kRunning}}));
  engine.Answer(2, false);  // the second failed too: the Retry fails
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kFailed}, {"s", Status::kFailed}}));
}

TEST(CompositeStatus, ACompositeNotReachedYetInARetriedPassIsShownIdle) {
  // OD-458: the Retry enters `s` again; `t` failed in pass 1 and shows idle
  // until pass 2 reaches it.
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Retry("r", 2, Sequence("s", {Leaf("a"), Sequence("t", {Leaf("b")})})));
  engine.Settle();
  engine.Answer(1);
  engine.Settle();
  engine.Answer(2, false);  // b failed: `t` and `s` fail, the Retry enters `s` again
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kRunning}, {"s", Status::kRunning}, {"t", Status::kIdle}}));
  engine.Answer(3);
  engine.Settle();
  EXPECT_EQ(StatusesOf(run), (Statuses{{"r", Status::kRunning}, {"s", Status::kRunning}, {"t", Status::kRunning}}));
}

TEST(CompositeStatus, TheTreesEndLeavesTheCompositesItEndedIdle) {
  // A Program Stop or Reset (EndTree): py_trees `root.stop(INVALID)`. A
  // composite that had already returned keeps its result.
  Engine engine;
  engine.leaves.scripts["b"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run =
      engine.Open(1, Sequence("root", {Sequence("done", {Leaf("a")}), Sequence("s", {Leaf("b")})}));
  engine.Settle();
  run.EndTree();
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kEnded);
  EXPECT_EQ(StatusesOf(run), (Statuses{{"root", Status::kIdle}, {"done", Status::kSucceeded},
                                       {"s", Status::kIdle}}));
}

}  // namespace
