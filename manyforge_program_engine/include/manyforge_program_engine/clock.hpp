#pragma once

// Injected time (ADR-0004) and the Program clock (model §2.2 and §2.9; the
// runner-function account RB-03 and R4).
//
// The engine reads time only through MonotonicClock; tests inject a fake one
// and never sleep. Program time is per run: it advances exactly while the
// run's tree is scheduled (Running, or waiting on an operator-Stop hold) and
// stands still during a Halt, a failure pause that keeps the tree dormant,
// and after the run ended (program_run_owner.py:1115-1124). Every deadline a
// node or a loop declares (a Timer, a timeout, a retry delay, a dwell, the
// background cycle) is a Program time; the event loop waits until the
// earliest one (contract §1, "Threads and rules").
//
// The Program clock and AttemptTime are used on the event loop only: no lock.

#include "manyforge_program_engine/types.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

/// Monotonic time in nanoseconds. Now() is thread-safe (the link readers
/// stamp what they post).
class MonotonicClock {
 public:
  virtual ~MonotonicClock() = default;
  [[nodiscard]] virtual Nanoseconds Now() const noexcept = 0;
};

/// CLOCK_MONOTONIC (std::chrono::steady_clock).
class SteadyMonotonicClock final : public MonotonicClock {
 public:
  [[nodiscard]] Nanoseconds Now() const noexcept override;
};

/// One run's Program time: monotonic, from 0 at the run's start, excluding
/// the time it was frozen. Only differences are meaningful.
class ProgramClock {
 public:
  /// Starts running at Program time 0.
  explicit ProgramClock(const MonotonicClock &source);

  [[nodiscard]] Nanoseconds Now() const noexcept;
  [[nodiscard]] bool frozen() const noexcept { return frozen_at_.has_value(); }
  /// Stops Program time; idempotent.
  void Freeze() noexcept;
  /// Lets Program time advance again; idempotent.
  void Resume() noexcept;
  void SetRunning(bool running) noexcept;

  /// The monotonic time at which Program time reaches `program_time` while
  /// the clock runs; nullopt while it is frozen (no deadline can pass) or
  /// when the sum does not fit int64.
  [[nodiscard]] std::optional<Nanoseconds> MonotonicAt(
      Nanoseconds program_time) const noexcept;

 private:
  const MonotonicClock &source_;
  Nanoseconds origin_;
  Nanoseconds frozen_total_{0};
  std::optional<Nanoseconds> frozen_at_;
};

/// How long the hold scope of a node has been held by an operator Stop, on
/// the run's Program clock (S2.4 provides it from the run's Stop state;
/// program_clock.py AttemptTime).
class HeldTimeSource {
 public:
  virtual ~HeldTimeSource() = default;
  [[nodiscard]] virtual Nanoseconds HeldNanoseconds(
      std::string_view hold_scope) const = 0;
};

/// Elapsed Program time of one node attempt. Program time already leaves
/// out a Halt; when the attempt excludes held time, the time its hold scope
/// (the nearest self-or-ancestor whose effective stop policy is `hold`) is
/// held by an operator Stop is left out as well, measured on the same
/// Program clock, so no interval is subtracted twice. A node without a hold
/// scope is never held and always counts.
class AttemptTime {
 public:
  explicit AttemptTime(const ProgramClock &clock,
                       const HeldTimeSource *held = nullptr,
                       std::string hold_scope = {});

  void Start(bool exclude_held) noexcept;
  [[nodiscard]] bool started() const noexcept { return started_.has_value(); }
  /// Elapsed Program time since Start; 0 before it.
  [[nodiscard]] Nanoseconds Elapsed() const;

 private:
  const ProgramClock &clock_;
  const HeldTimeSource *held_;
  std::string hold_scope_;
  std::optional<Nanoseconds> started_;
  std::optional<Nanoseconds> held_basis_;
};

}  // namespace manyforge::program_engine
