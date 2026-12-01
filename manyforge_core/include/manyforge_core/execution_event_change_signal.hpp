#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <utility>
#include <vector>

namespace manyforge::core {

/// Process-wide "something an events reader sees may have changed" signal:
/// raised after every committed operation-journal write, after a global rule
/// state projection or catalog install, after every Kernel change of a
/// Program-run fence fact (claim run, capture, Stop install, terminal,
/// release, selection revision, retire to ended), after the unlock of every
/// Kernel section that changes an operation's state, residence or pending
/// control (`KernelStateMutex`), and by the execution host's
/// carried-object-lost store. The event stream writers wait on it instead of
/// polling. A spurious raise only costs one re-read.
class ExecutionEventChangeSignal final {
public:
  void Notify() noexcept {
    {
      std::lock_guard lock(mutex_);
      ++generation_;
    }
    changed_.notify_all();
  }

  [[nodiscard]] std::uint64_t Generation() const {
    std::lock_guard lock(mutex_);
    return generation_;
  }

  /// Waits until the generation differs from `seen`, `deadline`, or `stop`;
  /// returns the current generation.
  std::uint64_t WaitAfter(const std::uint64_t seen,
                          const std::chrono::steady_clock::time_point deadline,
                          const std::stop_token stop) {
    std::unique_lock lock(mutex_);
    changed_.wait_until(lock, stop, deadline,
                        [&] { return generation_ != seen; });
    return generation_;
  }

  /// Waits, with no deadline, until the generation differs from `seen` or
  /// `stop`; returns the current generation. For a reader that has nothing
  /// to do on time (the engine link's facts, S1.6: no period drives them).
  std::uint64_t WaitAfter(const std::uint64_t seen, const std::stop_token stop) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, stop, [&] { return generation_ != seen; });
    return generation_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable_any changed_;
  std::uint64_t generation_{};
};

/// The one signal of this process.
inline ExecutionEventChangeSignal &execution_event_change_signal() {
  static ExecutionEventChangeSignal signal;
  return signal;
}

// ---------------------------------------------------------------------------
// Engine fact marks (OD-456): report by exception.
// ---------------------------------------------------------------------------

/// The kinds of engine facts (engine-receiver contract §4) a change marks.
/// A mark names the kind whose source changed; the execution host's facts
/// publisher reads and sends only marked kinds.
inline constexpr std::uint32_t kFactMarkCell = 1U << 0U;              ///< F8
inline constexpr std::uint32_t kFactMarkStopRecords = 1U << 1U;       ///< F5
inline constexpr std::uint32_t kFactMarkRunScope = 1U << 2U;          ///< F3
inline constexpr std::uint32_t kFactMarkOperations = 1U << 3U;        ///< F4
inline constexpr std::uint32_t kFactMarkRuleStates = 1U << 4U;        ///< F6
inline constexpr std::uint32_t kFactMarkWatches = 1U << 5U;           ///< F1
inline constexpr std::uint32_t kFactMarkJobs = 1U << 6U;              ///< F9
inline constexpr std::uint32_t kFactMarkResetCapability = 1U << 7U;   ///< F19
inline constexpr std::uint32_t kFactMarkValueSources = 1U << 8U;      ///< O20
/// The baselines of subjects whose changes are pushed one by one (F7, F18).
inline constexpr std::uint32_t kFactMarkBaselines = 1U << 9U;
/// Every kind the Kernel's state can change: what a Kernel section marks.
inline constexpr std::uint32_t kKernelFactMarks =
    kFactMarkCell | kFactMarkStopRecords | kFactMarkRunScope | kFactMarkOperations |
    kFactMarkRuleStates | kFactMarkWatches | kFactMarkResetCapability | kFactMarkValueSources;
/// Every kind: a composition change.
inline constexpr std::uint32_t kFactMarkAll = (1U << 10U) - 1U;

/// The process's fact marks: one bounded queue of {sequence, kinds}, and the
/// facts publisher's wake. A change marks after the section that made it
/// visible is released, so a mark is never posted under a ManyForge lock;
/// `Post` takes this object's own mutex for one bounded append, never
/// allocates and never waits. Every hand-off to the facts publisher and every
/// mark draws its position from the one `NextSequence` counter, taken under
/// the lock of the queue it goes into, so the publisher merges both queues in
/// the order the changes were made visible (contract §4, R2, R3). A full
/// queue drops further marks and records the overflow: the publisher then
/// reads every kind (facts are state, so nothing is lost).
class ExecutionFactMarks final {
 public:
  static constexpr std::size_t kCapacity = 1024U;

