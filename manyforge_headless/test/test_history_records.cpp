// The History records of a Program run (S1.10b): the one C++ builders the
// Manager's historian and Headless use. Ported from
// manyforge_headless_api/tests/test_program_run_history.py and
// test_activity_history.py (their rows stay there, through the binding).

#include "manyforge_headless/history_records.hpp"

#include <manyforge_program_engine/history_records.hpp>

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;

CanonicalValue Text(const char *text) { return CanonicalValue(text); }

CanonicalValue Attempt(Object changes = {}) {
  Object attempt{{"program_run_id", CanonicalValue(3.0)},
                 {"node_instance_id", Text("pick_1")},
                 {"node_id", Text("motion.move_to_pose")},
                 {"node_attempt_id", CanonicalValue(12.0)},
                 {"started_at_wall", Text("2026-11-24T10:00:00.125+00:00")},
                 {"finished_at_ns", Text("5000000000")},
                 {"finished_at_wall", Text("2026-11-24T10:00:01.365+00:00")},
                 {"duration_ms", CanonicalValue(1240.0)},
                 {"outcome", Text("succeeded")},
                 {"error", CanonicalValue(nullptr)},
                 {"scene_operation", CanonicalValue(nullptr)},
                 {"scene_resource_id", CanonicalValue(nullptr)},
                 {"caused_by", CanonicalValue(nullptr)},
                 {"ended_by", CanonicalValue(nullptr)},
                 {"triggers", CanonicalValue(nullptr)}};
  for (auto &[name, value] : changes)
    for (auto &[member, item] : attempt)
      if (member == name) item = value;
  return CanonicalValue(std::move(attempt));
}

std::string Message(const CanonicalValue &record) {
  return record.find_object_member("message")->as_string();
}

TEST(HistoryRecords, ANodeAttemptCarriesItsFactsAndADisplayLine) {
  const auto failed = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("failed")},
       {"error", CanonicalValue(Object{{"code", Text("motion_plan_failed")},
                                       {"message", Text("No path")}})}}));
  EXPECT_EQ(Message(failed),
            "Node pick_1 (motion.move_to_pose) failed: motion_plan_failed: No path"
            " \xC2\xB7 run 3 attempt 12 \xC2\xB7 1.24 s");
  EXPECT_EQ(failed.find_object_member("schema_version")->as_string(),
            "manyforge.activity_event.v4");
  // Only a failed or interrupted attempt carries an error.
  const auto stopped = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("stopped")},
       {"error", CanonicalValue(Object{{"code", Text("operation_stopped")}})}}));
  EXPECT_TRUE(stopped.find_object_member("error")->is_null());
  const auto scene = NodeAttemptActivityRecord(Attempt(
      {{"duration_ms", CanonicalValue(8.4)},
       {"scene_operation", Text("add_object")},
       {"scene_resource_id", Text("box_1")}}));
  EXPECT_NE(Message(scene).find("8 ms \xC2\xB7 add object box_1"), std::string::npos);
  // Each is a valid History event.
  static_cast<void>(ActivityRecordEvent(failed, "3f9a0000000000a1", 1, "x"));
}

TEST(HistoryRecords, AnAttemptStoppedByAnEarlierFailureNamesItsCause) {
  const auto record = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("stopped_by_earlier_failure")},
       {"caused_by", CanonicalValue(Object{{"node_attempt_id", CanonicalValue(4.0)},
                                           {"node_instance_id", Text("grip_1")}})}}));
  EXPECT_TRUE(record.find_object_member("error")->is_null());
  EXPECT_EQ(Message(record),
            "Node pick_1 (motion.move_to_pose) stopped by an earlier failure \xC2\xB7 run 3 attempt 12 "
            "\xC2\xB7 1.24 s \xC2\xB7 stopped after node grip_1 failed");
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, "x");
  EXPECT_EQ(event.event_type, "program_node_attempt_finished");
  // A cause without that outcome is refused.
  EXPECT_THROW(static_cast<void>(ActivityRecordEvent(
                   NodeAttemptActivityRecord(Attempt(
                       {{"caused_by", CanonicalValue(Object{
                                          {"node_attempt_id", CanonicalValue(4.0)},
                                          {"node_instance_id", Text("grip_1")}})}})),
                   "3f9a0000000000a1", 1, "x")),
               OperatorAlarmError);
}

