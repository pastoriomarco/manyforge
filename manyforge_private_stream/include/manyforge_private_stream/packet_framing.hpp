#pragma once

// Message framing shared by ManyForge's kept SEQPACKET connections: the
// Program runner's command and status sockets (program_link.hpp) and the
// engine link (engine_link.hpp).
//
// A message is one or more packets of at most a quarter of the sending
// connection's atomic send size (so a poll that reports room always has room
// for one). Every packet of a message but its last starts with a NUL byte,
// which is not part of the message; the last packet is the message's
// remaining bytes as they are. JSON text never holds a NUL byte, so a message
// that fits one packet is that packet unchanged.
//
// Transport only: deadlines are kernel `poll()` timeouts on the real steady
// clock; no lock is taken here.

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::private_stream {

using FramingClock = std::chrono::steady_clock;
/// The end of a wait; none: no time limit.
using Deadline = std::optional<FramingClock::time_point>;

/// The first byte of every packet of a message but its last.
inline constexpr char kContinuedPacket = '\0';

/// Largest message part one send carries atomically on this connected
/// SOCK_SEQPACKET socket, at most `maximum`. Raises the socket's send buffer
/// toward `maximum` first: an accepted socket does not inherit the
/// listener's, and the kernel caps it at twice net.core.wmem_max. Linux
/// refuses a unix datagram longer than the send buffer minus 32 bytes.
[[nodiscard]] inline std::size_t AtomicResponseCapacity(
    const int fd, const std::size_t maximum) noexcept {
  const int requested = static_cast<int>(
      std::min<std::size_t>(maximum, std::numeric_limits<int>::max()));
  static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &requested,
                                 sizeof(requested)));
  int configured = 0;
  socklen_t configured_size = sizeof(configured);
  if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &configured, &configured_size) !=
      0)
    return 0U;
  return std::min(maximum,
                  static_cast<std::size_t>(std::max(configured - 32, 0)));
}

/// poll()'s timeout for `deadline`: -1 without one, else the milliseconds
/// left, rounded up (0 once passed).
[[nodiscard]] inline int PollTimeout(const Deadline &deadline) noexcept {
  if (!deadline.has_value())
    return -1;
  const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                        *deadline - FramingClock::now())
                        .count();
  return static_cast<int>(
      std::clamp<long long>(left, 0, std::numeric_limits<int>::max()));
}

/// The packet size for a connection of `capacity` atomic send bytes.
[[nodiscard]] inline std::size_t PacketSize(const std::size_t capacity) noexcept {
  return std::max<std::size_t>(capacity / 4U, 2U);
}

/// Calls `send` with each packet of the non-empty message `bytes`, each at
/// most `packet_size` bytes; stops at the first false.
template <typename Send>
[[nodiscard]] bool ForEachPacket(std::string_view bytes,
                                 const std::size_t packet_size, Send &&send) {
  std::string packet;
  while (bytes.size() > packet_size) {
    packet.assign(1U, kContinuedPacket);
    packet.append(bytes.substr(0U, packet_size - 1U));
    if (!send(std::string_view(packet)))
      return false;
    bytes.remove_prefix(packet_size - 1U);
  }
  return send(bytes);
}

/// kMore: a packet of the message was read and more follow; kLast: the
/// message's last packet was read; kEnd: the peer ended its sending (or
/// closed) first; kTruncated: it did so in the middle of a message.
enum class PacketRead {
  kMore,
  kLast,
  kEnd,
  kTruncated,
  kFailed,
  kStopped,
  kTimedOut
};

