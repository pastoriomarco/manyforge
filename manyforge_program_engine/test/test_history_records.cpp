// S2.5: the entries of `manyforge.program_node_attempt_batch.v5` the engine
// sends on P4 (contract §7). Reference: models.py ProgramNodeAttemptFacts and
// ProgramRunEventFacts (the v2 shapes the Headless route checked), and the
// kept test_diagnostics.py `program_run_event_is_stamped_at_production`.

#include "manyforge_program_engine/history_records.hpp"

#include "history_capture_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"

#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;
using Outcome = link::P4AttemptOutcome;

// F2 (OD-496): the records are built typed (the facts checked, the P4
// input structs filled and encoded); what History keeps is the Manager's
// canonical writer over that typed record. These give it per record kind,
// or the format's refusal, as the builders before F2 returned it.
std::variant<CanonicalValue, std::string> NodeAttemptRecord(const AttemptRecordFacts &facts) {
  if (auto why = AttemptRefusal(facts))
    return *why;
  return history_test::StoredAttempt(facts);
}
std::variant<CanonicalValue, std::string> RunEventRecord(const RunEventFacts &facts) {
  if (auto why = RunEventRefusal(facts))
    return *why;
  return history_test::StoredRunEvent(facts);
}
std::variant<std::vector<CanonicalValue>, std::string> NodeCountsRecords(const NodeCountsFacts &facts) {
  auto parts = NodeCountsParts(facts);
  if (auto *why = std::get_if<std::string>(&parts))
    return *why;
  const auto &ranges = std::get<std::vector<NodeCountsPart>>(parts);
  HistoryEncoder encoder;
  std::vector<CanonicalValue> records;
  for (std::size_t i = 0U; i < ranges.size(); ++i)
    records.push_back(history_test::StoredRecord(encoder.NodeCounts(facts, ranges[i], i + 1U, ranges.size())));
  return records;
}
std::variant<CanonicalValue, std::string> FlightRecorderRecord(const FlightRecorderFacts &facts) {
  if (auto why = FlightRecorderRefusal(facts))
    return *why;
  HistoryEncoder encoder;
  return history_test::StoredRecord(encoder.FlightRecorder(facts));
}

AttemptRecordFacts Facts(const Outcome outcome) {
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

/// `program_node_stop_fence_active` with its hold revision (its own shape).
TypedError StopFence(const std::int64_t hold_revision, const std::optional<std::uint64_t> sequence = std::nullopt) {
  link::ErrorDetailsPreemptionIn details;
  details.hold_revision = hold_revision;
  if (!sequence.has_value())
    return TypedError::Encode("program_node_stop_fence_active", ErrorReason::held_before_admission, details);
  link::ErrorReferenceIn reference;
  reference.writer_epoch = 7U;
  reference.sequence = *sequence;
  auto error = TypedError::In("program_node_stop_fence_active", ErrorReason::held_before_admission, details);
  error.reference = &reference;
  return TypedError::Encode(error);
}

// --- An attempt's error is its LinkError (OD-511 (c), decided) -----------
//
// History keeps the TypedError's LinkError as the schema's own JSON (the
// generated converter): code, reason, the code's typed details, producer,
// cause, external text and reference; there is no message. Each case below checks the
// record's error member is exactly that.

/// The attempt record with `error`, and the same record with its error
/// member replaced by the LinkError's JSON: both as canonical JSON.
std::pair<std::string, std::string> Records(const TypedError &error) {
  AttemptRecordFacts facts = Facts(Outcome::failed);
  facts.error = error;
  const auto built = NodeAttemptRecord(facts);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(built));
  if (!std::holds_alternative<CanonicalValue>(built))
    return {};
  Object expected = std::get<CanonicalValue>(built).as_object();
  for (auto &[name, value] : expected)
    if (name == "error")
      value = link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&error.error()),
                                                  link::schema_json::TableIndex("LinkError"));
  return {content_identity::canonical_json(std::get<CanonicalValue>(built)),
          content_identity::canonical_json(CanonicalValue(std::move(expected)))};
}

/// The verified LinkError an L1 refusal frame carries (a receiver's refusal).
struct Refusal {
  std::string frame;
  const link::LinkError *error{nullptr};
};
Refusal RefusalFrame(const link::LinkErrorIn &in) {
  Refusal out;
  out.frame = engine_link::EncodeRefusal(engine_link::Link::kL1, 9U, in).value_or(std::string());
  EXPECT_TRUE(engine_link::Verify(engine_link::Link::kL1, out.frame));
  out.error = link::GetL1Frame(out.frame.data())->message_as_result()->error();
  EXPECT_NE(out.error, nullptr);
  return out;
}

TEST(HistoryBytes, AReceiversRefusalWithItsOwnShapeKeepsTodaysBytes) {
  // execution_host_engine_routing.cpp: engine_link_capacity_exceeded
  // {bound, element, key}, the key at its 257-byte bound (OD-596: two
  // 128-byte identities and the slash). (A Mock START rides on the L1 result frame beside the
  // error, never in its details: BATCH-050-ROWS-2 B1, OD-499 (59).)
  link::ErrorDetailsSizeLimitIn capacity;
  capacity.bound = 0;
  capacity.element = link::ErrorDetailsSizeLimitElement::target;
  const std::string key = std::string(128U, 'c') + "/" + std::string(128U, 't');
  capacity.key = key;
  link::ExternalTextIn outside;
  outside.text = "the run has no open capacities on this host";
  link::LinkErrorIn in;
  in.code = "engine_link_capacity_exceeded";
  in.details = {link::ErrorDetails::size_limit, &capacity};
  in.producer = "kernel";
  in.external_text = &outside;
  const Refusal refusal = RefusalFrame(in);
  ASSERT_NE(refusal.error, nullptr);
  const TypedError error = TypedError::Of(refusal.frame, *refusal.error);
  EXPECT_EQ(error.code(), "engine_link_capacity_exceeded");
  EXPECT_EQ(error.producer(), "kernel");
  ASSERT_NE(error.external_text(), nullptr);
  EXPECT_EQ(error.external_text()->text()->string_view(), "the run has no open capacities on this host");
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(&error.error(), "LinkError"),
            link::schema_json::CanonicalJsonOf(refusal.error, "LinkError"));
  const auto [now, then] = Records(error);
  EXPECT_FALSE(now.empty());
  EXPECT_EQ(now, then);
}

TEST(HistoryBytes, AnEngineFailureWithItsOwnShapeKeepsTodaysBytes) {
  // value_store.cpp InputFailure: node_input_unavailable with a null path and
  // a null source reference.
  link::ErrorDetailsProgramNodeIn input;
  input.input_problem = link::ErrorDetailsProgramNodeInputProblem::missing;
  input.source_kind = "blackboard_key";
  // As value_store.cpp: the omittable nullable wrappers set, their value null.
  link::HistNullableStringTextIn path_in;
  input.path = &path_in;
  link::HistNullableStringIdentityIn reference_in;
  input.source_reference = &reference_in;
  link::ErrorReferenceIn reference;
  reference.writer_epoch = 9'007'199'254'740'993ULL;
  reference.sequence = 4U;
  auto in = TypedError::In("node_input_unavailable", std::nullopt, input);
  in.reference = &reference;
  const TypedError error = TypedError::Encode(in);
  EXPECT_EQ(error.producer(), kEngineProducer);
  EXPECT_EQ(link::schema_json::CanonicalJsonOf(&error.error(), "LinkError"),
            R"({"code":"node_input_unavailable","details":{"input_problem":"missing","path":null,)"
            R"("source_kind":"blackboard_key","source_reference":null},"producer":"program_runner",)"
            R"("reference":{"sequence":4,"writer_epoch":"9007199254740993"}})");
  const auto [now, then] =
      Records(error);
  EXPECT_EQ(now, then);
  // A stop fence's integer hold revision.
  const auto [held, held042] = Records(StopFence(2));
  EXPECT_EQ(held, held042);
}

