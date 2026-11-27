// S2.5: the records writer's delivery cases of the kept
// manyforge_program_runner/tests/test_diagnostics.py that S2.2's
// test_records_writer.cpp does not cover. Not ported:
// `thread_start_failure_cannot_fail_program_transition` (a C++ writer thread
// that cannot start is not a reachable failure we engineer for: no OOM
// engineering). Waits for the writer are bounded condition waits.

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/records_writer.hpp"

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
  bool AwaitFrames(const std::size_t count) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, kBound, [&] { return frames.size() >= count; });
  }
  CanonicalValue Record(const std::size_t index) {
    const std::lock_guard lock(mutex);
    auto parsed = json_text::Parse(frames.at(index), kMaximumRecordFrameBytes);
    return *std::get<CanonicalValue>(parsed).find_object_member("record");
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
CanonicalValue Capture(const std::string &state, const int n) {
  return CanonicalValue(Object{{"capture", CanonicalValue(static_cast<double>(n))},
                               {"state", CanonicalValue(state)}});
}
CanonicalValue Attempt(const int n) {
  return CanonicalValue(Object{{"node_attempt_id", CanonicalValue(static_cast<double>(n))}});
}

TEST(RecordsDelivery, ARoutineFloodCannotDisplaceAPendingImportantCapture) {
  Gate gate;
  Channel channel;
  channel.gate = &gate;
  RecordsLimits limits;
  limits.diagnostic_capacity = 2U;
  RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc(), limits);
  writer.SubmitDiagnostic(Capture("succeeded", 0));
  ASSERT_TRUE(gate.AwaitHeld());
  writer.SubmitDiagnostic(Capture("failed", 1));
  writer.SubmitDiagnostic(Capture("intervention_required", 2));
  for (int i = 3; i < 20; ++i)
    writer.SubmitDiagnostic(Capture("succeeded", i));  // Each dropped.
  EXPECT_EQ(writer.DiagnosticHealth().lost_count, 17U);
  gate.Open();
  ASSERT_TRUE(channel.AwaitFrames(3U));
  EXPECT_EQ(*channel.Record(1).find_object_member("capture"), CanonicalValue(1.0));
  EXPECT_EQ(*channel.Record(2).find_object_member("capture"), CanonicalValue(2.0));
}

TEST(RecordsDelivery, AFailedDeliveryIsNotRetriedAndTheNextCaptureCarriesTheGap) {
  Channel channel;
  channel.failures = 1;
  RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc());
  writer.SubmitDiagnostic(Capture("failed", 0));
  ASSERT_TRUE(channel.AwaitFrames(1U));
  writer.SubmitDiagnostic(Capture("failed", 1));
  ASSERT_TRUE(channel.AwaitFrames(2U));
  // Two frames in all: the failed one was not sent again.
  EXPECT_EQ(*channel.Record(1).find_object_member("capture"), CanonicalValue(1.0));
  EXPECT_EQ(*channel.Record(1).find_object_member("delivery_loss_count"), CanonicalValue(1.0));
  EXPECT_EQ(writer.DiagnosticHealth().lost_count, 1U);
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

TEST(RecordsDelivery, CloseWaitsForTheSendInFlightAndCountsWhatIsPendingAsLost) {
  Gate gate;
  Channel channel;
  channel.gate = &gate;
  RecordsLimits limits;
  limits.attempt_batch = 1U;
  {
    RecordsWriter writer("0123456789abcdef", &channel, Quiet(), Utc(), limits);
    writer.SubmitAttempt(Attempt(0));
    ASSERT_TRUE(gate.AwaitHeld());  // In flight.
    writer.SubmitAttempt(Attempt(1));
    writer.SubmitAttempt(Attempt(2));
    std::thread opener([&gate] {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      gate.Open();
    });
    opener.detach();
    // The destructor waits for the send in flight; what is queued is lost.
  }
  // Only the attempt in flight was delivered.
  EXPECT_EQ(channel.frames.size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine
