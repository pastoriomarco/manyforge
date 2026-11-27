// The wake-to-quiescence measure (model §2.9; OD-213 without a period).
// Inventory gap 27 and the three late-tick tests of
// manyforge_behavior/tests/test_program_run_owner.py, changed by D5/E6: a run
// is ticked on wakes only, so a late span is a wake-to-quiescence span over
// the budget (10 ms here, the runner's tick period today) instead of a tick
// over the period. Spans are made with fake time that the test leaf takes.

#include "engine_test_support.hpp"

#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;
using Kind = LeafScript::Kind;

[[nodiscard]] std::map<std::string, std::string> Fields(const std::string &line) {
  std::map<std::string, std::string> fields;
  std::istringstream words(line);
  std::string word;
  words >> word;  // "manyforge_fault"
  while (words >> word) {
    const auto equals = word.find('=');
    fields[word.substr(0, equals)] = word.substr(equals + 1U);
  }
  return fields;
}

/// One run whose leaf `slow` waits for commands forever; each command makes
/// one wake whose span is the next scripted duration.
[[nodiscard]] ::manyforge::program_engine::Run &OpenSlowRun(Engine &engine,
                               const std::vector<Nanoseconds> &spans) {
  LeafScript slow = Waits(Kind::kWaitCommand);
  slow.keep_waiting = true;
  for (const Nanoseconds span : spans)
    slow.advance_on_resume.push_back(span);
  engine.leaves.scripts["slow"] = slow;
  ::manyforge::program_engine::Run &run = engine.Open(1, Leaf("slow"));
  engine.Settle();
  return run;
}

void Wake(Engine &engine) {
  engine.Poke(1, "slow", 1);
  engine.Settle();
}

// test_late_ticks_are_counted_and_logged_once_per_episode
TEST(LateSeries, LateSpansAreCountedAndLoggedOncePerSeries) {
  Engine engine;
  ::manyforge::program_engine::Run &run = OpenSlowRun(engine, {20 * kMs, 30 * kMs, 1 * kMs, 25 * kMs});
  Wake(engine);
  Wake(engine);
  // Counted; nothing is stopped and no line is written yet.
  EXPECT_FALSE(run.tree_end().has_value());
  EXPECT_EQ(engine.loop.LateCountsOf(1), (LateCounts{2U, 30 * kMs, 1U}));
  EXPECT_TRUE(engine.log.lines.empty());

  Wake(engine);  // Within the budget: the series ends with one line.
  ASSERT_EQ(engine.log.lines.size(), 1U);
  EXPECT_EQ(engine.log.lines[0].first, "program_ticks_late");
  EXPECT_EQ(engine.log.lines[0].second,
            "manyforge_fault code=program_ticks_late program_run_id=1 "
            "budget_ns=10000000 late_ticks=2 longest_tick_ns=30000000 "
            "episode_ended=1 late_ticks_total=2 longest_tick_ns_total=30000000 "
            "episodes_total=1 line=1 max_lines=64");

  Wake(engine);  // Late again: a second series opens.
  EXPECT_EQ(engine.loop.LateCountsOf(1), (LateCounts{3U, 30 * kMs, 2U}));
  EXPECT_EQ(engine.log.lines.size(), 1U);

  Wake(engine);  // Within the budget: the second series' line.
  ASSERT_EQ(engine.log.lines.size(), 2U);
  const auto second = Fields(engine.log.lines[1].second);
  EXPECT_EQ(second.at("late_ticks"), "1");
  EXPECT_EQ(second.at("longest_tick_ns"), "25000000");
  EXPECT_EQ(second.at("episode_ended"), "1");
  EXPECT_EQ(second.at("episodes_total"), "2");
}

// test_a_late_tick_episode_ends_when_its_run_leaves_the_schedule
TEST(LateSeries, ASeriesEndsWhenItsRunCloses) {
  Engine engine;
  static_cast<void>(OpenSlowRun(engine, {20 * kMs, 20 * kMs, 20 * kMs}));
  Wake(engine);
  Wake(engine);
  Wake(engine);
  EXPECT_TRUE(engine.log.lines.empty());
  engine.loop.CloseRun(1);
  ASSERT_EQ(engine.log.lines.size(), 1U);
  const auto line = Fields(engine.log.lines[0].second);
  EXPECT_EQ(line.at("late_ticks"), "3");
  EXPECT_EQ(line.at("episode_ended"), "1");
}

// test_a_long_late_tick_episode_writes_bounded_lines
TEST(LateSeries, ALongSeriesWritesBoundedLines) {
  EngineConfig config;
  config.late_lines.line_every = 2U;
  config.late_lines.maximum_lines_per_run = 3U;
  Engine engine(config);
  static_cast<void>(OpenSlowRun(engine, std::vector<Nanoseconds>(20U, 20 * kMs)));
  for (int wake = 0; wake < 20; ++wake)
    Wake(engine);
  // A line every 2 late spans while the series lasts, at most 3 per run;
  // every late span is still counted.
  ASSERT_EQ(engine.log.lines.size(), 3U);
  const std::vector<std::string> expected_late{"2", "4", "6"};
  for (std::size_t i = 0U; i < 3U; ++i) {
    const auto line = Fields(engine.log.lines[i].second);
    EXPECT_EQ(line.at("late_ticks"), expected_late[i]);
    EXPECT_EQ(line.at("episode_ended"), "0");
    EXPECT_EQ(line.at("line"), std::to_string(i + 1U));
  }
  EXPECT_EQ(engine.loop.LateCountsOf(1), (LateCounts{20U, 20 * kMs, 1U}));
}

TEST(LateSeries, TheSpanRunsFromTheWakeToQuiescenceAcrossTicks) {
  // Gap 27: three ticks of 4 ms each are each short, but the run reached
  // quiescence 12 ms after its wake: one late span.
  Engine engine;
  engine.leaves.scripts["w"] = Waits(Kind::kWaitCommand);
  for (const char *id : {"x1", "x2", "x3"}) {
    LeafScript step;
    step.advance_on_enter = 4 * kMs;
    engine.leaves.scripts[id] = step;
  }
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Sequence("s", {Leaf("w"), Leaf("x1"), Leaf("x2"), Leaf("x3")}));
  engine.Settle();
  EXPECT_EQ(engine.loop.LateCountsOf(1), LateCounts{});
  engine.Poke(1, "w", 1);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(engine.loop.LateCountsOf(1), (LateCounts{1U, 12 * kMs, 1U}));
}

TEST(LateSeries, ASpanWithinTheBudgetIsNotLate) {
  Engine engine;
  static_cast<void>(OpenSlowRun(engine, {10 * kMs}));
  Wake(engine);  // Exactly the budget: on time (late is beyond it).
  EXPECT_EQ(engine.loop.LateCountsOf(1), LateCounts{});
}

}  // namespace