/// Waits until `deadline` for the next packet of `fd`, or for `wake` (-1:
/// none). Appends its message bytes to `out` unless they would pass `limit`
/// in all; a packet over the limit is dropped and `over` set.
[[nodiscard]] inline PacketRead ReadPacket(const int fd, const int wake,
                                           std::string &out,
                                           const std::size_t limit, bool &over,
                                           const Deadline &deadline) {
  for (;;) {
    pollfd ready[2]{{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    const int count = ::poll(ready, wake >= 0 ? 2 : 1, PollTimeout(deadline));
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0)
      return PacketRead::kFailed;
    if (wake >= 0 && (ready[1].revents & POLLIN) != 0)
      return PacketRead::kStopped;
    if (count == 0)
      return PacketRead::kTimedOut;
    if (ready[0].revents == 0)
      continue;
    // SEQPACKET: the next packet's real length (0 at the peer's end) and
    // its first byte.
    char first = 0;
    const auto size =
        ::recv(fd, &first, sizeof(first), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
      continue;
    if (size < 0)
      return PacketRead::kFailed;
    if (size == 0) {
      static_cast<void>(::recv(fd, &first, sizeof(first), MSG_DONTWAIT));
      return PacketRead::kEnd;
    }
    const bool continued = first == kContinuedPacket;
    const auto length = static_cast<std::size_t>(size);
    const auto bytes = length - (continued ? 1U : 0U);
    if (over || bytes > limit - std::min(limit, out.size())) {
      over = true;
      // A one-byte read with MSG_TRUNC dequeues the whole packet.
      if (::recv(fd, &first, sizeof(first), MSG_TRUNC | MSG_DONTWAIT) < 0)
        return PacketRead::kFailed;
      return continued ? PacketRead::kMore : PacketRead::kLast;
    }
    const auto offset = out.size();
    out.resize(offset + length);
    const auto received = ::recv(fd, out.data() + offset, length, MSG_DONTWAIT);
    if (received != size) {
      out.resize(offset);
      return PacketRead::kFailed;
    }
    if (continued)
      out.erase(offset, 1U);
    return continued ? PacketRead::kMore : PacketRead::kLast;
  }
}

/// Reads one whole message into `out` (kLast).
[[nodiscard]] inline PacketRead ReadMessage(const int fd, const int wake,
                                            std::string &out,
                                            const std::size_t limit, bool &over,
                                            const Deadline &deadline) {
  for (bool started = false;; started = true) {
    const auto result = ReadPacket(fd, wake, out, limit, over, deadline);
    if (result == PacketRead::kEnd && started)
      return PacketRead::kTruncated;
    if (result != PacketRead::kMore)
      return result;
  }
}

enum class MessageSent { kSent, kFailed, kStopped, kTimedOut };

/// Sends the message `bytes` as its packets. Waits for room until
/// `deadline`; `wake` (-1: none) ends the wait. `maximum` is the largest
/// message the connection carries (it sizes the send buffer).
[[nodiscard]] inline MessageSent SendMessage(const int fd, const int wake,
                                             const std::string_view bytes,
                                             const std::size_t maximum,
                                             const Deadline &deadline) {
  const auto capacity = AtomicResponseCapacity(fd, maximum);
  if (capacity == 0U || bytes.empty())
    return MessageSent::kFailed;
  MessageSent result = MessageSent::kSent;
  static_cast<void>(ForEachPacket(
      bytes, PacketSize(capacity), [&](const std::string_view packet) {
        for (;;) {
          const auto sent = ::send(fd, packet.data(), packet.size(),
                                   MSG_NOSIGNAL | MSG_DONTWAIT);
          if (sent == static_cast<ssize_t>(packet.size()))
            return true;
          if (sent >= 0 ||
              (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            result = MessageSent::kFailed;
            return false;
          }
          pollfd ready[2]{{fd, POLLOUT, 0}, {wake, POLLIN, 0}};
          const int count =
              ::poll(ready, wake >= 0 ? 2 : 1, PollTimeout(deadline));
          if (count < 0 && errno != EINTR) {
            result = MessageSent::kFailed;
            return false;
          }
          if (wake >= 0 && (ready[1].revents & POLLIN) != 0) {
            result = MessageSent::kStopped;
            return false;
          }
          if (count == 0) {
            result = MessageSent::kTimedOut;
            return false;
          }
        }
      }));
  return result;
}

}  // namespace manyforge::private_stream
