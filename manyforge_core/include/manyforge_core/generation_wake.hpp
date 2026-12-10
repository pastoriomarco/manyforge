#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <ctime>
#include <optional>
#include <stop_token>

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace manyforge::core {

/// The generation a `GenerationWake` waiter read before its check.
using WakeGeneration = std::uint32_t;

/// OD-507 P5: the one generation wake of the process's event-driven waits:
/// the host's reconciliation lane (`reconcile_wake()`), the Kernel change
/// signal (`ExecutionEventChangeSignal`) and an arm's controller reports
/// (W10: the arm participant's waits and its sample consumer, OD-499 (58)).
///
/// A waiter reads `Generation` before it checks what it waits for, then
/// calls `WaitAfter` with that value: it returns once a `Notify` followed
/// the read, at its deadline or on its stop. There is no period: a waiter
/// that nobody notifies sleeps until its deadline (none: until its stop).
///
/// `Notify` is lock-free (ROS callbacks, Kernel unlocks, under any lock):
/// one atomic increment, and a futex wake only while a waiter sleeps. A
/// notify between the waiter's `Generation` read and its block is never
/// lost (the futex compares the word). A spurious notify costs a waiter one
/// re-check; a stop request notifies too.
class GenerationWake final {
 public:
  void Notify() noexcept {
    generation_.fetch_add(1U, std::memory_order_seq_cst);
    if (sleepers_.load(std::memory_order_seq_cst) != 0U)
      static_cast<void>(::syscall(SYS_futex, Word(), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr,
                                  nullptr, 0));
  }

  [[nodiscard]] WakeGeneration Generation() const noexcept {
    return generation_.load(std::memory_order_seq_cst);
  }

  /// Returns once the generation differs from `seen`, at `deadline` (none:
  /// no time limit) or on `stop`; returns the generation then. Steady clock
  /// (CLOCK_MONOTONIC).
  WakeGeneration WaitAfter(const WakeGeneration seen,
                           const std::optional<std::chrono::steady_clock::time_point> deadline,
                           const std::stop_token &stop) noexcept {
    // A stop notifies: the futex then sees a changed word whenever the
    // request lands relative to the block.
    std::stop_callback wake(stop, [this]() noexcept { Notify(); });
    while (!stop.stop_requested()) {
      sleepers_.fetch_add(1U, std::memory_order_seq_cst);
      if (generation_.load(std::memory_order_seq_cst) != seen) {
        sleepers_.fetch_sub(1U, std::memory_order_seq_cst);
        break;
      }
      timespec until{};
      if (deadline) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            deadline->time_since_epoch())
                            .count();
        until.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
        until.tv_nsec = static_cast<long>(ns % 1'000'000'000);
      }
      // Absolute CLOCK_MONOTONIC with FUTEX_WAIT_BITSET.
      const long waited =
          ::syscall(SYS_futex, Word(), FUTEX_WAIT_BITSET_PRIVATE, seen,
                    deadline ? &until : nullptr, nullptr, FUTEX_BITSET_MATCH_ANY);
      const int failure = waited == 0 ? 0 : errno;
      sleepers_.fetch_sub(1U, std::memory_order_seq_cst);
      if (failure == ETIMEDOUT) break;
      if (generation_.load(std::memory_order_seq_cst) != seen) break;
      // EINTR or a wake that raced a later notify: wait again.
    }
    return Generation();
  }

  /// `WaitAfter` with no time limit.
  WakeGeneration WaitAfter(const WakeGeneration seen, const std::stop_token &stop) noexcept {
    return WaitAfter(seen, std::nullopt, stop);
  }

 private:
  [[nodiscard]] std::uint32_t *Word() noexcept {
    static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    return reinterpret_cast<std::uint32_t *>(&generation_);
  }

  std::atomic<WakeGeneration> generation_{0U};
  std::atomic<std::uint32_t> sleepers_{0U};
};

}  // namespace manyforge::core
