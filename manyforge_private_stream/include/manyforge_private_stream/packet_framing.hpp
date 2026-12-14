#pragma once

// Message framing shared by ManyForge's kept SEQPACKET connections: the
// Program runner's command and status sockets (program_link.hpp), the engine
// link (engine_link.hpp), History's link and the Manager's command replies.
//
// A message is one or more packets of at most a quarter of the sending
// connection's atomic send size (so a poll that reports room always has room
// for one). EVERY packet starts with one marker byte, which is not part of
// the message: kMorePacket (more packets of this message follow) or
// kLastPacket (the message's last packet) (OD-470 (bl) 139; it replaces the
// NUL continuation byte, which left a one-packet message unmarked). A packet
// with any other first byte is malformed: the read fails (kFailed), as a
// packet the reader cannot take. The marker travels as its own iovec, so
// neither side copies the message to add or remove it.
//
// Transport only: deadlines are kernel `poll()` timeouts on the real steady
// clock; no lock is taken here.

#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>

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

/// The first byte of every packet: more of the message follows, or this is
/// its last packet.
inline constexpr char kMorePacket = '\x01';
inline constexpr char kLastPacket = '\x02';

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

/// The packet size (marker included) for a connection of `capacity` atomic
/// send bytes.
[[nodiscard]] inline std::size_t PacketSize(const std::size_t capacity) noexcept {
  return std::max<std::size_t>(capacity / 4U, 2U);
}

/// Calls `send(marker, part)` for each packet of the non-empty message
/// `bytes`: the packet is the marker byte followed by `part`, at most
/// `packet_size` bytes in all; stops at the first false. No copy: `part` is a
/// view of `bytes`.
template <typename Send>
[[nodiscard]] bool ForEachPacket(std::string_view bytes,
                                 const std::size_t packet_size, Send &&send) {
  const std::size_t part_size = packet_size - 1U;
  while (bytes.size() > part_size) {
    if (!send(kMorePacket, bytes.substr(0U, part_size)))
      return false;
    bytes.remove_prefix(part_size);
  }
  return send(kLastPacket, bytes);
}

/// One packet `marker` + `part` as one SEQPACKET datagram (two iovecs).
/// Returns ::sendmsg's result.
[[nodiscard]] inline ssize_t SendPacket(const int fd, const char marker,
                                        const std::string_view part,
                                        const int flags) noexcept {
  char head = marker;
  iovec pieces[2]{{&head, 1U},
                  {const_cast<char *>(part.data()), part.size()}};
  msghdr message{};
  message.msg_iov = pieces;
  message.msg_iovlen = 2;
  return ::sendmsg(fd, &message, flags);
}

/// kMore: a packet of the message was read and more follow; kLast: the
/// message's last packet was read; kEnd: the peer ended its sending (or
/// closed) first; kTruncated: it did so in the middle of a message; kFailed:
/// a socket error (errno names it); kMalformed: a packet without a valid
/// marker (dequeued; errno says nothing about it: OD-518 G-9).
enum class PacketRead {
  kMore,
  kLast,
  kEnd,
  kTruncated,
  kFailed,
  kMalformed,
  kStopped,
  kTimedOut
};

/// Waits until `deadline` for the next packet of `fd`, or for `wake` (-1:
/// none). Appends its message bytes to `out` unless they would pass `limit`
/// in all; a packet over the limit is dropped and `over` set. On kFailed,
/// `failure` (when given) is the failing call's errno, or 0 for a packet
/// read short.
[[nodiscard]] inline PacketRead ReadPacket(const int fd, const int wake,
                                           std::string &out,
                                           const std::size_t limit, bool &over,
                                           const Deadline &deadline,
                                           int *const failure = nullptr) {
  const auto failed = [failure](const int error) {
    if (failure != nullptr)
      *failure = error;
    return PacketRead::kFailed;
  };
  for (;;) {
    pollfd ready[2]{{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    const int count = ::poll(ready, wake >= 0 ? 2 : 1, PollTimeout(deadline));
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0)
      return failed(errno);
    if (wake >= 0 && (ready[1].revents & POLLIN) != 0)
      return PacketRead::kStopped;
    if (count == 0)
      return PacketRead::kTimedOut;
    if (ready[0].revents == 0)
      continue;
    // SEQPACKET: the next packet's real length (0 at the peer's end) and
    // its marker.
    char marker = 0;
    const auto size =
        ::recv(fd, &marker, sizeof(marker), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
      continue;
    if (size < 0)
      return failed(errno);
    if (size == 0) {
      static_cast<void>(::recv(fd, &marker, sizeof(marker), MSG_DONTWAIT));
      return PacketRead::kEnd;
    }
    if (marker != kMorePacket && marker != kLastPacket) {
      // Malformed: dequeue it (a one-byte read with MSG_TRUNC takes the
      // whole packet) and report it as such.
      static_cast<void>(::recv(fd, &marker, sizeof(marker), MSG_TRUNC | MSG_DONTWAIT));
      return PacketRead::kMalformed;
    }
    const bool more = marker == kMorePacket;
    const auto bytes = static_cast<std::size_t>(size) - 1U;
    if (over || bytes > limit - std::min(limit, out.size())) {
      over = true;
      if (::recv(fd, &marker, sizeof(marker), MSG_TRUNC | MSG_DONTWAIT) < 0)
        return failed(errno);
      return more ? PacketRead::kMore : PacketRead::kLast;
    }
    const auto offset = out.size();
    out.resize(offset + bytes);
    iovec pieces[2]{{&marker, 1U}, {out.data() + offset, bytes}};
    msghdr message{};
    message.msg_iov = pieces;
    message.msg_iovlen = 2;
    const auto received = ::recvmsg(fd, &message, MSG_DONTWAIT);
    if (received != size) {
      const int error = received < 0 ? errno : 0;
      out.resize(offset);
      return failed(error);
    }
    return more ? PacketRead::kMore : PacketRead::kLast;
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
      bytes, PacketSize(capacity), [&](const char marker, const std::string_view part) {
        for (;;) {
          const auto sent =
              SendPacket(fd, marker, part, MSG_NOSIGNAL | MSG_DONTWAIT);
          if (sent == static_cast<ssize_t>(part.size() + 1U))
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
