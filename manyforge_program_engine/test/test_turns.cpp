// Turns (D37, model §2.2) and fairness between runs (D19).
// Inventory gap 3 (one node step per ready branch, child order, nested
// Parallels on the same queue; a long instant chain does not delay a
// sibling's first request) and gap 4 (woken runs in wake order, one tick per
// turn), with the changed reference test
// test_program_run_owner.py::test_tick_host_does_not_let_one_slow_run_starve_another_run
// (D19/E3: no worker pool; a tick never blocks).
//
// OD-470 (aw) B1: a woken run is stepped until it is quiescent (rounds of
// one node step per ready branch, D37 within the run) before the next run;
// D19's one tick per turn is gone. The tests of fairness between runs are
// changed accordingly (named B1).

#include "engine_test_support.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

[[nodiscard]] std::vector<NodeSpec> Chain(const std::string &prefix,
                                          const int length) {
  std::vector<NodeSpec> leaves;
  for (int i = 1; i <= length; ++i)
    leaves.push_back(Leaf(prefix + std::to_string(i)));
  return leaves;
}

TEST(Turns, ReadyBranchesAdvanceOneNodeStepEachInChildOrder) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Parallel("p", "all",
                  {Sequence("x", Chain("x", 3)), Sequence("y", Chain("y", 3))}));
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:x1", "enter:y1", "enter:x2",
                                     "enter:y2", "enter:x3", "enter:y3"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  // Tick 1 enters the Parallel; ticks 2 to 4 give each branch one step.
  EXPECT_EQ(run.ticks(), 4U);
}

TEST(Turns, NestedParallelsShareTheRunsQueue) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Parallel("p", "all",
                  {Sequence("x", Chain("x", 3)),
                   Parallel("q", "all",
                            {Sequence("y", Chain("y", 2)),
                             Sequence("z", Chain("z", 2))})}));
  engine.Settle();
  // Tick 2: x1, then q enters and queues y and z behind x. Tick 3: x2, y1,
  // z1. Tick 4: x3, y2, z2.
  EXPECT_EQ(engine.journal,
            (Journal{"enter:x1", "enter:x2", "enter:y1", "enter:z1", "enter:x3",
                     "enter:y2", "enter:z2"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Turns, ALongInstantChainDoesNotDelayASiblingsFirstRequest) {
  Engine engine;
  engine.leaves.scripts["m"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Parallel("p", "all",
                  {Sequence("x", Chain("x", 50)), Sequence("y", {Leaf("m")})}));
  // B1: one turn runs the run until it waits; round 2 gave each branch one
  // step, so m's request left before x2 was entered.
  ASSERT_TRUE(engine.loop.Turn());
  ASSERT_EQ(engine.host.sent.size(), 1U);
  ASSERT_GE(engine.journal.size(), 3U);
  EXPECT_EQ(engine.journal[0], "enter:x1");
  EXPECT_EQ(engine.journal[1], "enter:m");
  EXPECT_EQ(engine.journal[2], "enter:x2");
  engine.Answer(1);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(Turns, TheSameEventsGiveTheSameInterleaving) {
  const auto play = [] {
    Engine engine;
    engine.leaves.scripts["m"] = Waits(Kind::kWaitRequest);
    engine.Open(1, Parallel("p", "all",
                            {Sequence("x", Chain("x", 4)),
                             Sequence("y", {Leaf("m"), Leaf("n")}),
                             Sequence("z", Chain("z", 2))}));
    engine.Settle();
    engine.Answer(1);
    engine.Settle();
    return engine.journal;
  };
  const Journal first = play();
  EXPECT_EQ(first, play());
  EXPECT_FALSE(first.empty());
}

// B1: in wake order, each until it is quiescent (was: one tick per turn).
TEST(Fairness, WokenRunsAreServedInWakeOrderEachUntilQuiescent_B1) {
  Engine engine;
  ::manyforge::program_engine::Run &a = engine.Open(1, Sequence("s", Chain("a", 3)));
  ::manyforge::program_engine::Run &b = engine.Open(2, Sequence("s", Chain("b", 3)));
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"enter:a1", "enter:a2", "enter:a3",
                                     "enter:b1", "enter:b2", "enter:b3"}));
  EXPECT_EQ(a.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(b.tree_end(), TreeEnd::kSucceeded);
}

TEST(Fairness, TheRunWokenFirstIsTickedFirst) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitCommand);
  engine.leaves.scripts["b"] = Waits(Kind::kWaitCommand);
  engine.Open(1, Leaf("a"));
  engine.Open(2, Leaf("b"));
  engine.Settle();
  engine.journal.clear();
  engine.Poke(2, "b", 1);
  engine.Poke(1, "a", 1);
  engine.Settle();
  EXPECT_EQ(engine.journal, (Journal{"resume:b", "resume:a"}));
}

// test_tick_host_does_not_let_one_slow_run_starve_another_run (changed by
// D19/E3, then by B1): a run's chain of instant nodes completes before the
// next run is stepped; the bound is the Program's work up to its next wait
// (LateSeries measures it as wake-to-quiescence).
TEST(Fairness, ARunsInstantChainCompletesBeforeTheNextRunIsStepped_B1) {
  Engine engine;
  ::manyforge::program_engine::Run &first = engine.Open(1, Sequence("s", Chain("long", 1000)));
  ::manyforge::program_engine::Run &second = engine.Open(2, Sequence("s", Chain("short", 2)));
  ASSERT_TRUE(engine.loop.Turn());
  EXPECT_EQ(first.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(second.tree_end(), TreeEnd::kSucceeded);
  EXPECT_LT(std::find(engine.journal.begin(), engine.journal.end(), "enter:long1000"),
            std::find(engine.journal.begin(), engine.journal.end(), "enter:short1"));
  EXPECT_FALSE(engine.loop.Turn());
}

}  // namespace
