#pragma once

// Server side shared by ManyForge's private SEQPACKET streams (the execution
// host's event stream; the Manager's status stream).
//
// One frame per packet, RFC 8785 canonical JSON. Each admitted subscriber is
// served by its own writer thread, which holds nothing but its own
// connection: a slow or dead reader only holds its own writer. A send that
// finds no room waits for `POLLOUT` in 100 ms slices (so a stop is seen) up to
// the caller's deadline, then gives up; the caller ends that subscription.
// A supervised role session of a stream (SendMarkedPacketUntilWake) has no
// deadline: it waits for room, the peer's close or the stream's stop.
//
// This is transport, not core logic: deadlines are kernel `poll()` timeouts on
// the real steady clock. What each stream accepts, reads and writes (its
// socket, its subscribe packet, its writer body, its codes and version) stays
// with that stream; this header holds only the parts both share.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace manyforge::private_stream {

/// Owns one descriptor; closes it on destruction. Move-only.
class Fd final {
public:
  explicit Fd(const int value = -1) noexcept : value_(value) {}
  ~Fd() {
    if (value_ >= 0)
      ::close(value_);
  }
  Fd(Fd &&other) noexcept : value_(std::exchange(other.value_, -1)) {}
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  Fd &operator=(Fd &&) = delete;
  [[nodiscard]] int get() const noexcept { return value_; }

private:
  int value_;
};

namespace detail {
/// Calls `send()` (one non-blocking datagram of `size` bytes) until it sends
/// whole, waiting for room as SendFrameBytes says.
template <typename Send>
[[nodiscard]] bool SendWaiting(const int fd, const std::size_t size, Send &&send,
                               const std::chrono::milliseconds send_deadline,
                               const std::stop_token &stop) noexcept {
  const auto deadline = std::chrono::steady_clock::now() + send_deadline;
  for (;;) {
    const auto sent = send();
    if (sent == static_cast<ssize_t>(size))
      return true;
    if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
      return false;
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline)
      return false;
    // A full socket buffer: wait for room in short slices so a stop is
    // seen promptly; nothing else waits on this writer.
    pollfd outbound{fd, POLLOUT, 0};
    static_cast<void>(::poll(&outbound, 1, 100));
  }
}
}  // namespace detail

/// Sends one marked packet of a framed message (packet_framing.hpp: `marker`
/// then `part`, one datagram), waiting for room as SendFrameBytes does.
[[nodiscard]] inline bool
SendMarkedPacket(const int fd, const char marker, const std::string_view part,
                 const std::chrono::milliseconds send_deadline,
                 const std::stop_token stop) noexcept {
  return detail::SendWaiting(
      fd, part.size() + 1U,
      [&] { return SendPacket(fd, marker, part, MSG_NOSIGNAL | MSG_DONTWAIT); },
      send_deadline, stop);
}

/// As SendMarkedPacket, with no deadline, for a client that must never be
/// dropped for being slow (a supervised role session). Waits for the socket to
/// be writable, the peer to close or `wake_fd` to become readable (an eventfd
/// the caller raises on its stop); both in one poll, no slicing and no clock.
/// Returns false when the peer is gone, the send failed or the wake was
/// raised.
[[nodiscard]] inline bool
SendMarkedPacketUntilWake(const int fd, const char marker, const std::string_view part,
                          const int wake_fd) noexcept {
  for (;;) {
    const auto sent = SendPacket(fd, marker, part, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == static_cast<ssize_t>(part.size() + 1U))
      return true;
    if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
      return false;
    pollfd waits[2] = {{fd, POLLOUT, 0}, {wake_fd, POLLIN, 0}};
    if (::poll(waits, 2, -1) < 0 && errno != EINTR)
      return false;
    if ((waits[1].revents & POLLIN) != 0 || (waits[0].revents & (POLLERR | POLLNVAL)) != 0)
      return false;
  }
}

