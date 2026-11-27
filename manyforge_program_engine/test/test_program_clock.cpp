// The Program clock (model §2.2, §2.9; RB-03 and R4 of the runner-function
// account: Program time advances while the tree is scheduled and stands
// still during a Halt, a dormant failure pause and after the run ended) and
// injected time (ADR-0004: exact int64 nanoseconds, checked addition, a
// fake clock and no sleep). Deadlines are the loop's earliest wake.

#include "engine_test_support.hpp"

#include <limits>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

class FakeHeldTime final : public HeldTimeSource {
 public:
  Nanoseconds HeldNanoseconds(std::string_view) const override { return held; }
  Nanoseconds held{0};
};

TEST(ProgramClock, StartsAtZeroAndFollowsTheMonotonicClock) {
  FakeClock clock;
  ProgramClock program(clock);
  EXPECT_EQ(program.Now(), 0);
  clock.Advance(7 * kMs);
  EXPECT_EQ(program.Now(), 7 * kMs);
  EXPECT_FALSE(program.frozen());
}

TEST(ProgramClock, StandsStillWhileFrozen) {
  FakeClock clock;
  ProgramClock program(clock);
  clock.Advance(5 * kMs);
  program.Freeze();
  program.Freeze();  // Idempotent.
  clock.Advance(1 * kSecond);
  EXPECT_EQ(program.Now(), 5 * kMs);
  EXPECT_TRUE(program.frozen());
  program.Resume();
  program.Resume();  // Idempotent.
  clock.Advance(2 * kMs);
  EXPECT_EQ(program.Now(), 7 * kMs);
  program.SetRunning(false);
  EXPECT_TRUE(program.frozen());
  program.SetRunning(true);
  EXPECT_FALSE(program.frozen());
}

TEST(ProgramClock, MapsADeadlineToMonotonicTimeOnlyWhileRunning) {
  FakeClock clock;
  const Nanoseconds start = clock.Now();
  ProgramClock program(clock);
  EXPECT_EQ(program.MonotonicAt(10 * kMs), start + 10 * kMs);
  clock.Advance(4 * kMs);
  program.Freeze();
  EXPECT_EQ(program.MonotonicAt(10 * kMs), std::nullopt);
  clock.Advance(100 * kMs);
  program.Resume();
  EXPECT_EQ(program.MonotonicAt(10 * kMs), start + 110 * kMs);
  EXPECT_EQ(program.MonotonicAt(std::numeric_limits<Nanoseconds>::max()),
            std::nullopt);
}

TEST(ProgramClock, CheckedAddRefusesOverflowAndNegatives) {
  EXPECT_EQ(CheckedAdd(1, 2), 3);
  EXPECT_EQ(CheckedAdd(std::numeric_limits<Nanoseconds>::max(), 1), std::nullopt);
  EXPECT_EQ(CheckedAdd(-1, 1), std::nullopt);
  EXPECT_EQ(CheckedAdd(1, -1), std::nullopt);
}

TEST(AttemptTime, ExcludesHeldTimeOnlyWhenAsked) {
  FakeClock clock;
  ProgramClock program(clock);
  FakeHeldTime held;
  AttemptTime counted(program, &held, "group");
  AttemptTime excluded(program, &held, "group");
  AttemptTime unscoped(program, &held, "");
  EXPECT_EQ(counted.Elapsed(), 0);  // Not started.
  counted.Start(false);
  excluded.Start(true);
  unscoped.Start(true);
  clock.Advance(10 * kMs);
  held.held = 4 * kMs;  // The hold scope was held for 4 ms meanwhile.
  EXPECT_EQ(counted.Elapsed(), 10 * kMs);
  EXPECT_EQ(excluded.Elapsed(), 6 * kMs);
  EXPECT_EQ(unscoped.Elapsed(), 10 * kMs);  // No hold scope: never held.
}

TEST(ProgramClock, ADeadlineIsTheLoopsEarliestWakeAndStandsStillWithTheClock) {
  Engine engine;
  LeafScript timer = Waits(Kind::kWaitDeadline);
  timer.duration = 100 * kMs;
  engine.leaves.scripts["timer"] = timer;
  const Nanoseconds opened = engine.clock.Now();
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("timer"));
  engine.Settle();
  EXPECT_EQ(engine.loop.NextDeadline(), opened + 100 * kMs);

  engine.AdvanceAndSettle(50 * kMs);
  run.SetTreeScheduled(false);  // A Halt: Program time stands at 50 ms.
  EXPECT_EQ(engine.loop.NextDeadline(), std::nullopt);
  engine.AdvanceAndSettle(1 * kSecond);
  EXPECT_FALSE(run.tree_end().has_value());

  run.SetTreeScheduled(true);
  engine.Settle();
  EXPECT_EQ(engine.loop.NextDeadline(), engine.clock.Now() + 50 * kMs);
  engine.AdvanceAndSettle(49 * kMs);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(1 * kMs);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(ProgramClock, StandsStillOnceTheTreeEnded) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("a"));
  engine.Settle();
  ASSERT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  const Nanoseconds at_end = run.program_clock().Now();
  engine.clock.Advance(1 * kSecond);
  EXPECT_EQ(run.program_clock().Now(), at_end);
}

}  // namespace
