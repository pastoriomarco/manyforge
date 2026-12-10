#pragma once

#include <poll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <manyforge_private_stream/packet_framing.hpp>

namespace manyforge::headless::detail {

/// How a wait of one Manager local exchange ended (OD-296 (a), OD-306 (a)).
enum class LocalPeerWaitEnd {
  kReady,       ///< the awaited events are ready
  kPeerClosed,  ///< the peer closed or failed the connection
  kStopped,     ///< the caller's stop came
};

/// Waits for `events` on `fd` with no time limit (OD-296 (a), OD-306 (a)):
/// it ends on the events, on the peer closing or failing the connection, or
/// on the caller's stop: `stop_fd` (-1: none) becoming readable, an eventfd
/// that stays readable once written. That is the lane's own stop or the
/// application stop's abandon signal, or, where the abandon signal is
/// already written for the whole stop (the application-stop Halt), the
/// forced-stop signal (OD-497 (20) M15). The stop is checked first. A failed
/// poll throws.
inline LocalPeerWaitEnd WaitForLocalPeer(const int fd, const short events, const int stop_fd) {
  std::array<pollfd, 2U> descriptors{{{fd, events, 0}, {stop_fd, POLLIN, 0}}};
  const nfds_t count = stop_fd >= 0 ? 2U : 1U;
  for (;;) {
    descriptors[0].revents = 0;
    descriptors[1].revents = 0;
    if (::poll(descriptors.data(), count, -1) < 0) {
      if (errno == EINTR) continue;
      throw std::system_error(errno, std::generic_category(),
                              "local exchange wait failed");
    }
    if (count == 2U && (descriptors[1].revents & POLLIN) != 0)
      return LocalPeerWaitEnd::kStopped;
    if ((descriptors[0].revents & events) != 0) return LocalPeerWaitEnd::kReady;
    if ((descriptors[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0)
      return LocalPeerWaitEnd::kPeerClosed;
  }
}

/// `request` sent on `connection` as ONE packet, as the peers of the
/// Manager's local exchanges take it: the engine's P3 liveness server
/// (program_link.cpp ProgramLivenessServer) and the execution host's
/// execution sockets (one ExecutionCommand frame per packet). The marked
/// framing of packet_framing.hpp is not theirs (its list of connections).
/// True when sent; false when the peer closed the connection first (its
/// answer, if any, is then already queued). A full socket calls `wait`
/// (true: writable again; false: closed). Throws when the request cannot be
/// one packet of this connection or the send fails otherwise.
template <class Wait>
bool SendLocalRequest(const int connection, const std::string_view request,
                      const std::string &label, const std::size_t maximum_bytes,
                      Wait &&wait) {
  if (private_stream::AtomicResponseCapacity(connection, maximum_bytes) < request.size())
    throw std::runtime_error("Manager daemon: " + label +
                             " request exceeds the connection's packet size");
  for (;;) {
    const auto sent = ::send(connection, request.data(), request.size(),
                             MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == static_cast<ssize_t>(request.size())) return true;
    if (sent < 0 && errno == EINTR) continue;
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (wait()) continue;
      return false;
    }
    if (sent < 0 && (errno == EPIPE || errno == ECONNRESET)) return false;
    throw std::runtime_error("Manager daemon: " + label + " request was not sent exactly");
  }
}

/// How reading the one reply packet of a local exchange ended.
enum class LocalReplyRead { kReply, kNotYet, kClosed, kOversized };

/// The one reply packet of `connection` (at most `maximum_bytes`), read
/// without waiting, as the peers send it (one packet, no marker).
inline LocalReplyRead ReadLocalReply(const int connection, const std::size_t maximum_bytes,
                                     std::string &reply) {
  reply.resize(maximum_bytes + 1U);
  ssize_t received = -1;
  // C21: a peer that closed with the request unread resets the connection,
  // and the reset is reported before the answer it sent first (a host
  // lane's `execution_command_lane_busy`); that answer is read on.
  bool reset_reported = false;
  do {
    received = ::recv(connection, reply.data(), reply.size(), MSG_DONTWAIT | MSG_TRUNC);
  } while (received < 0 &&
           (errno == EINTR || (errno == ECONNRESET && !std::exchange(reset_reported, true))));
  if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    reply.clear();
    return LocalReplyRead::kNotYet;
  }
  if (received <= 0) {
    reply.clear();
    return LocalReplyRead::kClosed;
  }
  if (static_cast<std::size_t>(received) > maximum_bytes) {
    reply.clear();
    return LocalReplyRead::kOversized;
  }
  reply.resize(static_cast<std::size_t>(received));
  return LocalReplyRead::kReply;
}

}  // namespace manyforge::headless::detail