TEST(HistoryBytes, ACodesOwnArmWithoutMembersKeepsTodaysBytes) {
  // A code whose arm carries no member: its details are the empty arm.
  const TypedError error = TypedError::Make("program_node_failed", ErrorReason::condition_false);
  EXPECT_EQ(error.details_type(), link::ErrorDetails::program_node);
  EXPECT_TRUE(PresentedDetails(error).empty());
  const auto [now, then] = Records(error);
  EXPECT_EQ(now, then);
}

TEST(TypedErrorForm, CopiesAssignsAndComparesByTheWholeError) {
  const TypedError a = StopFence(2, 1U);
  TypedError held;
  held.Reserve(1024U);
  held = StopFence(3, 1U);
  held = a;
  EXPECT_EQ(held, a);
  EXPECT_EQ(held.reason(), std::optional<ErrorReason>(ErrorReason::held_before_admission));
  EXPECT_EQ(held.error().details_as_preemption()->hold_revision(), std::optional<std::int64_t>(2));
  TypedError moved = std::move(held);
  EXPECT_EQ(moved, a);
  EXPECT_TRUE(held.empty());  // NOLINT(bugprone-use-after-move): moved-from is empty
  EXPECT_FALSE(held == StopFence(3, 1U));
  EXPECT_FALSE(held == StopFence(2, 1U));
  EXPECT_EQ(a, StopFence(2, 1U));
  EXPECT_FALSE(a == StopFence(3, 1U));
  EXPECT_NE(a, StopFence(2, 2U));
  const TypedError empty;
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(empty.code(), "");
  EXPECT_EQ(empty.details_type(), link::ErrorDetails::NONE);
}

TEST(HistoryRecords, AnAttemptKeepsEveryV2MemberAndAddsV3sMembers) {
  AttemptRecordFacts facts = Facts(Outcome::succeeded);
  facts.ended_by = link::P4AttemptEndedBy::target;
  const auto built = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(At(record, "program_run_id"), CanonicalValue(4.0));
  EXPECT_EQ(At(record, "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(record, "node_attempt_id"), CanonicalValue(2.0));
  EXPECT_EQ(At(record, "started_at_utc_ns"), CanonicalValue("1700000000000000000"));
  EXPECT_EQ(At(record, "finished_at_ns"), CanonicalValue("5000000000"));
  EXPECT_EQ(At(record, "finished_at_utc_ns"), CanonicalValue("1700000000250000000"));
  EXPECT_EQ(At(record, "duration_ms"), CanonicalValue(250.0));
  EXPECT_TRUE(At(record, "error").is_null());
  EXPECT_TRUE(At(record, "scene_operation").is_null());
  EXPECT_TRUE(At(record, "caused_by").is_null());
  EXPECT_EQ(At(record, "ended_by"), CanonicalValue("target"));
  EXPECT_EQ(record.find_object_member("triggers"), nullptr);  // v5: omitted for a node without triggers
  EXPECT_TRUE(At(record, "assessment").is_null());  // OD-505 (71): none here
  EXPECT_EQ(record.as_object().size(), 15U);
}

TEST(HistoryRecords, AStoppedByEarlierFailureAttemptNamesItsCauseAndOnlyItDoes) {
  AttemptRecordFacts facts = Facts(Outcome::stopped_by_earlier_failure);
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(facts)));
  facts.caused_by = NodeAttempt{4U, "set_output_3", 1U};
  const auto built = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &cause = At(std::get<CanonicalValue>(built), "caused_by");
  EXPECT_EQ(At(cause, "node_instance_id"), CanonicalValue("set_output_3"));
  EXPECT_EQ(At(cause, "node_attempt_id"), CanonicalValue(1.0));
  AttemptRecordFacts succeeded = Facts(Outcome::succeeded);
  succeeded.caused_by = facts.caused_by;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(succeeded)));
}

TEST(HistoryRecords, AnAttemptCarriesItsErrorExactlyWhenItFailedOrWasInterrupted) {
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(Facts(Outcome::failed))));
  AttemptRecordFacts failed = Facts(Outcome::interrupted);
  failed.error = TypedError::Make("component_action_interrupted_by_stop");
  const auto built = NodeAttemptRecord(failed);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &error = At(std::get<CanonicalValue>(built), "error");
  EXPECT_EQ(At(error, "code"), CanonicalValue("component_action_interrupted_by_stop"));
  EXPECT_EQ(At(error, "details"), CanonicalValue(Object{}));  // OD-511 (c): the code's arm without members
  AttemptRecordFacts stray = Facts(Outcome::succeeded);
  stray.error = failed.error;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(stray)));
}

// v4 (OD-440): a `not_started` attempt carries its cause as its error, and
// only with it.
TEST(HistoryRecords, ANotStartedAttemptCarriesItsCause) {
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(Facts(Outcome::not_started))));
  AttemptRecordFacts held = Facts(Outcome::not_started);
  held.error = StopFence(2);
  const auto built = NodeAttemptRecord(held);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(At(record, "outcome"), CanonicalValue("not_started"));
  EXPECT_EQ(At(At(record, "error"), "code"), CanonicalValue("program_node_stop_fence_active"));
  EXPECT_EQ(At(At(At(record, "error"), "details"), "hold_revision"), CanonicalValue(2.0));
}

// An unknown outcome or ended_by has no typed form any more (F2: the facts
// carry p4.fbs's enums).
TEST(HistoryRecords, AnEntryThatDoesNotFitTheFormatIsRefusedWithItsReason) {
  AttemptRecordFacts run = Facts(Outcome::succeeded);
  run.attempt.program_run_id = 0U;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(run)));
  AttemptRecordFacts long_id = Facts(Outcome::succeeded);
  long_id.scene_resource_id = std::string(257U, 'x');
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(long_id)));
}

// v5 (D35): a motion's attempt lists every trigger, fired or not; an
// answer outstanding at the record is null there and comes as a batch's
// `trigger_answers` entry.
TEST(HistoryRecords, AMotionListsEveryTriggerFiredOrNot) {
  AttemptRecordFacts facts = Facts(Outcome::succeeded);
  facts.ended_by = link::P4AttemptEndedBy::commit;
  facts.trigger_count = 3U;
  TriggerRecord &answered = facts.triggers[0];
  answered.index = 0U;
  answered.fired = true;
  answered.fired_at_ns = 4'000'000'000U;
  answered.point_used = link::TriggerPointUsed::point;
  answered.lag_s = 0.01;
  answered.fired_at_start_by_lag = false;
  answered.answer = TriggerAnswer{link::TriggerOutcome::succeeded, std::nullopt};
  TriggerRecord &outstanding = facts.triggers[1];
  outstanding.index = 1U;
  outstanding.fired = true;
  outstanding.fired_at_ns = 4'100'000'000U;
  facts.triggers[2].index = 2U;  // never fired
  const auto built = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const auto &triggers = At(std::get<CanonicalValue>(built), "triggers").as_array();
  ASSERT_EQ(triggers.size(), 3U);
  EXPECT_EQ(At(triggers[0], "fired"), CanonicalValue(true));
  EXPECT_EQ(At(triggers[0], "outcome"), CanonicalValue("succeeded"));
  EXPECT_EQ(At(triggers[1], "fired"), CanonicalValue(true));
  EXPECT_TRUE(At(triggers[1], "outcome").is_null());
  EXPECT_EQ(At(triggers[2], "fired"), CanonicalValue(false));
  EXPECT_TRUE(At(triggers[2], "fired_at_ns").is_null());
}

