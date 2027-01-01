// The History records of a Program run (S1.10b): the one C++ builders the
// Manager's historian and Headless use. Ported from
// manyforge_headless_api/tests/test_program_run_history.py and
// test_activity_history.py (their rows stay there, through the binding).

#include "manyforge_headless/history_records.hpp"

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_program_engine/attempt_inputs.hpp>
#include <manyforge_program_engine/history_records.hpp>

#include "p4_record_frame.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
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
                 {"started_at_utc_ns", Text("1795514400125000000")},
                 {"finished_at_ns", Text("5000000000")},
                 {"finished_at_utc_ns", Text("1795514401365000000")},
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

/// A typed error as the P4 records carry it (LinkError: code, details,
/// producer and, when the text came from outside, the marked external text).
CanonicalValue TypedErrorValue(const char *code, const char *text = nullptr) {
  auto error = core::MakeError(code);
  error.producer = std::string("program_engine");
  if (text != nullptr) core::SetExternalText(error, text);
  return core::ErrorCanonicalValue(error);
}

TEST(HistoryRecords, AnEngineLocalErrorHasNoProducerMemberInTheActivityRow) {
  const CanonicalValue error(Object{{"code", Text("program_node_failed")}, {"producer", Text("")}});
  const auto row = NodeAttemptActivityRecord(Attempt({{"outcome", Text("failed")}, {"error", error}}));
  const auto &kept = *row.find_object_member("error");
  EXPECT_EQ(kept.find_object_member("producer"), nullptr);
  EXPECT_EQ(kept.find_object_member("code")->as_string(), "program_node_failed");
}

TEST(HistoryRecords, ANodeAttemptCarriesItsFactsAndItsTypedError) {
  const auto failed = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("failed")},
       {"error", TypedErrorValue("motion_plan_failed", "No path")}}));
  // A 0.5.0 row carries the typed error and no rendered line (OD-516 (3.7)).
  EXPECT_EQ(failed.find_object_member("message"), nullptr);
  EXPECT_EQ(failed.find_object_member("schema_version")->as_string(),
            "manyforge.activity_event.v5");
  EXPECT_EQ(failed.find_object_member("subject")->as_string(), "motion.move_to_pose");
  EXPECT_EQ(failed.find_object_member("outcome")->as_string(), "failed");
  const auto &error = *failed.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(), "motion_plan_failed");
  EXPECT_EQ(error.find_object_member("external_text")
                ->find_object_member("text")
                ->as_string(),
            "No path");
  // The error is kept whole (OD-547 (1)): its producer stays.
  EXPECT_EQ(error.find_object_member("producer")->as_string(), "program_engine");
  EXPECT_EQ(failed.find_object_member("attempt")
                ->find_object_member("node_instance_id")
                ->as_string(),
            "pick_1");
  // A motion without triggers omits the member.
  EXPECT_EQ(failed.find_object_member("attempt")->find_object_member("triggers"), nullptr);
  // Only a failed, interrupted or not-started attempt carries an error.
  const auto stopped = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("stopped")},
       {"error", TypedErrorValue("operation_stopped")}}));
  EXPECT_TRUE(stopped.find_object_member("error")->is_null());
  const auto scene = NodeAttemptActivityRecord(Attempt(
      {{"duration_ms", CanonicalValue(8.4)},
       {"scene_operation", Text("add_object")},
       {"scene_resource_id", Text("box_1")}}));
  EXPECT_EQ(scene.find_object_member("attempt")
                ->find_object_member("scene_resource_id")
                ->as_string(),
            "box_1");
  // Each is a valid History event.
  static_cast<void>(ActivityRecordEvent(failed, "3f9a0000000000a1", 1, 1));
}

// OD-511 (c): an attempt error's typed details are kept whole, also over
// 2 KiB (the Manager's silent drop is removed; the LinkError bounds them).
TEST(HistoryRecords, AnAttemptErrorKeepsItsWholeDetails) {
  link::ErrorDetailsProgramNodeT details;
  // > 2 KiB of typed details (identity entries + diagnostic + digests)
  // kept whole without silent drop (OD-511 (c)), plus OD-491 truncation
  // metadata on oversized external_text.
  using Field = link::ErrorDetailsProgramNodeMismatchedFieldsItem;
  details.mismatched_fields = {Field::graph_revision, Field::node_environment_digest,
                               Field::retained_bundle_id};
  for (int i = 0; i < 5; ++i)
    details.accepted.push_back(std::string(120U, static_cast<char>('a' + i)));
  for (int i = 0; i < 2; ++i)
    details.keys.push_back(std::string(120U, static_cast<char>('f' + i)));
  details.node_id = std::string(120U, 'i');
  details.instance_id = std::string(120U, 'j');
  details.component_id = std::string(120U, 'm');
  details.option_id = std::string(120U, 'o');
  details.frame_id = std::string(120U, 'p');
  details.key = std::string(120U, 'k');
  details.diagnostic = std::make_unique<link::ErrorDetailsProgramNodeDiagnosticT>();
  details.diagnostic->code = std::string(120U, 'c');
  details.diagnostic->name = std::string(120U, 'n');
  details.node_environment_digest =
      std::make_unique<link::ErrorDetailsProgramNodeNodeEnvironmentDigestT>();
  details.node_environment_digest->active = std::string(120U, 'x');
  details.node_environment_digest->applied = std::string(120U, 'y');
  auto error = core::MakeError("program_node_failed", link::ErrorReason::condition_false,
                               std::move(details));
  error.producer = std::string("program_engine");
  core::SetExternalText(error, std::string(3200U, 'v'));
  const auto record = NodeAttemptActivityRecord(
      Attempt({{"outcome", Text("failed")},
               {"error", core::ErrorCanonicalValue(error)}}));
  const auto *kept_err = record.find_object_member("error");
  ASSERT_NE(kept_err, nullptr);
  const auto *kept = kept_err->find_object_member("details");
  ASSERT_NE(kept, nullptr);
  EXPECT_GT(content_identity::canonical_json(*kept).size(), 2048U);
  ASSERT_EQ(kept->find_object_member("mismatched_fields")->as_array().size(), 3U);
  ASSERT_EQ(kept->find_object_member("accepted")->as_array().size(), 5U);
  const auto *external = kept_err->find_object_member("external_text");
  ASSERT_NE(external, nullptr);
  EXPECT_EQ(external->find_object_member("text")->as_string().size(), link::kExternalTextBytes);
  EXPECT_TRUE(external->find_object_member("cut")->as_bool());
  // The whole row is accepted (its details are the code's own arm).
  static_cast<void>(ActivityRecordEvent(record, "3f9a0000000000a1", 1, 1));
}

TEST(HistoryRecords, AnAttemptStoppedByAnEarlierFailureNamesItsCause) {
  const auto record = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("stopped_by_earlier_failure")},
       {"caused_by", CanonicalValue(Object{{"node_attempt_id", CanonicalValue(4.0)},
                                           {"node_instance_id", Text("grip_1")}})}}));
  EXPECT_TRUE(record.find_object_member("error")->is_null());
  EXPECT_EQ(record.find_object_member("outcome")->as_string(),
            "stopped_by_earlier_failure");
  EXPECT_EQ(record.find_object_member("attempt")
                ->find_object_member("caused_by")
                ->find_object_member("node_instance_id")
                ->as_string(),
            "grip_1");
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, 1);
  EXPECT_EQ(event.event_type, "program_node_attempt_finished");
  // A cause without that outcome is refused.
  EXPECT_THROW(static_cast<void>(ActivityRecordEvent(
                   NodeAttemptActivityRecord(Attempt(
                       {{"caused_by", CanonicalValue(Object{
                                          {"node_attempt_id", CanonicalValue(4.0)},
                                          {"node_instance_id", Text("grip_1")}})}})),
                   "3f9a0000000000a1", 1, 1)),
               OperatorAlarmError);
}

// OD-440 (batch v4): a Start held before admission is `not_started`, its
// cause as its error; INFO, as any attempt that did not fail.
TEST(HistoryRecords, AnAttemptNotStartedCarriesItsCause) {
  const auto record = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("not_started")},
       {"error", TypedErrorValue("program_node_stop_fence_active", "held by a Stop")}}));
  const auto &error = *record.find_object_member("error");
  EXPECT_EQ(error.find_object_member("code")->as_string(), "program_node_stop_fence_active");
  EXPECT_EQ(error.find_object_member("external_text")
                ->find_object_member("text")
                ->as_string(),
            "held by a Stop");
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, 1);
  EXPECT_EQ(event.event_type, "program_node_attempt_finished");
  EXPECT_EQ(event.severity, "INFO");
  // Not started without its cause is refused.
  EXPECT_THROW(static_cast<void>(ActivityRecordEvent(
                   NodeAttemptActivityRecord(Attempt({{"outcome", Text("not_started")}})),
                   "3f9a0000000000a1", 1, 1)),
               OperatorAlarmError);
}

