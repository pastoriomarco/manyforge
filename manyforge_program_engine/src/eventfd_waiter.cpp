#include "manyforge_program_engine/eventfd_waiter.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string>

namespace manyforge::program_engine {

EventFdWaiter::EventFdWaiter(const MonotonicClock &clock)
    : clock_(clock), fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (fd_ < 0)
    throw std::runtime_error(std::string("eventfd failed: ") +
                             std::strerror(errno));
}

EventFdWaiter::~EventFdWaiter() { ::close(fd_); }

void EventFdWaiter::Signal() noexcept {
  const std::uint64_t one = 1U;
  // Fails only when the counter is already at its maximum: woken either way.
  [[maybe_unused]] const auto written = ::write(fd_, &one, sizeof(one));
}

void EventFdWaiter::Wait(const std::optional<Nanoseconds> deadline) {
  pollfd watched{fd_, POLLIN, 0};
  timespec timeout{};
  const timespec *limit = nullptr;
  if (deadline.has_value()) {
    Nanoseconds remaining = *deadline - clock_.Now();
    if (remaining < 0)
      remaining = 0;
    timeout.tv_sec = static_cast<time_t>(remaining / kSecond);
    timeout.tv_nsec = static_cast<long>(remaining % kSecond);
    limit = &timeout;
  }
  // EINTR (the stop signal) ends the wait like a Signal: the loop checks its
  // stop flag after each wait.
  const int ready = ::ppoll(&watched, 1U, limit, nullptr);
  if (ready > 0) {
    std::uint64_t count = 0U;
    [[maybe_unused]] const auto read = ::read(fd_, &count, sizeof(count));
  }
}

}  // namespace manyforge::program_engine
