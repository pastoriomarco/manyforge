// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The device tick of an I/O write model (OD-490, OD-498 (h)): the paced send
// tick on the host scheduler's controller-command lane, the drain a ROS
// callback's post wakes, and the answer-to-applied latency of the hand-off
// against applying in the callback itself (the 0.5.0 measurement).

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/io_device_tick.hpp>
#include <manyforge_roboplan/io_write_model.hpp>

namespace manyforge::roboplan_backend {
namespace {

using core::ActionOutcome;
using core::IoSignalDirection;
using Clock = std::chrono::steady_clock;

constexpr std::int64_t kMs = 1'000'000;

std::vector<IoBankSignal> Signals() {
  return {{"Q0", IoSignalDirection::kOutput, 0}};
}

IoDeviceCapabilities AnswerOnly() {
  IoDeviceCapabilities caps;
  caps.send_period_ns = 10 * kMs;
  caps.evidence = IoAppliedEvidence::kAnswerOnly;
  caps.answer_bound_ns = 10'000 * kMs;
  caps.one_in_flight = true;
  return caps;
}

bool WaitUntil(const std::function<bool()> &condition) {
  const auto until = Clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (Clock::now() > until) return false;
    std::this_thread::yield();
  }
  return true;
}

/// An adapter whose tick is an `IoDeviceTick`; `Ended` stamps the moment a
/// command's answer was applied.
class Adapter final : public IIoDeviceAdapter, public std::enable_shared_from_this<Adapter> {
public:
  Adapter(core::IClock &clock, std::shared_ptr<core::IScheduler> scheduler)
      : model("x", Signals(), AnswerOnly(), {}, clock),
        tick(model, clock, std::move(scheduler), {}) {
    model.Attach(*this);
    model.SetEnabled(true);
  }
  void ArmTick() override { tick.Arm(weak_from_this()); }
  bool Send(const IoCommand &command) override {
    seq.store(command.seq);
    sent.store(true);
    return true;
  }
  void Ended(const IoCommandRecord &) override {
    ended_at.store(Clock::now().time_since_epoch().count());
  }
  /// A ROS callback's answer, through the device tick.
  void Answer() {
    if (model.PostAnswer(seq.load(), 0U, IoCallAnswer::kApplied, 0, 0)) tick.Wake(weak_from_this());
  }

  IoWriteModel model;
  IoDeviceTick tick;
  std::atomic<std::uint16_t> seq{};
  std::atomic<bool> sent{};
  std::atomic<std::int64_t> ended_at{-1};
};

TEST(IoDeviceTick, AWriteIsSentOnThePacedTickAndItsPostedAnswerAppliedOnTheDrain) {
  core::FakeClock clock;
  clock.set(1'000 * kMs);
  auto scheduler = std::make_shared<core::ManualScheduler>();
  auto adapter = std::make_shared<Adapter>(clock, scheduler);
  auto write = std::async(std::launch::async, [&] {
    IoWriteRequest request;
    request.Add(0U, true);
    return adapter->model.Write(request, {});
  });
  ASSERT_TRUE(WaitUntil(
      [&] { return scheduler->pending_count(core::SchedulerPriority::ControllerCommand) == 1U; }));
  EXPECT_EQ(scheduler->last_priority(), core::SchedulerPriority::ControllerCommand);
  // Not before one send period.
  scheduler->advance_to(clock.now() + 9 * kMs);
  EXPECT_FALSE(adapter->sent.load());
  scheduler->advance_to(clock.now() + 10 * kMs);
  EXPECT_TRUE(adapter->sent.load());
  // Only an answer waited for: the tick stopped (B6).
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 0U);
  adapter->Answer();
  // The drain is due at once; the answer isn't applied before it runs.
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 1U);
  EXPECT_EQ(write.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  scheduler->advance_to(clock.now());
  EXPECT_EQ(write.get().outcome, ActionOutcome::kSucceeded);
  // A run after the owner went does nothing.
  adapter->Answer();
  std::weak_ptr<Adapter> weak = adapter;
  adapter.reset();
  EXPECT_TRUE(weak.expired());
  scheduler->advance_to(clock.now());
}

TEST(IoDeviceTick, ShutdownStopsTheSendsAndKeepsTheDrains) {
  core::FakeClock clock;
  clock.set(1'000 * kMs);
  auto scheduler = std::make_shared<core::ManualScheduler>();
  auto adapter = std::make_shared<Adapter>(clock, scheduler);
  adapter->tick.Shutdown();
  adapter->ArmTick();
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 0U);
  adapter->Answer();
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 1U);
  scheduler->advance_to(clock.now());
}

struct Percentiles final {
  double p50_us{};
  double p99_us{};
  double max_us{};
};

Percentiles Of(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  const auto at = [&](const double q) {
    return samples[static_cast<std::size_t>(q * static_cast<double>(samples.size() - 1U))];
  };
  return {at(0.50), at(0.99), samples.back()};
}

// The answer-to-applied latency (OD-498 (h), measured per release): from the
// answer's callback to the model having applied it (the command ended),
// before (applied in the callback) and after (posted, drained by the device
// tick on the production scheduler's controller-command lane). Timing is
// printed, not asserted (OD-240).
TEST(IoDeviceTick, AnswerToAppliedLatencyBeforeAndAfterTheHandOff) {
  core::FakeClock clock;
  clock.set(1'000 * kMs);
  auto scheduler = std::make_shared<SimpleScheduler>();
  auto adapter = std::make_shared<Adapter>(clock, scheduler);
  constexpr int kRounds = 2000;
  std::vector<double> before;
  std::vector<double> after;
  for (int round = 0; round < 2 * kRounds; ++round) {
    const bool direct = round % 2 == 0;
    adapter->sent.store(false);
    adapter->ended_at.store(-1);
    auto write = std::async(std::launch::async, [&] {
      IoWriteRequest request;
      request.Add(0U, true);
      return adapter->model.Write(request, {});
    });
    // The paced tick's deadline is on the fake clock: due at once.
    ASSERT_TRUE(WaitUntil([&] { return adapter->sent.load(); }));
    const auto start = Clock::now().time_since_epoch().count();
    if (direct)
      adapter->model.OnCallAnswer(adapter->seq.load(), 0U, IoCallAnswer::kApplied);
    else
      adapter->Answer();
    ASSERT_TRUE(WaitUntil([&] { return adapter->ended_at.load() >= 0; }));
    const auto us = static_cast<double>(adapter->ended_at.load() - start) / 1e3;
    (direct ? before : after).push_back(us);
    ASSERT_EQ(write.get().outcome, ActionOutcome::kSucceeded);
  }
  const auto b = Of(before);
  const auto a = Of(after);
  std::printf("io_answer_to_applied_us before(callback) p50=%.1f p99=%.1f max=%.1f\n", b.p50_us,
              b.p99_us, b.max_us);
  std::printf("io_answer_to_applied_us after(device tick) p50=%.1f p99=%.1f max=%.1f\n", a.p50_us,
              a.p99_us, a.max_us);
  RecordProperty("before_p50_us", std::to_string(b.p50_us));
  RecordProperty("after_p50_us", std::to_string(a.p50_us));
  scheduler->drain_all();
}

} // namespace
} // namespace manyforge::roboplan_backend
