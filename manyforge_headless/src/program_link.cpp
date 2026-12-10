// The Program engine's sockets and the Manager's relay sockets (OD-380 D5);
// see program_link.hpp.

#include "manyforge_headless/program_link.hpp"

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p4_encode.generated.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>

namespace manyforge::headless::gateway {
namespace {

using private_stream::Deadline;
using private_stream::Fd;
using private_stream::ReadMessage;
using private_stream::ReadPacket;
using private_stream::SendMessage;
using Clock = private_stream::FramingClock;
using Read = private_stream::PacketRead;
using Sent = private_stream::MessageSent;

constexpr std::string_view kRunnerProducer = "program_runner";
constexpr std::string_view kSocketUnavailable = "program_runner_socket_unavailable";
/// A records reader that takes no frame for this long is dropped (the
/// WebSocket's former ping timeout).
constexpr std::chrono::milliseconds kStatusSendDeadline{20000};

void Signal(const int wake) noexcept {
  const std::uint64_t one = 1U;
  // Fails only when the counter is already non-zero: woken either way.
  [[maybe_unused]] const auto written = ::write(wake, &one, sizeof(one));
}

[[nodiscard]] Fd NewEventFd() {
  Fd wake(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.get() < 0)
    throw std::runtime_error(std::string("eventfd failed: ") +
                             std::strerror(errno));
  return wake;
}

[[nodiscard]] GatewayError RunnerError(const std::string_view code,
                                       const std::string_view message,
                                       const std::string_view transport_error = {}) {
  content_identity::CanonicalValue::Object details;
  if (!transport_error.empty())
    details.emplace_back(
        "transport_error",
        content_identity::CanonicalValue(std::string(transport_error)));
  return GatewayError(std::string(code), std::string(message), std::move(details),
                      std::string(kRunnerProducer));
}

[[nodiscard]] GatewayError Unavailable(const std::string_view transport_error) {
  return RunnerError("program_runner_unavailable",
                     "independent Program runner is unavailable",
                     transport_error);
}

}  // namespace

// ---------------------------------------------------------------------------
// ProgramSocket
// ---------------------------------------------------------------------------

struct ProgramSocket::State {
  State(const std::filesystem::path &root, const std::string_view leaf_name)
      : leaf(leaf_name) {
    directory = std::make_unique<Fd>(::open(
        root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory->get() < 0)
      Fail("open the Program socket root");
    struct stat status {};
    if (::fstat(directory->get(), &status) != 0)
      Fail("inspect the Program socket root");
    if (!S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() ||
        (status.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        (status.st_mode & S_IRWXU) != S_IRWXU)
      Refuse("the Program socket root is not a private directory of this user");
    const std::string lock_name = "." + leaf + ".lock";
    lock = std::make_unique<Fd>(::openat(
        directory->get(), lock_name.c_str(),
        O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR));
    if (lock->get() < 0)
      Fail("open the Program socket lock");
    struct stat lock_status {};
    if (::fstat(lock->get(), &lock_status) != 0)
      Fail("inspect the Program socket lock");
    if (!S_ISREG(lock_status.st_mode))
      Refuse("the Program socket lock is not a regular file");
    if (::flock(lock->get(), LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK)
        Refuse("another Program runner already serves " + leaf + " in this root");
      Fail("acquire the Program socket lock");
    }
    struct stat existing {};
    if (::fstatat(directory->get(), leaf.c_str(), &existing,
                  AT_SYMLINK_NOFOLLOW) == 0) {
      // Under the lock: a socket left by an ended server of this user is
      // replaced.
      if (!S_ISSOCK(existing.st_mode) || existing.st_uid != ::geteuid())
        Refuse("the Program socket path is not a socket");
      if (::unlinkat(directory->get(), leaf.c_str(), 0) != 0)
        Fail("remove a stale Program socket");
    } else if (errno != ENOENT) {
      Fail("inspect the Program socket path");
    }
    const std::string address_text = "/proc/self/fd/" +
                                      std::to_string(directory->get()) + "/" +
                                      leaf;
    sockaddr_un address{};
    if (address_text.size() >= sizeof(address.sun_path))
      Refuse("the Program socket path exceeds the AF_UNIX bound");
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, address_text.c_str(), address_text.size() + 1U);
    listener = std::make_unique<Fd>(
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (listener->get() < 0)
      Fail("create the Program socket");
    if (::bind(listener->get(), reinterpret_cast<const sockaddr *>(&address),
               sizeof(address)) != 0)
      Fail("bind the Program socket");
    struct stat bound_status {};
    if (::fstatat(directory->get(), leaf.c_str(), &bound_status,
                  AT_SYMLINK_NOFOLLOW) != 0)
      Fail("inspect the bound Program socket");
    device = bound_status.st_dev;
    inode = bound_status.st_ino;
    bound = true;
    if (::fchmodat(directory->get(), leaf.c_str(), S_IRUSR | S_IWUSR, 0) != 0)
      Fail("restrict the Program socket");
    struct stat current {};
    if (::fstatat(directory->get(), leaf.c_str(), &current,
                  AT_SYMLINK_NOFOLLOW) != 0 ||
        current.st_dev != device || current.st_ino != inode ||
        !S_ISSOCK(current.st_mode) || current.st_uid != ::geteuid() ||
        current.st_nlink != 1 || (current.st_mode & 07777) != 0600)
      Refuse("the Program socket changed while binding");
    if (::listen(listener->get(), 64) != 0)
      Fail("listen on the Program socket");
  }

  /// Removes the socket, then (members) releases the lock.
  ~State() {
    struct stat current {};
    if (bound &&
        ::fstatat(directory->get(), leaf.c_str(), &current,
                  AT_SYMLINK_NOFOLLOW) == 0 &&
        current.st_dev == device && current.st_ino == inode)
      static_cast<void>(::unlinkat(directory->get(), leaf.c_str(), 0));
  }

  [[noreturn]] static void Refuse(const std::string &message) {
    throw GatewayError(std::string(kSocketUnavailable), message, {},
                       std::string(kRunnerProducer));
  }
  [[noreturn]] static void Fail(const std::string_view what) {
    Refuse(std::string("cannot ") + std::string(what) + ": " +
           std::strerror(errno));
  }

  std::string leaf;
  std::unique_ptr<Fd> directory;
  /// Declared before the listener: released after the socket is removed.
  std::unique_ptr<Fd> lock;
  std::unique_ptr<Fd> listener;
  dev_t device{};
  ino_t inode{};
  bool bound{false};
};

ProgramSocket::ProgramSocket(const std::filesystem::path &root,
                             const std::string_view leaf)
    : state_(std::make_unique<State>(root, leaf)) {}

ProgramSocket::~ProgramSocket() = default;

int ProgramSocket::fd() const noexcept { return state_->listener->get(); }

// ---------------------------------------------------------------------------
// ProgramRunnerLink
// ---------------------------------------------------------------------------

ProgramRunnerLink::Subscription::Subscription(const int fd)
    : fd_(fd), wake_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (wake_ < 0) {
    ::close(fd_);
    throw std::runtime_error(std::string("eventfd failed: ") +
                             std::strerror(errno));
  }
}

ProgramRunnerLink::Subscription::~Subscription() {
  ::close(fd_);
  ::close(wake_);
}

void ProgramRunnerLink::Subscription::Close() noexcept { Signal(wake_); }

bool ProgramRunnerLink::Subscription::Send(const std::string_view message) {
  return SendMessage(fd_, wake_, message, kMaximumProgramCommandRequestBytes,
                     std::nullopt) == Sent::kSent;
}

std::optional<std::string>
ProgramRunnerLink::Subscription::Next(const std::chrono::milliseconds timeout) {
  const Deadline deadline = Clock::now() + timeout;
  for (;;) {
    switch (ReadPacket(fd_, wake_, partial_, kMaximumProgramStatusMessageBytes,
                       over_, deadline)) {
      case Read::kMore:
        continue;
      case Read::kLast: {
        if (over_)
          throw RunnerError("program_runner_response_oversized",
                            "Program-runner response exceeds its byte bound");
        std::string message;
        message.swap(partial_);
        return message;
      }
      case Read::kTimedOut:
        return std::nullopt;
      case Read::kEnd:
      case Read::kTruncated:
        throw Unavailable("closed_by_runner");
      case Read::kStopped:
        throw Unavailable("subscription_closed");
      case Read::kFailed:
        break;
    }
    throw Unavailable("receive_failed");
  }
}

ProgramRunnerLink::ProgramRunnerLink(std::filesystem::path socket_root,
                                     const std::chrono::milliseconds connect_limit,
                                     const std::string_view command_socket,
                                     const std::string_view status_socket)
    : root_(std::make_unique<PinnedRunRoot>(std::move(socket_root),
                                            "program_runner_unavailable")),
      connect_limit_(connect_limit), command_socket_(command_socket),
      status_socket_(status_socket) {}

ProgramRunnerLink::~ProgramRunnerLink() = default;

ProgramRunnerLink::Exchange ProgramRunnerLink::Call(
    const std::string_view hello, const std::string_view request,
    const std::optional<std::chrono::milliseconds> limit) const {
  const Deadline deadline =
      limit.has_value() ? Deadline(Clock::now() + *limit) : std::nullopt;
  int raw = -1;
  try {
    raw = root_->Connect(command_socket_,
                         limit.has_value() ? std::min(connect_limit_, *limit)
                                           : connect_limit_);
  } catch (const std::exception &) {
    throw Unavailable("connect_failed");
  }
  const Fd connection(raw);
  // A send the server ended early (it answered a refusal and closed) still
  // leaves its answer to read.
  for (const std::string_view message : {hello, request})
    if (SendMessage(connection.get(), -1, message,
                    kMaximumProgramCommandRequestBytes,
                    deadline) == Sent::kTimedOut)
      throw Unavailable("write_timeout");
  Exchange answer;
  for (std::string *message : {&answer.hello, &answer.reply}) {
    bool over = false;
    switch (ReadMessage(connection.get(), -1, *message,
                        kMaximumProgramCommandReplyBytes, over, deadline)) {
      case Read::kLast:
        break;
      case Read::kEnd:
        throw Unavailable("closed_without_reply");
      case Read::kTruncated:
        // As an HTTP response cut short: the server is unavailable.
        throw Unavailable("closed_mid_reply");
      case Read::kTimedOut:
        // The former HTTP read timeout of a non-command read.
        throw Unavailable("read_timeout");
      case Read::kMore:
      case Read::kStopped:
      case Read::kFailed:
        throw Unavailable("receive_failed");
    }
    if (over)
      throw RunnerError("program_runner_response_oversized",
                        "Program-runner response exceeds its byte bound");
  }
  return answer;
}

std::unique_ptr<ProgramRunnerLink::Subscription>
ProgramRunnerLink::SubscribeStatus(const std::string_view hello) const {
  int raw = -1;
  try {
    raw = root_->Connect(status_socket_, connect_limit_);
  } catch (const std::exception &) {
    throw Unavailable("connect_failed");
  }
  auto subscription = std::make_unique<Subscription>(raw);
  // A fresh connection's send buffer holds the Hello.
  if (!hello.empty() &&
      SendMessage(raw, -1, hello, kMaximumProgramCommandRequestBytes,
                  Deadline(Clock::now() + connect_limit_)) != Sent::kSent)
    throw Unavailable("write_timeout");
  return subscription;
}

// ---------------------------------------------------------------------------
// ProgramRecordsPublisher (P4)
// ---------------------------------------------------------------------------

struct ProgramRecordsPublisher::State {
  State(std::filesystem::path path, std::string engine_hello, const std::string_view name)
      : root(std::move(path)), socket_name(name), hello(std::move(engine_hello)),
        stop(NewEventFd()) {}

