#include "manyforge_program_engine/eventfd_waiter.hpp"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace manyforge::program_engine {

EventFdWaiter::EventFdWaiter() : fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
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

}  // namespace manyforge::program_engine
