// S2.5: the entries of `manyforge.program_node_attempt_batch.v4` the engine
// sends on P4 (contract §7). Reference: models.py ProgramNodeAttemptFacts and
// ProgramRunEventFacts (the v2 shapes the Headless route checked), and the
// kept test_diagnostics.py `program_run_event_is_stamped_at_production`.

#include "manyforge_program_engine/history_records.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

AttemptRecordFacts Facts(const std::string &outcome) {
  AttemptRecordFacts facts;
  facts.attempt = NodeAttempt{4U, "move_1", 2U};
  facts.node_id = "motion.move_to_pose";
  facts.started_at_utc_ns = 1'700'000'000'000'000'000;
  facts.finished_at_ns = 5'000'000'000;
  facts.finished_at_utc_ns = 1'700'000'000'250'000'000;
  facts.duration_ms = 250.0;
  facts.outcome = outcome;
  return facts;
}

const CanonicalValue &At(const CanonicalValue &value, const char *name) {
  return *value.find_object_member(name);
}

TEST(HistoryRecords, AnAttemptKeepsEveryV2MemberAndAddsV3sMembers) {
  AttemptRecordFacts facts = Facts("succeeded");
  facts.ended_by = "target";
  facts.triggers = CanonicalValue(CanonicalValue::Array{
      CanonicalValue(Object{{"index", CanonicalValue(0.0)}, {"fired", CanonicalValue(true)}})});
  const auto built = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(At(record, "program_run_id"), CanonicalValue(4.0));
  EXPECT_EQ(At(record, "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(record, "node_attempt_id"), CanonicalValue(2.0));
  EXPECT_EQ(At(record, "started_at_wall"), CanonicalValue("2023-11-14T22:13:20+00:00"));
  EXPECT_EQ(At(record, "finished_at_ns"), CanonicalValue("5000000000"));
  EXPECT_EQ(At(record, "finished_at_wall"), CanonicalValue("2023-11-14T22:13:20.250000+00:00"));
  EXPECT_EQ(At(record, "duration_ms"), CanonicalValue(250.0));
  EXPECT_TRUE(At(record, "error").is_null());
  EXPECT_TRUE(At(record, "scene_operation").is_null());
  EXPECT_TRUE(At(record, "caused_by").is_null());
  EXPECT_EQ(At(record, "ended_by"), CanonicalValue("target"));
  EXPECT_EQ(At(record, "triggers"), *facts.triggers);
  EXPECT_EQ(record.as_object().size(), 15U);
}

TEST(HistoryRecords, AStoppedByEarlierFailureAttemptNamesItsCauseAndOnlyItDoes) {
  AttemptRecordFacts facts = Facts("stopped_by_earlier_failure");
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(facts)));
  facts.caused_by = NodeAttempt{4U, "set_output_3", 1U};
  const auto built = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &cause = At(std::get<CanonicalValue>(built), "caused_by");
  EXPECT_EQ(At(cause, "node_instance_id"), CanonicalValue("set_output_3"));
  EXPECT_EQ(At(cause, "node_attempt_id"), CanonicalValue(1.0));
  AttemptRecordFacts succeeded = Facts("succeeded");
  succeeded.caused_by = facts.caused_by;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(succeeded)));
}

TEST(HistoryRecords, AnAttemptCarriesItsErrorExactlyWhenItFailedOrWasInterrupted) {
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(Facts("failed"))));
  AttemptRecordFacts failed = Facts("interrupted");
  failed.error = TypedError{"component_action_interrupted_by_stop", "stopped", {}, {}};
  const auto built = NodeAttemptRecord(failed);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &error = At(std::get<CanonicalValue>(built), "error");
  EXPECT_EQ(At(error, "code"), CanonicalValue("component_action_interrupted_by_stop"));
  EXPECT_TRUE(At(error, "details").is_null());
  AttemptRecordFacts stray = Facts("succeeded");
  stray.error = failed.error;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(stray)));
}

