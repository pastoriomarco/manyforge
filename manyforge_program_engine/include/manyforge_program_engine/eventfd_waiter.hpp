#pragma once

// The production LoopWaiter: one eventfd (contract §1: the loop waits on one
// eventfd with the earliest Program-clock deadline). Signal writes the
// eventfd, which is async-signal-safe, so the stop signal handler can wake
// the loop too.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/types.hpp"

#include <optional>

namespace manyforge::program_engine {

class EventFdWaiter final : public LoopWaiter {
 public:
  /// Throws std::runtime_error when no eventfd can be made (start-up only).
  explicit EventFdWaiter(const MonotonicClock &clock);
  ~EventFdWaiter() override;
  EventFdWaiter(const EventFdWaiter &) = delete;
  EventFdWaiter &operator=(const EventFdWaiter &) = delete;

  void Signal() noexcept override;
  void Wait(std::optional<Nanoseconds> deadline) override;

  /// For a signal handler: write(fd, 8-byte 1) wakes the loop.
  [[nodiscard]] int fd() const noexcept { return fd_; }

 private:
  const MonotonicClock &clock_;
  int fd_;
};

}  // namespace manyforge::program_engine
