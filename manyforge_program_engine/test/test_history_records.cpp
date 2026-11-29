// S2.5: the entries of `manyforge.program_node_attempt_batch.v4` the engine
// sends on P4 (contract §7). Reference: models.py ProgramNodeAttemptFacts and
// ProgramRunEventFacts (the v2 shapes the Headless route checked), and the
// kept test_diagnostics.py `program_run_event_is_stamped_at_production`.

#include "manyforge_program_engine/history_records.hpp"

#include <gtest/gtest.h>

#include <string>
#include <variant>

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

}  // namespace
}  // namespace manyforge::program_engine