TEST(HistoryRecords, RunEventsLossesAndResetsReadAsBefore) {
  const CanonicalValue started(Object{
      {"program_run_id", CanonicalValue(12.0)},
      {"event", Text("program_run_started")},
      {"outcome", Text("started")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_utc_ns", Text("1795514400125000000")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{
                    {"scenario_id", Text("cell-pick")},
                    {"program_revision", CanonicalValue("sha256:" + std::string(64U, 'a'))},
                    {"source_label", Text("composer_ui")}})}});
  const auto run = RunEventActivityRecord(started);
  EXPECT_EQ(run.find_object_member("message"), nullptr);
  EXPECT_EQ(run.find_object_member("subject")->as_string(), "program_run_started");
  EXPECT_EQ(run.find_object_member("caller")->find_object_member("source_label")->as_string(),
            "composer_ui");
  const auto lost = RecordsLostActivityRecord(CanonicalValue(Object{
      {"count", CanonicalValue(1.0)},
      {"first_lost_utc_ns", Text("1795514400125000000")},
      {"last_lost_utc_ns", Text("1795514400125000000")}}));
  EXPECT_EQ(lost.find_object_member("message"), nullptr);
  EXPECT_EQ(lost.find_object_member("outcome")->as_string(), "lost");
  EXPECT_EQ(lost.find_object_member("records_lost")
                ->find_object_member("lost_count")
                ->as_number(),
            1.0);
  const auto reset = ProgramResetActivityRecord(CanonicalValue(Object{
      {"outcome", Text("succeeded")},
      {"error", CanonicalValue(nullptr)},
      {"reset", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)},
                                      {"program_run_id", CanonicalValue(7.0)},
                                      {"scene_revision_id", CanonicalValue(10.0)}})}}));
  EXPECT_EQ(reset.find_object_member("message"), nullptr);
  EXPECT_EQ(reset.find_object_member("subject")->as_string(), "program_reset");
  EXPECT_EQ(reset.find_object_member("reset")
                ->find_object_member("scene_revision_id")
                ->as_number(),
            10.0);
}

// OD-505 (71), OD-510 (4): a node attempt keeps its deciding F4 (typed)
// whole; it counts toward History's one record ceiling like every other
// member, so a row past the ceiling is refused whole.
// OD-591 Q-10: the one caller of a History record has up to 7 members; its
// transport, assurance and client address are checked.
CanonicalValue RunEventWithCaller(const Object &caller) {
  const CanonicalValue started(Object{
      {"program_run_id", CanonicalValue(12.0)},
      {"event", Text("program_run_started")},
      {"outcome", Text("started")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_utc_ns", Text("1795514400125000000")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{{"scenario_id", Text("cell-pick")}})}});
  auto record = RunEventActivityRecord(started).as_object();
  std::erase_if(record, [](const auto &member) { return member.first == "caller"; });
  record.emplace_back("caller", CanonicalValue(caller));
  return CanonicalValue(std::move(record));
}

TEST(HistoryRecords, ASevenMemberCallerWithAClientAddressIsAccepted) {
  for (const char *transport : {"http", "ws", "mcp", "ros", "internal"}) {
    const auto event = ActivityRecordEvent(
        RunEventWithCaller(Object{{"request_id", Text("req.1")},
                                  {"request_key", Text("key.1")},
                                  {"source_label", Text("composer_ui")},
                                  {"transport", Text(transport)},
                                  {"assurance", Text("externally_authenticated")},
                                  {"principal_id", Text("operator.1")},
                                  {"client_address", Text("2001:db8::1")}}),
        "3f9a0000000000a1", 1, 1);
    EXPECT_EQ(event.event_type, "program_run_started") << transport;
  }
}

TEST(HistoryRecords, ACallerWithABadAddressOrMarkIsRefused) {
  const auto refused = [](const Object &caller) {
    try {
      static_cast<void>(ActivityRecordEvent(RunEventWithCaller(caller), "3f9a0000000000a1", 1, 1));
    } catch (const OperatorAlarmError &) {
      return true;
    }
    return false;
  };
  EXPECT_TRUE(refused(Object{{"client_address", Text("testclient")}}));
  EXPECT_TRUE(refused(Object{{"client_address", Text("fe80::1%eth0")}}));
  EXPECT_TRUE(refused(Object{{"transport", Text("grpc")}}));
  EXPECT_TRUE(refused(Object{{"assurance", Text("configured_local_adapter")}}));
  EXPECT_TRUE(refused(Object{{"adapter_id", Text("x")}}));
  EXPECT_TRUE(refused(Object{{"request_id", Text("1")}, {"request_key", Text("2")},
                             {"source_label", Text("3")}, {"transport", Text("http")},
                             {"assurance", Text("unverified")}, {"principal_id", Text("5")},
                             {"client_address", Text("10.0.0.1")}, {"extra", Text("8")}}));
  EXPECT_FALSE(refused(Object{{"client_address", Text("10.0.0.1")}}));
}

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
  const auto event = ActivityRecordEvent(record, "3f9a0000000000a1", 1, 1795514402000000000LL);
  EXPECT_GT(event.payload_json.size(), 64U * 1024U);
  EXPECT_LE(event.payload_json.size(), kMaximumHistorianPayloadBytes);
  EXPECT_EQ(*event.payload.find_object_member("attempt")->find_object_member("assessment"), fits);
  // Past the ceiling: the assessment is not exempt, the row is refused.
  const auto over = NodeAttemptActivityRecord(
      Attempt({{"assessment", assessment(kMaximumHistorianPayloadBytes / 100U)}}));
  try {
    static_cast<void>(ActivityRecordEvent(over, "3f9a0000000000a1", 1, 1795514402000000000LL));
    ADD_FAILURE() << "a row past History's record ceiling was accepted";
  } catch (const OperatorAlarmError &error) {
    // The measured size and the ceiling, at the record's path (OD-516 (3.1)).
    const auto *details = core::DetailsOf<link::ErrorDetailsSizeLimitT>(error.error());
    ASSERT_NE(details, nullptr);
    EXPECT_GE(*details->bytes, kMaximumHistorianPayloadBytes);
    EXPECT_EQ(*details->maximum, kMaximumHistorianPayloadBytes);
    ASSERT_TRUE(details->problem != nullptr);
    EXPECT_EQ(details->problem->path, "record");
    EXPECT_EQ(details->problem->problem, core::ProblemKind::too_large);
    EXPECT_EQ(error.code(), "activity_record_invalid");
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
                             {"first_lost_utc_ns", Text("1795514400125000000")},
                             {"last_lost_utc_ns", Text("1795514401125000000")}})},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].event_type, "program_node_attempt_finished");
  EXPECT_EQ(events[1].event_type, "historian_records_lost");
  // Stamped `now`, the Runner's clock: the Runner's clock owner.
  EXPECT_EQ(events[1].payload.find_object_member("clock_owner")->as_string(),
            "program_runner:3f9a0000000000a1");
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
}

TEST(HistoryRecords, P4CommandFinishedBecomesOneRowWithItsCallerAndError) {
  const auto events_of = [](const CanonicalValue &record) {
    const auto message = test::P4RecordMessage(record);
    std::vector<std::string> failures;
    auto events = ProgramRecordEvents(
        test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
        [&](const std::string &code, const std::string &) { failures.push_back(code); });
    EXPECT_TRUE(failures.empty());
    return events;
  };
  const auto failed = events_of(CanonicalValue(Object{
      {"command", Text("blackboard_write")},
      {"outcome", Text("failed")},
      {"error", CanonicalValue(Object{{"code", Text("persistent_key_storage_unavailable")},
                                      {"details", CanonicalValue(Object{})},
                                      {"producer", Text("program_runner")}})},
      {"source_label", Text("composer")},
      {"key", Text("count")},
      {"repeat_count", CanonicalValue(3.0)},
      {"duration_ms", CanonicalValue(1500.0)},
      {"schema_version", Text("manyforge.program_command_finished.v1")}}));
  ASSERT_EQ(failed.size(), 1U);
  EXPECT_EQ(failed[0].component, "manyforge.program_runner");
  EXPECT_EQ(failed[0].event_type, "command_finished");
  EXPECT_EQ(failed[0].severity, "WARN");
  const auto &payload = failed[0].payload;
  EXPECT_EQ(*payload.find_object_member("subject"), Text("blackboard_write"));
  EXPECT_EQ(*payload.find_object_member("error")->find_object_member("code"),
            Text("persistent_key_storage_unavailable"));
  EXPECT_EQ(*payload.find_object_member("caller")->find_object_member("source_label"),
            Text("composer"));
  const auto *command = payload.find_object_member("command");
  EXPECT_EQ(*command->find_object_member("key"), Text("count"));
  EXPECT_EQ(*command->find_object_member("repeat_count"), CanonicalValue(3.0));
  EXPECT_EQ(command->find_object_member("reason"), nullptr);

  const auto dropped = events_of(CanonicalValue(Object{
      {"command", Text("stored_values_dropped")},
      {"outcome", Text("succeeded")},
      {"keys", Text("a, b")},
      {"key_count", CanonicalValue(2.0)},
      {"reason", Text("not_declared")},
      {"repeat_count", CanonicalValue(1.0)},
      {"schema_version", Text("manyforge.program_command_finished.v1")}}));
  ASSERT_EQ(dropped.size(), 1U);
  EXPECT_EQ(dropped[0].severity, "INFO");
  EXPECT_TRUE(dropped[0].payload.find_object_member("error")->is_null());
}