// OD-440 (batch v4): a Start held before admission is `not_started`, its
// cause as its error; INFO, as any attempt that did not fail.
TEST(HistoryRecords, AnAttemptNotStartedCarriesItsCause) {
  const auto record = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("not_started")},
       {"error", CanonicalValue(Object{
                     {"code", Text("program_node_stop_fence_active")},
                     {"message", Text("held by a Stop")},
                     {"details", CanonicalValue(Object{{"hold_revision", CanonicalValue(2.0)}})}})}}));
  EXPECT_EQ(Message(record),
            "Node pick_1 (motion.move_to_pose) not started: program_node_stop_fence_active: "
            "held by a Stop \xC2\xB7 run 3 attempt 12 \xC2\xB7 1.24 s");
  const auto &error = *record.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(), "program_node_stop_fence_active");
  EXPECT_EQ(error.find_object_member("details")->find_object_member("hold_revision")->as_number(), 2.0);
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, "x");
  EXPECT_EQ(event.event_type, "program_node_attempt_finished");
  EXPECT_EQ(event.severity, "INFO");
  // Not started without its cause is refused.
  EXPECT_THROW(static_cast<void>(ActivityRecordEvent(
                   NodeAttemptActivityRecord(Attempt({{"outcome", Text("not_started")}})),
                   "3f9a0000000000a1", 1, "x")),
               OperatorAlarmError);
}

TEST(HistoryRecords, RunEventsLossesAndResetsReadAsBefore) {
  const CanonicalValue started(Object{
      {"program_run_id", CanonicalValue(12.0)},
      {"event", Text("program_run_started")},
      {"outcome", Text("started")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_wall", Text("2026-11-24T10:00:00.125+00:00")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{
                    {"scenario_id", Text("cell-pick")},
                    {"program_revision", CanonicalValue("sha256:" + std::string(64U, 'a'))},
                    {"source_label", Text("composer_ui")}})}});
  const auto run = RunEventActivityRecord(started);
  EXPECT_EQ(Message(run),
            "Program run 12 started \xC2\xB7 scenario cell-pick \xC2\xB7 Program "
            "sha256:aaaaaaaaaaaa \xC2\xB7 composer_ui");
  EXPECT_EQ(run.find_object_member("caller")->find_object_member("source_label")->as_string(),
            "composer_ui");
  const auto lost = RecordsLostActivityRecord(CanonicalValue(Object{
      {"count", CanonicalValue(1.0)},
      {"first_lost_wall", Text("2026-11-24T10:00:00.125000+00:00")},
      {"last_lost_wall", Text("2026-11-24T10:00:00.125000+00:00")}}));
  EXPECT_EQ(Message(lost),
            "Program Runner history lost 1 record at 2026-11-24T10:00:00.125000+00:00");
  const auto reset = ProgramResetActivityRecord(CanonicalValue(Object{
      {"outcome", Text("succeeded")},
      {"error", CanonicalValue(nullptr)},
      {"reset", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)},
                                      {"program_run_id", CanonicalValue(7.0)},
                                      {"scene_revision_id", CanonicalValue(10.0)}})}}));
  EXPECT_EQ(Message(reset),
            "Program reset succeeded \xC2\xB7 run 7 \xC2\xB7 reloaded initial scene "
            "(scene revision 10)");
}

TEST(HistoryRecords, APtFourBatchIsItsEventsAndABadEntryIsCounted) {
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{
                       Attempt(), Attempt({{"outcome", Text("cancelled")}})})},
      {"lost_since_last_batch",
       CanonicalValue(Object{{"count", CanonicalValue(2.0)},
                             {"first_lost_wall", Text("2026-11-24T10:00:00.125000+00:00")},
                             {"last_lost_wall", Text("2026-11-24T10:00:01.125000+00:00")}})},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v4")}});
  std::vector<std::string> failures;
  const auto events = ProgramRecordEvents(
      batch, "3f9a0000000000a1", 1, "2026-11-24T10:00:02.000000000Z",
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].event_type, "program_node_attempt_finished");
  EXPECT_EQ(events[1].event_type, "historian_records_lost");
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
}

// OD-455 test 9: the engine's count and flight-recorder records (its real
// History recorder, a manual clock) are one History event each, with their
// type, severity, clock owner and row text; the deleted
// `program_diagnostic.v5` is refused as an unknown P4 record.
namespace engine = manyforge::program_engine;

class EngineClock final : public engine::MonotonicClock {
 public:
  [[nodiscard]] engine::Nanoseconds Now() const noexcept override { return now; }
  engine::Nanoseconds now{100'000'000'000};
};
class EngineRecords final : public engine::RecordSubmitter {
 public:
  void SubmitAttempt(CanonicalValue) noexcept override {}
  void SubmitRunEvent(CanonicalValue) noexcept override {}
  void SubmitRecord(CanonicalValue record) noexcept override { records.push_back(std::move(record)); }
  std::vector<CanonicalValue> records;
};
class EngineLog final : public engine::LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

std::vector<HistorianEvent> EventsOf(const CanonicalValue &record, std::vector<std::string> &failures) {
  return ProgramRecordEvents(record, "3f9a0000000000a1", 1, "2026-11-30T00:00:00.000000000Z",
                             [&](const std::string &code, const std::string &) { failures.push_back(code); });
}

TEST(HistoryRecords, HistoryAcceptsCountsAndFlightRecorder) {
  EngineClock clock;
  EngineRecords sink;
  EngineLog log;
  // 2026-11-18T11:06:40Z at the clock's zero.
  engine::HistoryRecorder history(sink, clock, [&clock] { return 1'795'000'000'000'000'000 + clock.now; }, log,
                                  "3f9a0000000000a1");
  history.OpenRun(7U, {{"check_1", "logic.check_condition"}, {"set_1", "logic.set_value"}});
  std::uint64_t attempt = 0U;
  const auto run = [&](const std::string &node, const std::string &kind, const std::string &outcome,
                       const bool counted) {
    const engine::NodeAttempt identity{7U, node, ++attempt};
    history.AttemptStarted(identity);
    clock.now += 100'000'000;
    engine::AttemptRecordFacts facts;
    facts.attempt = identity;
    facts.node_id = kind;
    facts.outcome = outcome;
    if (outcome == "failed")
      facts.error = engine::TypedError{"program_node_failed", "condition is not true", {}, {}};
    history.AttemptFinished(std::move(facts), counted);
  };
  for (int i = 0; i < 1230; ++i) run("set_1", "logic.set_value", "succeeded", true);
  run("check_1", "logic.check_condition", "failed", true);
  history.FlushCounts(7U, "run_end");
  run("move_1", "motion.move_to_pose", "succeeded", false);
  history.SaveFlightRecorder(7U, engine::FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 12U, std::nullopt});
  ASSERT_EQ(sink.records.size(), 2U);  // the counts, the flight recorder (no counts since)
  ASSERT_EQ(history.refused(), 0U);

  std::vector<std::string> failures;
  const auto counts = EventsOf(sink.records[0], failures);
  ASSERT_EQ(counts.size(), 1U);
  EXPECT_EQ(counts[0].component, "manyforge.program_runner");
  EXPECT_EQ(counts[0].event_type, "program_node_counts");
  EXPECT_EQ(counts[0].severity, "INFO");
  EXPECT_EQ(counts[0].occurred_at_wall,
            sink.records[0].find_object_member("window")->find_object_member("to_wall")->as_string());
  EXPECT_EQ(Message(counts[0].payload),
            "Program run 7 \xC2\xB7 instant nodes \xC2\xB7 1,230 succeeded, 1 failed (2 kinds) \xC2\xB7 "
            "11:08:20.000 to 11:10:23.100 \xC2\xB7 run end");
  EXPECT_EQ(counts[0].payload.find_object_member("clock_owner")->as_string(), "program_runner:3f9a0000000000a1");

  const auto saved = EventsOf(sink.records[1], failures);
  ASSERT_EQ(saved.size(), 1U);
  EXPECT_EQ(saved[0].event_type, "program_flight_recorder");
  EXPECT_EQ(saved[0].severity, "WARN");
  EXPECT_EQ(Message(saved[0].payload),
            "Program run 7 \xC2\xB7 flight recorder at Halt \xC2\xB7 200 attempts (1,032 earlier) \xC2\xB7 Stop 12");
  EXPECT_TRUE(failures.empty());

  // Strict: an unknown member, a count of the wrong type, and the removed
  // forensic capture are refused and counted, never stored.
  auto extra = sink.records[0].as_object();
  extra.emplace_back("note", Text("x"));
  EXPECT_TRUE(EventsOf(CanonicalValue(extra), failures).empty());
  auto typed = sink.records[1].as_object();
  for (auto &[name, value] : typed)
    if (name == "overwritten") value = Text("1032");
  EXPECT_TRUE(EventsOf(CanonicalValue(typed), failures).empty());
  EXPECT_TRUE(EventsOf(CanonicalValue(Object{{"schema_version", Text("manyforge.program_diagnostic.v5")},
                                             {"program_run_id", CanonicalValue(1.0)}}),
                       failures)
                  .empty());
  EXPECT_EQ(failures, (std::vector<std::string>(3U, "program_records_frame_invalid")));
}

}  // namespace
}  // namespace manyforge::headless