TEST(HistoryRecords, ATriggerEntryThatDoesNotFitIsRefused) {
  AttemptRecordFacts unfired = Facts(Outcome::succeeded);
  unfired.trigger_count = 1U;
  unfired.triggers[0].answer = TriggerAnswer{link::TriggerOutcome::succeeded, std::nullopt};
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(unfired)));
  AttemptRecordFacts index = Facts(Outcome::succeeded);
  index.trigger_count = 1U;
  index.triggers[0].index = kMaxAttemptTriggers;
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(index)));
  AttemptRecordFacts stray = Facts(Outcome::succeeded);
  stray.trigger_count = 1U;
  stray.triggers[0].fired = true;
  stray.triggers[0].answer = TriggerAnswer{link::TriggerOutcome::succeeded,
                                           TypedError::Make("motion_trigger_write_failed")};
  EXPECT_TRUE(std::holds_alternative<std::string>(NodeAttemptRecord(stray)));
}

TEST(HistoryRecords, ALateTriggerAnswerNamesItsAttemptAndCarriesItsError) {
  TriggerAnswerFacts facts{NodeAttempt{4U, "move_1", 2U}, 1U,
                           TriggerAnswer{link::TriggerOutcome::failed, TypedError::Make("motion_trigger_write_failed")}};
  ASSERT_FALSE(TriggerAnswerRefusal(facts).has_value());
  const CanonicalValue answer = history_test::StoredTriggerAnswer(facts);
  EXPECT_EQ(At(answer, "program_run_id"), CanonicalValue(4.0));
  EXPECT_EQ(At(answer, "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(answer, "node_attempt_id"), CanonicalValue(2.0));
  EXPECT_EQ(At(answer, "index"), CanonicalValue(1.0));
  EXPECT_EQ(At(answer, "outcome"), CanonicalValue("failed"));
  EXPECT_EQ(At(At(answer, "error"), "code"), CanonicalValue("motion_trigger_write_failed"));
  TriggerAnswerFacts index = facts;
  index.index = kMaxAttemptTriggers;
  EXPECT_TRUE(TriggerAnswerRefusal(index).has_value());
  TriggerAnswerFacts stray = facts;
  stray.answer.outcome = link::TriggerOutcome::succeeded;
  EXPECT_TRUE(TriggerAnswerRefusal(stray).has_value());
}

TEST(HistoryRecords, ARunEventIsStampedAtProductionAndKeepsItsShape) {
  RunEventFacts facts;
  facts.program_run_id = 4U;
  facts.outcome = link::P4RunEventOutcome::succeeded;
  facts.occurred_at_ns = 123;
  facts.occurred_at_utc_ns = 1'700'000'000'000'001'000;
  RunFinishedFacts finished;
  finished.run_revision = 9U;
  facts.facts = finished;
  const auto built = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &event = std::get<CanonicalValue>(built);
  // The stamps are the producer's, carried as given (delivery is later).
  EXPECT_EQ(At(event, "event"), CanonicalValue("program_run_finished"));
  EXPECT_EQ(At(event, "outcome"), CanonicalValue("succeeded"));
  EXPECT_EQ(At(event, "occurred_at_ns"), CanonicalValue("123"));
  EXPECT_EQ(At(event, "occurred_at_utc_ns"), CanonicalValue("1700000000000001000"));
  EXPECT_TRUE(At(event, "error").is_null());
  EXPECT_EQ(content_identity::canonical_json(At(event, "facts")), R"({"run_revision":9})");
  EXPECT_EQ(event.as_object().size(), 7U);
  // An audit event: its typed facts with its event_revision (OD-487 item 23).
  facts.outcome = link::P4RunEventOutcome::recorded;
  facts.facts = AuditEvent{3U, AuditEvent::HaltResumed{}};
  const auto recorded = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(recorded));
  EXPECT_EQ(At(std::get<CanonicalValue>(recorded), "event"), CanonicalValue("halt_resumed"));
  EXPECT_EQ(content_identity::canonical_json(At(std::get<CanonicalValue>(recorded), "facts")),
            R"({"event_revision":3,"reason":null})");
  facts.facts = BlendMissFacts{"node-a", 5U, link::P2BlendReasonCode::speed_changed_before_commit, 7U, {}};
  const auto miss = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(miss));
  const auto &row = std::get<CanonicalValue>(miss);
  EXPECT_EQ(At(row, "event"), CanonicalValue("blend_not_possible"));
  EXPECT_EQ(At(At(row, "facts"), "reason"), CanonicalValue("speed_changed_before_commit"));
  EXPECT_TRUE(At(At(row, "facts"), "stop_event_id").is_null());
  EXPECT_EQ(At(row, "facts").find_object_member("join_failure"), nullptr);
  // OD-652: absent when the reason names A and no refusal was typed.
  EXPECT_EQ(At(row, "facts").find_object_member("reason_node_instance_id"), nullptr);
  EXPECT_EQ(At(row, "facts").find_object_member("error_reason"), nullptr);

  // OD-652: the node the reason names (a confirm item) and the original
  // typed refusal travel with the record; A stays its node.
  facts.facts = BlendMissFacts{"node-a", 5U, link::P2BlendReasonCode::value_changed_too_late, 7U, {}, {},
                               std::string("gate"), link::ErrorReason::confirm_value_changed};
  const auto confirm = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(confirm));
  const auto &confirmed = At(std::get<CanonicalValue>(confirm), "facts");
  EXPECT_EQ(At(confirmed, "node_instance_id"), CanonicalValue("node-a"));
  EXPECT_EQ(At(confirmed, "reason_node_instance_id"), CanonicalValue("gate"));
  EXPECT_EQ(At(confirmed, "error_reason"), CanonicalValue("confirm_value_changed"));

  facts.facts = BlendMissFacts{"node-a", 5U, link::P2BlendReasonCode::joined_path_unavailable,
                              7U, {}, link::ErrorDetailsPlanningFailureJoinFailure::continuity};
  const auto invalid_join = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(invalid_join));
  const auto &details = At(std::get<CanonicalValue>(invalid_join), "facts");
  EXPECT_EQ(At(details, "reason"), CanonicalValue("joined_path_unavailable"));
  EXPECT_EQ(At(details, "join_failure"), CanonicalValue("continuity"));
  EXPECT_EQ(details.find_object_member("join_check"), nullptr);

  // The failing check travels with the miss: where, which, measured, allowed.
  BlendMissFacts checked{"node-a", 5U, link::P2BlendReasonCode::joined_path_unavailable,
                         7U, {}, link::ErrorDetailsPlanningFailureJoinFailure::limit};
  checked.error_reason = link::ErrorReason::tcp_linear_speed_limit_exceeded;
  checked.check = {link::ErrorDetailsPlanningFailureJoinPart::approach,
                   link::ErrorDetailsPlanningFailureJoinCheck::tcp_linear_speed, 0.29, 0.196};
  facts.facts = checked;
  const auto check = RunEventRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(check));
  const auto &found = At(std::get<CanonicalValue>(check), "facts");
  EXPECT_EQ(At(found, "join_failure"), CanonicalValue("limit"));
  EXPECT_EQ(At(found, "join_part"), CanonicalValue("approach"));
  EXPECT_EQ(At(found, "join_check"), CanonicalValue("tcp_linear_speed"));
  EXPECT_EQ(At(found, "join_measured"), CanonicalValue(0.29));
  EXPECT_EQ(At(found, "join_allowed"), CanonicalValue(0.196));
  EXPECT_EQ(At(found, "error_reason"), CanonicalValue("tcp_linear_speed_limit_exceeded"));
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

