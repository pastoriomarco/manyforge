// S2.2: the records writer (OD-419): History records on P4 and log lines on
// one ordinary thread, one bounded hand-off with counted drops. Reference:
// diagnostics.py (ProgramNodeAttemptPublisher, ProgramDiagnosticPublisher;
// test_program_diagnostics.py, KEEP), S2.1's log-writer bound.
//
// The writer thread is held or released by latches the test owns; waits
// for its progress are bounded condition waits, never sleeps.

#include "value_test_support.hpp"

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/records_writer.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace manyforge::program_engine::test {
namespace {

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

CanonicalValue Attempt(const int n) {
  return CanonicalValue(CanonicalValue::Object{{"node_attempt_id", Int(n)}});
}

CanonicalValue Capture(const std::string &state, const int n) {
  return CanonicalValue(
      CanonicalValue::Object{{"capture", Int(n)}, {"state", Text(state)}});
}

CanonicalValue Record(const std::string &frame) {
  auto parsed = json_text::Parse(frame, kMaximumRecordFrameBytes);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
  const auto &value = std::get<CanonicalValue>(parsed);
  EXPECT_EQ(*value.find_object_member("schema_version"),
            Text(std::string(kRecordsStreamSchema)));
  return *value.find_object_member("record");
}

TEST(RecordsWriter, AttemptsAndRunEventsGoOnP4InOneBatchWithTheBatchSchema) {
  RecordingChannel channel;
  Lines lines;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc());
  writer.SubmitAttempt(Attempt(1));
  writer.SubmitRunEvent(CanonicalValue(CanonicalValue::Object{{"event", Text("started")}}));
  // One batch or two, as the writer takes them; both reach P4.
  const auto count = [&channel](std::size_t &attempts, std::size_t &events) {
    const std::lock_guard lock(channel.mutex);
    attempts = 0U;
    events = 0U;
    for (const auto &frame : channel.frames) {
      const CanonicalValue record = Record(frame);
      EXPECT_EQ(*record.find_object_member("schema_version"),
                Text(std::string(kNodeAttemptBatchSchema)));
      EXPECT_EQ(*record.find_object_member("application_start_id"),
                Text("0123456789abcdef"));
      EXPECT_TRUE(record.find_object_member("lost_since_last_batch")->is_null());
      attempts += record.find_object_member("attempts")->as_array().size();
      events += record.find_object_member("run_events")->as_array().size();
    }
  };
  std::size_t attempts = 0U;
  std::size_t events = 0U;
  ASSERT_TRUE(channel.AwaitFrames(1U));
  count(attempts, events);
  if (attempts + events < 2U) {
    ASSERT_TRUE(channel.AwaitFrames(2U));
    count(attempts, events);
  }
  EXPECT_EQ(attempts, 1U);
  EXPECT_EQ(events, 1U);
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
  writer.SubmitAttempt(Attempt(0));
  ASSERT_TRUE(gate.AwaitHeld());  // The writer is stuck in Send.
  for (int i = 1; i <= 10; ++i)
    writer.SubmitAttempt(Attempt(i));  // Each returns at once.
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
  EXPECT_EQ(*loss->find_object_member("count"), Int(6));
  EXPECT_EQ(*loss->find_object_member("first_lost_wall"),
            Text("2023-11-14T22:13:20+00:00"));
}

TEST(RecordsWriter, WithoutAChannelRecordsAreLostAndTheEpisodeIsNoticedAtMostOnce) {
  Lines lines;
  {
    RecordsWriter writer("0123456789abcdef", nullptr, Into(lines), FixedUtc());
    writer.SubmitAttempt(Attempt(1));
    writer.SubmitAttempt(Attempt(2));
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
  limits.frame_bytes = 400U;
  limits.attempt_batch = 1U;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc(), limits);
  writer.SubmitAttempt(CanonicalValue(
      CanonicalValue::Object{{"text", Text(std::string(1000U, 'x'))}}));
  writer.SubmitAttempt(Attempt(1));  // Fits, and carries the loss.
  ASSERT_TRUE(channel.AwaitFrames(1U));
  EXPECT_GE(writer.AttemptHealth().lost_count, 1U);
}

TEST(RecordsWriter, AFailedOrInterventionCaptureDisplacesASucceededOneWhenFull) {
  Gate gate;
  RecordingChannel channel;
  channel.gate = &gate;
  Lines lines;
  RecordsLimits limits;
  limits.diagnostic_capacity = 2U;
  RecordsWriter writer("0123456789abcdef", &channel, Into(lines), FixedUtc(), limits);
  writer.SubmitDiagnostic(Capture("succeeded", 0));
  ASSERT_TRUE(gate.AwaitHeld());
  writer.SubmitDiagnostic(Capture("succeeded", 1));
  writer.SubmitDiagnostic(Capture("held", 2));
  writer.SubmitDiagnostic(Capture("succeeded", 3));  // Full: dropped.
  writer.SubmitDiagnostic(Capture("failed", 4));     // Displaces capture 1.
  EXPECT_EQ(writer.DiagnosticHealth().lost_count, 2U);
  gate.Open();
  ASSERT_TRUE(channel.AwaitFrames(3U));
  const std::lock_guard lock(channel.mutex);
  std::vector<CanonicalValue> sent;
  for (const auto &frame : channel.frames)
    sent.push_back(*Record(frame).find_object_member("capture"));
  EXPECT_EQ(sent, (std::vector<CanonicalValue>{Int(0), Int(2), Int(4)}));
  // Each carries the delivery's loss count when it was taken.
  EXPECT_EQ(*Record(channel.frames[2]).find_object_member("delivery_loss_count"), Int(2));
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
