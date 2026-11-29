// The History records of a Program run (S1.10b): the one C++ builders the
// Manager's historian and Headless use. Ported from
// manyforge_headless_api/tests/test_program_run_history.py and
// test_activity_history.py (their rows stay there, through the binding).

#include "manyforge_headless/history_records.hpp"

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

}  // namespace
}  // namespace manyforge::headless
