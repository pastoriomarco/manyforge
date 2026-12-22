// S2.2: the records writer (OD-419): History records on P4 and log lines on
// one ordinary thread, one bounded hand-off with counted drops. Reference:
// diagnostics.py (ProgramNodeAttemptPublisher), S2.1's log-writer bound.
// The runner's forensic captures (ProgramDiagnosticPublisher) are gone
// (OD-455).
//
// P4 is typed (OD-470 (p), (j)): each record travels as its `P4Frame{record}`
// and reads back, through the Manager's canonical writer
// (schema_json::ToCanonicalValue, as ProgramRecordEvents stores it), as the
// very record the engine handed over: the stored History bytes stay today's
// (OD-470 (be) 107). The records below have the exact shapes
// history_records.cpp and RecordsWriter::Deliver write; F2 (OD-496): they
// are handed over as typed facts (a batch's entries) or encoded frames (a
// standalone record) and read back as these stored forms.
//
// The writer thread is held or released by latches the test owns; waits
// for its progress are bounded condition waits, never sleeps.

#include "manyforge_program_engine/records_writer.hpp"

#include "history_capture_support.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;
constexpr auto kBound = std::chrono::seconds(5);

/// A latch the writer may be held on.
class Gate {
 public:
  void Hold() {
    std::unique_lock lock(mutex_);
    ++waiting_;
    changed_.notify_all();
    changed_.wait(lock, [this] { return open_; });
  }
  void Open() {
    const std::lock_guard lock(mutex_);
    open_ = true;
    changed_.notify_all();
  }
  bool AwaitHeld() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kBound, [this] { return waiting_ > 0; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  int waiting_{0};
  bool open_{false};
};

class RecordingChannel final : public RecordsChannel {
 public:
  bool Send(const std::string_view frame) override {
    if (gate != nullptr)
      gate->Hold();
    const std::lock_guard lock(mutex);
    frames.emplace_back(frame);
    changed.notify_all();
    return deliver;
  }
  bool AwaitFrames(const std::size_t count) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, kBound, [&] { return frames.size() >= count; });
  }
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::string> frames;
  Gate *gate{nullptr};
  bool deliver{true};
};

struct Lines {
  void operator()(core::LogSeverity, const std::string_view text, std::string_view) {
    if (gate != nullptr)
      gate->Hold();
    const std::lock_guard lock(mutex);
    written.emplace_back(text);
  }
  std::mutex mutex;
  std::vector<std::string> written;
  Gate *gate{nullptr};
};

LogLineWriter Into(Lines &lines) {
  return [&lines](const core::LogSeverity severity, const std::string_view text,
                  const std::string_view code) { lines(severity, text, code); };
}

UtcClock FixedUtc() {
  return [] { return std::int64_t{1'700'000'000'000'000'000}; };
}

CanonicalValue S(const std::string &text) { return CanonicalValue(text); }
CanonicalValue N(const double value) { return CanonicalValue(value); }

const link::P4Frame *Verified(const std::string &message) { return history_test::VerifiedP4(message); }
CanonicalValue Record(const std::string &message) { return history_test::StoredRecord(message); }

constexpr std::int64_t kUtc = 1'700'000'000'000'000'000;
constexpr std::uint64_t kErrorWriterEpoch = 9'007'199'254'740'993ULL;

CanonicalValue ErrorReference(const std::int64_t sequence) {
  return CanonicalValue(Object{{"writer_epoch", S("9007199254740993")}, {"sequence", N(static_cast<double>(sequence))}});
}

TypedError ReferencedError(link::LinkErrorIn error, const std::uint64_t sequence) {
  link::ErrorReferenceIn reference;
  reference.writer_epoch = kErrorWriterEpoch;
  reference.sequence = sequence;
  error.reference = &reference;
  return TypedError::Encode(error);
}

std::string Json(const CanonicalValue &value) { return content_identity::canonical_json(value); }