using Submitted = history_test::HistoryCapture;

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

  /// One attempt of `node` that takes `took` and ends with `outcome`;
  /// `instant`: it completed in the step it started (OD-673), with `inputs`.
  void Attempt(const std::string &node, const std::string &kind, const Outcome outcome,
               const bool instant, const Nanoseconds took = 100'000,
               std::optional<TypedError> error = std::nullopt, AttemptInputs *inputs = nullptr) {
    const NodeAttempt identity{7U, node, ++next_attempt};
    history.AttemptStarted(identity);
    clock.now += took;
    AttemptRecordFacts facts;
    facts.attempt = identity;
    facts.node_id = kind;
    facts.outcome = outcome;
    facts.error = std::move(error);
    history.AttemptFinished(std::move(facts), instant, inputs);
  }
};

// OD-642 measurement: the run's text sizes, one record at its end.
TEST(HistoryRecords, RunTextSizesRecordCarriesEveryKeyWholeAndRefusesWhatItCannotHold) {
  RunTextSizesFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.at_ns = 400;
  facts.at_utc_ns = kUtcAtZero + 400;
  facts.sizes = {{"label", 4096U}, {"names", 0U}};
  ASSERT_FALSE(RunTextSizesRefusal(facts).has_value());
  HistoryEncoder encoder;
  const CanonicalValue record = history_test::StoredRecord(encoder.RunTextSizes(facts));
  EXPECT_EQ(At(record, "schema_version"), CanonicalValue("manyforge.program_run_text_sizes.v1"));
  EXPECT_EQ(At(record, "program_run_id"), CanonicalValue(7.0));
  EXPECT_EQ(At(record, "at_ns"), CanonicalValue("400"));
  const auto &sizes = At(record, "sizes").as_array();
  ASSERT_EQ(sizes.size(), 2U);
  EXPECT_EQ(At(sizes[0], "key"), CanonicalValue("label"));
  EXPECT_EQ(At(sizes[0], "bytes"), CanonicalValue(4096.0));
  EXPECT_EQ(At(sizes[1], "key"), CanonicalValue("names"));
  EXPECT_EQ(At(sizes[1], "bytes"), CanonicalValue(0.0));
  EXPECT_EQ(content_identity::canonical_json(record).size(), RunTextSizesBytes(facts));

  RunTextSizesFacts none = facts;
  none.sizes.clear();
  EXPECT_TRUE(RunTextSizesRefusal(none).has_value());
  RunTextSizesFacts long_key = facts;
  long_key.sizes[0].key = std::string(269U, 'k');
  EXPECT_TRUE(RunTextSizesRefusal(long_key).has_value());
  long_key.sizes[0].key = std::string(268U, 'k');
  EXPECT_FALSE(RunTextSizesRefusal(long_key).has_value());
  RunTextSizesFacts huge = facts;
  huge.sizes[0].bytes = 1ULL << 60U;
  EXPECT_TRUE(RunTextSizesRefusal(huge).has_value());
  // Worst case per key: a 268-byte key and a 16 KiB size (5 digits) are 293
  // bytes with the separator; the record bound holds about 890 such keys.
  RunTextSizesFacts worst = facts;
  worst.sizes.assign(100U, RunTextValueSize{std::string(268U, 'k'), 16384U});
  EXPECT_LT(RunTextSizesBytes(worst), 100U * 320U);
  worst.sizes.assign(900U, RunTextValueSize{std::string(268U, 'k'), 16384U});
  EXPECT_TRUE(RunTextSizesRefusal(worst).has_value());
}

// CycleOwner::OnRunEnded's write: the store's text keys, key order, one
// record; none when no key held text, or the run has no store.
// An over-cap record is refused whole: counted, logged, nothing submitted.
TEST(HistoryRecords, RunTextSizesBeyondTheRecordBoundIsRefusedCountedAndNotSubmitted) {
  Recorder rig;
  std::vector<RunTextValueSize> sizes;
  for (std::size_t i = 0U; i < 900U; ++i) {
    std::string key(268U, 'k');
    key.replace(0U, 6U, std::to_string(1'000'000U + i).substr(1U));  // unique, ascending
    sizes.push_back({std::move(key), 16384U});
  }
  rig.history.RunTextSizes(7U, std::move(sizes));
  EXPECT_EQ(rig.history.refused(), 1U);
  EXPECT_TRUE(rig.sink.records.empty());
  EXPECT_EQ(rig.log.lines.size(), 1U);
  // Within the bound it is written, none refused further.
  rig.history.RunTextSizes(7U, {{"label", 4096U}});
  EXPECT_EQ(rig.history.refused(), 1U);
  EXPECT_EQ(rig.sink.records.size(), 1U);
}

TEST(HistoryRecords, RecordRunTextSizesWritesTheStoresTextKeysOnceAndNothingWithoutText) {
  using namespace test;
  auto store = OpenStore(Program({Key("label", "string"), Key("names", "string_list"), Key("count", "int64"),
                                  Key("unused", "string")}));
  Recorder none;
  RecordRunTextSizes(none.history, store.get(), 7U);
  RecordRunTextSizes(none.history, nullptr, 7U);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(3), OperatorOrigin())));
  RecordRunTextSizes(none.history, store.get(), 7U);
  EXPECT_TRUE(none.sink.records.empty());

  Recorder rig;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("label", Text(std::string(300U, 'x')), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("names", CanonicalValue(CanonicalValue::Array{Text("abc"), Text("de")}), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("label", Text("s"), OperatorOrigin())));
  RecordRunTextSizes(rig.history, store.get(), 7U);
  ASSERT_EQ(rig.sink.records.size(), 1U);
  const CanonicalValue &record = rig.sink.records[0];
  EXPECT_EQ(At(record, "schema_version"), CanonicalValue("manyforge.program_run_text_sizes.v1"));
  const auto &sizes = At(record, "sizes").as_array();
  ASSERT_EQ(sizes.size(), 2U);  // count (int) and unused (never written) are absent
  EXPECT_EQ(At(sizes[0], "key"), CanonicalValue("label"));
  EXPECT_EQ(At(sizes[0], "bytes"), CanonicalValue(300.0));  // the maximum, not the last
  EXPECT_EQ(At(sizes[1], "key"), CanonicalValue("names"));
  EXPECT_EQ(At(sizes[1], "bytes"), CanonicalValue(5.0));  // the texts together
  EXPECT_EQ(rig.history.refused(), 0U);
}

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