TEST(HistoryRecords, P4BlendMissBecomesOneTypedWarningRow) {
  const CanonicalValue miss(Object{
      {"program_run_id", CanonicalValue(12.0)},
      {"event", Text("blend_not_possible")},
      {"outcome", Text("recorded")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_utc_ns", Text("1795514400125000000")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{
                    {"node_instance_id", Text("next_motion")},
                    {"node_attempt_id", CanonicalValue(6.0)},
                    {"reason", Text("joined_path_unavailable")},
                    {"operation_id", CanonicalValue(23.0)},
                    {"stop_event_id", CanonicalValue(nullptr)},
                    {"join_failure", Text("connector")}})}});
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{miss})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  const auto message = test::P4RecordMessage(batch);
  std::vector<std::string> failures;
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  EXPECT_TRUE(failures.empty());
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].event_type, "blend_not_possible");
  // OD-652: each miss is a warning in History.
  EXPECT_EQ(events[0].severity, "WARN");
  EXPECT_EQ(events[0].occurred_at_ns, 5000000000LL);
  const auto *facts = events[0].payload.find_object_member("run_event");
  ASSERT_NE(facts, nullptr);
  EXPECT_EQ(*facts->find_object_member("node_instance_id"), Text("next_motion"));
  EXPECT_EQ(*facts->find_object_member("node_attempt_id"), CanonicalValue(6.0));
  EXPECT_EQ(*facts->find_object_member("reason"), Text("joined_path_unavailable"));
  EXPECT_EQ(*facts->find_object_member("operation_id"), CanonicalValue(23.0));
  EXPECT_TRUE(facts->find_object_member("stop_event_id")->is_null());
  EXPECT_EQ(*facts->find_object_member("join_failure"), Text("connector"));

  // The generated History union selects the new inner arm without a hint.
  const int table = link::json_view::TableIndex("ManagerHistoryActivityV5Payload");
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::json_view::FromJson(builder, table, events[0].payload));
  const auto *typed = flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer());
  EXPECT_EQ(content_identity::canonical_json(link::json_view::ToJson(typed, table)),
            content_identity::canonical_json(events[0].payload));
}

// OD-652: a miss naming a confirm item keeps A as its node, the item as the
// node its reason names, and the original typed refusal; both round-trip.
TEST(HistoryRecords, P4BlendMissKeepsTheReasonNodeAndTypedRefusal) {
  const CanonicalValue miss(Object{
      {"program_run_id", CanonicalValue(12.0)},
      {"event", Text("blend_not_possible")},
      {"outcome", Text("recorded")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_utc_ns", Text("1795514400125000000")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{
                    {"node_instance_id", Text("approach")},
                    {"node_attempt_id", CanonicalValue(6.0)},
                    {"reason", Text("value_changed_too_late")},
                    {"operation_id", CanonicalValue(23.0)},
                    {"stop_event_id", CanonicalValue(nullptr)},
                    {"reason_node_instance_id", Text("gate")},
                    {"error_reason", Text("confirm_value_changed")}})}});
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{miss})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  const auto message = test::P4RecordMessage(batch);
  std::vector<std::string> failures;
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  EXPECT_TRUE(failures.empty());
  ASSERT_EQ(events.size(), 1U);
  const auto *facts = events[0].payload.find_object_member("run_event");
  ASSERT_NE(facts, nullptr);
  EXPECT_EQ(*facts->find_object_member("node_instance_id"), Text("approach"));
  EXPECT_EQ(*facts->find_object_member("reason_node_instance_id"), Text("gate"));
  EXPECT_EQ(*facts->find_object_member("error_reason"), Text("confirm_value_changed"));
  const int table = link::json_view::TableIndex("ManagerHistoryActivityV5Payload");
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::json_view::FromJson(builder, table, events[0].payload));
  const auto *typed = flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer());
  EXPECT_EQ(content_identity::canonical_json(link::json_view::ToJson(typed, table)),
            content_identity::canonical_json(events[0].payload));
}

TEST(HistoryRecords, AProgramWriteBatchKeepsTheUnobservedEffectInTheStoredAttempt) {
  auto unobserved = Attempt({{"node_id", Text("io.set_outputs")}}).as_object();
  unobserved.emplace_back("detail", Text("effect_not_observed"));
  auto unrelated = Attempt().as_object();
  unrelated.emplace_back("detail", Text("effect_not_observed"));
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{
                       CanonicalValue(std::move(unobserved)), Attempt(), CanonicalValue(std::move(unrelated))})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
  const auto &write = *events[0].payload.find_object_member("attempt");
  ASSERT_NE(write.find_object_member("detail"), nullptr);
  EXPECT_EQ(*write.find_object_member("detail"), Text("effect_not_observed"));
  EXPECT_EQ(*events[0].payload.find_object_member("outcome"), Text("succeeded"));
  EXPECT_EQ(events[1].payload.find_object_member("attempt")->find_object_member("detail"), nullptr);
}

TEST(HistoryRecords, ARejectedPoseSurvivesTheAttemptProjectionWithoutAnExtraEvent) {
  const CanonicalValue joints(Object{
      {"joint_names", CanonicalValue(CanonicalValue::Array{
                          Text("j1"), Text("j2"), Text("j3"), Text("j4"), Text("j5"), Text("j6")})},
      {"positions_rad", CanonicalValue(CanonicalValue::Array{
                            CanonicalValue(0.0), CanonicalValue(-0.2), CanonicalValue(0.4),
                            CanonicalValue(0.6), CanonicalValue(-0.8), CanonicalValue(1.0)})}});
  for (const bool pick : {false, true}) {
    auto failed = Attempt({{"node_id", Text(pick ? "planning.plan_pick_sequence" : "motion.move_to_pose")},
                           {"outcome", Text("failed")},
                           {"error", TypedErrorValue(pick ? "no_feasible_candidate" : "ik_failed")}}).as_object();
    Object pose{{"component_id", Text("arm")}, {"joints", joints}};
    if (pick) {
      pose.emplace_back("gripper_joints", CanonicalValue(Object{
          {"joint_names", CanonicalValue(CanonicalValue::Array{Text("drive")})},
          {"positions_si", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.25)})}}));
      pose.emplace_back("candidate_index", CanonicalValue(0.0));
      pose.emplace_back("stage", Text("approach"));
    }
    failed.emplace_back("rejected_pose", CanonicalValue(pose));
    // Older entries can have a rejected pose without the Applied identity.
    const CanonicalValue model(Object{{"graph_revision", Text("graph-A")}, {"retained_bundle_id", Text("bundle-A")}});
    if (pick) failed.emplace_back("applied_model", model);
    const CanonicalValue entry(std::move(failed));
    const CanonicalValue batch(Object{
        {"application_start_id", Text("3f9a0000000000a1")},
        {"attempts", CanonicalValue(CanonicalValue::Array{entry, Attempt()})},
        {"lost_since_last_batch", CanonicalValue(nullptr)},
        {"run_events", CanonicalValue(CanonicalValue::Array{})},
        {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
    const auto message = test::P4RecordMessage(batch);
    const auto events = ProgramRecordEvents(
        test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
        [](const std::string &code, const std::string &) { ADD_FAILURE() << code; });
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events.front().event_type, "program_node_attempt_finished");
    const auto *stored = events.front().payload.find_object_member("attempt")->find_object_member("rejected_pose");
    ASSERT_NE(stored, nullptr);
    EXPECT_EQ(*stored, CanonicalValue(pose));
    const auto *identity = events.front().payload.find_object_member("attempt")->find_object_member("applied_model");
    if (pick) {
      ASSERT_NE(identity, nullptr);
      EXPECT_EQ(*identity, model);
    } else {
      EXPECT_EQ(identity, nullptr);
    }
    EXPECT_EQ(events.back().payload.find_object_member("attempt")->find_object_member("rejected_pose"), nullptr);
    const auto json = NodeAttemptActivityRecord(entry);
    EXPECT_EQ(*json.find_object_member("attempt"), *events.front().payload.find_object_member("attempt"));
  }
}

// A joined blend: A's stored attempt names B (`blend_joined_into`); an
// attempt without a join carries no such member.
TEST(HistoryRecords, AJoinedBlendsAttemptNamesTheMotionItJoinedInto) {
  auto joined = Attempt().as_object();
  joined.emplace_back("blend_joined_into", Text("move_to_drop"));
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(joined)), Attempt()})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  EXPECT_TRUE(failures.empty());
  ASSERT_EQ(events.size(), 2U);
  const auto *into = events[0].payload.find_object_member("attempt")->find_object_member("blend_joined_into");
  ASSERT_NE(into, nullptr);
  EXPECT_EQ(*into, Text("move_to_drop"));
  EXPECT_EQ(events[1].payload.find_object_member("attempt")->find_object_member("blend_joined_into"), nullptr);
}