/// One batch attempt entry (history_records.cpp NodeAttemptRecord).
CanonicalValue Attempt(const int n, const std::string &outcome = "succeeded",
                       CanonicalValue error = CanonicalValue(), CanonicalValue caused_by = CanonicalValue(),
                       CanonicalValue ended_by = CanonicalValue()) {
  return CanonicalValue(Object{
      {"program_run_id", N(7)},
      {"node_instance_id", S("pick/approach")},
      {"node_id", S("motion.move_to_pose")},
      {"node_attempt_id", N(n)},
      {"started_at_utc_ns", S("1700000000000000000")},
      {"finished_at_ns", S("123456789012")},
      {"finished_at_utc_ns", S("1700000000250000000")},
      {"duration_ms", N(250.5)},
      {"outcome", S(outcome)},
      {"error", std::move(error)},
      {"scene_operation", CanonicalValue()},
      {"scene_resource_id", CanonicalValue()},
      {"caused_by", std::move(caused_by)},
      {"ended_by", std::move(ended_by)},
      // OD-505 (71): the deciding F4; these attempts have none.
      {"assessment", CanonicalValue()},
  });
}

/// Every attempt form: its error (the LinkError, OD-511 (c)) with and
/// without details, caused_by, ended_by.
std::vector<CanonicalValue> Attempts() {
  return {
      Attempt(1, "succeeded", CanonicalValue(), CanonicalValue(), S("target")),
      Attempt(2, "failed",
              CanonicalValue(Object{{"code", S("program_node_stop_fence_active")},
                                    {"details", CanonicalValue(Object{{"by", CanonicalValue()}, {"hold_revision", N(2)}})},
                                    {"producer", S(std::string(kEngineProducer))},
                                    {"reference", ErrorReference(1)},
                                    {"reason", S("held_before_admission")}})),
      Attempt(3, "stopped_by_earlier_failure", CanonicalValue(),
              CanonicalValue(Object{{"node_instance_id", S("pick/approach")}, {"node_attempt_id", N(2)}})),
      Attempt(4, "not_started",
              CanonicalValue(Object{{"code", S("run_stopped")},
                                    {"details", CanonicalValue(Object{})},
                                    {"producer", S(std::string(kEngineProducer))},
                                    {"reference", ErrorReference(2)}})),
  };
}

/// The facts of Attempt(n) (the writer stamps nothing; the times are given).
AttemptRecordFacts AttemptFacts(const std::uint64_t n, const link::P4AttemptOutcome outcome) {
  AttemptRecordFacts facts;
  facts.attempt = NodeAttempt{7U, "pick/approach", n};
  facts.node_id = "motion.move_to_pose";
  facts.started_at_utc_ns = kUtc;
  facts.finished_at_ns = 123456789012;
  facts.finished_at_utc_ns = kUtc + 250'000'000;
  facts.duration_ms = 250.5;
  facts.outcome = outcome;
  return facts;
}
AttemptRecordFacts AttemptFacts(const std::uint64_t n) { return AttemptFacts(n, link::P4AttemptOutcome::succeeded); }

/// The facts of Attempts(), in order.
std::vector<AttemptRecordFacts> AttemptsFacts() {
  using Outcome = link::P4AttemptOutcome;
  std::vector<AttemptRecordFacts> out;
  out.push_back(AttemptFacts(1U));
  out.back().ended_by = link::P4AttemptEndedBy::target;
  out.push_back(AttemptFacts(2U, Outcome::failed));
  link::ErrorDetailsPreemptionIn fence;
  fence.hold_revision = 2;
  out.back().error =
      ReferencedError(TypedError::In("program_node_stop_fence_active", ErrorReason::held_before_admission, fence), 1U);
  out.push_back(AttemptFacts(3U, Outcome::stopped_by_earlier_failure));
  out.back().caused_by = NodeAttempt{7U, "pick/approach", 2U};
  out.push_back(AttemptFacts(4U, Outcome::not_started));
  out.back().error = ReferencedError(engine_link::CodeError("run_stopped", std::nullopt, ""), 2U);
  return out;
}