// OD-673: a tight loop of an attempt that completes in the step it started
// writes its first attempt row, then counts its identical repeats: one count
// record at the end of its period, with exact first and last times.
TEST(HistoryRecords, InstantLoopRecordsTheFirstAttemptAndCountsTheRepeats) {
  Recorder rig;
  const Nanoseconds opened = rig.clock.now;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}});
  for (int i = 0; i < 10'000; ++i)
    rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);
  const Nanoseconds first = opened + 2 * 100'000;  // the first counted: the second attempt
  const Nanoseconds last = opened + 10'000 * 100'000;
  ASSERT_EQ(rig.sink.attempts.size(), 1U);
  EXPECT_EQ(At(rig.sink.attempts[0], "node_attempt_id"), CanonicalValue(1.0));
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
  EXPECT_EQ(At(node, "succeeded"), CanonicalValue(9'999.0));
  EXPECT_EQ(At(node, "failed"), CanonicalValue(0.0));
  EXPECT_EQ(At(node, "first_finished_ns"), CanonicalValue(std::to_string(first)));
  EXPECT_EQ(At(node, "last_finished_ns"), CanonicalValue(std::to_string(last)));
  EXPECT_EQ(At(node, "first_finished_utc_ns"), CanonicalValue(std::to_string(kUtcAtZero + first)));
  EXPECT_EQ(At(node, "last_finished_utc_ns"), CanonicalValue(std::to_string(kUtcAtZero + last)));
  EXPECT_EQ(At(At(record, "totals"), "succeeded"), CanonicalValue(9'999.0));
  EXPECT_EQ(rig.history.refused(), 0U);
}

// Counts are written when their period ends, not earlier, and not again
// while no attempt was counted.
TEST(HistoryRecords, CountsFlushOnTheirDeadlineOnly) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"check_1", "logic.check_condition"}});
  rig.Attempt("check_1", "logic.check_condition", Outcome::succeeded, true);  // recorded
  EXPECT_FALSE(rig.history.Deadline().has_value());
  rig.Attempt("check_1", "logic.check_condition", Outcome::succeeded, true);  // counted
  const Nanoseconds first = rig.clock.now;
  ASSERT_EQ(rig.history.Deadline(), std::optional(first + kNodeCountsPeriod));
  rig.Attempt("check_1", "logic.check_condition", Outcome::succeeded, true);  // the period is the first's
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
  rig.Attempt("check_1", "logic.check_condition", Outcome::succeeded, true);
  EXPECT_EQ(rig.history.Deadline(), std::optional(rig.clock.now + kNodeCountsPeriod));
  EXPECT_EQ(rig.sink.attempts.size(), 1U);
}

// The run's end writes the counts since the last write.
TEST(HistoryRecords, RunEndFlushesCounts) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}, {"check_1", "logic.check_value"}});
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);
  rig.clock.now += kNodeCountsPeriod;
  rig.history.FlushDueCounts();
  for (int i = 0; i < 3; ++i)
    rig.Attempt("check_1", "logic.check_value", Outcome::succeeded, true);
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 2U);
  const CanonicalValue &end = rig.sink.records[1];
  EXPECT_EQ(At(end, "reason"), CanonicalValue("run_end"));
  ASSERT_EQ(At(end, "nodes").as_array().size(), 1U);  // only what was counted since
  EXPECT_EQ(At(Nodes(end, 0U), "node_instance_id"), CanonicalValue("check_1"));
  EXPECT_EQ(At(Nodes(end, 0U), "succeeded"), CanonicalValue(2.0));
  rig.history.ForgetRun(7U);  // forgotten: nothing more
  EXPECT_EQ(rig.sink.records.size(), 2U);
  EXPECT_FALSE(rig.history.Deadline().has_value());
}

// OD-673 rule 1: an attempt that took time (a wait that waited), acted or
// ended otherwise (a Stop's interruption) is recorded every time, also when
// identical; nothing of it is counted.
TEST(HistoryRecords, AttemptsThatTookTimeOrActedAreAlwaysRecorded) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"move_1", "motion.move_to_pose"}, {"out_1", "io.set_output"},
                           {"wait_1", "logic.wait_for_value"}, {"timer_1", "timer"}});
  for (int i = 0; i < 3; ++i) {
    rig.Attempt("move_1", "motion.move_to_pose", Outcome::succeeded, false);
    rig.Attempt("out_1", "io.set_output", Outcome::succeeded, false);
    rig.Attempt("wait_1", "logic.wait_for_value", Outcome::succeeded, false);
    rig.Attempt("timer_1", "timer", Outcome::interrupted, false, 100'000,
                TypedError::Make("program_node_interrupted"));
  }
  EXPECT_EQ(rig.sink.attempts.size(), 12U);
  rig.history.ForgetRun(7U);
  EXPECT_TRUE(rig.sink.records.empty());  // nothing counted
}

/// Inputs reading `key` = `value` (OD-673: the values an attempt read).
[[nodiscard]] AttemptInputs ReadInputs(const double value) {
  AttemptInputs inputs;
  link::params::LogicWaitForValueParameters parameters;
  parameters.key = "count";
  inputs.parameters = std::move(parameters);
  inputs.blackboard.emplace("count", CanonicalValue(value));
  return inputs;
}

// OD-673 rule 2: an instant attempt is recorded when what it read changed;
// the repeats of a recorded outcome are counted.
TEST(HistoryRecords, AnInstantAttemptIsRecordedWhenTheValueItReadChanges) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"wait_1", "logic.wait_for_value"}});
  const double seen[] = {1.0, 1.0, 1.0, 2.0, 2.0, 1.0};
  for (const double value : seen) {
    AttemptInputs inputs = ReadInputs(value);
    rig.Attempt("wait_1", "logic.wait_for_value", Outcome::succeeded, true, 100'000, std::nullopt, &inputs);
  }
  std::vector<CanonicalValue> recorded;
  for (const auto &attempt : rig.sink.attempts)
    recorded.push_back(At(attempt, "node_attempt_id"));
  // 1 (first), 4 (2.0), 6 (back to 1.0); 2, 3 and 5 are counted.
  EXPECT_EQ(recorded, (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(4.0), CanonicalValue(6.0)}));
  for (const auto &attempt : rig.sink.attempts)
    EXPECT_NE(attempt.find_object_member("resolved_inputs"), nullptr);  // the values it read
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 1U);
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(3.0));
}

// OD-673 rule 2 for failures: a failure repeated identically is recorded once
// and then counted (its error's own reference aside); a different error is
// recorded; a success after it is recorded (its outcome changed).
TEST(HistoryRecords, AnIdenticalInstantFailureIsRecordedOnceThenCounted) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"check_1", "logic.check_condition"}});
  const auto condition_false = [] { return TypedError::Make("program_node_failed", ErrorReason::condition_false); };
  for (int i = 0; i < 4; ++i)  // each Make carries its own error reference
    rig.Attempt("check_1", "logic.check_condition", Outcome::failed, true, 100'000, condition_false());
  rig.Attempt("check_1", "logic.check_condition", Outcome::failed, true, 100'000,
              TypedError::Make("program_node_failed", ErrorReason::comparison_failed));
  rig.Attempt("check_1", "logic.check_condition", Outcome::failed, true, 100'000,
              TypedError::Make("program_node_failed", ErrorReason::comparison_failed));
  rig.Attempt("check_1", "logic.check_condition", Outcome::succeeded, true);
  std::vector<CanonicalValue> recorded;
  for (const auto &attempt : rig.sink.attempts)
    recorded.push_back(At(attempt, "node_attempt_id"));
  EXPECT_EQ(recorded, (std::vector<CanonicalValue>{CanonicalValue(1.0), CanonicalValue(5.0), CanonicalValue(7.0)}));
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 1U);
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "failed"), CanonicalValue(4.0));
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(0.0));
}

// OD-673: the comparison is with the node's previous RECORDED attempt: an
// attempt that waited in between is recorded and becomes that attempt.
TEST(HistoryRecords, AnAttemptThatWaitedBecomesTheOutcomeInstantRepeatsAreComparedWith) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"wait_1", "io.wait_for_input"}});
  rig.Attempt("wait_1", "io.wait_for_input", Outcome::succeeded, true);
  rig.Attempt("wait_1", "io.wait_for_input", Outcome::succeeded, true);   // counted
  rig.Attempt("wait_1", "io.wait_for_input", Outcome::failed, false, 5 * kSecondNs,
              TypedError::Make("io_wait_timeout", ErrorReason::not_matched_in_time));  // waited: recorded
  rig.Attempt("wait_1", "io.wait_for_input", Outcome::succeeded, true);   // changed since: recorded
  rig.Attempt("wait_1", "io.wait_for_input", Outcome::succeeded, false);  // waited: recorded
  EXPECT_EQ(rig.sink.attempts.size(), 4U);
}