// OD-547 (1), (3): a P4 record error that names its writer's History record
// (a cause or a relayed error recorded by its peer) keeps that reference.
TEST(HistoryRecords, APtFourRecordErrorKeepsItsReference) {
  const auto failed = Attempt(
      {{"outcome", Text("failed")},
       // OD-511 (c): the P4 error is the engine's LinkError (details and
       // producer required).
       {"error", CanonicalValue(Object{{"code", Text("manager_command_rejected")},
                                       {"details", CanonicalValue(Object{})},
                                       {"producer", Text("manager")},
                                       {"external_text", CanonicalValue(Object{
                                                           {"cut", CanonicalValue(true)},
                                                           {"text", Text("the Manager refused")}})},
                                       {"reference", CanonicalValue(Object{
                                                         {"sequence", CanonicalValue(5.0)},
                                                         {"writer_epoch", CanonicalValue(9.0)}})}})}});
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{failed})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  std::vector<std::string> failures;
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [&](const std::string &code, const std::string &) { failures.push_back(code); });
  ASSERT_EQ(events.size(), 1U);
  EXPECT_TRUE(failures.empty());
  const auto &error = *events[0].payload.find_object_member("error");
  const auto &external = *error.find_object_member("external_text");
  EXPECT_EQ(*external.find_object_member("cut"), CanonicalValue(true));
  const auto *reference = error.find_object_member("reference");
  ASSERT_NE(reference, nullptr);
  EXPECT_EQ(reference->find_object_member("sequence")->as_number(), 5.0);
  EXPECT_EQ(reference->find_object_member("writer_epoch")->as_number(), 9.0);
  EXPECT_EQ(error.find_object_member("code")->as_string(), "manager_command_rejected");
  // The row carries no rendered line; the error keeps its producer.
  EXPECT_EQ(events[0].payload.find_object_member("message"), nullptr);
  EXPECT_EQ(error.find_object_member("producer")->as_string(), "manager");
  // An error without a reference stores none.
  const auto plain = NodeAttemptActivityRecord(Attempt(
      {{"outcome", Text("failed")}, {"error", TypedErrorValue("motion_plan_failed")}}));
  EXPECT_EQ(plain.find_object_member("error")->find_object_member("external_text"), nullptr);
  EXPECT_EQ(plain.find_object_member("error")->find_object_member("reference"), nullptr);
}

// OD-506 (77) S2, OD-501 (3): a failed model attempt carries its failure as
// the one typed error (v3), whole; its outside text is cut once by the
// producer, and the record as a whole stays within History's ceiling.
CanonicalValue FailedModelAttempt(core::ErrorDTO error, const bool store_full_responses = false) {
  const auto digest = [](const char digit) { return Text(("sha256:" + std::string(64U, digit)).c_str()); };
  return CanonicalValue(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"argument_digests", CanonicalValue(Object{{"object", digest('4')}})},
      {"argument_values", CanonicalValue(nullptr)},
      {"assistant_projection_digest", digest('1')},
      {"attachment_digest", CanonicalValue(nullptr)},
      {"audit_policy", CanonicalValue(Object{{"redact_argument_values", CanonicalValue(true)},
                                             {"store_full_prompts", CanonicalValue(false)},
                                             {"store_full_responses",
                                              CanonicalValue(store_full_responses)}})},
      {"error", core::ErrorCanonicalValue(error)},
      {"error_code", Text("model_request_failed")},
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
      {"occurred_at_utc_ns", Text("1786356001000000000")},
      {"outcome", Text("transport_error")},
      {"program_run_id", CanonicalValue(1.0)},
      {"prompt_digest", digest('3')},
      {"prompt_text", CanonicalValue(nullptr)},
      {"prompt_template_digest", digest('2')},
      {"prompt_template_id", Text("select")},
      {"prompt_template_version", Text("1")},
      {"response_digest", CanonicalValue(nullptr)},
      {"response_value", CanonicalValue(nullptr)},
      {"schema_version", Text("manyforge.program_model_attempt.v3")},
      {"usage", CanonicalValue(nullptr)},
      {"validated_output_digest", CanonicalValue(nullptr)}});
}

