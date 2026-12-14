// Waking, quiescence and coalescing (model E6, §2.2; D5).
// Inventory gap 5 (zero ticks while every leaf waits; no tick from data no
// leaf waits for; RUNNING without a declared wait cannot be written;
// coalescing never loses an edge), the three kept tests of
// manyforge_behavior/tests/test_program_tick_wake.py, and the two former
// WakeSet tests of manyforge_headless/test/test_gateway_events.cpp (one kept, one
// changed by D5: the wait ends at the earliest node deadline, not a period).
// Also the routing rules: a late answer of an ended attempt changes no other
// attempt (E3), a closed link reaches every run (OD-405).
//
// OD-470 (aw): an arrival is judged at once and its run stepped until
// quiescent in the arrival's turn (N6, B1); there is no inbox and no posting
// thread (N1). Tests changed by it name B1 or N1; the coalescing test is
// restored to 0.4.1's (every row reaches the wait, OD-470 (au)).

#include "engine_test_support.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

/// A declared rule_state subject (N4).
[[nodiscard]] SubjectDeclaration Rule(const std::string &rule) {
  SubjectDeclaration declaration;
  declaration.fact = manyforge::link::L1Fact::rule_state;
  declaration.first = rule;
  return declaration;
}

/// A rule_state row carrying `value` (its `sequence`; 1 is the rule
/// tripped, anything else clear).
[[nodiscard]] CanonicalValue::Object RuleRow(const double value) {
  return {{"installed", CanonicalValue(true)},
          {"sequence", CanonicalValue(value)},
          {"state", CanonicalValue(value == 1.0 ? "tripped" : "clear")}};
}

[[nodiscard]] std::size_t Count(const Journal &journal, const std::string &entry) {
  return static_cast<std::size_t>(
      std::count(journal.begin(), journal.end(), entry));
}

// test_a_woken_run_is_ticked_at_once_and_alone
TEST(Wake, AWokenRunIsTickedAtOnceAndAlone) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitCommand);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitCommand);
  ::manyforge::program_engine::Run &first = engine.Open(1, Leaf("a"));
  ::manyforge::program_engine::Run &second = engine.Open(2, Leaf("b"));
  engine.Settle();
  const auto first_ticks = first.ticks();
  const auto second_ticks = second.ticks();
  engine.Poke(1, "a", 1);
  // At once: the first turn after the post ticks it, without a clock step.
  ASSERT_TRUE(engine.loop.Turn());
  EXPECT_EQ(first.ticks(), first_ticks + 1U);
  EXPECT_EQ(second.ticks(), second_ticks);  // Only the woken run.
  EXPECT_EQ(first.tree_end(), TreeEnd::kSucceeded);
}

// test_a_run_woken_during_its_tick_is_ticked_again_right_after_never_twice_at_once
// B1: the events made during the run's step are acted on in the same turn
// (a second round), never twice at once.
TEST(Wake, ARunWokenDuringItsTickIsTickedAgainRightAfterNeverTwiceAtOnce) {
  Engine engine;
  LeafScript a = Waits(Kind::kWaitCommand);
  // Two events arrive while the run is being stepped.
  a.on_enter = [&engine](const NodeAttempt &attempt) {
    engine.Poke(attempt.program_run_id, attempt.node_instance_id,
                attempt.node_attempt_id);
    engine.Poke(attempt.program_run_id, attempt.node_instance_id,
                attempt.node_attempt_id);
  };
  engine.leaves.scripts["a"] = a;
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  ASSERT_TRUE(engine.loop.Turn());  // Round 1: entered; round 2: acts.
  EXPECT_EQ(run.ticks(), 2U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_FALSE(engine.loop.Turn());
  EXPECT_EQ(run.ticks(), 2U);
}

// test_a_sender_answer_wakes_its_run_without_waiting_for_the_period
TEST(Wake, AnAnswerWakesItsRunWithoutWaitingForAPeriod) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  engine.Settle();
  // No period: with every leaf waiting there is nothing to wake for.
  EXPECT_EQ(engine.loop.NextDeadline(), std::nullopt);
  engine.Answer(1);
  // B1: acted on in the arrival's own turn.
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_FALSE(engine.loop.Turn());
}

