// Repeat and Retry (control_flow.py RepeatDecorator, RetryDecorator; RB-14),
// mapped to manyforge_behavior/tests/test_repeat_retry.py: the five kept
// tests keep their results; the five changed by D6/E7 keep their results and
// lose the one-cycle-per-tick cadence: an iteration that waited for nothing
// repeats at the Program's minimum background cycle (10 ms here), one that
// waited continues at once.

#include "engine_test_support.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace {

using namespace manyforge::program_engine;
using namespace manyforge::program_engine::test;

[[nodiscard]] std::size_t Count(const Journal &journal, const std::string &entry) {
  return static_cast<std::size_t>(
      std::count(journal.begin(), journal.end(), entry));
}

// --- Changed by D6/E7. ---

// test_indefinite_execution_yields_each_tick_and_has_no_lifetime_counter
TEST(RepeatRetry, IndefiniteExecutionYieldsEachCycleAndHasNoLifetimeCounter) {
  for (const bool retry : {false, true}) {
    Engine engine;
    if (retry)
      engine.leaves.scripts["leaf"] = Fails();
    ::manyforge::program_engine::Run &run = engine.Open(1, retry ? Retry("forever", -1, Leaf("leaf"))
                                    : Repeat("forever", -1, Leaf("leaf")));
    engine.Settle();
    for (int cycle = 1; cycle < 10'000; ++cycle)
      engine.AdvanceAndSettle(10 * kMs);
    EXPECT_EQ(Count(engine.journal, "enter:leaf"), 10'000U);
    EXPECT_FALSE(run.tree_end().has_value());
    // Waiting between cycles, nothing is outstanding: ending it is immediate.
    run.EndTree();
    EXPECT_EQ(run.tree_end(), TreeEnd::kEnded);
  }
}

// test_repeat_fixed_count
TEST(RepeatRetry, RepeatFixedCount) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("repeat", 3, Leaf("leaf")));
  engine.Settle();
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 1U);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(9 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 1U);  // Not before the cycle.
  engine.AdvanceAndSettle(1 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 2U);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 3U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// test_retry_succeeds_after_failures
TEST(RepeatRetry, RetrySucceedsAfterFailures) {
  Engine engine;
  LeafScript leaf;
  leaf.fail_first = 2U;
  engine.leaves.scripts["leaf"] = leaf;
  ::manyforge::program_engine::Run &run = engine.Open(1, Retry("retry", 5, Leaf("leaf")));
  engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 3U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// test_retry_gives_up
TEST(RepeatRetry, RetryGivesUp) {
  Engine engine;
  engine.leaves.scripts["leaf"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(1, Retry("retry", 2, Leaf("leaf")));
  engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 2U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
}

// test_nested_retry_repeat: retry(2) > repeat(3) > sequence([leaf]).
TEST(RepeatRetry, NestedRetryRepeat) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Retry("retry", 2,
               Repeat("repeat", 3, Sequence("sequence", {Leaf("leaf")}))));
  engine.Settle();
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_FALSE(run.tree_end().has_value());
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 3U);
}

// --- Kept. ---

// test_repeat_single_cycle
TEST(RepeatRetry, RepeatSingleCycle) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("repeat", 1, Leaf("leaf")));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 1U);
}

// test_repeat_propagates_failure
TEST(RepeatRetry, RepeatPropagatesFailure) {
  Engine engine;
  engine.leaves.scripts["leaf"] = Fails();
  ::manyforge::program_engine::Run &run = engine.Open(1, Repeat("repeat", 5, Leaf("leaf")));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 1U);
}

// test_retry_immediate_success
TEST(RepeatRetry, RetryImmediateSuccess) {
  Engine engine;
  ::manyforge::program_engine::Run &run = engine.Open(1, Retry("retry", 5, Leaf("leaf")));
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 1U);
}