// OD-673: an attempt row lost at admission (the writer's queue full) is no
// recorded attempt: the next identical instant attempt is recorded, not
// counted, and only an admitted row is compared with.
TEST(HistoryRecords, AnInstantAttemptLostAtAdmissionIsRecordedAgainOnItsRetry) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}});
  rig.sink.full = true;
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // lost
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // lost again
  rig.sink.full = false;
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // recorded
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // counted
  rig.Attempt("set_1", "logic.set_value", Outcome::failed, true, 100'000,
              TypedError::Make("program_node_failed", ErrorReason::condition_false));
  ASSERT_EQ(rig.sink.attempts.size(), 2U);
  EXPECT_EQ(At(rig.sink.attempts[0], "node_attempt_id"), CanonicalValue(3.0));
  EXPECT_EQ(At(rig.sink.attempts[1], "node_attempt_id"), CanonicalValue(5.0));
  // A row lost after a recorded one drops the baseline too.
  rig.sink.full = true;
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // changed: a row, lost
  rig.sink.full = false;
  rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);  // recorded, not counted
  ASSERT_EQ(rig.sink.attempts.size(), 3U);
  EXPECT_EQ(At(rig.sink.attempts[2], "node_attempt_id"), CanonicalValue(7.0));
  rig.history.ForgetRun(7U);
  ASSERT_EQ(rig.sink.records.size(), 1U);
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(1.0));
}

// The flight recorder keeps the run's last 200 attempts, oldest first,
// counted ones included; a save writes it with the counts of that instant
// (also as their own record).
TEST(HistoryRecords, FlightRecorderKeepsLast200) {
  Recorder rig;
  rig.history.OpenRun(7U, {{"set_1", "logic.set_value"}, {"move_1", "motion.move_to_pose"}});
  for (int i = 0; i < 249; ++i)
    rig.Attempt("set_1", "logic.set_value", Outcome::succeeded, true);
  rig.Attempt("move_1", "motion.move_to_pose", Outcome::failed, false, 100'000,
              TypedError::Make("planning_failed", std::nullopt,
                               {.external_text = std::string(1500U, 'm')}));
  rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"failure_pause", "move_1", 250U, std::nullopt,
                                                           "planning_failed"});
  // set_1's first attempt and the motion's row; the motion's carries the
  // error whole: its outside text is cut once, at the external ceiling.
  ASSERT_EQ(rig.sink.attempts.size(), 2U);
  EXPECT_EQ(At(rig.sink.attempts[0], "node_instance_id"), CanonicalValue("set_1"));
  const CanonicalValue &row_error = At(rig.sink.attempts[1], "error");
  EXPECT_EQ(At(At(row_error, "external_text"), "text").as_string().size(), link::kExternalTextBytes);
  EXPECT_EQ(At(At(row_error, "external_text"), "cut"), CanonicalValue(true));
  ASSERT_EQ(rig.sink.records.size(), 2U);
  EXPECT_EQ(At(rig.sink.records[0], "reason"), CanonicalValue("flight_recorder"));
  const CanonicalValue &saved = rig.sink.records[1];
  EXPECT_EQ(At(saved, "schema_version"), CanonicalValue("manyforge.program_flight_recorder.v1"));
  const auto &attempts = At(saved, "attempts").as_array();
  ASSERT_EQ(attempts.size(), 200U);
  for (std::size_t i = 0U; i < attempts.size(); ++i)
    EXPECT_EQ(At(attempts[i], "node_attempt_id"), CanonicalValue(static_cast<double>(51U + i)));
  EXPECT_EQ(At(attempts.back(), "node_instance_id"), CanonicalValue("move_1"));
  EXPECT_EQ(At(attempts.back(), "error"), row_error);  // the ring keeps the same typed error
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
  EXPECT_EQ(At(Nodes(rig.sink.records[0], 0U), "succeeded"), CanonicalValue(248.0));
  EXPECT_EQ(At(At(saved, "counts"), "window"), At(rig.sink.records[0], "window"));
  EXPECT_EQ(At(At(saved, "counts"), "totals"), At(rig.sink.records[0], "totals"));
  EXPECT_EQ(At(At(saved, "counts"), "parts"), CanonicalValue(1.0));
  EXPECT_EQ(rig.history.refused(), 0U);
}

TEST(HistoryRecords, FailedPlacePreservesTheRuleAndPathPositionOnTheExistingAttempt) {
  Recorder rig;
  auto facts = Facts(Outcome::failed);
  facts.attempt = NodeAttempt{7U, "place_1", 1U};
  facts.node_id = "planning.plan_place_sequence";
  link::ErrorDetailsOperationStopIn details;
  details.contact_rule_violation = link::ErrorReason::contact_before_terminal_window;
  details.collision_rule_id = "pads";
  details.checked_sample_index = 0;
  details.sample_fraction = 0.625;
  facts.error = TypedError::Encode("no_feasible_candidate", details);
  rig.history.OpenRun(7U, {{"place_1", facts.node_id}});
  rig.history.AttemptStarted(facts.attempt);
  rig.history.AttemptFinished(std::move(facts), false);
  ASSERT_EQ(rig.sink.attempts.size(), 1U);
  const auto &saved = At(At(rig.sink.attempts.front(), "error"), "details");
  EXPECT_EQ(At(saved, "contact_rule_violation"), CanonicalValue("contact_before_terminal_window"));
  EXPECT_EQ(At(saved, "collision_rule_id"), CanonicalValue("pads"));
  EXPECT_EQ(At(saved, "checked_sample_index"), CanonicalValue(0.0));
  EXPECT_EQ(At(saved, "sample_fraction"), CanonicalValue(0.625));
}

TEST(HistoryRecords, FailedPickKeepsItsEvidenceAfterThePlanningFrameIsGone) {
  Recorder rig;
  auto facts = Facts(Outcome::failed);
  facts.attempt = NodeAttempt{7U, "pick_1", 1U};
  facts.node_id = "planning.plan_pick_sequence";
  facts.error = TypedError::Make("no_feasible_candidate");
  EXPECT_EQ(history_test::StoredAttempt(facts).find_object_member("pick_evidence"), nullptr);
  rig.history.OpenRun(7U, {{"pick_1", facts.node_id}});
  rig.history.AttemptStarted(facts.attempt);
  {
    flatbuffers::FlatBufferBuilder builder;
    link::PickEvidenceBuilder evidence(builder);
    evidence.add_scene_revision_id(42U);
    evidence.add_attempted_count(2U);
    evidence.add_candidate_count(4U);
    evidence.add_roll_deg(-5.0);
    builder.Finish(evidence.Finish());
    facts.pick_evidence = KeepPickEvidence(*flatbuffers::GetRoot<link::PickEvidence>(builder.GetBufferPointer()));
    ASSERT_TRUE(facts.pick_evidence);
  }
  rig.history.AttemptFinished(std::move(facts), false);
  ASSERT_EQ(rig.sink.attempts.size(), 1U);
  const auto &saved = At(rig.sink.attempts.front(), "pick_evidence");
  EXPECT_EQ(At(saved, "roll_deg"), CanonicalValue(-5.0));
  EXPECT_EQ(saved.find_object_member("straight_down"), nullptr);
  EXPECT_EQ(rig.history.refused(), 0U);
}

