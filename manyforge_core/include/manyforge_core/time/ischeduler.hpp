#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string_view>

#include <manyforge_core/time/iclock.hpp>

namespace manyforge::core {

/// Handle for a scheduled callback. Used to cancel.
using ScheduleHandle = uint64_t;

/// Worker-pool affinity hint for scheduled callbacks.
///
/// Production schedulers (SimpleScheduler) MUST keep these roles on independent
/// worker threads or on an explicitly documented stronger execution substrate.
/// The roles are ordered by runtime criticality, but the primary invariant is
/// isolation: blocking lifecycle/background work must not starve controller
/// command progress, runtime-safety ticks, or stop-control watchdogs.
///
/// Test schedulers (ManualScheduler) and adapters that single-thread callbacks
/// SHOULD treat the value as advisory while preserving it for assertions.
enum class SchedulerPriority {
  ControllerCommand = 0,
  RuntimeSafety = 1,
  StopControl = 2,
  Lifecycle = 3,
  Monitoring = 4,
  Background = 5,

  // Deprecated compatibility alias for code that still includes the old
  // two-lane contract. New code must choose the narrower role explicitly.
  Safety = RuntimeSafety,
};

inline constexpr std::size_t kSchedulerPriorityCount = 6;

inline constexpr SchedulerPriority scheduler_priority_at(std::size_t index) {
  switch (index) {
    case 0:
      return SchedulerPriority::ControllerCommand;
    case 1:
      return SchedulerPriority::RuntimeSafety;
    case 2:
      return SchedulerPriority::StopControl;
    case 3:
      return SchedulerPriority::Lifecycle;
    case 4:
      return SchedulerPriority::Monitoring;
    default:
      return SchedulerPriority::Background;
  }
}

inline constexpr std::size_t scheduler_priority_index(
    SchedulerPriority priority) {
  switch (priority) {
    case SchedulerPriority::ControllerCommand:
      return 0;
    case SchedulerPriority::RuntimeSafety:
      return 1;
    case SchedulerPriority::StopControl:
      return 2;
    case SchedulerPriority::Lifecycle:
      return 3;
    case SchedulerPriority::Monitoring:
      return 4;
    case SchedulerPriority::Background:
      return 5;
  }
  return 5;
}

inline constexpr std::string_view scheduler_priority_name(
    SchedulerPriority priority) {
  switch (priority) {
    case SchedulerPriority::ControllerCommand:
      return "controller_command";
    case SchedulerPriority::RuntimeSafety:
      return "runtime_safety";
    case SchedulerPriority::StopControl:
      return "stop_control";
    case SchedulerPriority::Lifecycle:
      return "lifecycle";
    case SchedulerPriority::Monitoring:
      return "monitoring";
    case SchedulerPriority::Background:
      return "background";
  }
  return "unknown";
}

/// A wake of one callback on one scheduler lane, made once at configuration
/// and posted from any thread, a ROS callback included (OD-111,
/// OD-499 (51) (h)): the callback runs once on its lane soon after a post;
/// posts before that run starts merge into it, a post during the run makes
/// one more run.
class IScheduledWake {
 public:
  virtual ~IScheduledWake() = default;
  /// The run holds `owner` (the object the callback is a member of) while it
  /// runs and does nothing once `owner` went. The production scheduler's
  /// post never allocates and never waits for a run; it only takes its
  /// lane's queue lock for a few pointer writes.
  virtual void post(std::weak_ptr<const void> owner) noexcept = 0;
};

/// Abstract scheduler interface for deferred callbacks.
/// No std::this_thread::sleep_for in core.
/// Production: backed by rclcpp timers or a timer thread.
/// Tests: use ManualScheduler for deterministic advancement.
class IScheduler {
 public:
  virtual ~IScheduler() = default;

  /// Schedule a callback to fire at or after the given deadline.
  /// Returns a handle that can be used to cancel.
  ///
  /// The `priority` hint selects which worker pool runs the callback
  /// in production schedulers — see `SchedulerPriority` for the
  /// threading invariants. Callers omitting the argument get `Lifecycle`;
  /// runtime-critical callbacks must select their narrower role explicitly.
  /// A due callback may begin before `schedule()` returns; callers that publish
  /// the returned handle into generation-owned state must support that handoff.
  virtual ScheduleHandle schedule(
      TimePoint deadline, std::function<void()> callback,
      SchedulerPriority priority = SchedulerPriority::Lifecycle) = 0;

