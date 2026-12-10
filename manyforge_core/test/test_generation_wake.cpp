// OD-507 P5: the one generation wake (reconciliation lane, Kernel change
// signal, an arm's controller reports). Moved from ros2_control_execution's
// former `ExecutionChangeSignal` tests (OD-470 (z) W10, OD-499 (58) F12);
// the period fallback is gone.
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/generation_wake.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stop_token>
#include <thread>

namespace manyforge::core {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

TEST(GenerationWake, AReportEndsTheWait) {
  GenerationWake wake;
  const auto seen = wake.Generation();
  std::jthread reporter([&] {
    std::this_thread::sleep_for(20ms);
    wake.Notify();
  });
  const auto started = Clock::now();
  EXPECT_EQ(wake.WaitAfter(seen, std::stop_token{}), seen + 1U);
  EXPECT_LT(Clock::now() - started, 4s);
}

// A report after the generation the waiter read always ends its wait, also
// one made before it blocks.
TEST(GenerationWake, AReportAfterTheReadGenerationIsNeverLost) {
  GenerationWake wake;
  const auto seen = wake.Generation();
  wake.Notify();  // between the read and the wait
  EXPECT_EQ(wake.WaitAfter(seen, Clock::now() + 5s, std::stop_token{}), seen + 1U);
}

TEST(GenerationWake, CancellationEndsTheWait) {
  GenerationWake wake;
  std::stop_source cancel;
  std::jthread canceller([&] {
    std::this_thread::sleep_for(20ms);
    cancel.request_stop();
  });
  const auto started = Clock::now();
  static_cast<void>(wake.WaitAfter(wake.Generation(), cancel.get_token()));
  EXPECT_LT(Clock::now() - started, 4s);
}

TEST(GenerationWake, AStopRequestedBeforeTheWaitEndsItAtOnce) {
  GenerationWake wake;
  std::stop_source cancel;
  cancel.request_stop();
  const auto started = Clock::now();
  static_cast<void>(wake.WaitAfter(wake.Generation(), cancel.get_token()));
  EXPECT_LT(Clock::now() - started, 1s);
}

// No period: a waiter nobody notifies sleeps until its deadline, and with no
// deadline until its stop.
TEST(GenerationWake, AWaiterWithNoNotifyDoesNotWake) {
  GenerationWake wake;
  wake.Notify();  // before the read: not a later report
  const auto seen = wake.Generation();
  const auto deadline = Clock::now() + 150ms;
  EXPECT_EQ(wake.WaitAfter(seen, deadline, std::stop_token{}), seen);
  EXPECT_GE(Clock::now(), deadline);

  std::atomic<bool> returned{false};
  std::jthread waiter([&](std::stop_token stop) {
    static_cast<void>(wake.WaitAfter(wake.Generation(), stop));
    returned.store(true);
  });
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(returned.load());
  waiter.request_stop();
  waiter.join();
  EXPECT_TRUE(returned.load());
}

// The Kernel change signal is the same wake and also raises the
// reconciliation lane's.
TEST(GenerationWake, TheKernelChangeSignalRaisesItselfAndTheReconcileLane) {
  ExecutionEventChangeSignal signal;
  const auto seen = signal.Generation();
  const auto lane = reconcile_wake().Generation();
  signal.Notify();
  EXPECT_EQ(signal.WaitAfter(seen, Clock::now() + 5s, std::stop_token{}), seen + 1U);
  EXPECT_NE(reconcile_wake().Generation(), lane);
}

}  // namespace
}  // namespace manyforge::core