TEST(HistoryRecords, AModelAttemptCarriesItsTypedFailureWithinTheRecordCeiling) {
  auto error = core::MakeError("model_request_failed");
  error.producer = std::string("model_receiver");
  // The producer's record keeps its outside text whole (OD-547, OD-491):
  // the wire copy's 1 KiB cut is not applied to the record.
  core::SetExternalText(error, std::string(64U * 1024U, 'e'));
  error.external_text->text = std::string(64U * 1024U, 'e');
  error.external_text->cut = false;
  const auto attempt = ProgramModelAttemptEvent(FailedModelAttempt(error));
  // The failure is the typed error (no `error_message` member in a v3 row).
  EXPECT_EQ(attempt.event.payload.find_object_member("error_message"), nullptr);
  const auto &carried = *attempt.event.payload.find_object_member("error");
  EXPECT_EQ(carried.find_object_member("code")->as_string(), "model_request_failed");
  // The outside text kept whole in the record.
  EXPECT_EQ(carried.find_object_member("external_text")
                ->find_object_member("text")
                ->as_string(),
            std::string(64U * 1024U, 'e'));
  EXPECT_FALSE(attempt.event.event_id.empty());
  // The receipt names the record that keeps the text (the refusal carries it).
  const auto receipt = ProgramModelAttemptReceipt(attempt, IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(receipt.find_object_member("event_id")->as_string(), attempt.event.event_id);
  // Rows past History's ceiling are refused whole (no silent cut).
  auto huge = core::MakeError("model_request_failed");
  huge.producer = std::string("model_receiver");
  auto over = FailedModelAttempt(huge, true);
  auto members = over.as_object();
  for (auto &[name, value] : members) {
    if (name == "response_digest") value = Text(("sha256:" + std::string(64U, '5')).c_str());
    if (name == "response_value")
      value = CanonicalValue(std::string(kMaximumHistorianPayloadBytes, 'r'));
  }
  EXPECT_THROW(static_cast<void>(ProgramModelAttemptEvent(CanonicalValue(std::move(members)))),
               OperatorAlarmError);
}

// OD-642: the model receiver's scene-selection build summary, on the model
// attempt's path. `request` and `ids` are Program value texts.
// Maximal valid counters: run 2^53-1, node attempt 2^48-1 (the class 2 key's
// largest attempt); the key is theirs with the build's reserved phase 18.
// `fill`: the byte of the frame and revision texts.
CanonicalValue SelectionBuild(std::string request, CanonicalValue::Array ids,
                              std::string node = "build_selection_context",
                              const char fill = 'x') {
  const double count = static_cast<double>(ids.size());
  return CanonicalValue(Object{
      {"application_start_id", Text("3f9a00000000002a")},
      {"candidate_count", CanonicalValue(count)},
      {"candidate_object_ids", CanonicalValue(std::move(ids))},
      {"manifest_digest", CanonicalValue("sha256:" + std::string(64U, '7'))},
      {"node_attempt_id", CanonicalValue(281474976710655.0)},
      {"node_instance_id", CanonicalValue(node)},
      {"occurred_at_ns", CanonicalValue(1300.0)},
      {"occurred_at_utc_ns", Text("1786356001000000000")},
      {"program_run_id", CanonicalValue(9007199254740991.0)},
      {"scene_context_id",
       CanonicalValue("scene-selection-9007199254740991-281474976710655-" + node)},
      {"scene_frame_id", CanonicalValue(std::string(512U, fill))},
      {"scene_revision",
       CanonicalValue(Object{{"content_hash", CanonicalValue(std::string(128U, fill))},
                             {"revision_id", CanonicalValue(9007199254740991.0)},
                             {"scene_id", CanonicalValue(std::string(128U, fill))}})},
      {"schema_version", Text("manyforge.program_scene_selection_build.v1")},
      {"selection_build_id", Text("801fffffffffffffffffffffffff0012")},
      {"selection_request_text", CanonicalValue(std::move(request))}});
}

TEST(HistoryRecords, ASceneSelectionBuildSummaryIsItsOwnEventOnTheModelPath_OD642) {
  const auto build = ProgramModelAttemptEvent(
      SelectionBuild("Select the sphere object.", {Text("cube_part"), Text("sphere_part")}));
  EXPECT_EQ(build.event.event_type, "program_scene_selection_build");
  EXPECT_EQ(build.event.severity, "INFO");
  EXPECT_EQ(build.record_id, "801fffffffffffffffffffffffff0012");
  const auto receipt = ProgramModelAttemptReceipt(build, IEventHistoryStore::AppendStatus::kStored);
  EXPECT_EQ(receipt.find_object_member("record_id")->as_string(),
            "801fffffffffffffffffffffffff0012");
  EXPECT_EQ(receipt.find_object_member("schema_version")->as_string(),
            "manyforge.program_model_receiver_commit.v1");

  // The worst legal summary: every bound at its maximum, every text byte a
  // control character with no short escape (six bytes in canonical JSON):
  // 1-7 and 14-22, never \b \t \n \f \r. Below the ceiling (about 220 KB).
  constexpr char kSixByteEscapes[] = {1, 2, 3, 4, 5, 6, 7, 14, 15, 16, 17, 18, 19, 20, 21, 22};
  CanonicalValue::Array ids;
  for (std::size_t index = 0U; index < 4096U; ++index) {
    std::string id(4U, '\x01');
    for (std::size_t digit = 0U; digit < 4U; ++digit)
      id[digit] = kSixByteEscapes[(index >> (4U * (3U - digit))) & 0xFU];
    ids.emplace_back(std::move(id));
  }
  const auto worst = ProgramModelAttemptEvent(
      SelectionBuild(std::string(link::catalog::kProgramValueBytes, '\x01'), ids,
                     std::string(512U, '\x01'), '\x01'));
  EXPECT_LT(content_identity::canonical_json(worst.event.payload).size(), 222'000U);

  // Past the Program value bound (the ids together, or the request): refused.
  CanonicalValue::Array too_many_bytes{CanonicalValue(std::string(512U, 'a'))};
  for (std::size_t index = 1U; index < 33U; ++index)
    too_many_bytes.emplace_back(std::string(511U, 'a') + static_cast<char>('A' + index));
  EXPECT_THROW(static_cast<void>(ProgramModelAttemptEvent(SelectionBuild("x", too_many_bytes))),
               OperatorAlarmError);
  EXPECT_THROW(static_cast<void>(ProgramModelAttemptEvent(SelectionBuild(
                   std::string(link::catalog::kProgramValueBytes + 1U, 'x'), {Text("a")}))),
               OperatorAlarmError);
  // The count names the ids.
  auto miscounted = SelectionBuild("x", {Text("a"), Text("b")}).as_object();
  for (auto &[name, value] : miscounted)
    if (name == "candidate_count") value = CanonicalValue(3.0);
  EXPECT_THROW(static_cast<void>(ProgramModelAttemptEvent(CanonicalValue(std::move(miscounted)))),
               OperatorAlarmError);
  // The node attempt fits the class 2 key's 48 bits.
  auto attempt_over = SelectionBuild("x", {Text("a")}).as_object();
  for (auto &[name, value] : attempt_over)
    if (name == "node_attempt_id") value = CanonicalValue(281474976710656.0);
  EXPECT_THROW(static_cast<void>(ProgramModelAttemptEvent(CanonicalValue(std::move(attempt_over)))),
               OperatorAlarmError);
}

// OD-455 test 9: the engine's count and flight-recorder records (its real
// History recorder, a manual clock) are one History event each, with their
// type, severity, clock owner and catalog code; the deleted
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
  bool SubmitAttempt(const engine::AttemptRecordFacts &) noexcept override { return true; }
  void SubmitRunEvent(engine::RunEventFacts &&) noexcept override {}
  void CountLost(std::uint64_t) noexcept override {}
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
  return ProgramRecordEvents(test::P4RecordOf(frame), "3f9a0000000000a1", 1, 1795996800000000000LL,
                             [&](const std::string &code, const std::string &) { failures.push_back(code); });
}

TEST(HistoryRecords, ResolvedInputsTravelWithTheirAttemptAndOnlyAnOversizedRowIsRefused) {
  const auto attempt = [](const std::uint64_t id, const std::size_t bytes) {
    engine::AttemptRecordFacts facts;
    facts.attempt = engine::NodeAttempt{7U, "pick_1", id};
    facts.node_id = "motion.move_to_pose";
    facts.started_at_utc_ns = 1795514400125000000LL;
    facts.finished_at_utc_ns = 1795514401365000000LL;
    facts.finished_at_ns = 5000000000LL;
    facts.duration_ms = 1240.0;
    if (bytes != 0U) {
      auto inputs = std::make_shared<engine::AttemptInputs>();
      inputs->blackboard.emplace("goal", CanonicalValue(std::string(bytes, 'g')));
      inputs->origins["goal"] = {"blackboard_key", "trial.goal"};
      facts.resolved_inputs = std::move(inputs);
    }
    return facts;
  };
  const auto older = attempt(1U, 0U);
  const auto over = attempt(2U, kMaximumHistorianPayloadBytes);
  const auto last = attempt(3U, 5U);
  const engine::AttemptRecordFacts *entries[] = {&older, &over, &last};
  engine::HistoryEncoder encoder;
  const auto frame = encoder.Batch("3f9a0000000000a1", entries, {}, std::nullopt);
  ASSERT_FALSE(frame.empty());
  std::vector<std::string> failures;
  const auto events = EventsOf(std::vector<std::uint8_t>(frame.begin(), frame.end()), failures);
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].payload.find_object_member("attempt")->find_object_member("resolved_inputs"), nullptr);
  const auto *inputs = events[1].payload.find_object_member("attempt")->find_object_member("resolved_inputs");
  ASSERT_NE(inputs, nullptr);
  EXPECT_EQ(*inputs->find_object_member("blackboard")->find_object_member("goal"), Text("ggggg"));
  const auto &origins = inputs->find_object_member("origins")->as_array();
  ASSERT_EQ(origins.size(), 1U);
  EXPECT_EQ(*origins.front().find_object_member("reference"), Text("trial.goal"));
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
                       const bool instant) {
    const engine::NodeAttempt identity{7U, node, ++attempt};
    history.AttemptStarted(identity);
    clock.now += 100'000'000;
    engine::AttemptRecordFacts facts;
    facts.attempt = identity;
    facts.node_id = kind;
    facts.outcome = outcome == "failed" ? link::P4AttemptOutcome::failed : link::P4AttemptOutcome::succeeded;
    if (outcome == "failed")
      facts.error = engine::TypedError::Make("program_node_failed", link::ErrorReason::condition_false);
    if (kind == "io.set_output")
      facts.detail = link::P4AttemptDetail::effect_not_observed;
    history.AttemptFinished(std::move(facts), instant);
  };
  for (int i = 0; i < 1230; ++i) run("set_1", "logic.set_value", "succeeded", true);
  run("check_1", "logic.check_condition", "failed", true);
  history.FlushCounts(7U, "run_end");
  run("move_1", "motion.move_to_pose", "succeeded", false);
  run("out_1", "io.set_output", "succeeded", false);
  history.SaveFlightRecorder(7U, engine::FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 12U, std::nullopt});
  history.RunTextSizes(7U, {{"label", 4096U}, {"names", 0U}});
  ASSERT_EQ(sink.records.size(), 3U);  // the counts, the flight recorder (no counts since), the text sizes
  ASSERT_EQ(history.refused(), 0U);

  std::vector<std::string> failures;
  const auto counts = EventsOf(sink.records[0], failures);
  ASSERT_EQ(counts.size(), 1U);
  EXPECT_EQ(counts[0].component, "manyforge.program_runner");
  EXPECT_EQ(counts[0].event_type, "program_node_counts");
  EXPECT_EQ(counts[0].severity, "INFO");
  EXPECT_EQ(counts[0].occurred_at_utc_ns,
            content_identity::parse_nonnegative_int64(
                *RecordJson(sink.records[0]).find_object_member("window")->find_object_member("to_utc_ns")));
  // The catalog code replaces 0.4.2's rendered line (OD-520).
  EXPECT_EQ(counts[0].payload.find_object_member("message"), nullptr);
  EXPECT_EQ(counts[0].payload.find_object_member("code")->as_string(),
            "program_run_node_counts");
  EXPECT_EQ(counts[0].payload.find_object_member("clock_owner")->as_string(), "program_runner:3f9a0000000000a1");

  const auto saved = EventsOf(sink.records[1], failures);
  ASSERT_EQ(saved.size(), 1U);
  EXPECT_EQ(saved[0].event_type, "program_flight_recorder");
  EXPECT_EQ(saved[0].severity, "WARN");
  EXPECT_EQ(saved[0].payload.find_object_member("message"), nullptr);
  EXPECT_EQ(saved[0].payload.find_object_member("code")->as_string(),
            "program_run_flight_recorder_saved");
  const auto &last = saved[0].payload.find_object_member("attempts")->as_array().back();
  EXPECT_EQ(*last.find_object_member("node_id"), Text("io.set_output"));
  EXPECT_EQ(last.find_object_member("detail"), nullptr);
  // The run's text sizes: INFO at the run's end, every key whole.
  const auto text_sizes = EventsOf(sink.records[2], failures);
  ASSERT_EQ(text_sizes.size(), 1U);
  EXPECT_EQ(text_sizes[0].event_type, "program_run_text_sizes");
  EXPECT_EQ(text_sizes[0].severity, "INFO");
  EXPECT_EQ(text_sizes[0].payload.find_object_member("code")->as_string(), "program_run_text_sizes");
  const auto &text_rows = text_sizes[0].payload.find_object_member("sizes")->as_array();
  ASSERT_EQ(text_rows.size(), 2U);
  EXPECT_EQ(*text_rows[0].find_object_member("key"), Text("label"));
  EXPECT_EQ(*text_rows[0].find_object_member("bytes"), CanonicalValue(4096.0));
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