/// One run event (history_records.cpp RunEventRecord).
CanonicalValue RunEvent(const std::string &event, const std::string &outcome, CanonicalValue error, Object facts) {
  return CanonicalValue(Object{
      {"program_run_id", N(7)},
      {"event", S(event)},
      {"outcome", S(outcome)},
      {"occurred_at_ns", S("123000000000")},
      {"occurred_at_utc_ns", S("1700000000000000000")},
      {"error", std::move(error)},
      {"facts", CanonicalValue(std::move(facts))},
  });
}

/// The run's start and end (cycle_owner.cpp) and audit events (RunOwner::Audit).
std::vector<CanonicalValue> RunEvents() {
  return {
      RunEvent("program_run_started", "started", CanonicalValue(),
               Object{{"scenario_id", S("bin-pick")}, {"program_revision", S("rev-1")},
                      {"applied_record_digest", S("sha256:00")}, {"program_binding_id", S("binding-1")},
                      {"request_key", S("key-1")}, {"source_label", S("operator")}}),
      RunEvent("program_run_finished", "failed",
               CanonicalValue(Object{{"code", S("program_tree_failed")},
                                     {"details", CanonicalValue(Object{})},  // a LinkError (OD-511)
                                     {"producer", S(std::string(kEngineProducer))},
                                     {"reference", ErrorReference(3)}}),
               Object{{"run_revision", N(12)}, {"end_reason", S("failed")}, {"node_instance_id", S("pick/approach")}}),
      RunEvent("program_run_finished", "stopped", CanonicalValue(), Object{{"run_revision", N(13)}}),
      RunEvent("halt_resumed", "recorded", CanonicalValue(),
               Object{{"event_revision", N(4)}, {"reason", CanonicalValue()}}),
      RunEvent("program_node_retry", "recorded", CanonicalValue(),
               Object{{"event_revision", N(5)}, {"node_instance_id", S("pick/approach")}, {"retry_count", N(1)}}),
  };
}

CanonicalValue Window() {
  return CanonicalValue(Object{{"from_ns", S("100")},
                               {"to_ns", S("200")},
                               {"from_utc_ns", S("1700000000000000000")},
                               {"to_utc_ns", S("1700000001000000000")}});
}
CanonicalValue Totals() { return CanonicalValue(Object{{"succeeded", N(5)}, {"failed", N(1)}}); }

/// history_records.cpp NodeCountsRecords.
CanonicalValue NodeCounts() {
  return CanonicalValue(Object{
      {"schema_version", S("manyforge.program_node_counts.v1")},
      {"application_start_id", S("0123456789abcdef")},
      {"program_run_id", N(7)},
      {"reason", S("run_end")},
      {"part", N(1)},
      {"parts", N(1)},
      {"window", Window()},
      {"nodes", CanonicalValue(Array{CanonicalValue(Object{{"node_instance_id", S("count/a")},
                                                           {"node_id", S("logic.set_value")},
                                                           {"succeeded", N(5)},
                                                           {"failed", N(1)},
                                                           {"first_finished_ns", S("110")},
                                                           {"last_finished_ns", S("190")},
                                                           {"first_finished_utc_ns", S("1700000000000000000")},
                                                           {"last_finished_utc_ns", S("1700000001000000000")}})})},
      {"totals", Totals()},
  });
}

/// history_records.cpp FlightRecorderRecord.
CanonicalValue FlightRecorder() {
  Array attempts;
  for (auto &attempt : Attempts())
    attempts.push_back(std::move(attempt));
  return CanonicalValue(Object{
      {"schema_version", S("manyforge.program_flight_recorder.v1")},
      {"application_start_id", S("0123456789abcdef")},
      {"program_run_id", N(7)},
      {"trigger", CanonicalValue(Object{{"kind", S("stop")},
                                        {"at_ns", S("300")},
                                        {"at_utc_ns", S("1700000002000000000")},
                                        {"node_instance_id", S("pick/approach")},
                                        {"node_attempt_id", N(2)},
                                        {"stop_event_id", CanonicalValue()},
                                        {"code", CanonicalValue()}})},
      {"attempts", CanonicalValue(std::move(attempts))},
      {"overwritten", N(0)},
      {"counts", CanonicalValue(Object{{"window", Window()}, {"totals", Totals()}, {"parts", N(1)}})},
  });
}

