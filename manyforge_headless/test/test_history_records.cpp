// The History records of a Program run (S1.10b): the one C++ builders the
// Manager's historian and Headless use. Ported from
// manyforge_headless_api/tests/test_program_run_history.py and
// test_activity_history.py (their rows stay there, through the binding).

#include "manyforge_headless/history_records.hpp"

#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_program_engine/history_records.hpp>

#include "p4_record_frame.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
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
                 {"assessment", CanonicalValue(nullptr)}};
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
            "manyforge.activity_event.v5");
  // v5 (OD-510 (5)): v3's `triggers` is gone from new rows (OD-508).
  EXPECT_EQ(failed.find_object_member("attempt")->find_object_member("triggers"), nullptr);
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

// OD-511 (c): an attempt error's details are kept whole, also over 2 KiB
// (the Manager's silent drop is removed; the LinkError bounds them).
TEST(HistoryRecords, AnAttemptErrorKeepsItsWholeDetails) {
  Object details;
  for (int i = 0; i < 16; ++i)
    details.emplace_back("key_" + std::to_string(i), CanonicalValue(std::string(200U, 'v')));
  const auto record = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("failed")},
       {"error", CanonicalValue(Object{{"code", Text("motion_plan_failed")},
                                       {"message", Text("No path")},
                                       {"details", CanonicalValue(details)}})}}));
  const auto *kept = record.find_object_member("error")->find_object_member("details");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(*kept, CanonicalValue(details));
}

// OD-498 (e), OD-491: a cut error text is marked; an uncut one is as before.
TEST(HistoryRecords, ACutErrorTextIsMarkedAndAWholeOneIsUnchanged) {
  const auto error_of = [](const CanonicalValue &record) {
    return *record.find_object_member("error");
  };
  const auto failed = [](Object error) {
    return NodeAttemptActivityRecord(
        Attempt({{"outcome", Text("failed")}, {"error", CanonicalValue(std::move(error))}}));
  };
  // A whole text at History's 2 KiB bound: no mark, the same members.
  const auto whole = error_of(failed({{"code", Text("motion_plan_failed")},
                                      {"message", CanonicalValue(std::string(2048U, 'm'))}}));
  EXPECT_EQ(whole, CanonicalValue(Object{{"code", Text("motion_plan_failed")},
                                         {"message", CanonicalValue(std::string(2048U, 'm'))}}));
  // Over the bound: the first 2 KiB, marked.
  const auto cut = failed({{"code", Text("motion_plan_failed")},
                           {"message", CanonicalValue(std::string(3000U, 'm'))}});
  EXPECT_EQ(error_of(cut).find_object_member("message")->as_string(), std::string(2048U, 'm'));
  EXPECT_EQ(*error_of(cut).find_object_member("truncated"), CanonicalValue(true));
  static_cast<void>(ActivityRecordEvent(cut, "3f9a0000000000a1", 1, "x"));
  // Cut before History (its producer's mark): kept marked.
  const auto marked = error_of(failed({{"code", Text("motion_plan_failed")},
                                       {"message", Text("No path")},
                                       {"truncated", CanonicalValue(true)}}));
  EXPECT_EQ(*marked.find_object_member("truncated"), CanonicalValue(true));
  // A reset error the same way.
  const auto reset = ProgramResetActivityRecord(CanonicalValue(Object{
      {"outcome", Text("failed")},
      {"error", CanonicalValue(Object{{"code", Text("reset_failed")},
                                      {"message", CanonicalValue(std::string(2049U, 'r'))}})},
      {"reset", CanonicalValue(Object{{"program_run_id", CanonicalValue(7.0)}})}}));
  EXPECT_EQ(*error_of(reset).find_object_member("truncated"), CanonicalValue(true));
  // The mark is only ever true.
  auto members = cut.as_object();
  for (auto &[name, value] : members)
    if (name == "error")
      value = CanonicalValue(Object{{"code", Text("motion_plan_failed")},
                                    {"truncated", CanonicalValue(false)}});
  EXPECT_THROW(static_cast<void>(ActivityRecordEvent(CanonicalValue(std::move(members)),
                                                     "3f9a0000000000a1", 1, "x")),
               std::exception);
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

// OD-505 (71), OD-510 (4): a node attempt keeps its deciding F4 (typed)
// whole; it counts toward History's one record ceiling like every other
// member, so a row past the ceiling is refused whole.
TEST(HistoryRecords, ANodeAttemptKeepsItsDecidingAssessmentWhole) {
  // Each participant takes more than 100 bytes of canonical JSON.
  const auto assessment = [](const std::size_t participants) {
    return CanonicalValue(Object{
        {"operation_id", CanonicalValue(11.0)},
        {"resident", CanonicalValue(false)},
        {"recovery_participants",
         CanonicalValue(CanonicalValue::Array(
             participants, CanonicalValue(Object{{"command_target_id", Text("arm")},
                                                 {"controllable_component_id",
                                                  CanonicalValue(std::string(100U, 'c'))}})))}});
  };
  // About 105 KB: past 0.4.2's 64 KiB activity bound, within the ceiling.
  const auto fits = assessment(700U);
  const auto record = NodeAttemptActivityRecord(Attempt({{"assessment", fits}}));
  EXPECT_EQ(*record.find_object_member("attempt")->find_object_member("assessment"), fits);
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, "2026-11-24T10:00:02.000000000Z");
  EXPECT_GT(event.payload_json.size(), 64U * 1024U);
  EXPECT_LE(event.payload_json.size(), kMaximumHistorianPayloadBytes);
  EXPECT_EQ(*event.payload.find_object_member("attempt")->find_object_member("assessment"), fits);
  // Past the ceiling: the assessment is not exempt, the row is refused.
  const auto over = NodeAttemptActivityRecord(
      Attempt({{"assessment", assessment(kMaximumHistorianPayloadBytes / 100U)}}));
  try {
    static_cast<void>(ActivityRecordEvent(over, "3f9a0000000000a1", 1, "2026-11-24T10:00:02.000000000Z"));
    ADD_FAILURE() << "a row past History's record ceiling was accepted";
  } catch (const OperatorAlarmError &error) {
    EXPECT_NE(std::string(error.what()).find("exceeds its byte bound"), std::string::npos) << error.what();
  }
}