  /// The acceptor: admits one connection at a time, greets it (Greet) and
  /// then holds it as the subscriber, which it drops when it goes away
  /// (after its Hello it sends nothing: input or a hangup ends it), also
  /// when nothing is sent. Holds the lock only to read or swap the
  /// subscriber.
  void Accept(const std::stop_token &token) {
    while (!token.stop_requested()) {
      std::shared_ptr<const Fd> held;
      {
        const std::lock_guard lock(mutex);
        held = subscriber;
      }
      pollfd ready[4]{{socket->fd(), POLLIN, 0},
                      {stop.get(), POLLIN, 0},
                      {held != nullptr ? held->get() : -1, POLLIN | POLLRDHUP, 0},
                      {greeting.has_value() ? greeting->get() : -1, POLLIN | POLLRDHUP, 0}};
      const int count = ::poll(ready, 4, -1);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
          (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
        return;
      if (held != nullptr && ready[2].revents != 0) {
        const std::lock_guard lock(mutex);
        if (subscriber == held)
          subscriber.reset();
        continue;
      }
      if (greeting.has_value() && ready[3].revents != 0) {
        Greet();
        continue;
      }
      if ((ready[0].revents & POLLIN) != 0)
        Admit();
    }
  }

  void Admit() {
    for (;;) {
      Fd client(::accept4(socket->fd(), nullptr, nullptr,
                          SOCK_CLOEXEC | SOCK_NONBLOCK));
      if (client.get() < 0) {
        if (errno == EINTR || errno == ECONNABORTED)
          continue;
        return;  // EAGAIN: none left.
      }
      if (!private_stream::PeerIsSameUser(client.get()))
        continue;
      bool admitted = false;
      {
        const std::lock_guard lock(mutex);
        if (subscriber == nullptr && !greeting.has_value() && !closed) {
          greeting.emplace(std::move(client));
          partial.clear();
          over = false;
          admitted = true;
        }
      }
      if (!admitted)
        static_cast<void>(SendMessage(client.get(), stop.get(),
                                      ErrorFrame("program_runner_unavailable",
                                                 "the Program engine serves one records subscription"),
                                      kMaximumProgramRecordMessageBytes,
                                      Deadline(Clock::now() + kStatusSendDeadline)));
    }
  }

  /// OD-470 (j): the admitted connection's first message is the Manager's
  /// Hello, read as its packets arrive (the acceptor never waits for it).
  /// A Hello of the Manager and P4's schema version is answered with the
  /// engine's Hello and makes the connection the subscriber; any other first
  /// message gets P4's error frame and the connection ends; a connection
  /// that ends first is dropped.
  void Greet() {
    const int fd = greeting->get();
    switch (ReadPacket(fd, -1, partial, link::catalog::kP4FrameRequestBytes, over,
                       Deadline(Clock::now()))) {
      case Read::kMore:
      case Read::kTimedOut:
        return;  // The rest at its next packet.
      case Read::kLast:
        break;
      default:
        greeting.reset();
        return;
    }
    std::string_view code;
    std::string message;
    const link::P4Frame *frame = over ? nullptr : Verified(partial);
    const link::Hello *peer = frame != nullptr ? frame->message_as_hello() : nullptr;
    if (peer == nullptr || peer->role() != link::Role::manager) {
      code = "program_records_frame_invalid";
      message = "the first P4 frame is not the Manager's hello";
    } else if (peer->schema_version() != link::catalog::kP4FrameSchemaVersion) {
      code = "link_schema_version_mismatch";
      message = "the Program engine sends P4 schema version " +
                std::to_string(link::catalog::kP4FrameSchemaVersion) +
                ", the Manager reads version " + std::to_string(peer->schema_version());
    }
    partial.clear();
    over = false;
    const Deadline deadline(Clock::now() + kStatusSendDeadline);
    if (!code.empty()) {
      static_cast<void>(SendMessage(fd, stop.get(), ErrorFrame(code, message),
                                    kMaximumProgramRecordMessageBytes, deadline));
      greeting.reset();
      return;
    }
    if (SendMessage(fd, stop.get(), hello, kMaximumProgramRecordMessageBytes, deadline) !=
        Sent::kSent) {
      greeting.reset();
      return;
    }
    const std::lock_guard lock(mutex);
    if (!closed)
      subscriber = std::make_shared<const Fd>(std::move(*greeting));
    greeting.reset();
  }

  /// A verified P4 frame (the root's generated options), else null.
  [[nodiscard]] static const link::P4Frame *Verified(const std::string &message) {
    const auto *data = reinterpret_cast<const std::uint8_t *>(message.data());
    flatbuffers::Verifier::Options options;
    options.max_depth = link::catalog::kP4FrameVerifierMaxDepth;
    options.max_tables = link::catalog::kP4FrameVerifierMaxTables;
    flatbuffers::Verifier verifier(data, message.size(), options);
    return link::VerifyP4FrameBuffer(verifier) ? link::GetP4Frame(data) : nullptr;
  }

  /// The P4 error frame (p4.fbs) that ends a connection: a second records
  /// subscriber, a first message that is not the Manager's Hello of P4's
  /// schema version.
  [[nodiscard]] static std::string ErrorFrame(const std::string_view code,
                                              const std::string_view message) {
    // None of these codes has a details shape of its own.
    link::HistErrorDetailsFallbackIn none;
    link::LinkErrorIn error;
    error.code = code;
    error.message = message;
    error.details = {link::HistErrorDetails::fallback, &none};
    error.producer = kRunnerProducer;
    link::ErrorFrameIn ended;
    ended.error = &error;
    link::P4FrameIn root;
    root.message = {link::P4Message::error, &ended};
    link::Encoder encoder(link::catalog::kP4FrameRequestBytes,
                          link::catalog::kP4FrameRequestOffsets, false);
    encoder.Begin();
    const auto bytes = encoder.Finish(link::Encode(encoder, root), link::P4FrameIdentifier());
    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }

  std::filesystem::path root;
  std::string socket_name;
  /// The engine's Hello, sent to each subscriber after the Manager's.
  std::string hello;
  /// Written once at Close: ends the acceptor's poll and a waiting Send.
  Fd stop;
  std::unique_ptr<ProgramSocket> socket;
  std::jthread acceptor;
  /// The admitted connection whose Hello is awaited, the packets of it read
  /// so far (the acceptor's own).
  std::optional<Fd> greeting;
  std::string partial;
  bool over{false};
  mutable std::mutex mutex;
  std::shared_ptr<const Fd> subscriber;
  bool started{false};
  bool closed{false};
};

ProgramRecordsPublisher::ProgramRecordsPublisher(
    std::filesystem::path socket_root, std::string hello,
    const std::string_view socket_name)
    : state_(std::make_shared<State>(std::move(socket_root), std::move(hello),
                                     socket_name)) {}

ProgramRecordsPublisher::~ProgramRecordsPublisher() { Close(); }

void ProgramRecordsPublisher::Start() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->started || state_->closed)
      throw std::runtime_error("the Program records publisher starts once");
    state_->started = true;
  }
  state_->socket =
      std::make_unique<ProgramSocket>(state_->root, state_->socket_name);
  state_->acceptor = std::jthread(
      [state = state_](const std::stop_token token) { state->Accept(token); });
}