RunTextSizesFacts RunTextSizesFactsOf() {
  RunTextSizesFacts facts;
  facts.application_start_id = "0123456789abcdef";
  facts.program_run_id = 7U;
  facts.at_ns = 400;
  facts.at_utc_ns = kUtc + 3'000'000'000;
  facts.sizes = {{"label", 4096U}, {"names", 0U}};
  return facts;
}

CanonicalValue RunTextSizes() {
  return CanonicalValue(Object{
      {"schema_version", S("manyforge.program_run_text_sizes.v1")},
      {"application_start_id", S("0123456789abcdef")},
      {"program_run_id", N(7)},
      {"at_ns", S("400")},
      {"at_utc_ns", S("1700000003000000000")},
      {"sizes", CanonicalValue(Array{CanonicalValue(Object{{"key", S("label")}, {"bytes", N(4096)}}),
                                     CanonicalValue(Object{{"key", S("names")}, {"bytes", N(0)}})})},
  });
}

/// history_records.cpp ResetOutcomeRecord, succeeded (with its reloaded
/// scene) or failed (with its error).
CanonicalValue ResetOutcome(const bool failed, const std::string &outcome = {}) {
  const CanonicalValue none;
  Object out{
      {"schema_version", S("manyforge.program_reset_outcome.v1")},
      {"outcome", S(!outcome.empty() ? outcome : failed ? "failed" : "succeeded")},
      {"reset", CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(true)},
                                      {"reset_robot_position", CanonicalValue(false)},
                                      {"reset_stored_values", CanonicalValue(false)},
                                      {"program_run_id", failed ? none : N(7)},
                                      {"program_revision", failed ? none : S("rev-1")},
                                      {"applied_record_digest", failed ? none : S("sha256:00")},
                                      {"scene_revision_id", failed ? none : N(3)},
                                      {"scene_content_hash", failed ? none : S("sha256:11")},
                                      {"cause_code", failed ? S("scene_reload_failed") : none}})},
  };
  if (failed)
    out.emplace_back("error", CanonicalValue(Object{{"code", S("scene_reload_failed")},
                                                    {"details", CanonicalValue(Object{})},
                                                    {"producer", S(std::string(kEngineProducer))},
                                                    {"reference", ErrorReference(4)}}));
  return CanonicalValue(std::move(out));
}

/// The facts of RunEvents(), in order.
std::vector<RunEventFacts> RunEventsFacts() {
  using O = link::P4RunEventOutcome;
  const auto event = [](const O outcome) {
    RunEventFacts facts;
    facts.program_run_id = 7U;
    facts.outcome = outcome;
    facts.occurred_at_ns = 123000000000;
    facts.occurred_at_utc_ns = kUtc;
    return facts;
  };
  std::vector<RunEventFacts> out;
  out.push_back(event(O::started));
  out.back().facts = RunStartedFacts{"bin-pick", "rev-1", "sha256:00", "binding-1", "key-1", "operator"};
  out.push_back(event(O::failed));
  out.back().error = ReferencedError(engine_link::CodeError("program_tree_failed", std::nullopt, ""), 3U);
  RunFinishedFacts failed;
  failed.run_revision = 12U;
  failed.end_reason = link::P4RunEndReason::failed;
  failed.node_instance_id = "pick/approach";
  out.back().facts = failed;
  out.push_back(event(O::stopped));
  RunFinishedFacts stopped;
  stopped.run_revision = 13U;
  out.back().facts = stopped;
  out.push_back(event(O::recorded));
  out.back().facts = AuditEvent{4U, AuditEvent::HaltResumed{}};
  out.push_back(event(O::recorded));
  out.back().facts = AuditEvent{5U, AuditEvent::NodeRetry{"pick/approach", 1U}};
  return out;
}