// WakeSet.WakesOnlyTheRunsWatchingAChange
TEST(Wake, AFactWakesOnlyTheRunsWatchingItsSubject) {
  Engine engine;
  LeafScript a = Waits(Kind::kWaitFact);
  a.fact = RuleFact("r1");
  LeafScript b = Waits(Kind::kWaitFact);
  b.fact = RuleFact("r2");
  engine.leaves.scripts["a"] = a;
  engine.leaves.scripts["b"] = b;
  engine.leaves.scripts["c"] = Waits(Kind::kWaitCommand);
  engine.Declare({Rule("r1"),
                  Rule("r2")});
  ::manyforge::program_engine::Run &first = engine.Open(1, Leaf("a"));
  ::manyforge::program_engine::Run &second = engine.Open(2, Leaf("b"));
  ::manyforge::program_engine::Run &third = engine.Open(3, Leaf("c"));
  engine.Settle();
  const auto second_ticks = second.ticks();
  const auto third_ticks = third.ticks();
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue("r1")}},
                  RuleRow(1.0));
  engine.Settle();
  EXPECT_EQ(first.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(second.ticks(), second_ticks);
  EXPECT_EQ(third.ticks(), third_ticks);
  // A subject nobody watches (not declared: not kept, B4) wakes nothing.
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue("r3")}},
                  RuleRow(1.0));
  EXPECT_FALSE(engine.loop.Turn());
}

// WakeSet.CoalescesWakesFromAnyThreadAndEndsAtItsDeadline (changed by D5;
// N1: no posting threads; the engine-local events of one turn are acted on
// together, in order)
TEST(Wake, EventsOfOneTurnAreActedOnTogetherAndTheWaitEndsAtTheEarliestDeadline) {
  Engine engine;
  LeafScript a = Waits(Kind::kWaitCommand);
  a.keep_waiting = true;
  engine.leaves.scripts["a"] = a;
  LeafScript timer = Waits(Kind::kWaitDeadline);
  timer.duration = 100 * kMs;
  engine.leaves.scripts["timer"] = timer;
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  engine.Open(2, Leaf("timer"));
  const Nanoseconds opened = engine.clock.Now();
  engine.Settle();
  const auto ticks = run.ticks();
  for (int i = 0; i < 3; ++i)
    engine.Poke(1, "a", 1);
  ASSERT_TRUE(engine.loop.Turn());
  EXPECT_FALSE(engine.loop.Turn());
  EXPECT_EQ(run.ticks(), ticks + 1U);  // Three events, one round.
  EXPECT_EQ(Count(engine.journal, "resume:a"), 3U);
  // Nothing ready: the loop waits until the timer's deadline, nothing else.
  EXPECT_EQ(engine.loop.NextDeadline(), opened + 100 * kMs);
}

TEST(Quiescence, ARunWaitingOnAnInputMakesZeroTicksUntilTheEdge) {
  Engine engine;
  LeafScript a = Waits(Kind::kWaitFact);
  a.fact = RuleFact("r1");
  engine.leaves.scripts["a"] = a;
  engine.Declare({Rule("r1"),
                  Rule("other")});
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  engine.Settle();
  const auto ticks = run.ticks();
  // Time passes and unrelated data flows: no tick (no period, E6).
  for (int step = 0; step < 1000; ++step) {
    engine.clock.Advance(1 * kMs);
    engine.PostFact("rule_state", {{"rule_id", CanonicalValue("other")}},
                    RuleRow(static_cast<double>(step)));
    EXPECT_FALSE(engine.loop.Turn());
  }
  EXPECT_EQ(run.ticks(), ticks);
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue("r1")}},
                  RuleRow(1.0));
  engine.Settle();
  EXPECT_EQ(run.ticks(), ticks + 1U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Quiescence, RunningWithoutADeclaredWaitCannotBeWritten) {
  static_assert(!std::is_default_constructible_v<Wait>);
  static_assert(!std::is_default_constructible_v<LeafStep>);
  static_assert(!std::is_default_constructible_v<EndResult>);
  EXPECT_FALSE(LeafStep::Succeeded().running());
  EXPECT_TRUE(LeafStep::Running(Wait::ForCommand()).wait().has_value());
}