// test_a_count_is_fixed_or_resolved_per_attempt_never_defaulted
TEST(RepeatRetry, ACountIsFixedOrResolvedPerAttemptNeverDefaulted) {
  for (const NodeKind kind : {NodeKind::kRepeat, NodeKind::kRetry}) {
    Engine engine;
    RunSetup setup;
    setup.program_run_id = 1;
    setup.root = Composite("loop", kind, {Leaf("leaf")});  // Neither.
    setup.leaves = &engine.leaves;
    auto refused = engine.loop.OpenRun(std::move(setup));
    ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
    const auto &error = std::get<TypedError>(refused);
    EXPECT_EQ(error.code(), "program_capture_resolution_failed");
    EXPECT_EQ(error.reason(), std::optional<ErrorReason>(ErrorReason::parameter_resolver_missing));
    const auto *details = error.error().details_as_program_node();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), CompositeParameter(kind));
    EXPECT_EQ(details->problem()->problem(), manyforge::link::ProblemKind::missing);
    ASSERT_NE(details->node_instance_id(), nullptr);
    ASSERT_NE(details->node_instance_id()->value(), nullptr);
    EXPECT_EQ(details->node_instance_id()->value()->string_view(), "loop");
  }
  // Fixed counts outside -1 and 1 to 1,000,000 are refused too.
  for (const std::int64_t count : {-2LL, 0LL, 1'000'001LL}) {
    Engine engine;
    RunSetup setup;
    setup.program_run_id = 1;
    setup.root = Repeat("loop", count, Leaf("leaf"));
    setup.leaves = &engine.leaves;
    EXPECT_TRUE(std::holds_alternative<TypedError>(
        engine.loop.OpenRun(std::move(setup))));
  }
}

TEST(RepeatRetry, ACountIsResolvedAtEachAttemptOfTheLoop) {
  // repeat(2) > repeat(per attempt: 2, then 1) > leaf.
  Engine engine;
  QueuedParameters parameters;
  parameters.answers["num_cycles"].push_back(
      ResolvedParameter{CanonicalValue(2.0), "program_parameter", "loops"});
  parameters.answers["num_cycles"].push_back(
      ResolvedParameter{CanonicalValue(1.0), "program_parameter", "loops"});
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Repeat("outer", 2, Composite("inner", NodeKind::kRepeat, {Leaf("leaf")})),
      nullptr, &parameters);
  engine.Settle();
  engine.AdvanceAndSettle(10 * kMs);
  EXPECT_EQ(parameters.calls, 2U);
  EXPECT_EQ(Count(engine.journal, "enter:leaf"), 3U);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

TEST(RepeatRetry, AnInvalidResolvedCountFailsTheLoopBeforeItsChild) {
  Engine engine;
  RecordingObserver observer;
  QueuedParameters parameters;
  parameters.answers["num_cycles"].push_back(
      ResolvedParameter{CanonicalValue(0.0), "program_parameter", "loops"});
  ::manyforge::program_engine::Run &run = engine.Open(
      1, Composite("loop", NodeKind::kRepeat, {Leaf("leaf")}), &observer,
      &parameters);
  engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_TRUE(engine.journal.empty());
  ASSERT_EQ(observer.composite_failures.size(), 1U);
  EXPECT_EQ(observer.composite_failures[0].second.code(), "node_input_unavailable");
  const auto *details = observer.composite_failures[0].second.error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->input_problem(), manyforge::link::ErrorDetailsProgramNodeInputProblem::invalid);
  ASSERT_NE(details->path(), nullptr);
  ASSERT_NE(details->path()->value(), nullptr);
  EXPECT_EQ(details->path()->value()->string_view(), "num_cycles");
  ASSERT_NE(details->source_kind(), nullptr);
  EXPECT_EQ(details->source_kind()->string_view(), "program_parameter");
  ASSERT_NE(details->source_reference(), nullptr);
  ASSERT_NE(details->source_reference()->value(), nullptr);
  EXPECT_EQ(details->source_reference()->value()->string_view(), "loops");
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "num_cycles");
  EXPECT_EQ(details->problem()->problem(), manyforge::link::ProblemKind::out_of_range);
}

// test_attempt_numbers_count_from_one_per_run_without_identity_history
TEST(RepeatRetry, AttemptNumbersCountFromOnePerRun) {
  Engine engine;
  RecordingObserver first;
  RecordingObserver second;
  engine.Open(1, Repeat("r", 5, Sequence("s", {Leaf("a"), Leaf("b")})), &first);
  engine.Open(2, Repeat("r", 5, Sequence("s", {Leaf("a"), Leaf("b")})), &second);
  engine.Settle();
  for (int cycle = 1; cycle < 5; ++cycle)
    engine.AdvanceAndSettle(10 * kMs);
  for (const RecordingObserver *observer : {&first, &second}) {
    ASSERT_EQ(observer->entered.size(), 10U);
    for (std::size_t i = 0U; i < 10U; ++i) {
      EXPECT_EQ(observer->entered[i].node_attempt_id, i + 1U);
      EXPECT_EQ(observer->entered[i].node_instance_id, i % 2U == 0U ? "a" : "b");
    }
  }
}

}  // namespace
