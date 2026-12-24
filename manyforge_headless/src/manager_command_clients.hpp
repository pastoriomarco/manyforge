#pragma once

// The one-shot clients of the Manager's command socket (SX-3021, C3, C16).
// A client holds one of a fixed number of slots from its accept until its
// descriptor closes: waiting for its request on the scene lane, handed to the
// command lane, at the run-start worker, or waiting for its reply's packets.
// One more is accepted, answered `manager_command_lane_busy` and closed at
// once, so no holder grows. A full descriptor table (EMFILE, ENFILE) is a
// defect (OD-529: another descriptor user broke its bound): the Manager
// raises `manager_descriptors_exhausted` once, the connection waits in the
// backlog and accepting pauses until a slot is released; it never ends the
// lane.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace manyforge::headless::detail {

/// The Manager process's own descriptor ceiling: its RLIMIT_NOFILE soft
/// limit, and never more than this (a container's limit can be a million).
inline constexpr std::uint64_t kManagerDescriptorCeiling = 4096U;

/// C16: the one-shot client capacity, at configuration. The descriptors left
/// under the ceiling once the Manager's standing ones (`open`) and its other
/// listeners' declared connections (`declared`) are counted; half of them,
/// so the Manager's own short-lived descriptors (its exchanges with the
/// execution host and the Program engine, its journals and files) keep the
/// other half. 0: the ceiling is too low, refused at configuration.
[[nodiscard]] constexpr std::size_t CommandClientCapacity(const std::uint64_t ceiling,
                                                          const std::size_t open,
                                                          const std::size_t declared) noexcept {
  const auto bounded = ceiling < kManagerDescriptorCeiling ? ceiling : kManagerDescriptorCeiling;
  const auto committed = static_cast<std::uint64_t>(open) + declared;
  return bounded > committed ? static_cast<std::size_t>((bounded - committed) / 2U) : 0U;
}

/// The descriptors this process holds now (its /proc/self/fd entries).
[[nodiscard]] inline std::size_t OpenDescriptorCount() {
  std::size_t count = 0U;
  for ([[maybe_unused]] const auto &entry :
       std::filesystem::directory_iterator("/proc/self/fd"))
    ++count;
  // The iterator's own directory descriptor.
  return count > 0U ? count - 1U : 0U;
}

/// The fixed number of one-shot client slots. Taken by the scene lane at
/// accept; released by whichever thread closes the client, which then
/// signals `released_fd()` (the scene lane polls it while accepting is
/// paused). Outlives every slot (declared before their holders).
class CommandClientSlots final {
 public:
  /// One taken slot, released when it ends; empty when default made.
  class Slot final {
   public:
    Slot() noexcept = default;
    Slot(Slot &&other) noexcept : slots_(std::exchange(other.slots_, nullptr)) {}
    Slot &operator=(Slot &&other) noexcept {
      if (this != &other) {
        Release();
        slots_ = std::exchange(other.slots_, nullptr);
      }
      return *this;
    }
    Slot(const Slot &) = delete;
    Slot &operator=(const Slot &) = delete;
    ~Slot() { Release(); }
    [[nodiscard]] bool Held() const noexcept { return slots_ != nullptr; }
    void Release() noexcept {
      if (auto *const slots = std::exchange(slots_, nullptr)) slots->Release();
    }

   private:
    friend class CommandClientSlots;
    explicit Slot(CommandClientSlots *slots) noexcept : slots_(slots) {}
    CommandClientSlots *slots_{};
  };