TEST(HistoryRecords, APtFourBatchIsItsEventsAndABadEntryIsCounted) {
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      // The second attempt names no node kind: a typed record whose entry
      // History refuses (its subject is empty).
      {"attempts", CanonicalValue(CanonicalValue::Array{
                       Attempt(), Attempt({{"node_id", Text("")}})})},
      {"lost_since_last_batch",
       CanonicalValue(Object{{"count", CanonicalValue(2.0)},
                             {"first_lost_wall", Text("2026-11-24T10:00:00.125000+00:00")},
                             {"last_lost_wall", Text("2026-11-24T10:00:01.125000+00:00")}})},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v4")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, "2026-11-24T10:00:02.000000000Z",
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].event_type, "program_node_attempt_finished");
  EXPECT_EQ(events[1].event_type, "historian_records_lost");
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
}

// OD-501 (3), OD-506 (77) S3: a P4 record error that names the History
// record keeping its refusal's whole text is stored with that id.
TEST(HistoryRecords, APtFourRecordErrorKeepsItsHistoryEventId) {
  const auto failed = Attempt(
      {{"outcome", Text("failed")},
       // OD-511 (c): the P4 error is the engine's LinkError (details and
       // producer required).
       {"error", CanonicalValue(Object{{"code", Text("manager_command_rejected")},
                                       {"details", CanonicalValue(Object{})},
                                       {"history_event_id", Text("event-0123456789abcdef0123456789abcdef")},
                                       {"message", Text("the Manager refused (cut)")},
                                       {"producer", Text("manager")}})}});
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{failed})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v4")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, "2026-11-24T10:00:02.000000000Z",
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 1U);
  EXPECT_TRUE(failures.empty());
  const auto &error = *events[0].payload.find_object_member("error");
  ASSERT_NE(error.find_object_member("history_event_id"), nullptr);
  EXPECT_EQ(error.find_object_member("history_event_id")->as_string(),
            "event-0123456789abcdef0123456789abcdef");
  EXPECT_EQ(error.find_object_member("code")->as_string(), "manager_command_rejected");
  // The display line is unchanged by the id.
  EXPECT_EQ(Message(events[0].payload).find("event-0123"), std::string::npos);
  // An error without the id stores none.
  const auto plain = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("failed")},
       {"error", CanonicalValue(Object{{"code", Text("motion_plan_failed")}})}}));
  EXPECT_EQ(plain.find_object_member("error")->find_object_member("history_event_id"), nullptr);
}

// OD-506 (77) S2, OD-501 (3): a failed model attempt keeps its failure's
// whole text up to History's record ceiling (was 4 KiB); the record as a
// whole stays within that ceiling.
CanonicalValue FailedModelAttempt(std::string error_message) {
  const auto digest = [](const char digit) { return Text(("sha256:" + std::string(64U, digit)).c_str()); };
  return CanonicalValue(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"argument_digests", CanonicalValue(Object{{"object", digest('4')}})},
      {"argument_values", CanonicalValue(nullptr)},
      {"assistant_projection_digest", digest('1')},
      {"attachment_digest", CanonicalValue(nullptr)},
      {"audit_policy", CanonicalValue(Object{{"redact_argument_values", CanonicalValue(true)},
                                             {"store_full_prompts", CanonicalValue(false)},
                                             {"store_full_responses", CanonicalValue(false)}})},
      {"error_code", Text("model_request_failed")},
      {"error_message", CanonicalValue(std::move(error_message))},
      {"external_attempt_index", CanonicalValue(1.0)},
      {"external_resource_alias", Text("site_llm")},
      {"latency_ms", CanonicalValue(12.5)},
      {"model_attempt_id", Text("80000000000000010000000000010102")},
      {"model_endpoint_alias", Text("planning_model")},
      {"model_id", Text("model-a")},
      {"model_version", Text("")},
      {"node_attempt_id", CanonicalValue(1.0)},
      {"node_instance_id", Text("query-model")},
      {"occurred_at_ns", CanonicalValue(1300.0)},
      {"occurred_at_wall", Text("2026-08-10T10:00:01Z")},
      {"outcome", Text("transport_error")},
      {"program_run_id", CanonicalValue(1.0)},
      {"prompt_digest", digest('3')},
      {"prompt_text", CanonicalValue(nullptr)},
      {"prompt_template_digest", digest('2')},
      {"prompt_template_id", Text("select")},
      {"prompt_template_version", Text("1")},
      {"response_digest", CanonicalValue(nullptr)},
      {"response_value", CanonicalValue(nullptr)},
      {"schema_version", Text("manyforge.program_model_attempt.v2")},
      {"usage", CanonicalValue(nullptr)},
      {"validated_output_digest", CanonicalValue(nullptr)}});
}

