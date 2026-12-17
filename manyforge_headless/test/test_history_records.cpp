// The History records of a Program run (S1.10b): the one C++ builders the
// Manager's historian and Headless use. Ported from
// manyforge_headless_api/tests/test_program_run_history.py and
// test_activity_history.py (their rows stay there, through the binding).

#include "manyforge_headless/history_records.hpp"

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_program_engine/attempt_inputs.hpp>
#include <manyforge_program_engine/history_records.hpp>

#include "p4_record_frame.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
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
  // v5 (OD-510 (5)): v3's `triggers` is gone from new rows (OD-508).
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
  EXPECT_EQ(failures, std::vector<std::string>{"activity_record_invalid"});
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
                       const bool counted) {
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
    history.AttemptFinished(std::move(facts), counted);
  };
  for (int i = 0; i < 1230; ++i) run("set_1", "logic.set_value", "succeeded", true);
  run("check_1", "logic.check_condition", "failed", true);
  history.FlushCounts(7U, "run_end");
  run("move_1", "motion.move_to_pose", "succeeded", false);
  run("out_1", "io.set_output", "succeeded", false);
  history.SaveFlightRecorder(7U, engine::FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 12U, std::nullopt});
  ASSERT_EQ(sink.records.size(), 2U);  // the counts, the flight recorder (no counts since)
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