  explicit CommandClientSlots(const std::size_t capacity)
      : capacity_(capacity), released_fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
    if (capacity_ == 0U)
      // The Manager's descriptor ceiling leaves no command client capacity.
      throw core::ProblemError("manager.command_clients.capacity", core::ProblemKind::out_of_range);
    if (released_fd_ < 0)
      throw core::ProblemError("manager.command_clients.release_signal",
                               core::ProblemKind::invalid_value,
                               std::system_error(errno, std::generic_category()).what());
  }
  ~CommandClientSlots() { static_cast<void>(::close(released_fd_)); }
  CommandClientSlots(const CommandClientSlots &) = delete;
  CommandClientSlots &operator=(const CommandClientSlots &) = delete;

  /// Readable once a slot was released since the last `TakeReleased`.
  [[nodiscard]] int released_fd() const noexcept { return released_fd_; }
  void TakeReleased() noexcept {
    std::uint64_t count = 0U;
    [[maybe_unused]] const auto read = ::read(released_fd_, &count, sizeof(count));
  }

  /// A slot, or an empty one when all are held.
  [[nodiscard]] Slot TryTake() noexcept {
    const std::lock_guard lock(mutex_);
    if (held_ >= capacity_) return Slot{};
    ++held_;
    return Slot{this};
  }
  [[nodiscard]] std::size_t held() const noexcept {
    const std::lock_guard lock(mutex_);
    return held_;
  }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

 private:
  void Release() noexcept {
    {
      const std::lock_guard lock(mutex_);
      --held_;
    }
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto written = ::write(released_fd_, &one, sizeof(one));
  }

  const std::size_t capacity_;
  const int released_fd_;
  mutable std::mutex mutex_;  // leaf: the count only
  std::size_t held_{};
};

enum class CommandAcceptEnd {
  kNone,              // no connection waited, or one of another user (closed)
  kAdmitted,          // `client` holds `slot`
  kBusy,              // every slot held: answered and closed
  kOutOfDescriptors,  // EMFILE or ENFILE: the connection waits in the backlog
};

struct AcceptedCommandClient final {
  CommandAcceptEnd end{CommandAcceptEnd::kNone};
  int client{-1};
  CommandClientSlots::Slot slot;
  /// kOutOfDescriptors: EMFILE or ENFILE.
  int error{};
};

/// Accepts one waiting connection of the non-blocking `listening` socket.
/// Never waits. A client of another user is closed; one beyond the slots is
/// answered `answer_busy(client)` and closed, its one request taken first
/// when it is there. Any accept failure other than
/// those of an empty backlog or a full descriptor table throws.
[[nodiscard]] inline AcceptedCommandClient AcceptCommandClient(
    const int listening, CommandClientSlots &slots,
    const std::function<void(int)> &answer_busy) {
  AcceptedCommandClient accepted;
  const int client = ::accept4(listening, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
  if (client < 0) {
    if (errno == EMFILE || errno == ENFILE) {
      accepted.end = CommandAcceptEnd::kOutOfDescriptors;
      accepted.error = errno;
      return accepted;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED)
      return accepted;
    throw core::ProblemError("manager.command_lane.accept", core::ProblemKind::invalid_value,
                             std::system_error(errno, std::generic_category()).what());
  }
  if (!private_stream::PeerIsSameUser(client)) {
    static_cast<void>(::close(client));
    return accepted;
  }
  accepted.slot = slots.TryTake();
  if (!accepted.slot.Held()) {
    // A one-shot client sends one request packet: take it when it is here,
    // without waiting, so the close does not reset the connection (one
    // packet at most; a client's reset still leaves the answer buffered).
    static_cast<void>(::recv(client, nullptr, 0U, MSG_DONTWAIT | MSG_TRUNC));
    answer_busy(client);
    static_cast<void>(::close(client));
    accepted.end = CommandAcceptEnd::kBusy;
    return accepted;
  }
  accepted.end = CommandAcceptEnd::kAdmitted;
  accepted.client = client;
  return accepted;
}

/// OD-529: the Manager section's `fault` member for a full descriptor table
/// at the command listener (`error`: EMFILE, the process's own limit, or
/// ENFILE, the system's): the typed error, its reason naming the limit.
[[nodiscard]] inline content_identity::CanonicalValue ManagerDescriptorsExhaustedFault(
    const int error) {
  return core::ErrorCanonicalValue(core::MakeError(
      "manager_descriptors_exhausted", error == ENFILE
                                           ? core::ErrorReason::system_descriptor_limit
                                           : core::ErrorReason::process_descriptor_limit));
}

}  // namespace manyforge::headless::detail