  /// Configuration: a wake of `callback` on `priority`'s lane. The
  /// production scheduler (SimpleScheduler) posts it without allocating;
  /// this default, for the test schedulers, schedules the callback, due at
  /// once, on each post not already pending.
  [[nodiscard]] virtual std::shared_ptr<IScheduledWake> make_wake(
      std::function<void()> callback, SchedulerPriority priority);

  /// Cancel a previously scheduled callback. No-op if already fired or invalid.
  virtual void cancel(ScheduleHandle handle) = 0;

  /// Cancel, and report whether the callback was removed before it was
  /// dequeued, so it can never run. False when it was already dequeued (it
  /// may still be running) or when the scheduler cannot prove removal.
  [[nodiscard]] virtual bool cancel_before_dequeue(ScheduleHandle handle) {
    cancel(handle);
    return false;
  }

  /// Wait until callbacks already dequeued on the given priority lane have
  /// returned. Test schedulers that invoke callbacks synchronously may keep the
  /// default no-op implementation.
  virtual void drain(SchedulerPriority /*priority*/) {}

  /// Bounded form of drain(). Returns false when callbacks already dequeued on
  /// the given lane did not return before the timeout. Synchronous test
  /// schedulers may keep the default no-op implementation.
  virtual bool drain_for(SchedulerPriority priority,
                         std::chrono::nanoseconds /*timeout*/) {
    drain(priority);
    return true;
  }

  /// Drain every priority lane known to the scheduler.
  virtual void drain_all() {
    for (std::size_t i = 0; i < kSchedulerPriorityCount; ++i) {
      drain(scheduler_priority_at(i));
    }
  }

  /// Bounded form of drain_all().
  virtual bool drain_all_for(std::chrono::nanoseconds timeout) {
    bool drained = true;
    for (std::size_t i = 0; i < kSchedulerPriorityCount; ++i) {
      drained = drain_for(scheduler_priority_at(i), timeout) && drained;
    }
    return drained;
  }

  /// A callback on the Stop/safety path threw (a ControllerCommand,
  /// RuntimeSafety or StopControl callback, or a runtime-collision lookahead
  /// authority/observer callback). A production scheduler hands the typed
  /// reason to the containment its host installed: motion admission closes
  /// for the rest of the runtime and a Halt is requested; without one it
  /// writes one typed line. This default is used only by test schedulers.
  virtual void contain_safety_path_fault(std::string_view /*reason_code*/) noexcept {
    std::terminate();
  }
};

namespace detail {

/// `IScheduler::make_wake`'s default: one `schedule` per post not already
/// pending (allocates; test schedulers only).
class ScheduledWakeOnSchedule final
    : public IScheduledWake,
      public std::enable_shared_from_this<ScheduledWakeOnSchedule> {
 public:
  ScheduledWakeOnSchedule(IScheduler& scheduler, std::function<void()> callback,
                          SchedulerPriority priority)
      : scheduler_(scheduler), callback_(std::move(callback)), priority_(priority) {}

  void post(std::weak_ptr<const void> owner) noexcept override {
    if (pending_.exchange(true, std::memory_order_acq_rel)) return;
    scheduler_.schedule(
        TimePoint{0},
        [self = weak_from_this(), owner = std::move(owner)] {
          const auto wake = self.lock();
          if (!wake) return;
          wake->pending_.store(false, std::memory_order_release);
          if (const auto held = owner.lock()) wake->callback_();
        },
        priority_);
  }

 private:
  IScheduler& scheduler_;
  const std::function<void()> callback_;
  const SchedulerPriority priority_;
  std::atomic<bool> pending_{false};
};

}  // namespace detail

inline std::shared_ptr<IScheduledWake> IScheduler::make_wake(
    std::function<void()> callback, const SchedulerPriority priority) {
  return std::make_shared<detail::ScheduledWakeOnSchedule>(*this, std::move(callback), priority);
}

}  // namespace manyforge::core
