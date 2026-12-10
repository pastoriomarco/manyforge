#pragma once

// The loop's wake descriptor: one eventfd in the loop's epoll set
// (EventLoop::SetWakeFd; OD-470 (aw) N1). Signal writes it, which is
// async-signal-safe, so the stop signal handler wakes the loop too; the loop
// drains it when it reads it.

namespace manyforge::program_engine {

class EventFdWaiter final {
 public:
  /// Throws std::runtime_error when no eventfd can be made (start-up only).
  EventFdWaiter();
  ~EventFdWaiter();
  EventFdWaiter(const EventFdWaiter &) = delete;
  EventFdWaiter &operator=(const EventFdWaiter &) = delete;

  /// Any thread (also a signal handler: write(fd, 8-byte 1)).
  void Signal() noexcept;
  [[nodiscard]] int fd() const noexcept { return fd_; }

 private:
  int fd_;
};

}  // namespace manyforge::program_engine