TEST(HistoryRecords, RejectedPoseKeepsEveryJointOnlyOnTheFailedAttempt) {
  const std::vector<std::string> names{"j1", "j2", "j3", "j4", "j5", "j6"};
  const std::vector<double> positions{-0.5, 0.0, 0.25, 0.75, -1.0, 1.5};
  const auto keep = [&](bool pick) {
    flatbuffers::FlatBufferBuilder builder;
    const auto joints = link::CreateRejectedJointPositions(builder, builder.CreateVectorOfStrings(names),
                                               builder.CreateVector(positions));
    const auto component = builder.CreateString("arm");
    const auto gripper = link::CreateRejectedGripperPositions(builder,
        builder.CreateVectorOfStrings(std::vector<std::string>{"drive"}),
        builder.CreateVector(std::vector<double>{0.25}));
    link::RejectedPoseBuilder pose(builder);
    pose.add_component_id(component);
    pose.add_joints(joints);
    if (pick) {
      pose.add_gripper_joints(gripper);
      pose.add_candidate_index(0U);
      pose.add_stage(link::PickCandidateStage::approach);
    }
    builder.Finish(pose.Finish());
    return KeepRejectedPose(*flatbuffers::GetRoot<link::RejectedPose>(builder.GetBufferPointer()));
  };
  for (const bool pick : {false, true}) {
    Recorder rig;
    auto facts = Facts(Outcome::failed);
    facts.attempt = NodeAttempt{7U, "move_1", 1U};
    if (pick) facts.node_id = "planning.plan_pick_sequence";
    facts.error = TypedError::Make(pick ? "no_feasible_candidate" : "ik_failed");
    EXPECT_EQ(history_test::StoredAttempt(facts).find_object_member("rejected_pose"), nullptr);
    rig.history.OpenRun(7U, {{"move_1", facts.node_id}});
    rig.history.AttemptStarted(facts.attempt);
    facts.rejected_pose = keep(pick);  // the source frame is gone before encoding
    EXPECT_EQ(history_test::StoredAttempt(facts).find_object_member("applied_model"), nullptr);
    facts.applied_model = std::make_shared<const AppliedModelFacts>(AppliedModelFacts{"graph-A", ""});
    EXPECT_TRUE(AttemptRefusal(facts).has_value());
    facts.applied_model = std::make_shared<const AppliedModelFacts>(
        AppliedModelFacts{std::string(link::catalog::kIdentityBytes + 1U, 'g'), "bundle-A"});
    EXPECT_TRUE(AttemptRefusal(facts).has_value());
    facts.applied_model = std::make_shared<const AppliedModelFacts>(AppliedModelFacts{"graph-A", "bundle-A"});
    rig.history.AttemptFinished(std::move(facts), false);
    ASSERT_EQ(rig.sink.attempts.size(), 1U);
    const auto &model = At(rig.sink.attempts.front(), "applied_model");
    EXPECT_EQ(At(model, "graph_revision"), CanonicalValue("graph-A"));
    EXPECT_EQ(At(model, "retained_bundle_id"), CanonicalValue("bundle-A"));
    const auto *pose = rig.sink.attempts.front().find_object_member("rejected_pose");
    ASSERT_NE(pose, nullptr);
    EXPECT_EQ(At(*pose, "component_id"), CanonicalValue("arm"));
    const auto &joints = At(*pose, "joints");
    const auto &stored_names = At(joints, "joint_names").as_array();
    const auto &stored_positions = At(joints, "positions_rad").as_array();
    ASSERT_EQ(stored_names.size(), names.size());
    ASSERT_EQ(stored_positions.size(), positions.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
      EXPECT_EQ(stored_names[i], CanonicalValue(names[i]));
      EXPECT_EQ(stored_positions[i], CanonicalValue(positions[i]));
    }
    if (pick) {
      const auto &tool = At(*pose, "gripper_joints");
      EXPECT_EQ(At(tool, "joint_names").as_array().at(0), CanonicalValue("drive"));
      EXPECT_EQ(At(tool, "positions_si").as_array().at(0), CanonicalValue(0.25));
      EXPECT_EQ(At(*pose, "candidate_index"), CanonicalValue(0.0));
      EXPECT_EQ(At(*pose, "stage"), CanonicalValue("approach"));
    } else {
      EXPECT_EQ(pose->find_object_member("gripper_joints"), nullptr);
      EXPECT_EQ(pose->find_object_member("candidate_index"), nullptr);
      EXPECT_EQ(pose->find_object_member("stage"), nullptr);
    }
    rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 3U, std::nullopt});
    ASSERT_FALSE(rig.sink.records.empty());
    const auto &ring = At(rig.sink.records.back(), "attempts").as_array();
    ASSERT_EQ(ring.size(), 1U);
    EXPECT_EQ(ring.front().find_object_member("rejected_pose"), nullptr);
    EXPECT_EQ(ring.front().find_object_member("applied_model"), nullptr);
  }
}