  struct Mark {
    std::uint64_t sequence{};
    std::uint32_t kinds{};
  };

  /// Any thread, holding no ManyForge lock.
  void Post(const std::uint32_t kinds) noexcept {
    if (kinds == 0U) return;
    {
      std::lock_guard lock(mutex_);
      if (count_ == kCapacity) {
        overflow_ = true;
      } else {
        ring_[count_++] = Mark{NextSequence(), kinds};
      }
    }
    ready_.notify_all();
  }
  /// The facts publisher's own hand-off queue holds new work: wake it.
  void Wake() noexcept {
    {
      std::lock_guard lock(mutex_);
      woken_ = true;
    }
    ready_.notify_all();
  }
  /// The position of a mark or of a hand-off; taken under that queue's lock.
  [[nodiscard]] std::uint64_t NextSequence() noexcept {
    return next_.fetch_add(1U, std::memory_order_relaxed);
  }
  /// The publisher: waits until a mark, a wake or `stop`.
  void Wait(const std::stop_token stop) {
    std::unique_lock lock(mutex_);
    ready_.wait(lock, stop, [&] { return count_ != 0U || overflow_ || woken_; });
  }
  /// The publisher: moves the posted marks to `out` (its capacity reserved
  /// once, kCapacity) and returns whether marks were dropped since the last
  /// take.
  [[nodiscard]] bool Take(std::vector<Mark> &out) {
    out.clear();
    std::lock_guard lock(mutex_);
    out.insert(out.end(), ring_.begin(), ring_.begin() + static_cast<std::ptrdiff_t>(count_));
    count_ = 0U;
    woken_ = false;
    return std::exchange(overflow_, false);
  }

 private:
  std::mutex mutex_;
  std::condition_variable_any ready_;
  std::array<Mark, kCapacity> ring_{};
  std::size_t count_{0U};
  bool overflow_{false};
  bool woken_{false};
  std::atomic<std::uint64_t> next_{1U};
};

/// The one fact-mark queue of this process.
inline ExecutionFactMarks &execution_fact_marks() {
  static ExecutionFactMarks marks;
  return marks;
}

/// No mark and no change signal is posted while the posting thread holds a
/// Kernel lock (OD-456; under a lock, no second lock). The Kernel's mutexes
/// (`KernelMutex`, `kernel_mutex.hpp`) count themselves here per thread.
/// A post made while one is held is kept in this thread's record (memory
/// only: a depth, a kinds mask, a flag) and made when the thread releases
/// its outermost Kernel lock, also when the section ends by exception (the
/// lock's guard releases it). A post with none held is made at once.
class KernelLockDepth final {
 public:
  static void Entered() noexcept { ++Local().depth; }
  static void Left() noexcept {
    auto &thread = Local();
    if (--thread.depth == 0U) Flush(thread);
  }
  /// The process's marks for `kinds` and, when `signal`, its change signal.
  static void Raise(const std::uint32_t kinds, const bool signal) noexcept {
    auto &thread = Local();
    thread.kinds |= kinds;
    thread.signal = thread.signal || signal;
    if (thread.depth == 0U) Flush(thread);
  }
  /// Whether this thread holds a Kernel lock.
  [[nodiscard]] static bool Held() noexcept { return Local().depth != 0U; }

 private:
  struct Thread {
    std::uint32_t depth{0U};
    std::uint32_t kinds{0U};
    bool signal{false};
  };
  static Thread &Local() noexcept {
    thread_local Thread thread;
    return thread;
  }
  static void Flush(Thread &thread) noexcept {
    if (const auto kinds = std::exchange(thread.kinds, 0U); kinds != 0U)
      execution_fact_marks().Post(kinds);
    if (std::exchange(thread.signal, false)) execution_event_change_signal().Notify();
  }
};

/// A change made visible (a Kernel section, a fence fact, a rule catalog, a
/// journal write fault, a host source): marks `kinds`, then raises the
/// change signal, after this thread's Kernel locks (KernelLockDepth).
inline void NotifyExecutionChange(const std::uint32_t kinds) noexcept {
  KernelLockDepth::Raise(kinds, true);
}

/// Marks `kinds` only (no change signal), after this thread's Kernel locks.
inline void PostExecutionFactMarks(const std::uint32_t kinds) noexcept {
  KernelLockDepth::Raise(kinds, false);
}

/// Raises the change signal only, after this thread's Kernel locks.
inline void NotifyExecutionEventChange() noexcept { KernelLockDepth::Raise(0U, true); }

} // namespace manyforge::core
