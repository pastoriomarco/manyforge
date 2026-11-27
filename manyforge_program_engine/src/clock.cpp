#include "manyforge_program_engine/clock.hpp"

#include <chrono>
#include <utility>

namespace manyforge::program_engine {

Nanoseconds SteadyMonotonicClock::Now() const noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

ProgramClock::ProgramClock(const MonotonicClock &source)
    : source_(source), origin_(source.Now()) {}

Nanoseconds ProgramClock::Now() const noexcept {
  const Nanoseconds reading = frozen_at_.value_or(source_.Now());
  return reading - origin_ - frozen_total_;
}

void ProgramClock::Freeze() noexcept {
  if (!frozen_at_.has_value())
    frozen_at_ = source_.Now();
}

void ProgramClock::Resume() noexcept {
  if (frozen_at_.has_value()) {
    frozen_total_ += source_.Now() - *frozen_at_;
    frozen_at_.reset();
  }
}

void ProgramClock::SetRunning(const bool running) noexcept {
  if (running)
    Resume();
  else
    Freeze();
}

std::optional<Nanoseconds> ProgramClock::MonotonicAt(
    const Nanoseconds program_time) const noexcept {
  if (frozen_at_.has_value())
    return std::nullopt;
  const auto shifted = CheckedAdd(origin_, frozen_total_);
  if (!shifted.has_value())
    return std::nullopt;
  return CheckedAdd(program_time < 0 ? 0 : program_time, *shifted);
}

AttemptTime::AttemptTime(const ProgramClock &clock,
                         const HeldTimeSource *held, std::string hold_scope)
    : clock_(clock), held_(held), hold_scope_(std::move(hold_scope)) {}

void AttemptTime::Start(const bool exclude_held) noexcept {
  started_ = clock_.Now();
  held_basis_.reset();
  if (exclude_held && held_ != nullptr && !hold_scope_.empty())
    held_basis_ = held_->HeldNanoseconds(hold_scope_);
}

Nanoseconds AttemptTime::Elapsed() const {
  if (!started_.has_value())
    return 0;
  Nanoseconds elapsed = clock_.Now() - *started_;
  if (held_basis_.has_value())
    elapsed -= held_->HeldNanoseconds(hold_scope_) - *held_basis_;
  return elapsed;
}

}  // namespace manyforge::program_engine