/// Sends `bytes` (one already encoded frame) as one packet, or returns false:
/// the frame is empty or above `max_bytes`, the peer is gone, `stop` was
/// requested, or the socket had no room for `send_deadline`.
[[nodiscard]] inline bool
SendFrameBytes(const int fd, const std::string_view bytes,
               const std::size_t max_bytes,
               const std::chrono::milliseconds send_deadline,
               const std::stop_token stop) noexcept {
  if (bytes.empty() || bytes.size() > max_bytes)
    return false;
  return detail::SendWaiting(
      fd, bytes.size(),
      [&] { return ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT); },
      send_deadline, stop);
}

/// As SendFrameBytes, for one frame held in `parts` (concatenated in order,
/// one packet: one ::sendmsg with an iovec per part), so a frame assembled
/// from bytes held elsewhere is sent without being copied into one buffer.
template <std::size_t N>
[[nodiscard]] bool SendFrameParts(const int fd, const std::array<std::string_view, N> &parts,
                                  const std::size_t max_bytes,
                                  const std::chrono::milliseconds send_deadline,
                                  const std::stop_token stop) noexcept {
  std::array<iovec, N> pieces{};
  std::size_t size = 0U;
  for (std::size_t index = 0U; index < N; ++index) {
    pieces[index] = iovec{const_cast<char *>(parts[index].data()), parts[index].size()};
    size += parts[index].size();
  }
  if (size == 0U || size > max_bytes)
    return false;
  msghdr message{};
  message.msg_iov = pieces.data();
  message.msg_iovlen = N;
  return detail::SendWaiting(
      fd, size, [&] { return ::sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT); },
      send_deadline, stop);
}

/// True when the connected peer runs as this process's effective user.
[[nodiscard]] inline bool PeerIsSameUser(const int fd) noexcept {
  ucred peer{};
  socklen_t peer_size = sizeof(peer);
  return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) == 0 &&
         peer_size == sizeof(peer) && peer.uid == ::geteuid();
}

/// The bounds and texts of one stream's subscriber pool.
struct SubscriberPoolOptions final {
  /// Concurrent subscribers; one more is refused with the "full" error.
  std::size_t max_subscribers{};
  /// The "full" error frame, encoded once at configuration by the stream's
  /// owner in its own schema's root (its error message, typed details:
  /// OD-470 (p), decision 8); sent as is.
  std::string full_frame;
  /// The bound and send deadline used for the "full" error frame.
  std::size_t max_frame_bytes{};
  std::chrono::milliseconds send_deadline{};
  /// For a stream whose client sends its opening packets right after
  /// connecting: the time from the admission within which a refused client's
  /// opening arrives (the stream's own opening limit).
  std::chrono::milliseconds refusal_read_deadline{};
  /// The packets of that opening (zero: the client sends nothing first and is
  /// sent the "full" error at once). A refused client's opening packets are
  /// all read and discarded first, together within `refusal_read_deadline`:
  /// a packet left unread makes the close reset the connection, and the
  /// client loses the "full" error (OD-499 (54)).
  std::size_t refusal_opening_packets{};
};

/// Reads and discards up to `packets` packets of `fd`, together within
/// `deadline`; returns early when the peer sends nothing more in time or
/// hangs up.
inline void DiscardOpeningPackets(const int fd, const std::size_t packets,
                                  const std::chrono::milliseconds deadline) noexcept {
  using Clock = std::chrono::steady_clock;
  const auto until = Clock::now() + deadline;
  for (std::size_t packet = 0U; packet < packets; ++packet) {
    pollfd inbound{fd, POLLIN, 0};
    int ready = -1;
    do {
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
      ready = ::poll(&inbound, 1, static_cast<int>(std::max<std::int64_t>(left.count(), 0)));
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0 || (inbound.revents & POLLIN) == 0)
      return;
    // SEQPACKET: a one-byte read with MSG_TRUNC dequeues the whole packet.
    char byte = 0;
    if (::recv(fd, &byte, sizeof(byte), MSG_DONTWAIT | MSG_TRUNC) <= 0)
      return;
  }
}