NodeCountsFacts NodeCountsFactsOf() {
  NodeCountsFacts facts;
  facts.application_start_id = "0123456789abcdef";
  facts.program_run_id = 7U;
  facts.reason = "run_end";
  facts.from_ns = 100;
  facts.to_ns = 200;
  facts.from_utc_ns = kUtc;
  facts.to_utc_ns = kUtc + 1'000'000'000;
  NodeCountFacts node;
  node.node_instance_id = "count/a";
  node.node_id = "logic.set_value";
  node.succeeded = 5U;
  node.failed = 1U;
  node.first_finished_ns = 110;
  node.last_finished_ns = 190;
  node.first_finished_utc_ns = kUtc;
  node.last_finished_utc_ns = kUtc + 1'000'000'000;
  facts.nodes.push_back(node);
  return facts;
}

FlightRecorderFacts FlightRecorderFactsOf() {
  FlightRecorderFacts facts;
  facts.application_start_id = "0123456789abcdef";
  facts.program_run_id = 7U;
  facts.trigger = FlightRecorderTrigger{"stop", "pick/approach", 2U, std::nullopt, std::nullopt};
  facts.at_ns = 300;
  facts.at_utc_ns = kUtc + 2'000'000'000;
  facts.attempts = AttemptsFacts();
  facts.counts = NodeCountsFactsOf();
  facts.counts_parts = 1U;
  return facts;
}

ResetOutcomeFacts ResetOutcomeFactsOf(const bool failed) {
  ResetOutcomeFacts facts;
  facts.outcome = failed ? "failed" : "succeeded";
  facts.reload_initial_scene = true;
  if (failed) {
    facts.error = ReferencedError(engine_link::CodeError("scene_reload_failed", std::nullopt, ""), 4U);
    facts.cause_code = "scene_reload_failed";
  } else {
    facts.program_run_id = 7U;
    facts.program_revision = "rev-1";
    facts.applied_record_digest = "sha256:00";
    facts.scene_revision_id = 3U;
    facts.scene_content_hash = "sha256:11";
  }
  return facts;
}

/// A standalone record's frame, as HistoryRecorder submits it.
std::string Frame(const std::span<const std::uint8_t> frame) {
  EXPECT_FALSE(frame.empty());
  return std::string(reinterpret_cast<const char *>(frame.data()), frame.size());
}
std::span<const std::uint8_t> Bytes(const std::string &frame) {
  return {reinterpret_cast<const std::uint8_t *>(frame.data()), frame.size()};
}

TEST(RecordsWriter, TheHelloIsTheEnginesOfP4sSchemaVersion) {
  const std::string message = EncodeP4Hello("0123456789abcdef");
  const link::P4Frame *frame = Verified(message);
  ASSERT_NE(frame, nullptr);
  const link::Hello *hello = frame->message_as_hello();
  ASSERT_NE(hello, nullptr);
  EXPECT_EQ(hello->role(), link::Role::program_runner);
  EXPECT_EQ(hello->schema_version(), link::catalog::kP4FrameSchemaVersion);
  EXPECT_EQ(hello->application_start_id()->str(), "0123456789abcdef");
}