void ProgramRecordsPublisher::Close() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return;
    state_->closed = true;
  }
  Signal(state_->stop.get());
  if (state_->acceptor.joinable()) {
    state_->acceptor.request_stop();
    state_->acceptor.join();
  }
  {
    const std::lock_guard lock(state_->mutex);
    state_->subscriber.reset();
  }
  state_->socket.reset();
}

bool ProgramRecordsPublisher::Send(const std::string_view message) {
  if (message.empty() || message.size() > kMaximumProgramRecordMessageBytes)
    return false;
  std::shared_ptr<const Fd> held;
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return false;
    held = state_->subscriber;
  }
  if (held == nullptr)
    return false;
  // Waits only for room; the peer going away or Close ends the wait.
  if (SendMessage(held->get(), state_->stop.get(), message,
                  kMaximumProgramRecordMessageBytes,
                  std::nullopt) == Sent::kSent)
    return true;
  const std::lock_guard lock(state_->mutex);
  if (state_->subscriber == held)
    state_->subscriber.reset();
  return false;
}

bool ProgramRecordsPublisher::subscribed() const {
  const std::lock_guard lock(state_->mutex);
  return state_->subscriber != nullptr;
}

// ---------------------------------------------------------------------------
// ProgramLivenessServer (P3)
// ---------------------------------------------------------------------------