/// The subscribers of one stream: at most `max_subscribers` writer threads,
/// one per connection. `Admit` and the destructor are called by one thread
/// only (the stream's acceptor); thread creation and the reaping
/// of finished writers happen there.
class SubscriberPool final {
public:
  /// Serves one subscriber until it fails, disconnects or `stop`; must not
  /// throw. The connection closes when it returns.
  using Serve = std::function<void(int client, std::stop_token stop)>;

  explicit SubscriberPool(SubscriberPoolOptions options)
      : options_(std::move(options)) {}

  SubscriberPool(const SubscriberPool &) = delete;
  SubscriberPool &operator=(const SubscriberPool &) = delete;

  /// Stops every writer (each sees it within one send slice or at once in
  /// its wait) and joins it; each connection closes with its writer.
  ~SubscriberPool() { writers_.clear(); }

  /// Reaps finished writers, then either starts `serve` on its own thread
  /// for `client` or, at the cap, discards `client`'s opening packets
  /// (`refusal_opening_packets`, within `refusal_read_deadline`), sends the
  /// "full" error (`stop` ends that send early) and closes `client`.
  void Admit(Fd client, Serve serve, const std::stop_token stop) {
    writers_.remove_if([](const Writer &writer) { return writer.done->load(); });
    if (writers_.size() >= options_.max_subscribers) {
      DiscardOpeningPackets(client.get(), options_.refusal_opening_packets,
                            options_.refusal_read_deadline);
      static_cast<void>(SendFrameBytes(client.get(), options_.full_frame,
                                       options_.max_frame_bytes, options_.send_deadline, stop));
      return;
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    writers_.push_back(Writer{
        done,
        std::jthread([done, serve = std::move(serve),
                      fd = std::make_shared<Fd>(std::move(client))](
                         const std::stop_token writer_stop) {
          serve(fd->get(), writer_stop);
          done->store(true);
        })});
  }

private:
  struct Writer final {
    std::shared_ptr<std::atomic<bool>> done;
    std::jthread thread;
  };

  SubscriberPoolOptions options_;
  std::list<Writer> writers_;
};

/// Accepts subscribers on the listening `socket` (its own thread, the
/// stream's acceptor) until `stop` or a socket failure, admitting each peer
/// of this process's user into one pool; then ends every subscription (each
/// writer sees the stop within one send slice) and returns once they are
/// closed. `serve` runs on each subscriber's writer thread.
inline void AcceptSubscribers(const int socket, SubscriberPoolOptions options,
                              const SubscriberPool::Serve &serve,
                              const std::stop_token stop) noexcept {
  Fd wake(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.get() < 0)
    return;
  const std::stop_callback wake_on_stop(stop, [&wake] {
    const std::uint64_t one = 1U;
    // An eventfd write only fails when the counter is already non-zero
    // (EAGAIN): the poll loop is woken either way.
    [[maybe_unused]] const auto written =
        ::write(wake.get(), &one, sizeof(one));
  });
  // Declared after the stop wake: destroyed first, it stops and joins
  // every writer; each socket closes with its writer.
  SubscriberPool writers(std::move(options));
  while (!stop.stop_requested()) {
    pollfd ready[2]{{socket, POLLIN, 0}, {wake.get(), POLLIN, 0}};
    const int count = ::poll(ready, 2, -1);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0 || stop.stop_requested() ||
        (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
      break;
    if ((ready[0].revents & POLLIN) == 0)
      continue;
    Fd client(::accept4(socket, nullptr, nullptr,
                        SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (client.get() < 0 || !PeerIsSameUser(client.get()))
      continue;
    writers.Admit(std::move(client), serve, stop);
  }
}

} // namespace manyforge::private_stream