TEST(HistoryRecords, AModelAttemptKeepsItsWholeFailureTextUpToTheRecordCeiling) {
  const std::string long_text(64U * 1024U, 'e');
  const auto attempt = ProgramModelAttemptEvent(FailedModelAttempt(long_text));
  EXPECT_EQ(attempt.event.payload.find_object_member("error_message")->as_string(), long_text);
  EXPECT_FALSE(attempt.event.event_id.empty());
  // The receipt names the record that keeps the text (the refusal carries it).
  const auto receipt = ProgramModelAttemptReceipt(attempt, IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(receipt.find_object_member("event_id")->as_string(), attempt.event.event_id);
  // A text past History's record ceiling is kept up to it: cut at a
  // character boundary so the record fits (here 2-byte characters).
  std::string longer;
  for (std::size_t i = 0U; i < kMaximumHistorianPayloadBytes; ++i) longer += "\xC3\xA9";
  const auto fitted = ProgramModelAttemptEvent(FailedModelAttempt(longer));
  EXPECT_LE(fitted.event.payload_json.size(), kMaximumHistorianPayloadBytes);
  const auto &kept = fitted.event.payload.find_object_member("error_message")->as_string();
  EXPECT_GE(kept.size(), kMaximumHistorianPayloadBytes - 4096U);
  EXPECT_EQ(kept.size() % 2U, 0U);
  EXPECT_EQ(longer.compare(0U, kept.size(), kept), 0);
  // The same record resent is the same attempt (its identity is the attempt id).
  EXPECT_EQ(ProgramModelAttemptEvent(FailedModelAttempt(longer)).event.event_id, fitted.event.event_id);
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
// The engine hands each standalone record over as its encoded P4 frame.
class EngineRecords final : public engine::RecordSubmitter {
 public:
  void SubmitAttempt(const engine::AttemptRecordFacts &) noexcept override {}
  void SubmitRunEvent(engine::RunEventFacts &&) noexcept override {}
  void SubmitRecord(std::span<const std::uint8_t> frame) noexcept override {
    records.emplace_back(frame.begin(), frame.end());
  }
  std::vector<std::vector<std::uint8_t>> records;
};

/// A frame's record as today's record JSON (the schema's canonical writer).
CanonicalValue RecordJson(const std::vector<std::uint8_t> &frame) {
  const auto &record = *link::GetP4Frame(frame.data())->message_as_record();
  static const int kFrameTable = link::schema_json::TableIndex("P4RecordFrame");
  return *link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&record),
                                              kFrameTable)
              .find_object_member("record");
}
class EngineLog final : public engine::LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

std::vector<HistorianEvent> EventsOf(const std::vector<std::uint8_t> &frame,
                                     std::vector<std::string> &failures) {
  return ProgramRecordEvents(test::P4RecordOf(frame), "3f9a0000000000a1", 1, "2026-11-30T00:00:00.000000000Z",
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
    facts.outcome = outcome == "failed" ? link::P4AttemptOutcome::failed : link::P4AttemptOutcome::succeeded;
    if (outcome == "failed")
      facts.error = engine::TypedError::Plain("program_node_failed", "condition is not true");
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
            RecordJson(sink.records[0]).find_object_member("window")->find_object_member("to_wall")->as_string());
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

  // Strict (OD-470 (s)): an unknown member, a count of the wrong type, and
  // the removed forensic capture are no P4 record at all: the typed frame
  // cannot hold them (on the wire such a frame does not verify and the
  // reader reports program_records_frame_invalid), so nothing is stored.
  auto extra = RecordJson(sink.records[0]).as_object();
  extra.emplace_back("note", Text("x"));
  EXPECT_THROW(static_cast<void>(test::P4RecordMessage(CanonicalValue(extra))), link::json_view::ViewError);
  auto typed = RecordJson(sink.records[1]).as_object();
  for (auto &[name, value] : typed)
    if (name == "overwritten") value = Text("1032");
  EXPECT_THROW(static_cast<void>(test::P4RecordMessage(CanonicalValue(typed))), link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(test::P4RecordMessage(
                   CanonicalValue(Object{{"schema_version", Text("manyforge.program_diagnostic.v5")},
                                         {"program_run_id", CanonicalValue(1.0)}}))),
               link::json_view::ViewError);
  EXPECT_TRUE(failures.empty());
}

}  // namespace
}  // namespace manyforge::headless