TEST(RecordsWriter, EveryRecordKindTravelsTypedAndReadsBackAsTheRecordHandedOver) {
  RecordingChannel channel;
  Lines lines;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc());
  const std::vector<CanonicalValue> attempts = Attempts();
  const std::vector<CanonicalValue> events = RunEvents();
  const std::vector<CanonicalValue> standalone{NodeCounts(), FlightRecorder(), ResetOutcome(false),
                                               ResetOutcome(true), RunTextSizes()};
  HistoryEncoder encoder;
  const std::vector<std::string> frames{
      Frame(encoder.NodeCounts(NodeCountsFactsOf(), NodeCountsPart{0U, 1U}, 1U, 1U)),
      Frame(encoder.FlightRecorder(FlightRecorderFactsOf())), Frame(encoder.ResetOutcome(ResetOutcomeFactsOf(false))),
      Frame(encoder.ResetOutcome(ResetOutcomeFactsOf(true))), Frame(encoder.RunTextSizes(RunTextSizesFactsOf()))};
  for (const auto &attempt : AttemptsFacts())
    writer.SubmitAttempt(attempt);
  for (auto &event : RunEventsFacts())
    writer.SubmitRunEvent(std::move(event));
  for (const auto &frame : frames)
    writer.SubmitRecord(Bytes(frame));
  // The batches (as many as the writer takes) carry every attempt and run
  // event in submission order; each standalone record has its own frame.
  Array got_attempts;
  Array got_events;
  std::vector<CanonicalValue> got_standalone;
  for (std::size_t seen = 0U; got_attempts.size() + got_events.size() < attempts.size() + events.size() ||
                              got_standalone.size() < standalone.size();) {
    ASSERT_TRUE(channel.AwaitFrames(seen + 1U));
    const std::lock_guard lock(channel.mutex);
    for (; seen < channel.frames.size(); ++seen) {
      const CanonicalValue record = Record(channel.frames[seen]);
      ASSERT_TRUE(record.is_object());
      if (*record.find_object_member("schema_version") != S(std::string(kNodeAttemptBatchSchema))) {
        got_standalone.push_back(record);
        continue;
      }
      EXPECT_EQ(*record.find_object_member("application_start_id"), S("0123456789abcdef"));
      EXPECT_TRUE(record.find_object_member("lost_since_last_batch")->is_null());
      for (const auto &entry : record.find_object_member("attempts")->as_array())
        got_attempts.push_back(entry);
      for (const auto &entry : record.find_object_member("run_events")->as_array())
        got_events.push_back(entry);
    }
  }
  ASSERT_EQ(got_attempts.size(), attempts.size());
  for (std::size_t i = 0U; i < attempts.size(); ++i)
    EXPECT_EQ(Json(got_attempts[i]), Json(attempts[i]));
  ASSERT_EQ(got_events.size(), events.size());
  for (std::size_t i = 0U; i < events.size(); ++i)
    EXPECT_EQ(Json(got_events[i]), Json(events[i]));
  ASSERT_EQ(got_standalone.size(), standalone.size());
  for (std::size_t i = 0U; i < standalone.size(); ++i)
    EXPECT_EQ(Json(got_standalone[i]), Json(standalone[i]));
  EXPECT_EQ(writer.RecordHealth().lost_count, 0U);
  EXPECT_EQ(writer.AttemptHealth().lost_count, 0U);
}

TEST(RecordsWriter, ARecordTheSchemaHasNoFormForIsLostAndCountedAsAnUnencodableOne) {
  RecordingChannel channel;
  Lines lines;
  RecordsLimits limits;
  limits.attempt_batch = 1U;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc(), limits);
  // An audit event P4's form cannot hold (a reason over its `text`
  // capacity): its batch is lost and counted.
  RunEventFacts wrong = RunEventsFacts()[3];
  wrong.facts = AuditEvent{4U, AuditEvent::HaltResumed{std::string(300U, 'r')}};
  writer.SubmitRunEvent(std::move(wrong));
  writer.SubmitAttempt(AttemptFacts(1U));  // Fits, and is sent.
  ASSERT_TRUE(channel.AwaitFrames(1U));
  {
    const std::lock_guard lock(channel.mutex);
    ASSERT_EQ(channel.frames.size(), 1U);
    EXPECT_EQ(Json(Record(channel.frames[0]).find_object_member("attempts")->as_array().at(0)), Json(Attempt(1)));
  }
  ASSERT_TRUE(history_test::AwaitAttemptsSent(writer, 1U));
  const DeliveryHealth health = writer.AttemptHealth();
  EXPECT_EQ(health.lost_count, 1U);
  EXPECT_EQ(health.sent_count, 1U);
}