// --- byte identity of the typed builders ---------------------------------------

// ORACLE, test-only: the builders as they were before the typed ones, the
// whole frame written by ToCanonicalValue and walked by member name. The
// typed path must give these events byte for byte.
namespace oracle {

constexpr std::size_t kMaximumEventFacts = 29U;
constexpr std::size_t kFactTextBytes = 1024U;
constexpr std::size_t kCallerTextBytes = 256U;

const CanonicalValue *Find(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}
CanonicalValue Get(const CanonicalValue &object, const std::string_view name) {
  const auto *member = Find(object, name);
  return member != nullptr ? *member : CanonicalValue(nullptr);
}
bool Truthy(const CanonicalValue &value) {
  if (value.is_null()) return false;
  if (value.is_bool()) return value.as_bool();
  if (value.is_number()) return value.as_number() != 0.0;
  if (value.is_string()) return !value.as_string().empty();
  if (value.is_array()) return !value.as_array().empty();
  return !value.as_object().empty();
}
std::string Str(const CanonicalValue &value) {
  if (value.is_string()) return value.as_string();
  if (value.is_null()) return "None";
  if (value.is_bool()) return value.as_bool() ? "True" : "False";
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::floor(number) == number && std::fabs(number) <= 9007199254740991.0)
      return std::to_string(static_cast<long long>(number));
  }
  return content_identity::canonical_json(value);
}
CanonicalValue Error(const CanonicalValue &error) {
  if (!error.is_object() || !Truthy(Get(error, "code"))) return CanonicalValue(nullptr);
  Object typed;
  for (const std::string_view name : {"code", "reason", "details", "cause", "external_text",
                                      "vendor_code", "producer", "reference"}) {
    const auto *member = Find(error, name);
    if (member == nullptr || member->is_null()) continue;
    if (name == "producer" && member->is_string() && member->as_string().empty()) continue;
    typed.emplace_back(name, *member);
  }
  return CanonicalValue(std::move(typed));
}
CanonicalValue Record(const std::string_view kind, std::string subject, const std::string &outcome,
                      CanonicalValue error) {
  return CanonicalValue(Object{{"action", CanonicalValue(nullptr)},
                               {"components", CanonicalValue(CanonicalValue::Array{})},
                               {"error", std::move(error)},
                               {"kind", CanonicalValue(std::string(kind))},
                               {"outcome", CanonicalValue(outcome)},
                               {"schema_version", CanonicalValue(std::string(kActivityEventSchemaVersion))},
                               {"subject", CanonicalValue(std::move(subject))}});
}
CanonicalValue With(CanonicalValue record, const std::string_view name, CanonicalValue value) {
  auto members = record.as_object();
  members.emplace_back(std::string(name), std::move(value));
  return CanonicalValue(std::move(members));
}
CanonicalValue Scalar(const CanonicalValue &value) {
  if (value.is_null() || value.is_bool()) return value;
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::floor(number) == number && std::fabs(number) > 9007199254740991.0) return CanonicalValue(Str(value));
    return value;
  }
  const auto text = value.is_string() ? value.as_string() : content_identity::canonical_json(value);
  return CanonicalValue(std::string(link::CutToCeiling(text, kFactTextBytes).text));
}

CanonicalValue NodeAttempt(const CanonicalValue &facts) {
  const auto outcome = Str(Get(facts, "outcome"));
  const auto typed = outcome == "failed" || outcome == "interrupted" || outcome == "not_started"
                         ? Error(Get(facts, "error"))
                         : CanonicalValue(nullptr);
  Object attempt;
  for (const auto name :
       {"program_run_id", "node_instance_id", "node_attempt_id", "started_at_utc_ns", "finished_at_ns",
        "finished_at_utc_ns", "duration_ms", "scene_operation", "scene_resource_id", "caused_by", "ended_by",
        "assessment"})
    attempt.emplace_back(name, Get(facts, name));
  if (const auto *detail = Find(facts, "detail")) attempt.emplace_back("detail", *detail);
  if (const auto *inputs = Find(facts, "resolved_inputs")) attempt.emplace_back("resolved_inputs", *inputs);
  if (const auto *triggers = Find(facts, "triggers")) attempt.emplace_back("triggers", *triggers);
  return With(Record("program_node_attempt", Str(Get(facts, "node_id")), outcome, typed), "attempt",
              CanonicalValue(std::move(attempt)));
}

CanonicalValue RunEvent(const CanonicalValue &entry) {
  const auto event = Str(Get(entry, "event"));
  const auto outcome = Str(Get(entry, "outcome"));
  const auto typed = outcome == "failed" ? Error(Get(entry, "error")) : CanonicalValue(nullptr);
  const auto facts_value = Get(entry, "facts");
  const auto facts = facts_value.is_object() ? facts_value.as_object() : Object{};
  Object caller;
  Object kept;
  for (const auto &[name, value] : facts) {
    if ((name == "request_key" || name == "source_label") && value.is_string() && !value.as_string().empty()) {
      caller.emplace_back(name,
                          CanonicalValue(std::string(link::CutToCeiling(value.as_string(), kCallerTextBytes).text)));
      continue;
    }
    if (kept.size() < kMaximumEventFacts) kept.emplace_back(name, Scalar(value));
  }
  Object run_event = kept;
  run_event.emplace_back("program_run_id", Get(entry, "program_run_id"));
  {
    const auto text = Str(Get(entry, "occurred_at_ns"));
    long long number = 0;
    const auto parsed = std::sscanf(text.c_str(), "%lld", &number) == 1;
    run_event.emplace_back("occurred_at_ns", parsed && number <= 9007199254740991LL
                                                 ? CanonicalValue(static_cast<double>(number))
                                                 : CanonicalValue(text));
  }
  run_event.emplace_back("occurred_at_utc_ns", Get(entry, "occurred_at_utc_ns"));
  auto record = With(Record("program_run_event", event, outcome, typed), "run_event",
                     CanonicalValue(std::move(run_event)));
  if (!caller.empty()) record = With(std::move(record), "caller", CanonicalValue(std::move(caller)));
  return record;
}

CanonicalValue RecordsLost(const CanonicalValue &loss) {
  const auto count = Get(loss, "count");
  return With(Record("records_lost", std::string(kProgramHistoryPublisher), "lost", CanonicalValue(nullptr)),
              "records_lost",
              CanonicalValue(Object{{"first_lost_utc_ns", Get(loss, "first_lost_utc_ns")},
                                    {"last_lost_utc_ns", Get(loss, "last_lost_utc_ns")},
                                    {"lost_count", count}}));
}

CanonicalValue ProgramReset(const CanonicalValue &body) {
  const auto outcome = Str(Get(body, "outcome"));
  const auto typed = Error(Get(body, "error"));
  const auto reset = Get(body, "reset");
  Object facts;
  for (const auto name : {"reload_initial_scene", "reset_robot_position", "reset_stored_values", "program_run_id",
                          "program_revision", "applied_record_digest", "scene_revision_id", "scene_content_hash",
                          "cause_code"})
    facts.emplace_back(name, Get(reset, name));
  return With(Record("program_reset", "program_reset", outcome, typed), "reset", CanonicalValue(std::move(facts)));
}

/// The old ProgramRecordEvents of a batch or a Reset outcome.
std::vector<HistorianEvent> Events(const link::P4RecordFrame &frame, const std::string &start,
                                   const std::int64_t now_ns, const std::int64_t now_utc_ns,
                                   const std::function<void(const std::string &)> &failed) {
  std::vector<HistorianEvent> events;
  // `now` is the Runner's clock (the host's raw CLOCK_MONOTONIC): a record
  // without its own time is filed under the Runner's clock owner.
  const auto on_runner_clock = [&](HistorianEvent event) {
    auto payload = event.payload.as_object();
    for (auto &[name, value] : payload)
      if (name == "clock_owner") value = CanonicalValue("program_runner:" + start);
    return MakeHistorianEvent(std::move(event.component), std::move(event.event_type),
                              std::move(event.severity), event.occurred_at_ns, event.occurred_at_utc_ns,
                              CanonicalValue(std::move(payload)));
  };
  const auto attempt = [&](const CanonicalValue &activity) {
    try {
      events.push_back(on_runner_clock(ActivityRecordEvent(activity, start, now_ns, now_utc_ns)));
    } catch (const core::TypedError &error) {
      failed(error.code());
    } catch (const std::exception &) {
      failed("activity_record_invalid");
    }
  };
  const auto written = link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&frame),
                                                           link::schema_json::TableIndex("P4RecordFrame"));
  const CanonicalValue &record = *written.find_object_member("record");
  if (frame.record_type() == link::P4Record::reset_outcome) {
    attempt(ProgramReset(record));
    return events;
  }
  for (const char *list : {"attempts", "run_events"}) {
    const bool attempts = std::string_view(list) == "attempts";
    for (const auto &entry : record.find_object_member(list)->as_array()) {
      try {
        attempt(attempts ? NodeAttempt(entry) : RunEvent(entry));
      } catch (const std::exception &) {
        failed("activity_record_invalid");
      }
    }
  }
  if (const auto *loss = Find(record, "lost_since_last_batch"); loss != nullptr && loss->is_object())
    attempt(RecordsLost(*loss));
  return events;
}

}  // namespace oracle

