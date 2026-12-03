#pragma once

// The status publication's rate bound for progress (OD-415 NM-7, refined by
// OD-467 (f)): a change of progress alone is published at once, and then at
// most every 50 ms; progress inside the window is coalesced into one
// publication of the latest state at its end. A state transition is
// published at once and restarts the window (Published). This is the one
// decided timer of the run owner; it paces a display, never an outcome
// (OD-214). Loop only, no lock; time is injected.

#include "manyforge_program_engine/types.hpp"

#include <optional>

namespace manyforge::program_engine {

inline constexpr Nanoseconds kStatusPublicationInterval = 50 * kMillisecond;

class StatusRate {
 public:
  explicit StatusRate(Nanoseconds interval = kStatusPublicationInterval) : interval_(interval) {}

  /// Something visible changed at `now`: true when it is published now.
  [[nodiscard]] bool Changed(Nanoseconds now) noexcept {
    if (!last_.has_value() || now - *last_ >= interval_) {
      last_ = now;
      pending_ = false;
      return true;
    }
    pending_ = true;
    return false;
  }
  /// A transition published at `now` outside the window (OD-467 (f)): it
  /// carries every change so far, so nothing waits, and the window restarts
  /// from it.
  void Published(Nanoseconds now) noexcept {
    last_ = now;
    pending_ = false;
  }
  /// At a turn's end: true when a coalesced change is due now.
  [[nodiscard]] bool Due(Nanoseconds now) noexcept {
    if (!pending_ || now - *last_ < interval_)
      return false;
    last_ = now;
    pending_ = false;
    return true;
  }
  /// The monotonic time a coalesced change is due; nullopt when none waits.
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const noexcept {
    if (!pending_)
      return std::nullopt;
    return *last_ + interval_;
  }

 private:
  Nanoseconds interval_;
  std::optional<Nanoseconds> last_;
  bool pending_{false};
};

}  // namespace manyforge::program_engine
