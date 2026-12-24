// S2.5: the records writer's delivery cases of the kept
// manyforge_program_runner/tests/test_diagnostics.py that S2.2's
// test_records_writer.cpp does not cover. Not ported:
// `thread_start_failure_cannot_fail_program_transition` (a C++ writer thread
// that cannot start is not a reachable failure we engineer for: no OOM
// engineering). Waits for the writer are bounded condition waits. Each
// frame is a typed `P4Frame{record}` (OD-470 (p)), read back as the Manager
// stores it (test_records_writer.cpp covers every record kind).

#include "manyforge_program_engine/records_writer.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_generated.h>
#include <manyforge_link_schema/schema_json.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;
constexpr auto kBound = std::chrono::seconds(5);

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

class Channel final : public RecordsChannel {
 public:
  bool Send(const std::string_view frame) override {
    if (gate != nullptr)
      gate->Hold();
    const std::lock_guard lock(mutex);
    frames.emplace_back(frame);
    changed.notify_all();
    const bool delivered = failures == 0;
    if (failures > 0)
      --failures;
    return delivered;
  }
  void EndWaits() noexcept override {
    if (gate != nullptr)
      gate->Open();
  }
  bool AwaitFrames(const std::size_t count) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, kBound, [&] { return frames.size() >= count; });
  }
  CanonicalValue Record(const std::size_t index) {
    const std::lock_guard lock(mutex);
    const std::string &message = frames.at(index);
    const auto *data = reinterpret_cast<const std::uint8_t *>(message.data());
    flatbuffers::Verifier::Options options;
    options.max_depth = link::catalog::kP4FrameVerifierMaxDepth;
    options.max_tables = link::catalog::kP4FrameVerifierMaxTables;
    flatbuffers::Verifier verifier(data, message.size(), options);
    EXPECT_TRUE(link::VerifyP4FrameBuffer(verifier));
    const link::P4RecordFrame *record = link::GetP4Frame(data)->message_as_record();
    EXPECT_NE(record, nullptr);
    return *link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(record),
                                                link::schema_json::TableIndex("P4RecordFrame"))
                .find_object_member("record");
  }
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::string> frames;
  Gate *gate{nullptr};
  int failures{0};
};

LogLineWriter Quiet() {
  return [](core::LogSeverity, std::string_view, std::string_view) {};
}
UtcClock Utc() {
  return [] { return std::int64_t{1'700'000'000'000'000'000}; };
}
/// One finished attempt's facts (the batch entry of history_records.cpp).
AttemptRecordFacts Attempt(const int n) {
  AttemptRecordFacts facts;
  facts.attempt = NodeAttempt{7U, "pick/approach", static_cast<std::uint64_t>(n)};
  facts.node_id = "motion.move_to_pose";
  facts.started_at_utc_ns = 1'700'000'000'000'000'000;
  facts.finished_at_ns = 123456789012;
  facts.finished_at_utc_ns = 1'700'000'000'250'000'000;
  facts.duration_ms = 250.5;
  facts.outcome = link::P4AttemptOutcome::succeeded;
  return facts;
}

TEST(RecordsDelivery, AttemptsLostByAFailedSendAreCountedAndGoWithTheNextBatch) {
  Channel channel;
  channel.failures = 1;
  RecordsLimits limits;
  limits.attempt_batch = 1U;
  RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc(), limits);
  writer.SubmitAttempt(Attempt(1));
  ASSERT_TRUE(channel.AwaitFrames(1U));
  writer.SubmitAttempt(Attempt(2));
  ASSERT_TRUE(channel.AwaitFrames(2U));
  const CanonicalValue second = channel.Record(1);
  EXPECT_EQ(*second.find_object_member("lost_since_last_batch")->find_object_member("count"),
            CanonicalValue(1.0));
  EXPECT_EQ(writer.AttemptHealth().lost_count, 1U);
}