// OD-470 (au): every row of a subject reaches the waiting leaf, in arrival
// order (0.4.1's test restored; S1's latest-per-subject coalescing withdrawn).
// B1: each arrival is acted on in its own turn (0.4.1: one tick for both).
TEST(Quiescence, CoalescingNeverLosesAnEdge) {
  Engine engine;
  LeafScript a = Waits(Kind::kWaitFact);
  a.fact = RuleFact("r1");
  a.keep_waiting = true;
  engine.leaves.scripts["a"] = a;
  engine.Declare({Rule("r1")});
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  engine.Settle();
  const auto ticks = run.ticks();
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue("r1")}},
                  RuleRow(1.0));
  engine.PostFact("rule_state", {{"rule_id", CanonicalValue("r1")}},
                  RuleRow(0.0));
  engine.Settle();
  EXPECT_EQ(run.ticks(), ticks + 2U);
  EXPECT_EQ(Count(engine.journal, "fact:a:1"), 1U);
  EXPECT_EQ(Count(engine.journal, "fact:a:0"), 1U);
  EXPECT_LT(std::find(engine.journal.begin(), engine.journal.end(), "fact:a:1"),
            std::find(engine.journal.begin(), engine.journal.end(), "fact:a:0"));
}

TEST(Routing, ALateAnswerOfAnEndedAttemptChangesNoOtherAttempt) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitCommand);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Repeat("r", 2, Parallel("p", "one", {Leaf("a"), Leaf("b")})));
  engine.Settle();
  // Iteration 1: a (attempt 1, request 1), b (attempt 2).
  engine.Poke(1, "b", 2);
  engine.Settle();
  // b succeeded, a was ended; iteration 2 began at once (it waited):
  // a (attempt 3, request 2), b (attempt 4).
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 2U);
  const auto resumes = Count(engine.journal, "resume:a");
  engine.Answer(1);  // The ended attempt's late answer.
  engine.Settle();
  EXPECT_EQ(Count(engine.journal, "resume:a"), resumes);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.Answer(2);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Routing, AClosedLinkReachesEveryRunAndItsWaitingLeaves) {
  Engine engine;
  RecordingObserver first;
  RecordingObserver second;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &one = engine.Open(1, Leaf("a"), &first);
  ::manyforge::program_engine::Run &two = engine.Open(2, Leaf("a"), &second);
  engine.Settle();
  manyforge::engine_link::LinkClosed closed;
  closed.code = "execution_owner_connection_lost";
  closed.cause = manyforge::engine_link::CloseCause::kPeerClosed;
  engine.loop.LinkClosed(LinkId::kExecutionHost, closed);
  engine.Settle();
  EXPECT_EQ(one.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(two.tree_end(), TreeEnd::kFailed);
  for (const RecordingObserver *observer : {&first, &second}) {
    ASSERT_EQ(observer->finished.size(), 1U);
    EXPECT_EQ(observer->finished[0].code, "execution_owner_connection_lost");
  }
}

TEST(Routing, ARequestTheLinkRefusesIsTheNodesResult) {
  Engine engine;
  RecordingObserver observer;
  engine.host.refusal = TypedError::Make("execution_command_oversized", ErrorReason::member_over_capacity,
                                         {.producer = "program_runner"});
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"), &observer);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  ASSERT_EQ(observer.finished.size(), 1U);
  EXPECT_EQ(observer.finished[0].code, "execution_command_oversized");
}

TEST(Routing, ADormantRunKeepsItsEventsAndItsObserverSeesThemAtOnce) {
  Engine engine;
  RecordingObserver observer;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"), &observer);
  engine.Settle();
  // A Halt (OD-423). SetTreeScheduled(false) alone is a failure pause, whose
  // judged results step at once (OD-499 (61)).
  run.SetHalted(true);
  engine.Settle();
  const auto events = observer.events;
  engine.Answer(1);
  engine.Settle();
  EXPECT_EQ(observer.events, events + 1U);  // Seen when routed.
  EXPECT_EQ(Count(engine.journal, "resume:a"), 0U);
  EXPECT_FALSE(run.tree_end().has_value());
  run.SetHalted(false);  // Execute
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

}  // namespace