// OD-665: only a joined blend's attempt row names B (`blend_joined_into`);
// a row without a join, and the flight recorder's copy of a joined one,
// carry no such member.
TEST(HistoryRecords, OnlyAJoinedAttemptRowNamesTheMotionItJoinedInto) {
  AttemptRecordFacts facts = Facts(Outcome::succeeded);
  facts.ended_by = link::P4AttemptEndedBy::target;
  const auto plain = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(plain));
  EXPECT_EQ(std::get<CanonicalValue>(plain).find_object_member("blend_joined_into"), nullptr);
  facts.blend_joined_into = "move_2";
  const auto joined = NodeAttemptRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(joined));
  EXPECT_EQ(At(std::get<CanonicalValue>(joined), "blend_joined_into"), CanonicalValue("move_2"));

  Recorder rig;
  rig.history.OpenRun(7U, {{"move_1", "motion.move_to_pose"}});
  const NodeAttempt identity{7U, "move_1", 1U};
  rig.history.AttemptStarted(identity);
  rig.clock.now += 100'000;
  AttemptRecordFacts finished;
  finished.attempt = identity;
  finished.node_id = "motion.move_to_pose";
  finished.outcome = Outcome::succeeded;
  finished.ended_by = link::P4AttemptEndedBy::target;
  finished.blend_joined_into = "move_2";
  rig.history.AttemptFinished(std::move(finished), false);
  rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 3U, std::nullopt});
  ASSERT_EQ(rig.sink.attempts.size(), 1U);
  EXPECT_EQ(At(rig.sink.attempts[0], "blend_joined_into"), CanonicalValue("move_2"));
  ASSERT_FALSE(rig.sink.records.empty());
  const CanonicalValue &saved = rig.sink.records.back();
  EXPECT_EQ(At(saved, "schema_version"), CanonicalValue("manyforge.program_flight_recorder.v1"));
  const auto &ring = At(saved, "attempts").as_array();
  ASSERT_EQ(ring.size(), 1U);
  EXPECT_EQ(ring[0].find_object_member("blend_joined_into"), nullptr);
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
  EXPECT_EQ(Members(At(record, "window")), (std::set<std::string>{"from_ns", "to_ns", "from_utc_ns", "to_utc_ns"}));
  EXPECT_EQ(Members(Nodes(record, 0U)),
            (std::set<std::string>{"node_instance_id", "node_id", "succeeded", "failed", "first_finished_ns",
                                   "last_finished_ns", "first_finished_utc_ns", "last_finished_utc_ns"}));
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
// (each with a 256-byte node instance id and 256 bytes of outside text)
// saved while a Program at its node bound (100,000 counted nodes,
// authoring_forest.py) ran every node fit the record bound and are not
// refused; the nodes go to the companion count records (196 parts).
TEST(HistoryRecords, AFlightRecorderAtTheProgramBoundFits) {
  FlightRecorderFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  // Identities at the schema's identity capacity (128 B, common.fbs).
  facts.trigger = FlightRecorderTrigger{"failure_pause", std::string(128U, 'n'), 200U, std::nullopt,
                                        std::string(128U, 'c')};
  facts.at_ns = 30;
  facts.at_utc_ns = kUtcAtZero + 30;
  for (std::uint64_t i = 1U; i <= kFlightRecorderAttempts; ++i) {
    AttemptRecordFacts attempt = Facts(Outcome::failed);
    attempt.attempt = NodeAttempt{7U, std::string(122U, 'n') + std::to_string(100000U + i), i};
    // The ring keeps each attempt's typed error whole.
    attempt.error = TypedError::Make("program_node_failed", ErrorReason::condition_false,
                                     {.external_text = std::string(256U, 'e')});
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

// F2: the record bounds are counted from the typed facts; the count is
// the stored canonical form's size, byte for byte, for every member form
// (errors with and without details, causes, scene identities,
// durations, escaped texts), and the count records split where the stored
// nodes' bytes say (the split rule of the builders before F2).
TEST(HistoryRecords, TheCountedBytesAreTheStoredFormsBytes) {
  FlightRecorderFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.trigger = FlightRecorderTrigger{"failure_pause", "move \"1\"", 2U, std::nullopt, "planning_failed"};
  facts.at_ns = 30;
  facts.at_utc_ns = kUtcAtZero + 30;
  const std::array<double, 5> durations{0.0, 0.001, 250.5, 1234567.125, 86400000.0};
  for (std::size_t i = 0U; i < durations.size(); ++i) {
    AttemptRecordFacts attempt = Facts(i % 2U == 0U ? Outcome::failed : Outcome::succeeded);
    attempt.attempt = NodeAttempt{7U, "node\t" + std::to_string(i), i + 1U};
    attempt.duration_ms = durations[i];
    attempt.started_at_utc_ns = i == 0U ? 0 : kUtcAtZero + static_cast<std::int64_t>(i) * 1'000;
    if (i % 2U == 0U)
      attempt.error = i == 2U ? StopFence(4)
                              : TypedError::Make("program_node_failed", ErrorReason::condition_false,
                                                 {.external_text = std::string(300U, 'm')});
    if (i == 1U) {
      attempt.ended_by = link::P4AttemptEndedBy::end_reached;
      attempt.scene_operation = "attach_carried_object";
    }
    facts.attempts.push_back(std::move(attempt));
  }
  AttemptRecordFacts caused = Facts(Outcome::stopped_by_earlier_failure);
  caused.attempt = NodeAttempt{7U, "after", 9U};
  caused.caused_by = NodeAttempt{7U, "node\t0", 1U};
  facts.attempts.push_back(std::move(caused));
  facts.overwritten = 12U;
  facts.counts = Window(3U);
  facts.counts_parts = 1U;
  const auto stored = FlightRecorderRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(stored)) << std::get<std::string>(stored);
  EXPECT_EQ(FlightRecorderBytes(facts), content_identity::canonical_json(std::get<CanonicalValue>(stored)).size());
  facts.trigger = FlightRecorderTrigger{"stop", std::nullopt, std::nullopt, 5U, std::nullopt};
  facts.at_utc_ns = 30;
  facts.counts.from_utc_ns = 10;
  facts.counts.to_utc_ns = 20;
  facts.attempts.clear();
  const auto empty = FlightRecorderRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(empty));
  EXPECT_EQ(FlightRecorderBytes(facts), content_identity::canonical_json(std::get<CanonicalValue>(empty)).size());

  // Long identities with escaped characters: the parts are cut by the
  // stored bytes, not by the 512 nodes.
  NodeCountsFacts window = Window(2000U);
  for (auto &node : window.nodes)
    node.node_instance_id = std::string(120U, '\\') + std::string(130U, 'n') + node.node_instance_id;
  auto parts = NodeCountsRecords(window);
  ASSERT_TRUE(std::holds_alternative<std::vector<CanonicalValue>>(parts));
  const auto &records = std::get<std::vector<CanonicalValue>>(parts);
  constexpr std::size_t kNodeBytes = kMaximumProgramRecordBytes - 4U * 1024U;
  std::size_t next = 0U;
  for (const auto &record : records) {
    EXPECT_LE(content_identity::canonical_json(record).size(), kMaximumProgramRecordBytes);
    const auto &nodes = At(record, "nodes").as_array();
    ASSERT_FALSE(nodes.empty());
    std::size_t bytes = 0U;
    for (const auto &node : nodes)
      bytes += content_identity::canonical_json(node).size() + 1U;
    EXPECT_LE(bytes, kNodeBytes);
    next += nodes.size();
    if (next < window.nodes.size() && nodes.size() < kNodeCountsPerRecord) {
      // The next node would not have fit (the split is where the bytes say).
      NodeCountsFacts single = window;
      single.nodes = {window.nodes[next]};
      const auto alone = NodeCountsRecords(single);
      ASSERT_TRUE(std::holds_alternative<std::vector<CanonicalValue>>(alone));
      const std::size_t size =
          content_identity::canonical_json(At(std::get<std::vector<CanonicalValue>>(alone)[0], "nodes").as_array()[0])
              .size() +
          1U;
      EXPECT_GT(bytes + size, kNodeBytes);
    }
  }
  EXPECT_EQ(next, window.nodes.size());
  EXPECT_GT(records.size(), 2000U / kNodeCountsPerRecord + 1U);
}

TEST(HistoryRecords, FlightRecorderFormat) {
  FlightRecorderFacts facts;
  facts.application_start_id = kStartId;
  facts.program_run_id = 7U;
  facts.trigger = FlightRecorderTrigger{"halt", std::nullopt, std::nullopt, 3U, std::nullopt};
  facts.at_ns = 30;
  facts.at_utc_ns = kUtcAtZero + 30;
  facts.attempts.push_back(Facts(Outcome::succeeded));
  facts.attempts[0].attempt.program_run_id = 7U;
  facts.counts = Window(1U);
  facts.counts_parts = 1U;
  auto built = FlightRecorderRecord(facts);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(built));
  const CanonicalValue &record = std::get<CanonicalValue>(built);
  EXPECT_EQ(Members(record), (std::set<std::string>{"schema_version", "application_start_id", "program_run_id",
                                                    "trigger", "attempts", "overwritten", "counts"}));
  EXPECT_EQ(Members(At(record, "trigger")),
            (std::set<std::string>{"kind", "at_ns", "at_utc_ns", "node_instance_id", "node_attempt_id",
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
  rig.Attempt("set_1", "", Outcome::succeeded, true);  // its row, refused
  rig.Attempt("set_1", "", Outcome::succeeded, true);  // OD-673: none recorded yet, so a row again
  rig.history.SaveFlightRecorder(7U, FlightRecorderTrigger{"stop", std::nullopt, std::nullopt, 4U, std::nullopt});
  EXPECT_TRUE(rig.sink.records.empty());
  EXPECT_TRUE(rig.sink.attempts.empty());
  EXPECT_EQ(rig.history.refused(), 3U);  // both rows and the flight recorder (nothing counted)
  ASSERT_EQ(rig.log.lines.size(), 3U);
  EXPECT_NE(rig.log.lines[2].find("flight recorder dropped"), std::string::npos);
}

}  // namespace
}  // namespace manyforge::program_engine
