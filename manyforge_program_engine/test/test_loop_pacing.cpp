// Loop pacing (D6, E7, model §2.2 "Pacing of loops"). Inventory gap 6: an
// iteration that waited continues at once; one that did not repeats at the
// minimum background cycle with bounded work; the cycle runs on the Program
// clock. (The polling-loop validation warning is Program validation, not
// the engine; see the S2.1 report.)

#include "engine_test_support.hpp"

#include <algorithm>
#include <string>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

[[nodiscard]] std::size_t Count(const Journal &journal, const std::string &entry) {
  return static_cast<std::size_t>(
      std::count(journal.begin(), journal.end(), entry));
}

TEST(LoopPacing, AnIterationThatWaitedContinuesAtOnce) {
  Engine engine;
  engine.leaves.scripts["a"] = Waits(Kind::kWaitRequest);
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("r", 3, Leaf("a")));
  engine.Settle();
  for (std::uint64_t request = 1U; request <= 3U; ++request) {
    ASSERT_EQ(engine.host.sent.size(), request);
    engine.Answer(request);
    engine.Settle();  // No clock step: the next iteration needs none.
  }
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(LoopPacing, AnEndlessLoopOfNonWaitingNodesRepeatsAtTheMinimumCycle) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("r", -1, Sequence("s", {Leaf("a")})));
  engine.Settle();
  // One second of Program time in 1 ms steps: iterations at 0, 10, ...,
  // 1000 ms, one tick each; no other tick.
  engine.AdvanceAndSettle(1 * kMs, 1000);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 101U);
  EXPECT_EQ(run.ticks(), 101U);
  EXPECT_FALSE(run.tree_end().has_value());
}

TEST(LoopPacing, TheCycleIsTheProgramsMinimumBackgroundCycle) {
  Engine engine;
  engine.Open(1, Repeat("r", -1, Leaf("a")), nullptr, nullptr, 25 * kMs);
  engine.Settle();
  engine.AdvanceAndSettle(1 * kMs, 100);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 5U);  // 0, 25, 50, 75, 100 ms.
}

TEST(LoopPacing, PacingRunsOnProgramTimeAndStandsStillWhileHalted) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("r", -1, Leaf("a")));
  engine.Settle();
  engine.AdvanceAndSettle(4 * kMs);
  run.SetTreeScheduled(false);  // Program time stands still at 4 ms.
  engine.AdvanceAndSettle(1 * kSecond);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 1U);
  EXPECT_EQ(engine.loop.NextDeadline(), std::nullopt);
  run.SetTreeScheduled(true);
  engine.Settle();
  engine.AdvanceAndSettle(5 * kMs);  // Program time 9 ms.
  EXPECT_EQ(Count(engine.journal, "enter:a"), 1U);
  engine.AdvanceAndSettle(1 * kMs);  // Program time 10 ms.
  EXPECT_EQ(Count(engine.journal, "enter:a"), 2U);
}

TEST(LoopPacing, AnOuterLoopOverAPacedInnerLoopIsNotPacedAgain) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("outer", 2, Repeat("inner", 2, Leaf("a"))));
  engine.Settle();
  EXPECT_EQ(Count(engine.journal, "enter:a"), 1U);
  // At 10 ms the inner loop's second iteration ends it; its pacing counted
  // as a wait for the outer one, which starts its next iteration at once.
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 3U);
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:a"), 4U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(LoopPacing, ACycleOutsideOneMillisecondToOneSecondIsRefused) {
  Engine engine;
  for (const Nanoseconds cycle : {kMillisecond - 1, kSecond + 1}) {
    RunSetup setup;
    setup.program_run_id = 1;
    setup.root = Leaf("a");
    setup.leaves = &engine.leaves;
    setup.minimum_background_cycle = cycle;
    EXPECT_TRUE(std::holds_alternative<TypedError>(
        engine.loop.OpenRun(std::move(setup))));
  }
}

}  // namespace