// v4 (OD-440): a `not_started` attempt carries its cause as its error, and
// only with it.
TEST(HistoryRecords, ANotStartedAttemptCarriesItsCause) {
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(Facts("not_started"))));
  AttemptRecordFacts held = Facts("not_started");
  held.error = TypedError{"program_node_stop_fence_active", "held", Object{{"hold_revision", CanonicalValue(2.0)}}, {}};
  const auto built = NodeAttemptRecord(held);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(At(record, "outcome"), CanonicalValue("not_started"));
  EXPECT_EQ(At(At(record, "error"), "code"), CanonicalValue("program_node_stop_fence_active"));
  EXPECT_EQ(At(At(At(record, "error"), "details"), "hold_revision"), CanonicalValue(2.0));
}

TEST(HistoryRecords, AnEntryThatDoesNotFitTheFormatIsRefusedWithItsReason) {
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(Facts("queued"))));
  AttemptRecordFacts ended = Facts("succeeded");
  ended.ended_by = "timeout";
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(ended)));
  AttemptRecordFacts run = Facts("succeeded");
  run.attempt.program_run_id = 0U;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(run)));
  AttemptRecordFacts long_id = Facts("succeeded");
  long_id.scene_resource_id = std::string(257U, 'x');
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(long_id)));
}

TEST(HistoryRecords, ARunEventIsStampedAtProductionAndKeepsItsShape) {
  RunEventFacts facts;
  facts.program_run_id = 4U;
  facts.event = "program_run_finished";
  facts.outcome = "succeeded";
  facts.occurred_at_ns = 123;
  facts.occurred_at_utc_ns = 1'700'000'000'000'001'000;
  const auto built = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &event = std::get<CanonicalValue>(built);
  // The stamps are the producer's, carried as given (delivery is later).
  EXPECT_EQ(At(event, "occurred_at_ns"), CanonicalValue("123"));
  EXPECT_EQ(At(event, "occurred_at_wall"), CanonicalValue("2023-11-14T22:13:20.000001+00:00"));
  EXPECT_TRUE(At(event, "error").is_null());
  EXPECT_EQ(At(event, "facts"), CanonicalValue(Object{}));
  facts.event = "Program-Run";
  EXPECT_TRUE(std::holds_alternative<std::string>(RunEventRecord(facts)));
  facts.event = "program_run_finished";
  for (int i = 0; i < 30; ++i)
    facts.facts.emplace_back("f" + std::to_string(i), CanonicalValue(true));
  EXPECT_TRUE(std::holds_alternative<std::string>(RunEventRecord(facts)));
}

// ---------------------------------------------------------------------------
// OD-455: the counts of instant nodes and the flight recorder.
// ---------------------------------------------------------------------------

constexpr Nanoseconds kSecondNs = 1'000'000'000;
constexpr std::int64_t kUtcAtZero = 1'700'000'000'000'000'000;
const std::string kStartId = "0123456789abcdef";

class ManualClock final : public MonotonicClock {
 public:
  [[nodiscard]] Nanoseconds Now() const noexcept override { return now; }
  Nanoseconds now{100 * kSecondNs};
};

class Submitted final : public RecordSubmitter {
 public:
  void SubmitAttempt(CanonicalValue attempt) noexcept override { attempts.push_back(std::move(attempt)); }
  void SubmitRunEvent(CanonicalValue event) noexcept override { events.push_back(std::move(event)); }
  void SubmitRecord(CanonicalValue record) noexcept override { records.push_back(std::move(record)); }
  std::vector<CanonicalValue> attempts;
  std::vector<CanonicalValue> events;
  std::vector<CanonicalValue> records;
};

class Lines final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string text) noexcept override {
    lines.push_back(std::move(text));
  }
  std::vector<std::string> lines;
};

/// The recorder on a manual clock; the UTC clock follows it.
struct Recorder {
  ManualClock clock;
  Submitted sink;
  Lines log;
  HistoryRecorder history{sink, clock, [this] { return kUtcAtZero + clock.now; }, log, kStartId};
  std::uint64_t next_attempt{0U};