TEST(RecordsWriter, ASubmitterNeverWaitsForAStalledChannelAndAFullQueueCountsItsDrops) {
  Gate gate;
  RecordingChannel channel;
  channel.gate = &gate;
  Lines lines;
  RecordsLimits limits;
  limits.attempt_capacity = 4U;
  limits.attempt_batch = 1U;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc(), limits);
  writer.SubmitAttempt(AttemptFacts(1U));
  ASSERT_TRUE(gate.AwaitHeld());  // The writer is stuck in Send.
  for (std::uint64_t i = 2U; i <= 11U; ++i)
    writer.SubmitAttempt(AttemptFacts(i));  // Each returns at once.
  const DeliveryHealth health = writer.AttemptHealth();
  EXPECT_EQ(health.enqueued_count, 4U);
  EXPECT_EQ(health.lost_count, 6U);
  EXPECT_TRUE(health.delivery_failed);
  gate.Open();
  ASSERT_TRUE(channel.AwaitFrames(2U));
  // The next batch carries the losses since the last delivered one.
  const std::lock_guard lock(channel.mutex);
  const CanonicalValue second = Record(channel.frames[1]);
  const auto *loss = second.find_object_member("lost_since_last_batch");
  ASSERT_TRUE(loss->is_object());
  EXPECT_EQ(*loss->find_object_member("count"), N(6));
  EXPECT_EQ(*loss->find_object_member("first_lost_utc_ns"), S("1700000000000000000"));
}

TEST(RecordsWriter, WithoutAChannelRecordsAreLostAndTheEpisodeIsNoticedAtMostOnce) {
  Lines lines;
  {
    RecordsWriter writer("0123456789abcdef", nullptr, Into(lines), FixedUtc());
    writer.SubmitAttempt(AttemptFacts(1U));
    writer.SubmitAttempt(AttemptFacts(2U));
  }
  // At shutdown what is queued is lost too; the losses are counted either way.
  const std::lock_guard lock(lines.mutex);
  std::size_t notices = 0U;
  for (const auto &line : lines.written)
    notices += line.find("node-attempt delivery unavailable") != std::string::npos;
  EXPECT_LE(notices, 1U);
}

TEST(RecordsWriter, AFrameOverTheP4BoundIsLostAndCounted) {
  RecordingChannel channel;
  Lines lines;
  RecordsLimits limits;
  limits.frame_bytes = 1024U;
  limits.attempt_batch = 1U;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc(), limits);
  AttemptRecordFacts large = AttemptFacts(1U, link::P4AttemptOutcome::failed);
  // Outside text within the error's ceiling (link::kExternalTextBytes), the
  // entry over the frame's.
  const std::string said(1000U, 'x');
  ErrorParts parts;
  parts.external_text = said;
  large.error = TypedError::Make("motion_execution_failed", std::nullopt, parts);
  ASSERT_NE(large.error->external_text(), nullptr);
  ASSERT_EQ(large.error->external_text()->text()->size(), 1000U);
  writer.SubmitAttempt(large);
  writer.SubmitAttempt(AttemptFacts(2U));  // Fits, and carries the loss.
  ASSERT_TRUE(channel.AwaitFrames(1U));
  EXPECT_GE(writer.AttemptHealth().lost_count, 1U);
  const std::lock_guard lock(channel.mutex);
  for (const auto &frame : channel.frames)
    EXPECT_LE(frame.size(), 1024U);
}

TEST(RecordsWriter, LogLinesAreBoundedAndTheDropCountRidesOnTheNextLineWritten) {
  Gate gate;
  Lines lines;
  lines.gate = &gate;
  RecordsLimits limits;
  limits.log_line_capacity = 3U;
  {
    RecordsWriter writer("0123456789abcdef", nullptr, Into(lines), FixedUtc(), limits);
    writer.Warning("program_ticks_late", "first");
    ASSERT_TRUE(gate.AwaitHeld());  // The writer is writing the first line.
    for (int i = 0; i < 8; ++i)
      writer.Warning("program_ticks_late", "line " + std::to_string(i));
    EXPECT_EQ(writer.dropped_log_lines(), 5U);
    gate.Open();
  }  // Queued lines are written at shutdown.
  const std::lock_guard lock(lines.mutex);
  ASSERT_EQ(lines.written.size(), 4U);
  EXPECT_EQ(lines.written[1], "line 0 dropped_lines=5");
}

}  // namespace
}  // namespace manyforge::program_engine::test