/// ProgramRecordEvents of `record` against the oracle: the same events, byte
/// for byte, and the same failures; returns the event count.
std::size_t ExpectOracleEvents(const CanonicalValue &record) {
  const auto message = test::P4RecordMessage(record);
  const auto &frame = test::P4RecordOf(message);
  std::vector<std::string> failures;
  const auto events = ProgramRecordEvents(frame, "3f9a0000000000a1", 7, 1795514402000000000LL,
                                          [&](const std::string &code, const std::string &) { failures.push_back(code); });
  std::vector<std::string> oracle_failures;
  const auto expected = oracle::Events(frame, "3f9a0000000000a1", 7, 1795514402000000000LL,
                                       [&](const std::string &code) { oracle_failures.push_back(code); });
  EXPECT_EQ(failures, oracle_failures);
  EXPECT_EQ(events.size(), expected.size());
  for (std::size_t i = 0; i < std::min(events.size(), expected.size()); ++i) {
    EXPECT_EQ(events[i].payload_json, expected[i].payload_json) << i;
    EXPECT_EQ(content_identity::canonical_json(events[i].payload), expected[i].payload_json) << i;
    EXPECT_EQ(events[i].event_id, expected[i].event_id) << i;
    EXPECT_EQ(events[i].component, expected[i].component) << i;
    EXPECT_EQ(events[i].event_type, expected[i].event_type) << i;
    EXPECT_EQ(events[i].severity, expected[i].severity) << i;
    EXPECT_EQ(events[i].occurred_at_ns, expected[i].occurred_at_ns) << i;
    EXPECT_EQ(events[i].occurred_at_utc_ns, expected[i].occurred_at_utc_ns) << i;
  }
  return events.size() + failures.size();
}

/// A whole LinkError as P4 carries it (the form APtFourRecordErrorKeepsItsReference uses).
CanonicalValue LinkErrorValue() {
  return CanonicalValue(Object{{"code", Text("manager_command_rejected")},
                               {"details", CanonicalValue(Object{})},
                               {"producer", Text("program_engine")},
                               {"external_text", CanonicalValue(Object{{"cut", CanonicalValue(true)},
                                                                       {"text", Text("the device refused")}})},
                               {"reference", CanonicalValue(Object{{"sequence", CanonicalValue(5.0)},
                                                                   {"writer_epoch", CanonicalValue(9.0)}})}});
}

TEST(HistoryRecords, TypedBatchEventsAreTheWholeFrameJsonEventsByteForByte) {
  // Every member History reads: an error, a scene operation, ended_by,
  // caused_by, detail, resolved inputs, and integers beyond 2^53 - 1 (the UTC
  // times, a program_run_id, a fact).
  auto rich = Attempt({{"outcome", Text("failed")},
                       {"error", LinkErrorValue()},
                       {"scene_operation", Text("add_object")},
                       {"scene_resource_id", Text("box_1")},
                       {"caused_by", CanonicalValue(Object{{"node_attempt_id", CanonicalValue(4.0)},
                                                           {"node_instance_id", Text("place_1")}})},
                       {"ended_by", Text("target")}})
                  .as_object();
  rich.emplace_back("detail", Text("effect_not_observed"));
  rich.emplace_back("resolved_inputs",
                    CanonicalValue(Object{
                        {"parameters", CanonicalValue(Object{{"speed", CanonicalValue(0.5)}})},
                        {"blackboard", CanonicalValue(Object{{"goal", Text("g")}})},
                        {"origins", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                        {"path", Text("goal")},
                                        {"kind", Text("blackboard_key")},
                                        {"reference", Text("trial.goal")}})})}}));
  const auto large_run = Attempt({{"program_run_id", Text("9007199254740993")}, {"ended_by", Text("commit")}});
  const CanonicalValue started(Object{
      {"program_run_id", CanonicalValue(3.0)},
      {"event", Text("program_run_started")},
      {"outcome", Text("started")},
      {"occurred_at_ns", Text("5000000000")},
      {"occurred_at_utc_ns", Text("1795514400125000000")},
      {"error", CanonicalValue(nullptr)},
      {"facts", CanonicalValue(Object{{"scenario_id", Text("bin_picking")},
                                      {"program_revision", Text("rev-1")},
                                      {"applied_record_digest", Text("sha256:00")},
                                      {"program_binding_id", Text("binding-1")},
                                      {"request_key", Text("key.1")},
                                      {"source_label", Text("operator panel")}})}});
  const CanonicalValue finished(Object{
      {"program_run_id", CanonicalValue(3.0)},
      {"event", Text("program_run_finished")},
      {"outcome", Text("failed")},
      {"occurred_at_ns", Text("9007199254740993")},
      {"occurred_at_utc_ns", Text("1795514401125000000")},
      {"error", LinkErrorValue()},
      {"facts", CanonicalValue(Object{{"run_revision", Text("9007199254740993")},
                                      {"end_reason", Text("failed")},
                                      {"node_instance_id", Text("pick_1")}})}});
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{Attempt(), CanonicalValue(std::move(rich)), large_run})},
      {"lost_since_last_batch",
       CanonicalValue(Object{{"count", CanonicalValue(2.0)},
                             {"first_lost_utc_ns", Text("1795514400125000000")},
                             {"last_lost_utc_ns", Text("1795514401125000000")}})},
      {"run_events", CanonicalValue(CanonicalValue::Array{started, finished})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  // Every entry is an event or a counted failure, on both sides.
  EXPECT_EQ(ExpectOracleEvents(batch), 6U);
}

TEST(HistoryRecords, TypedResetEventIsTheWholeFrameJsonEventByteForByte) {
  for (const bool failed : {true, false}) {
    Object reset{{"outcome", Text(failed ? "failed" : "succeeded")},
                 {"reset", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)},
                                                 {"reset_robot_position", CanonicalValue(false)},
                                                 {"reset_stored_values", CanonicalValue(true)},
                                                 {"program_run_id", failed ? Text("9007199254740993")
                                                                           : CanonicalValue(nullptr)},
                                                 {"program_revision", CanonicalValue(nullptr)},
                                                 {"applied_record_digest", CanonicalValue(nullptr)},
                                                 {"scene_revision_id", CanonicalValue(nullptr)},
                                                 {"scene_content_hash", CanonicalValue(nullptr)},
                                                 {"cause_code", failed ? Text("program_reset_failed")
                                                                       : CanonicalValue(nullptr)}})},
                 {"schema_version", Text("manyforge.program_reset_outcome.v1")}};
    if (failed) reset.emplace_back("error", LinkErrorValue());
    EXPECT_EQ(ExpectOracleEvents(CanonicalValue(std::move(reset))), 1U) << failed;
  }
}

TEST(HistoryRecords, AttemptTriggersKeepFiringFactsPendingAnswersAndTypedErrors) {
  const auto trigger = [](double index, bool fired, CanonicalValue outcome, CanonicalValue error) {
    return CanonicalValue(Object{
        {"index", CanonicalValue(index)}, {"fired", CanonicalValue(fired)},
        {"fired_at_ns", fired ? Text("9007199254740993") : CanonicalValue(nullptr)},
        {"point_used", fired ? Text("at_commit") : CanonicalValue(nullptr)},
        {"lag_s", fired ? CanonicalValue(0.01) : CanonicalValue(nullptr)},
        {"fired_at_start_by_lag", fired ? CanonicalValue(false) : CanonicalValue(nullptr)},
        {"outcome", std::move(outcome)}, {"error", std::move(error)}});
  };
  const CanonicalValue none(nullptr);
  const CanonicalValue rows(CanonicalValue::Array{
      trigger(0, true, Text("succeeded"), none), trigger(1, true, none, none),
      trigger(2, false, none, none), trigger(3, true, Text("failed"), LinkErrorValue())});
  auto attempt = Attempt({{"ended_by", Text("commit")}}).as_object();
  attempt.emplace_back("triggers", rows);
  const CanonicalValue entry(std::move(attempt));
  const CanonicalValue batch(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{entry, Attempt()})},
      {"lost_since_last_batch", none}, {"run_events", CanonicalValue(CanonicalValue::Array{})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
  const auto message = test::P4RecordMessage(batch);
  const auto events = ProgramRecordEvents(
      test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
      [](const std::string &code, const std::string &) { ADD_FAILURE() << code; });
  ASSERT_EQ(events.size(), 2U);
  const auto *stored = events.front().payload.find_object_member("attempt")->find_object_member("triggers");
  ASSERT_NE(stored, nullptr);
  EXPECT_EQ(*stored, rows);
  EXPECT_EQ(events.back().payload.find_object_member("attempt")->find_object_member("triggers"), nullptr);
  EXPECT_EQ(ExpectOracleEvents(batch), 2U);

  for (const auto &bad : {trigger(8, true, none, none), trigger(0, false, Text("failed"), none),
                          trigger(0, true, Text("succeeded"), LinkErrorValue())}) {
    auto malformed = Attempt().as_object();
    malformed.emplace_back("triggers", CanonicalValue(CanonicalValue::Array{bad}));
    const auto record = NodeAttemptActivityRecord(CanonicalValue(std::move(malformed)));
    EXPECT_THROW(static_cast<void>(ActivityRecordEvent(record, "3f9a0000000000a1", 1, 1)), OperatorAlarmError);
  }
}