  /// One attempt of `node` that takes `took` and ends with `outcome`.
  void Attempt(const std::string &node, const std::string &kind, const std::string &outcome,
               const bool counted, const Nanoseconds took = 100'000,
               std::optional<TypedError> error = std::nullopt) {
    const NodeAttempt identity{7U, node, ++next_attempt};
    history.AttemptStarted(identity);
    clock.now += took;
    AttemptRecordFacts facts;
    facts.attempt = identity;
    facts.node_id = kind;
    facts.outcome = outcome;
    facts.error = std::move(error);
    history.AttemptFinished(std::move(facts), counted);
  }
};

const CanonicalValue &Nodes(const CanonicalValue &record, const std::size_t index) {
  return At(record, "nodes").as_array().at(index);
}

std::set<std::string> Members(const CanonicalValue &value) {
  std::set<std::string> names;
  for (const auto &[name, member] : value.as_object()) {
    static_cast<void>(member);
    names.insert(name);
  }
  return names;
}

// Test 2: a tight loop of an instant kind writes no attempt row, one count
// record at the end of its period, with exact first and last times.
TEST(HistoryRecords, InstantLoopWritesCountsNotAttempts) {
  Recorder rig;
  const Nanoseconds opened = rig.clock.now;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}});
  for (int i = 0; i < 10'000; ++i)
    rig.Attempt("set_1", "logic.set_value", "succeeded", true);
  const Nanoseconds first = opened + 100'000;
  const Nanoseconds last = opened + 10'000 * 100'000;
  EXPECT_TRUE(rig.sink.attempts.empty());
  EXPECT_TRUE(rig.sink.records.empty());  // its period has not ended
  rig.clock.now = first + kNodeCountsPeriod;
  rig.history.FlushDueCounts();
  ASSERT_EQ(rig.sink.records.size(), 1U);
  const CanonicalValue &record = rig.sink.records[0];
  EXPECT_EQ(At(record, "schema_version"), CanonicalValue("manyforge.program_node_counts.v1"));
  EXPECT_EQ(At(record, "reason"), CanonicalValue("period"));
  EXPECT_EQ(At(record, "application_start_id"), CanonicalValue(kStartId));
  EXPECT_EQ(At(record, "program_run_id"), CanonicalValue(7.0));
  EXPECT_EQ(At(At(record, "window"), "from_ns"), CanonicalValue(std::to_string(opened)));
  EXPECT_EQ(At(At(record, "window"), "to_ns"), CanonicalValue(std::to_string(first + kNodeCountsPeriod)));
  const CanonicalValue &node = Nodes(record, 0U);
  EXPECT_EQ(At(node, "node_instance_id"), CanonicalValue("set_1"));
  EXPECT_EQ(At(node, "node_id"), CanonicalValue("logic.set_value"));
  EXPECT_EQ(At(node, "succeeded"), CanonicalValue(10'000.0));
  EXPECT_EQ(At(node, "failed"), CanonicalValue(0.0));
  EXPECT_EQ(At(node, "first_finished_ns"), CanonicalValue(std::to_string(first)));
  EXPECT_EQ(At(node, "last_finished_ns"), CanonicalValue(std::to_string(last)));
  EXPECT_EQ(At(node, "first_finished_wall"), CanonicalValue(WallTime(kUtcAtZero + first)));
  EXPECT_EQ(At(node, "last_finished_wall"), CanonicalValue(WallTime(kUtcAtZero + last)));
  EXPECT_EQ(At(At(record, "totals"), "succeeded"), CanonicalValue(10'000.0));
  EXPECT_EQ(rig.history.refused(), 0U);
}

// Test 3: counts are written when their period ends, not earlier, and not
// again while no counted node ran.
TEST(HistoryRecords, CountsFlushOnTheirDeadlineOnly) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"wait_1", "timer"}});
  EXPECT_FALSE(rig.history.Deadline().has_value());
  rig.Attempt("wait_1", "timer", "succeeded", true);
  const Nanoseconds first = rig.clock.now;
  ASSERT_EQ(rig.history.Deadline(), std::optional(first + kNodeCountsPeriod));
  rig.Attempt("wait_1", "timer", "succeeded", true);  // the period is the first's
  EXPECT_EQ(rig.history.Deadline(), std::optional(first + kNodeCountsPeriod));
  rig.clock.now = first + kNodeCountsPeriod - 1;
  rig.history.FlushDueCounts();
  EXPECT_TRUE(rig.sink.records.empty());
  rig.clock.now = first + kNodeCountsPeriod;
  rig.history.FlushDueCounts();
  ASSERT_EQ(rig.sink.records.size(), 1U);
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(2.0));
  EXPECT_FALSE(rig.history.Deadline().has_value());
  rig.clock.now += 60 * kSecondNs;
  rig.history.FlushDueCounts();
  EXPECT_EQ(rig.sink.records.size(), 1U);
  rig.Attempt("wait_1", "timer", "succeeded", true);
  EXPECT_EQ(rig.history.Deadline(), std::optional(rig.clock.now + kNodeCountsPeriod));
}