struct ProgramLivenessServer::State {
  State(std::filesystem::path socket_path, Handler on_packet)
      : path(std::move(socket_path)), handler(std::move(on_packet)),
        stop(NewEventFd()) {}

  void Serve(const std::stop_token &token) {
    // Fixed slots: the listening socket, the stop, then the connections.
    std::array<std::optional<Fd>, kMaximumProgramLivenessConnections> clients{};
    std::array<pollfd, 2U + kMaximumProgramLivenessConnections> ready{};
    while (!token.stop_requested()) {
      const bool room = std::any_of(clients.begin(), clients.end(),
                                    [](const auto &client) { return !client.has_value(); });
      // A full table leaves new connections in the backlog.
      ready[0] = {room ? socket->fd() : -1, POLLIN, 0};
      ready[1] = {stop.get(), POLLIN, 0};
      for (std::size_t index = 0U; index < clients.size(); ++index)
        ready[2U + index] = {clients[index] ? clients[index]->get() : -1, POLLIN | POLLRDHUP, 0};
      const int count = ::poll(ready.data(), ready.size(), -1);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
          (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
        return;
      for (std::size_t index = 0U; index < clients.size(); ++index) {
        const short events = ready[2U + index].revents;
        if (!clients[index] || events == 0)
          continue;
        // A request is answered; a peer that closed or failed, or a request
        // that cannot be answered, ends the connection.
        if ((events & POLLIN) == 0 || !Exchange(clients[index]->get()))
          clients[index].reset();
      }
      if ((ready[0].revents & POLLIN) == 0)
        continue;
      Fd client(::accept4(socket->fd(), nullptr, nullptr,
                          SOCK_CLOEXEC | SOCK_NONBLOCK));
      if (client.get() < 0 || !private_stream::PeerIsSameUser(client.get()))
        continue;
      for (auto &slot : clients) {
        if (slot.has_value())
          continue;
        slot.emplace(std::move(client));
        break;
      }
    }
  }

  /// One exchange on a connection whose request arrived: answers it once.
  /// False when it cannot be answered (the connection then ends).
  bool Exchange(const int client) {
    // SEQPACKET with MSG_TRUNC: the packet's real length; a longer one is
    // dropped whole.
    std::string packet(kMaximumProgramLivenessPacketBytes + 1U, '\0');
    const auto size = ::recv(client, packet.data(), packet.size(),
                             MSG_DONTWAIT | MSG_TRUNC);
    if (size <= 0 ||
        static_cast<std::size_t>(size) > kMaximumProgramLivenessPacketBytes)
      return false;
    packet.resize(static_cast<std::size_t>(size));
    std::optional<std::string> reply;
    try {
      reply = handler(packet);
    } catch (...) {
      return false;  // Refused: no reply (the handler logs its refusals).
    }
    if (!reply.has_value() || reply->empty() ||
        reply->size() > kMaximumProgramLivenessPacketBytes)
      return false;
    // One packet; the peer reads each reply before its next request, so
    // the socket buffer holds it.
    return ::send(client, reply->data(), reply->size(), MSG_NOSIGNAL | MSG_DONTWAIT) ==
           static_cast<ssize_t>(reply->size());
  }

  std::filesystem::path path;
  Handler handler;
  Fd stop;
  std::unique_ptr<ProgramSocket> socket;
  std::jthread server;
  std::mutex mutex;
  bool started{false};
  bool closed{false};
};

ProgramLivenessServer::ProgramLivenessServer(std::filesystem::path socket_path,
                                             Handler handler)
    : state_(std::make_shared<State>(std::move(socket_path), std::move(handler))) {}

ProgramLivenessServer::~ProgramLivenessServer() { Close(); }

void ProgramLivenessServer::Start() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->started || state_->closed)
      throw std::runtime_error("the Program liveness server starts once");
    state_->started = true;
  }
  const auto &path = state_->path;
  if (!path.is_absolute() || !path.has_filename() ||
      path.filename() == "." || path.filename() == "..")
    throw GatewayError(std::string(kSocketUnavailable),
                       "the Program liveness socket path must be absolute", {},
                       std::string(kRunnerProducer));
  state_->socket = std::make_unique<ProgramSocket>(path.parent_path(),
                                                   path.filename().string());
  state_->server = std::jthread(
      [state = state_](const std::stop_token token) { state->Serve(token); });
}

void ProgramLivenessServer::Close() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return;
    state_->closed = true;
  }
  Signal(state_->stop.get());
  if (state_->server.joinable()) {
    state_->server.request_stop();
    state_->server.join();
  }
  state_->socket.reset();
}

}  // namespace manyforge::headless::gateway