/// One late trigger answer as P4 carries it.
CanonicalValue TriggerAnswered(const char *outcome, CanonicalValue error) {
  return CanonicalValue(Object{{"program_run_id", CanonicalValue(3.0)},
                               {"event", Text("motion_trigger_answered")},
                               {"outcome", Text(outcome)},
                               {"occurred_at_ns", Text("5000000000")},
                               {"occurred_at_utc_ns", Text("1795514400125000000")},
                               {"error", std::move(error)},
                               {"facts", CanonicalValue(Object{{"node_instance_id", Text("pick_1")},
                                                               {"node_attempt_id", CanonicalValue(12.0)},
                                                               {"index", CanonicalValue(0.0)}})}});
}

/// A node-attempt batch whose attempt carries a trigger and whose run events
/// carry one late answer.
CanonicalValue BatchWithTriggers() {
  auto attempt = Attempt().as_object();
  attempt.emplace_back("triggers", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                       {"index", CanonicalValue(0.0)},
                                       {"fired", CanonicalValue(true)},
                                       {"fired_at_ns", CanonicalValue(nullptr)},
                                       {"point_used", CanonicalValue(nullptr)},
                                       {"lag_s", CanonicalValue(nullptr)},
                                       {"fired_at_start_by_lag", CanonicalValue(nullptr)},
                                       {"outcome", Text("failed")},
                                       {"error", CanonicalValue(nullptr)}})}));
  return CanonicalValue(Object{
      {"application_start_id", Text("3f9a0000000000a1")},
      {"attempts", CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(attempt))})},
      {"lost_since_last_batch", CanonicalValue(nullptr)},
      {"run_events", CanonicalValue(CanonicalValue::Array{TriggerAnswered("succeeded", CanonicalValue(nullptr))})},
      {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}});
}

/// The byte of `table`'s field `field` (a one-byte scalar the buffer holds).
std::uint8_t &FieldByte(const void *table, const flatbuffers::voffset_t field) {
  const auto *address = reinterpret_cast<const flatbuffers::Table *>(table)->GetAddressOf(field);
  if (address == nullptr) throw std::logic_error("field not stored");
  return *const_cast<std::uint8_t *>(address);
}

/// The refusal ProgramRecordEvents and the old whole-frame conversion
/// (oracle) give `frame`: both refuse it, with the same SchemaJsonError.
void ExpectSameFrameRefusal(const link::P4RecordFrame &frame, const std::string_view expected_member) {
  const auto refusal = [](const auto &run) -> std::string {
    try {
      run();
    } catch (const link::schema_json::SchemaJsonError &error) {
      return error.what();
    }
    return "not refused";
  };
  const auto ignore = [](const std::string &, const std::string &) {};
  const auto current = refusal([&] {
    static_cast<void>(ProgramRecordEvents(frame, "3f9a0000000000a1", 7, 1795514402000000000LL, ignore));
  });
  const auto old = refusal([&] {
    static_cast<void>(oracle::Events(frame, "3f9a0000000000a1", 7, 1795514402000000000LL, [](const std::string &) {}));
  });
  EXPECT_NE(current, "not refused");
  EXPECT_EQ(current, old);
  EXPECT_NE(current.find(expected_member), std::string::npos) << current;
}

// A trigger write answered after its motion's row: its own row, linked by the
// run, node and attempt; WARN unless it succeeded, its error whole.
TEST(HistoryRecords, ALateTriggerAnswerBecomesOneLinkedRow) {
  const auto stored = [](const char *outcome, CanonicalValue error) {
    const auto message = test::P4RecordMessage(CanonicalValue(Object{
        {"application_start_id", Text("3f9a0000000000a1")},
        {"attempts", CanonicalValue(CanonicalValue::Array{})},
        {"lost_since_last_batch", CanonicalValue(nullptr)},
        {"run_events", CanonicalValue(CanonicalValue::Array{TriggerAnswered(outcome, std::move(error))})},
        {"schema_version", Text("manyforge.program_node_attempt_batch.v5")}}));
    return ProgramRecordEvents(test::P4RecordOf(message), "3f9a0000000000a1", 1, 1795514402000000000LL,
                               [](const std::string &code, const std::string &) { ADD_FAILURE() << code; });
  };
  const auto done = stored("succeeded", CanonicalValue(nullptr));
  ASSERT_EQ(done.size(), 1U);
  EXPECT_EQ(done[0].event_type, "motion_trigger_answered");
  EXPECT_EQ(done[0].severity, "INFO");
  EXPECT_EQ(done[0].occurred_at_ns, 5000000000LL);
  const auto *facts = done[0].payload.find_object_member("run_event");
  ASSERT_NE(facts, nullptr);
  EXPECT_EQ(*facts->find_object_member("program_run_id"), CanonicalValue(3.0));
  EXPECT_EQ(*facts->find_object_member("node_instance_id"), Text("pick_1"));
  EXPECT_EQ(*facts->find_object_member("node_attempt_id"), CanonicalValue(12.0));
  EXPECT_EQ(*facts->find_object_member("index"), CanonicalValue(0.0));
  for (const char *outcome : {"failed", "unknown"}) {
    const auto missed = stored(outcome, LinkErrorValue());
    ASSERT_EQ(missed.size(), 1U);
    EXPECT_EQ(missed[0].severity, "WARN");
    EXPECT_FALSE(missed[0].payload.find_object_member("error")->is_null());
    const auto bare = stored(outcome, CanonicalValue(nullptr));
    ASSERT_EQ(bare.size(), 1U);
    EXPECT_EQ(*bare[0].payload.find_object_member("outcome"), Text(outcome));
    EXPECT_TRUE(bare[0].payload.find_object_member("error")->is_null());
  }
}

// Members History does not read still refuse the whole frame as the
// canonical writer does: the host is ManyForge's own, so a value outside the
// schema is a defect, never passed over.
TEST(HistoryRecords, AnOutOfSchemaTriggerAnswerOutcomeRefusesTheFrame) {
  auto message = test::P4RecordMessage(BatchWithTriggers());
  const auto &frame = test::P4RecordOf(message);
  // The unchanged frame is accepted (one attempt, one run event).
  EXPECT_EQ(ExpectOracleEvents(BatchWithTriggers()), 2U);
  const auto *answer = frame.record_as_node_attempt_batch()->run_events()->Get(0);
  FieldByte(answer, link::P4RunEvent::VT_OUTCOME) = 200U;
  ExpectSameFrameRefusal(frame, "outcome");
}

TEST(HistoryRecords, AnOutOfSchemaTriggerOutcomeRefusesTheFrame) {
  auto message = test::P4RecordMessage(BatchWithTriggers());
  const auto &frame = test::P4RecordOf(message);
  const auto *trigger = frame.record_as_node_attempt_batch()->attempts()->Get(0)->triggers()->Get(0);
  FieldByte(trigger, link::TriggerEntry::VT_OUTCOME) = 200U;
  ExpectSameFrameRefusal(frame, "outcome");
}

// application_start_id is a string: its one refusal by the writer is the
// required member absent (missing), kept the same.
TEST(HistoryRecords, AnAbsentApplicationStartIdRefusesTheFrame) {
  auto message = test::P4RecordMessage(BatchWithTriggers());
  const auto &frame = test::P4RecordOf(message);
  const auto *batch = reinterpret_cast<const flatbuffers::Table *>(frame.record_as_node_attempt_batch());
  // Its vtable entry cleared: the batch no longer holds the member.
  auto *vtable = const_cast<std::uint8_t *>(batch->GetVTable());
  std::memset(vtable + link::P4NodeAttemptBatch::VT_APPLICATION_START_ID, 0, sizeof(flatbuffers::voffset_t));
  ExpectSameFrameRefusal(frame, "application_start_id");
}

}  // namespace
}  // namespace manyforge::headless