// Test 4: the run's end writes the counts since the last write.
TEST(HistoryRecords, RunEndFlushesCounts) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}, {"check_1", "logic.check_value"}});
  rig.Attempt("set_1", "logic.set_value", "succeeded", true);
  rig.clock.now += kNodeCountsPeriod;
  rig.history.FlushDueCounts();
  rig.Attempt("check_1", "logic.check_value", "succeeded", true);
  rig.Attempt("check_1", "logic.check_value", "succeeded", true);
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 2U);
  const CanonicalValue &end = rig.sink.records[1];
  EXPECT_EQ(At(end, "reason"), CanonicalValue("run_end"));
  ASSERT_EQ(At(end, "nodes").as_array().size(), 1U);  // only what ran since
  EXPECT_EQ(At(Nodes(end, 0U), "node_instance_id"), CanonicalValue("check_1"));
  EXPECT_EQ(At(Nodes(end, 0U), "succeeded"), CanonicalValue(2.0));
  rig.history.ForgetRun(7U);  // forgotten: nothing more
  EXPECT_EQ(rig.sink.records.size(), 2U);
  EXPECT_FALSE(rig.history.Deadline().has_value());
}

// Test 5: effects, waits and every non-success keep their attempt rows; a
// failed check of an instant kind is counted under `failed` (Q1 B).
TEST(HistoryRecords, EffectsWaitsAndNonSuccessKeepAttemptRows) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"check_1", "logic.check_condition"}, {"timer_1", "timer"}});
  rig.Attempt("move_1", "motion.move_to_pose", "succeeded", false);
  rig.Attempt("out_1", "io.set_output", "succeeded", false);
  rig.Attempt("wait_1", "logic.wait_for_value", "succeeded", false);
  rig.Attempt("check_1", "logic.check_condition", "failed", true, 100'000,
              TypedError{"program_node_failed", "condition is not true", {}, {}});
  rig.Attempt("timer_1", "timer", "interrupted", true, 100'000,
              TypedError{"program_node_interrupted", "the running attempt was stopped", {}, {}});
  std::vector<CanonicalValue> nodes;
  for (const auto &attempt : rig.sink.attempts)
    nodes.push_back(At(attempt, "node_instance_id"));
  EXPECT_EQ(nodes, (std::vector<CanonicalValue>{CanonicalValue("move_1"), CanonicalValue("out_1"),
                                                CanonicalValue("wait_1"), CanonicalValue("timer_1")}));
  EXPECT_EQ(At(rig.sink.attempts[3], "outcome"), CanonicalValue("interrupted"));
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 1U);
  ASSERT_EQ(At(rig.sink.records[0], "nodes").as_array().size(), 1U);
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "node_instance_id"), CanonicalValue("check_1"));
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(0.0));
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "failed"), CanonicalValue(1.0));
  EXPECT_EQ(At(At(rig.sink.records[0], "totals"), "failed"), CanonicalValue(1.0));
}