// A standalone record that was lost is reported too, with the next record that
// goes through even when no batch follows.
TEST(RecordsDelivery, ALostStandaloneRecordIsReportedAfterTheNextOneThatGoesThrough) {
  Channel channel;
  channel.failures = 1;
  RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc());
  HistoryEncoder encoder;
  CommandFinishedFacts facts;
  facts.command = "stored_values_save";
  const auto frame = encoder.CommandFinished(facts);
  ASSERT_FALSE(frame.empty());
  writer.SubmitRecord(frame);
  ASSERT_TRUE(channel.AwaitFrames(1U));
  writer.SubmitRecord(frame);
  ASSERT_TRUE(channel.AwaitFrames(3U));
  const CanonicalValue report = channel.Record(2);
  EXPECT_EQ(*report.find_object_member("lost_since_last_batch")->find_object_member("count"), CanonicalValue(1.0));
  EXPECT_TRUE(report.find_object_member("attempts")->as_array().empty());
  // Reported once.
  writer.SubmitRecord(frame);
  writer.SubmitAttempt(Attempt(1));
  ASSERT_TRUE(channel.AwaitFrames(5U));
  std::size_t reports = 0U;
  for (std::size_t i = 0U; i < 5U; ++i)
    if (const CanonicalValue record = channel.Record(i);
        const auto *loss = record.find_object_member("lost_since_last_batch"))
      reports += loss->is_object();
  EXPECT_EQ(reports, 1U);
}

// Records their producer could not make are reported without any other record.
TEST(RecordsDelivery, RecordsNeverMadeAreReportedOnTheirOwn) {
  Channel channel;
  RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc());
  writer.CountLost(3U);
  ASSERT_TRUE(channel.AwaitFrames(1U));
  EXPECT_EQ(*channel.Record(0).find_object_member("lost_since_last_batch")->find_object_member("count"),
            CanonicalValue(3.0));
}

// The engine's end: what is queued goes out as far as the channel takes it.
TEST(RecordsDelivery, CloseEndsTheChannelsWaitsAndSendsWhatIsQueued) {
  Gate gate;
  Channel channel;
  channel.gate = &gate;
  RecordsLimits limits;
  limits.attempt_batch = 1U;
  HistoryEncoder encoder;
  CommandFinishedFacts facts;
  facts.command = "stored_values_save";
  {
    RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc(), limits);
    writer.SubmitAttempt(Attempt(0));
    ASSERT_TRUE(gate.AwaitHeld());  // In flight until EndWaits opens the gate.
    writer.SubmitAttempt(Attempt(1));
    writer.SubmitRecord(encoder.CommandFinished(facts));
    writer.SubmitRecord(encoder.CommandFinished(facts));
  }
  ASSERT_EQ(channel.frames.size(), 4U);
  std::size_t commands = 0U;
  for (std::size_t i = 0U; i < channel.frames.size(); ++i)
    commands += channel.Record(i).find_object_member("command") != nullptr;
  EXPECT_EQ(commands, 2U);
}

// What the channel no longer takes is counted, in one last log line.
TEST(RecordsDelivery, WhatCannotBeSentAtCloseIsCountedInTheLog) {
  Gate gate;
  Channel channel;
  channel.gate = &gate;
  channel.failures = 100;
  std::mutex mutex;
  std::vector<std::string> lines;
  HistoryEncoder encoder;
  CommandFinishedFacts facts;
  facts.command = "stored_values_save";
  {
    RecordsWriter writer(
        "0123456789abcdef", &channel,
        [&](core::LogSeverity, const std::string_view text, std::string_view) {
          const std::lock_guard lock(mutex);
          lines.emplace_back(text);
        },
        Utc());
    writer.SubmitRecord(encoder.CommandFinished(facts));
    ASSERT_TRUE(gate.AwaitHeld());
    writer.SubmitRecord(encoder.CommandFinished(facts));
    writer.SubmitRecord(encoder.CommandFinished(facts));
  }
  const std::lock_guard lock(mutex);
  ASSERT_FALSE(lines.empty());
  EXPECT_NE(lines.back().find("lost_count=3"), std::string::npos) << lines.back();
}

}  // namespace
}  // namespace manyforge::program_engine