// Test 6: the flight recorder keeps the run's last 200 attempts, oldest
// first, instant ones included; a save writes it with the counts of that
// instant (also as their own record).
TEST(HistoryRecords, FlightRecorderKeepsLast200) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}});
  for (int i = 0; i < 249; ++i)
    rig.Attempt("set_1", "logic.set_value", "succeeded", true);
  rig.Attempt("move_1", "motion.move_to_pose", "failed", false, 100'000,
              TypedError{"planning_failed", std::string(1000U, 'm'), {}, {}});
  rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"failure_pause", "move_1", 250U, std::nullopt,
                                                           "planning_failed"});
  ASSERT_EQ(rig.sink.attempts.size(), 1U);  // the motion's row keeps 2 KiB of its message
  EXPECT_EQ(At(At(rig.sink.attempts[0], "error"), "message").as_string().size(), 1000U);
  ASSERT_EQ(rig.sink.records.size(), 2U);
  EXPECT_EQ(At(rig.sink.records[0], "reason"), CanonicalValue("flight_recorder"));
  const CanonicalValue &saved = rig.sink.records[1];
  EXPECT_EQ(At(saved, "schema_version"), CanonicalValue("manyforge.program_flight_recorder.v1"));
  const auto &attempts = At(saved, "attempts").as_array();
  ASSERT_EQ(attempts.size(), 200U);
  for (std::size_t i = 0U; i < attempts.size(); ++i)
    EXPECT_EQ(At(attempts[i], "node_attempt_id"), CanonicalValue(static_cast<double>(51U + i)));
  EXPECT_EQ(At(attempts.back(), "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(At(attempts.back(), "error"), "message").as_string().size(), kFlightRecorderMessageBytes);
  EXPECT_EQ(At(saved, "overwritten"), CanonicalValue(50.0));
  const CanonicalValue &trigger = At(saved, "trigger");
  EXPECT_EQ(At(trigger, "kind"), CanonicalValue("failure_pause"));
  EXPECT_EQ(At(trigger, "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(trigger, "node_attempt_id"), CanonicalValue(250.0));
  EXPECT_TRUE(At(trigger, "stop_event_id").is_null());
  EXPECT_EQ(At(trigger, "code"), CanonicalValue("planning_failed"));
  EXPECT_EQ(At(trigger, "at_ns"), CanonicalValue(std::to_string(rig.clock.now)));
  // Its counts name the window, totals and parts; the nodes are in the
  // count record of the same instant.
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(249.0));
  EXPECT_EQ(At(At(saved, "counts"), "window"), At(rig.sink.records[0], "window"));
  EXPECT_EQ(At(At(saved, "counts"), "totals"), At(rig.sink.records[0], "totals"));
  EXPECT_EQ(At(At(saved, "counts"), "parts"), CanonicalValue(1.0));
  EXPECT_EQ(rig.history.refused(), 0U);
}

[[nodiscard]] NodeCountsFacts Window(const std::size_t nodes) {
  NodeCountsFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.reason = "period";
  facts.from_ns = 10;
  facts.to_ns = 20;
  facts.from_utc_ns = kUtcAtZero + 10;
  facts.to_utc_ns = kUtcAtZero + 20;
  for (std::size_t i = 0U; i < nodes; ++i) {
    NodeCountFacts node;
    char id[16];
    std::snprintf(id, sizeof(id), "n%05zu", i);
    node.node_instance_id = id;
    node.node_id = "logic.set_value";
    node.succeeded = 2U;
    node.failed = i % 2U;
    node.first_finished_ns = 11;
    node.last_finished_ns = 19;
    facts.nodes.push_back(std::move(node));
  }
  return facts;
}

// Test 8: the builders keep their formats: field sets, refusals, the split
// of a large window; a refused record is dropped, counted and logged.
TEST(HistoryRecords, CountRecordFormat) {
  auto built = NodeCountsRecords(Window(2U));
  ASSERT_TRUE(std::holds_alternative<std::vector<CanonicalValue>>(built));
  const CanonicalValue &record = std::get<std::vector<CanonicalValue>>(built).at(0);
  EXPECT_EQ(Members(record), (std::set<std::string>{"schema_version", "application_start_id", "program_run_id",
                                                    "reason", "part", "parts", "window", "nodes", "totals"}));
  EXPECT_EQ(Members(At(record, "window")), (std::set<std::string>{"from_ns", "to_ns", "from_wall", "to_wall"}));
  EXPECT_EQ(Members(Nodes(record, 0U)),
            (std::set<std::string>{"node_instance_id", "node_id", "succeeded", "failed", "first_finished_ns",
                                   "last_finished_ns", "first_finished_wall", "last_finished_wall"}));
  EXPECT_EQ(Members(At(record, "totals")), (std::set<std::string>{"succeeded", "failed"}));
  const auto refused = [](NodeCountsFacts facts) {
    return std::holds_alternative<std::string>(NodeCountsRecords(facts));
  };
  NodeCountsFacts wrong = Window(2U);
  wrong.reason = "hourly";
  EXPECT_TRUE(refused(wrong));
  wrong = Window(2U);
  wrong.application_start_id = "start";
  EXPECT_TRUE(refused(wrong));
  wrong = Window(2U);
  std::swap(wrong.nodes[0], wrong.nodes[1]);  // not sorted
  EXPECT_TRUE(refused(wrong));
  wrong = Window(2U);
  wrong.nodes[0].succeeded = 0U;  // did not run
  EXPECT_TRUE(refused(wrong));
  wrong = Window(2U);
  wrong.nodes[1].last_finished_ns = 21;  // after its window
  EXPECT_TRUE(refused(wrong));
  // 1,300 counted nodes that ran: three parts with the same window and totals.
  auto split = NodeCountsRecords(Window(1300U));
  ASSERT_TRUE(std::holds_alternative<std::vector<CanonicalValue>>(split));
  const auto &parts = std::get<std::vector<CanonicalValue>>(split);
  ASSERT_EQ(parts.size(), 3U);
  std::size_t listed = 0U;
  for (std::size_t i = 0U; i < parts.size(); ++i) {
    EXPECT_EQ(At(parts[i], "part"), CanonicalValue(static_cast<double>(i + 1U)));
    EXPECT_EQ(At(parts[i], "parts"), CanonicalValue(3.0));
    EXPECT_EQ(At(parts[i], "window"), At(parts[0], "window"));
    EXPECT_EQ(At(At(parts[i], "totals"), "succeeded"), CanonicalValue(2600.0));
    EXPECT_EQ(At(At(parts[i], "totals"), "failed"), CanonicalValue(650.0));
    EXPECT_LE(At(parts[i], "nodes").as_array().size(), kNodeCountsPerRecord);
    listed += At(parts[i], "nodes").as_array().size();
  }
  EXPECT_EQ(listed, 1300U);
  EXPECT_EQ(At(Nodes(parts[1], 0U), "node_instance_id"), CanonicalValue("n00512"));
}

// The flight recorder's size does not grow with the Program: 200 attempts
// (each with a 256-byte node instance id and an error cut to 256 bytes)
// saved while a Program at its node bound (100,000 counted nodes,
// authoring_forest.py) ran every node fit the record bound and are not
// refused; the nodes go to the companion count records (196 parts).
TEST(HistoryRecords, AFlightRecorderAtTheProgramBoundFits) {
  FlightRecorderFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.trigger = FlightRecorderTrigger{"failure_pause", std::string(256U, 'n'), 200U, std::nullopt,
                                        std::string(256U, 'c')};
  facts.at_ns = 30;
  facts.at_utc_ns = kUtcAtZero + 30;
  for (std::uint64_t i = 1U; i <= kFlightRecorderAttempts; ++i) {
    AttemptRecordFacts attempt = Facts("failed");
    attempt.attempt = NodeAttempt{7U, std::string(250U, 'n') + std::to_string(100000U + i), i};
    attempt.error = TypedError{"program_node_failed", std::string(4096U, 'm'), {}, {}};
    facts.attempts.push_back(std::move(attempt));
  }
  facts.counts = Window(100'000U);
  auto parts = NodeCountsRecords(facts.counts);
  ASSERT_TRUE(std::holds_alternative<std::vector<CanonicalValue>>(parts));
  facts.counts_parts = std::get<std::vector<CanonicalValue>>(parts).size();
  EXPECT_EQ(facts.counts_parts, 196U);
  for (const auto &part : std::get<std::vector<CanonicalValue>>(parts))
    EXPECT_LE(content_identity::canonical_json(part).size(), kMaximumProgramRecordBytes);
  auto built = FlightRecorderRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built)) << std::get<std::string>(built);
  EXPECT_LE(content_identity::canonical_json(std::get<CanonicalValue>(built)).size(), kMaximumProgramRecordBytes);
  EXPECT_EQ(At(At(std::get<CanonicalValue>(built), "counts"), "parts"), CanonicalValue(196.0));
}

TEST(HistoryRecords, FlightRecorderFormat) {
  FlightRecorderFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.trigger = FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 3U, std::nullopt};
  facts.at_ns = 30;
  facts.at_utc_ns = kUtcAtZero + 30;
  facts.attempts.push_back(Facts("succeeded"));
  facts.attempts[0].attempt.program_run_id = 7U;
  facts.counts = Window(1U);
  facts.counts_parts = 1U;
  auto built = FlightRecorderRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(Members(record), (std::set<std::string>{"schema_version", "application_start_id", "program_run_id",
                                                    "trigger", "attempts", "overwritten", "counts"}));
  EXPECT_EQ(Members(At(record, "trigger")),
            (std::set<std::string>{"kind", "at_ns", "at_wall", "node_instance_id", "node_attempt_id",
                                   "stop_event_id", "code"}));
  EXPECT_EQ(Members(At(record, "counts")), (std::set<std::string>{"window", "totals", "parts"}));
  EXPECT_EQ(At(record, "attempts").as_array().at(0), std::get<CanonicalValue>(NodeAttemptRecord(facts.attempts[0])));
  const auto refused = [](FlightRecorderFacts wrong) {
    return std::holds_alternative<std::string>(FlightRecorderRecord(wrong));
  };
  FlightRecorderFacts wrong = facts;
  wrong.trigger.kind = "reset";
  EXPECT_TRUE(refused(wrong));
  wrong = facts;
  wrong.attempts.assign(201U, facts.attempts[0]);
  EXPECT_TRUE(refused(wrong));
  wrong = facts;
  wrong.attempts[0].attempt.program_run_id = 8U;  // another run's attempt
  EXPECT_TRUE(refused(wrong));
  wrong = facts;
  wrong.counts.program_run_id = 8U;
  EXPECT_TRUE(refused(wrong));
  wrong = facts;
  wrong.trigger.code = std::string(257U, 'c');
  EXPECT_TRUE(refused(wrong));
  // A record that does not fit is dropped, counted and logged.
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", ""}});  // a kind the format refuses
  rig.Attempt("set_1", "", "succeeded", true);
  rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"stop", std::nullopt, std::nullopt, 4U, std::nullopt});
  EXPECT_TRUE(rig.sink.records.empty());
  EXPECT_EQ(rig.history.refused(), 2U);  // its counts and the flight recorder
  ASSERT_EQ(rig.log.lines.size(), 2U);
  EXPECT_NE(rig.log.lines[1].find("flight recorder dropped"), std::string::npos);
}

}  // namespace
}  // namespace manyforge::program_engine
