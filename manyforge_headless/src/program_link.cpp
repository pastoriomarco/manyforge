// The Program runner's command and status sockets (OD-380 D5); see
// program_link.hpp for the protocol.

#include "manyforge_headless/program_link.hpp"

#include "manyforge_headless/gateway_core.hpp"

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
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <vector>
#include <utility>

namespace manyforge::headless::gateway {
namespace {

using private_stream::Deadline;
using private_stream::Fd;
using private_stream::ForEachPacket;
using private_stream::PacketSize;
using private_stream::ReadMessage;
using private_stream::ReadPacket;
using private_stream::SendMessage;
using Clock = private_stream::FramingClock;
using Read = private_stream::PacketRead;
using Sent = private_stream::MessageSent;

constexpr std::string_view kRunnerProducer = "program_runner";
constexpr std::string_view kSocketUnavailable = "program_runner_socket_unavailable";
/// A status reader that takes no frame for this long is dropped (the
/// WebSocket's former ping timeout); a closed reader ends its writer at once.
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

[[nodiscard]] std::string JsonText(const std::string_view text) {
  return content_identity::canonical_json(
      content_identity::CanonicalValue(std::string(text)));
}

/// A listening socket bound in a private root through its directory
/// descriptor (the root is checked like the runner's liveness root: a
/// directory of this user, not writable by group or others), held under the
/// socket's single-server lock `.<leaf>.lock` (flock, as the Manager and the
/// execution host hold their roots); removed again when it is still the one
/// bound here.
class BoundSocket final {
 public:
  BoundSocket(const std::filesystem::path &root, const std::string_view leaf)
      : leaf_(leaf) {
    directory_ = std::make_unique<Fd>(::open(
        root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory_->get() < 0)
      Fail("open the Program socket root");
    struct stat status {};
    if (::fstat(directory_->get(), &status) != 0)
      Fail("inspect the Program socket root");
    if (!S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() ||
        (status.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        (status.st_mode & S_IRWXU) != S_IRWXU)
      Refuse("the Program socket root is not a private directory of this user");
    const std::string lock_name = "." + leaf_ + ".lock";
    lock_ = std::make_unique<Fd>(::openat(
        directory_->get(), lock_name.c_str(),
        O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR));
    if (lock_->get() < 0)
      Fail("open the Program socket lock");
    struct stat lock_status {};
    if (::fstat(lock_->get(), &lock_status) != 0)
      Fail("inspect the Program socket lock");
    if (!S_ISREG(lock_status.st_mode))
      Refuse("the Program socket lock is not a regular file");
    if (::flock(lock_->get(), LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK)
        Refuse("another Program runner already serves " + leaf_ + " in this root");
      Fail("acquire the Program socket lock");
    }
    struct stat existing {};
    if (::fstatat(directory_->get(), leaf_.c_str(), &existing,
                  AT_SYMLINK_NOFOLLOW) == 0) {
      // Under the lock: a socket left by an ended runner of this user is
      // replaced.
      if (!S_ISSOCK(existing.st_mode) || existing.st_uid != ::geteuid())
        Refuse("the Program socket path is not a socket");
      if (::unlinkat(directory_->get(), leaf_.c_str(), 0) != 0)
        Fail("remove a stale Program socket");
    } else if (errno != ENOENT) {
      Fail("inspect the Program socket path");
    }
    const std::string address_text = "/proc/self/fd/" +
                                      std::to_string(directory_->get()) + "/" +
                                      leaf_;
    sockaddr_un address{};
    if (address_text.size() >= sizeof(address.sun_path))
      Refuse("the Program socket path exceeds the AF_UNIX bound");
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, address_text.c_str(), address_text.size() + 1U);
    listener_ = std::make_unique<Fd>(
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (listener_->get() < 0)
      Fail("create the Program socket");
    if (::bind(listener_->get(), reinterpret_cast<const sockaddr *>(&address),
               sizeof(address)) != 0)
      Fail("bind the Program socket");
    struct stat bound {};
    if (::fstatat(directory_->get(), leaf_.c_str(), &bound,
                  AT_SYMLINK_NOFOLLOW) != 0)
      Fail("inspect the bound Program socket");
    device_ = bound.st_dev;
    inode_ = bound.st_ino;
    bound_ = true;
    if (::fchmodat(directory_->get(), leaf_.c_str(), S_IRUSR | S_IWUSR, 0) != 0)
      Fail("restrict the Program socket");
    struct stat current {};
    if (::fstatat(directory_->get(), leaf_.c_str(), &current,
                  AT_SYMLINK_NOFOLLOW) != 0 ||
        current.st_dev != device_ || current.st_ino != inode_ ||
        !S_ISSOCK(current.st_mode) || current.st_uid != ::geteuid() ||
        current.st_nlink != 1 || (current.st_mode & 07777) != 0600)
      Refuse("the Program socket changed while binding");
    if (::listen(listener_->get(), 64) != 0)
      Fail("listen on the Program socket");
  }

  /// Removes the socket, then (members) releases the lock.
  ~BoundSocket() {
    struct stat current {};
    if (bound_ &&
        ::fstatat(directory_->get(), leaf_.c_str(), &current,
                  AT_SYMLINK_NOFOLLOW) == 0 &&
        current.st_dev == device_ && current.st_ino == inode_)
      static_cast<void>(::unlinkat(directory_->get(), leaf_.c_str(), 0));
  }

  BoundSocket(const BoundSocket &) = delete;
  BoundSocket &operator=(const BoundSocket &) = delete;

  [[nodiscard]] int get() const noexcept { return listener_->get(); }

 private:
  [[noreturn]] static void Refuse(const std::string &message) {
    throw GatewayError(std::string(kSocketUnavailable), message, {},
                       std::string(kRunnerProducer));
  }
  [[noreturn]] static void Fail(const std::string_view what) {
    Refuse(std::string("cannot ") + std::string(what) + ": " +
           std::strerror(errno));
  }

  std::string leaf_;
  std::unique_ptr<Fd> directory_;
  /// Declared before the listener: released after the socket is removed.
  std::unique_ptr<Fd> lock_;
  std::unique_ptr<Fd> listener_;
  dev_t device_{};
  ino_t inode_{};
  bool bound_{false};
};

/// Sends one status message as its packets; each packet waits for room at
/// most kStatusSendDeadline (a reader that takes nothing for that long is
/// dropped) and `stop` ends the wait.
[[nodiscard]] bool SendStatusMessage(const int client,
                                     const std::string_view bytes,
                                     const std::size_t capacity,
                                     const std::stop_token &stop) {
  return ForEachPacket(bytes, PacketSize(capacity),
                       [&](const std::string_view packet) {
                         return private_stream::SendFrameBytes(
                             client, packet, capacity, kStatusSendDeadline,
                             stop);
                       });
}

/// A reply the core itself sends (canonical JSON).
[[nodiscard]] std::string ErrorReply(const std::string_view code,
                                     const std::string_view message) {
  using Value = content_identity::CanonicalValue;
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kProgramCommandResponseApiVersion))},
      {"error", Value(Value::Object{
                    {"code", Value(std::string(code))},
                    {"details", Value(Value::Object{})},
                    {"message", Value(std::string(message))},
                    {"producer", Value(std::string(kRunnerProducer))}})},
      {"ok", Value(false)}}));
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
// ProgramCommandServer
// ---------------------------------------------------------------------------

struct ProgramCommandServer::State {
  struct Pending {
    std::uint64_t token;
    Fd connection;
    std::string bytes;
  };

  State(std::filesystem::path path, const std::string_view name)
      : root(std::move(path)), socket_name(name), stop(NewEventFd()) {}

  /// A connection whose request is still arriving.
  struct Incoming {
    Fd connection;
    std::string bytes;
    bool over{false};
    bool started{false};
  };

  /// One poll serves the listening socket and every connection whose
  /// request is still arriving, so a slow or silent client holds only its
  /// own place in the set.
  void Listen(const std::stop_token &token) {
    std::list<Incoming> incoming;
    std::vector<pollfd> ready;
    while (!token.stop_requested()) {
      ready.assign({pollfd{socket->get(), POLLIN, 0}, pollfd{stop.get(), POLLIN, 0}});
      for (const auto &client : incoming)
        ready.push_back(pollfd{client.connection.get(), POLLIN, 0});
      const int count = ::poll(ready.data(), ready.size(), -1);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
          (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
        return;
      std::size_t index = 2U;
      for (auto client = incoming.begin(); client != incoming.end(); ++index)
        client = ready[index].revents != 0 && Receive(*client)
                     ? incoming.erase(client)
                     : std::next(client);
      if ((ready[0].revents & POLLIN) != 0)
        Accept(incoming);
    }
  }

  /// Accepts every waiting connection; one past the bound of arriving
  /// requests is refused at once.
  void Accept(std::list<Incoming> &incoming) {
    for (;;) {
      Fd client(::accept4(socket->get(), nullptr, nullptr,
                          SOCK_CLOEXEC | SOCK_NONBLOCK));
      if (client.get() < 0) {
        if (errno == EINTR || errno == ECONNABORTED)
          continue;
        return;  // EAGAIN: none left (or a transient accept failure).
      }
      if (!private_stream::PeerIsSameUser(client.get()))
        continue;
      if (incoming.size() >= kMaximumQueuedProgramCommands) {
        Busy(client);
        continue;
      }
      incoming.push_back(Incoming{std::move(client), {}, false, false});
    }
  }

  /// Reads the packets `client` has sent so far (never waits). True when the
  /// connection leaves the set: its request was queued or answered, or it
  /// ended or failed (dropped).
  bool Receive(Incoming &client) {
    for (;;) {
      const auto read = ReadPacket(client.connection.get(), -1, client.bytes,
                                   kMaximumProgramCommandRequestBytes,
                                   client.over, Clock::now());
      if (read == Read::kMore) {
        client.started = true;
        continue;
      }
      if (read == Read::kTimedOut)
        return false;
      if (read == Read::kLast)
        Complete(client);
      return true;
    }
  }

  /// A whole request: queued for `Next`, or answered with its refusal.
  void Complete(Incoming &client) {
    if (client.over) {
      static_cast<void>(SendMessage(
          client.connection.get(), stop.get(),
          ErrorReply("program_runner_request_body_oversized",
                     "Program-runner request body exceeds its byte bound"),
          kMaximumProgramCommandReplyBytes, std::nullopt));
      return;
    }
    bool full = false;
    {
      const std::lock_guard lock(mutex);
      if (closed)
        return;
      full = queue.size() >= kMaximumQueuedProgramCommands;
      if (!full)
        queue.push_back(Pending{next_token++, std::move(client.connection),
                                std::move(client.bytes)});
    }
    if (full) {
      Busy(client.connection);
      return;
    }
    ready_cv.notify_one();
  }

  void Busy(const Fd &client) {
    static_cast<void>(SendMessage(
        client.get(), stop.get(),
        ErrorReply("execution_control_ingress_busy",
                   "the Program runner's command intake is at its limit"),
        kMaximumProgramCommandReplyBytes, std::nullopt));
  }

  std::filesystem::path root;
  std::string socket_name;
  Fd stop;
  std::unique_ptr<BoundSocket> socket;
  std::jthread listener;
  std::mutex mutex;
  std::condition_variable ready_cv;
  std::deque<Pending> queue;
  std::unordered_map<std::uint64_t, Fd> taken;
  std::uint64_t next_token{1};
  bool started{false};
  bool closed{false};
};

ProgramCommandServer::ProgramCommandServer(std::filesystem::path socket_root,
                                           const std::string_view socket_name)
    : state_(std::make_shared<State>(std::move(socket_root), socket_name)) {}

ProgramCommandServer::~ProgramCommandServer() { Close(); }

void ProgramCommandServer::Start() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->started || state_->closed)
      throw std::runtime_error("the Program command server starts once");
    state_->started = true;
  }
  state_->socket =
      std::make_unique<BoundSocket>(state_->root, state_->socket_name);
  state_->listener = std::jthread(
      [state = state_](const std::stop_token token) { state->Listen(token); });
}

void ProgramCommandServer::Close() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return;
    state_->closed = true;
  }
  state_->ready_cv.notify_all();
  Signal(state_->stop.get());
  if (state_->listener.joinable()) {
    state_->listener.request_stop();
    state_->listener.join();
  }
  std::deque<State::Pending> queued;
  std::unordered_map<std::uint64_t, Fd> taken;
  {
    const std::lock_guard lock(state_->mutex);
    queued.swap(state_->queue);
    taken.swap(state_->taken);
  }
  // The connections close here, outside the lock; their clients see the
  // runner gone.
  queued.clear();
  taken.clear();
  state_->socket.reset();
}

std::optional<ProgramCommandServer::Request>
ProgramCommandServer::Next(const std::chrono::milliseconds timeout) {
  std::unique_lock lock(state_->mutex);
  state_->ready_cv.wait_for(lock, timeout, [this] {
    return state_->closed || !state_->queue.empty();
  });
  if (state_->closed || state_->queue.empty())
    return std::nullopt;
  auto pending = std::move(state_->queue.front());
  state_->queue.pop_front();
  state_->taken.emplace(pending.token, std::move(pending.connection));
  return Request{pending.token, std::move(pending.bytes)};
}

void ProgramCommandServer::Reply(const std::uint64_t token,
                                 const std::string_view reply) {
  std::unordered_map<std::uint64_t, Fd>::node_type connection;
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return;
    connection = state_->taken.extract(token);
  }
  if (connection.empty())
    throw std::invalid_argument("the Program command token is not awaiting a reply");
  // A client that went away ends the send; the reply is then dropped, as an
  // HTTP response to a closed connection was.
  static_cast<void>(SendMessage(connection.mapped().get(), state_->stop.get(),
                                reply, kMaximumProgramCommandReplyBytes,
                                std::nullopt));
}

// ---------------------------------------------------------------------------
// ProgramStatusPublisher
// ---------------------------------------------------------------------------

struct ProgramStatusPublisher::State {
  struct Withdrawn {
    std::string code;
    std::string message;
  };
  struct Newest {
    std::uint64_t generation{};
    std::uint64_t critical_generation{};
    std::shared_ptr<const std::string> cycle;
    std::shared_ptr<const Withdrawn> withdrawn;
  };

  State(std::filesystem::path path, const std::string_view name)
      : root(std::move(path)), socket_name(name) {}

  /// Wakes every waiting writer. Takes the lock only to copy the writers'
  /// descriptors; each stays open while its copy is held.
  void WakeWriters() {
    std::vector<std::shared_ptr<const Fd>> wakes;
    {
      const std::lock_guard lock(mutex);
      wakes = writer_wakes;
    }
    for (const auto &wake : wakes)
      Signal(wake->get());
  }

  void RequestRead() {
    {
      const std::lock_guard lock(mutex);
      read_requested = true;
    }
    read_cv.notify_all();
  }

  /// Serves one subscriber on its own writer thread. Holds the lock only to
  /// copy the newest value; never while it sends or waits. While waiting it
  /// also watches the connection, so a subscriber that went away frees its
  /// place at once, also when nothing is published.
  void Serve(const int client, const std::stop_token &stop) noexcept {
    try {
      const auto capacity = private_stream::AtomicResponseCapacity(
          client, kMaximumProgramStatusMessageBytes);
      if (capacity == 0U)
        return;
      const auto wake = std::make_shared<const Fd>(NewEventFd());
      std::uint64_t sent = 0U;
      bool read_wanted = false;
      // Registered for this writer's life.
      struct Registration {
        State &state;
        std::shared_ptr<const Fd> fd;
        Registration(State &owner, std::shared_ptr<const Fd> descriptor,
                     std::uint64_t &sent, bool &read_wanted)
            : state(owner), fd(std::move(descriptor)) {
          const std::lock_guard lock(state.mutex);
          state.writer_wakes.push_back(fd);
          if (state.newest.withdrawn != nullptr) {
            // Not sent again: this subscriber waits for a fresh read of
            // the state, as each new connection read it before.
            sent = state.newest.generation;
            read_wanted = true;
          }
        }
        ~Registration() {
          const std::lock_guard lock(state.mutex);
          std::erase(state.writer_wakes, fd);
        }
        Registration(const Registration &) = delete;
        Registration &operator=(const Registration &) = delete;
      } const registration(*this, wake, sent, read_wanted);
      if (read_wanted)
        RequestRead();
      const std::stop_callback wake_on_stop(stop, [&wake] { Signal(wake->get()); });
      std::uint64_t sequence = 0U;
      for (;;) {
        Newest value;
        bool ready = false;
        {
          const std::lock_guard lock(mutex);
          if (closed || stop.stop_requested()) {
            break;
          }
          ready = newest.generation > sent;
          if (ready)
            value = newest;
        }
        if (!ready) {
          // The subscriber sends nothing: input or a hangup ends it.
          pollfd events[2]{{client, POLLIN | POLLRDHUP, 0}, {wake->get(), POLLIN, 0}};
          const int count = ::poll(events, 2, -1);
          if (count < 0 && errno != EINTR)
            break;
          if (events[0].revents != 0)
            break;
          if ((events[1].revents & POLLIN) != 0) {
            std::uint64_t drained = 0U;
            // Fails only when already drained (EAGAIN): nothing to do.
            [[maybe_unused]] const auto read =
                ::read(wake->get(), &drained, sizeof(drained));
          }
          continue;
        }
        if (value.withdrawn != nullptr) {
          static_cast<void>(private_stream::SendFrame(
              client,
              private_stream::ErrorFrame(kProgramStatusStreamApiVersion,
                                         value.withdrawn->code,
                                         value.withdrawn->message),
              capacity, kStatusSendDeadline, stop));
          break;
        }
        const bool critical = sequence == 0U || value.critical_generation > sent;
        ++sequence;
        std::string message = "{\"api_version\":";
        message += JsonText(kProgramStatusStreamApiVersion);
        message += ",\"frame\":{\"event_class\":";
        message += critical ? "\"critical\"" : "\"node_progress\"";
        message += ",\"program_cycle\":";
        message += *value.cycle;
        message += ",\"schema_version\":";
        message += JsonText(kProgramControlStateSchema);
        message += ",\"server_sequence\":\"";
        message += std::to_string(sequence);
        message += "\"},\"type\":\"frame\"}";
        if (message.size() > kMaximumProgramStatusMessageBytes) {
          static_cast<void>(private_stream::SendFrame(
              client,
              private_stream::ErrorFrame(
                  kProgramStatusStreamApiVersion,
                  "program_runner_response_oversized",
                  "the Program status frame exceeds its byte bound"),
              capacity, kStatusSendDeadline, stop));
          break;
        }
        if (!SendStatusMessage(client, message, capacity, stop))
          break;
        sent = value.generation;
      }
    } catch (...) {
      // Composing a frame fails only on memory; the subscription ends and
      // the reader reconnects.
    }
  }

  std::filesystem::path root;
  std::string socket_name;
  std::unique_ptr<BoundSocket> socket;
  std::jthread acceptor;
  std::mutex mutex;
  /// The writers' wake descriptors.
  std::vector<std::shared_ptr<const Fd>> writer_wakes;
  Newest newest;
  /// The status pump's read request (RequestRead / WaitReadRequest).
  std::condition_variable read_cv;
  bool read_requested{false};
  bool started{false};
  bool closed{false};
};

ProgramStatusPublisher::ProgramStatusPublisher(
    std::filesystem::path socket_root, const std::string_view socket_name)
    : state_(std::make_shared<State>(std::move(socket_root), socket_name)) {}

ProgramStatusPublisher::~ProgramStatusPublisher() { Close(); }

void ProgramStatusPublisher::Start() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->started || state_->closed)
      throw std::runtime_error("the Program status publisher starts once");
    state_->started = true;
  }
  state_->socket =
      std::make_unique<BoundSocket>(state_->root, state_->socket_name);
  state_->acceptor = std::jthread([state = state_](const std::stop_token stop) {
    private_stream::AcceptSubscribers(
        state->socket->get(),
        private_stream::SubscriberPoolOptions{
            kMaximumProgramStatusSubscribers,
            std::string(kProgramStatusStreamApiVersion),
            "program_runner_unavailable",
            "the Program runner serves its bounded number of status "
            "subscriptions",
            kMaximumProgramStatusMessageBytes, kStatusSendDeadline},
        [state](const int client, const std::stop_token writer_stop) {
          state->Serve(client, writer_stop);
        },
        stop);
  });
}

void ProgramStatusPublisher::Close() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->closed)
      return;
    state_->closed = true;
  }
  state_->read_cv.notify_all();
  state_->WakeWriters();
  if (state_->acceptor.joinable()) {
    // Stops the acceptor; it ends every writer before it returns.
    state_->acceptor.request_stop();
    state_->acceptor.join();
  }
  state_->socket.reset();
}

void ProgramStatusPublisher::Publish(std::string program_cycle,
                                     const bool critical) {
  auto cycle = std::make_shared<const std::string>(std::move(program_cycle));
  {
    const std::lock_guard lock(state_->mutex);
    auto &newest = state_->newest;
    ++newest.generation;
    if (critical)
      newest.critical_generation = newest.generation;
    newest.cycle = std::move(cycle);
    newest.withdrawn.reset();
  }
  state_->WakeWriters();
}

void ProgramStatusPublisher::Withdraw(const std::string_view code,
                                      const std::string_view message) {
  auto withdrawn = std::make_shared<const State::Withdrawn>(
      State::Withdrawn{std::string(code), std::string(message)});
  {
    const std::lock_guard lock(state_->mutex);
    auto &newest = state_->newest;
    ++newest.generation;
    newest.cycle.reset();
    newest.withdrawn = std::move(withdrawn);
  }
  state_->WakeWriters();
}

void ProgramStatusPublisher::RequestRead() { state_->RequestRead(); }

bool ProgramStatusPublisher::WaitReadRequest(
    const std::optional<std::chrono::milliseconds> timeout) {
  std::unique_lock lock(state_->mutex);
  const auto ready = [this] {
    return state_->closed || state_->read_requested;
  };
  if (timeout.has_value())
    state_->read_cv.wait_for(lock, *timeout, ready);
  else
    state_->read_cv.wait(lock, ready);
  if (state_->closed || !state_->read_requested)
    return false;
  state_->read_requested = false;
  return true;
}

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

std::string ProgramRunnerLink::Call(
    const std::string_view request,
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
  // A send the runner ended early (it answered a refusal and closed) still
  // leaves its reply to read.
  if (SendMessage(connection.get(), -1, request,
                  kMaximumProgramCommandRequestBytes,
                  deadline) == Sent::kTimedOut)
    throw Unavailable("write_timeout");
  std::string reply;
  bool over = false;
  switch (ReadMessage(connection.get(), -1, reply,
                      kMaximumProgramCommandReplyBytes, over, deadline)) {
    case Read::kLast:
      break;
    case Read::kEnd:
      throw Unavailable("closed_without_reply");
    case Read::kTruncated:
      // As an HTTP response cut short: the runner is unavailable.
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
  return reply;
}

std::unique_ptr<ProgramRunnerLink::Subscription>
ProgramRunnerLink::SubscribeStatus() const {
  int raw = -1;
  try {
    raw = root_->Connect(status_socket_, connect_limit_);
  } catch (const std::exception &) {
    throw Unavailable("connect_failed");
  }
  return std::make_unique<Subscription>(raw);
}


// ---------------------------------------------------------------------------
// ProgramRecordsPublisher (P4)
// ---------------------------------------------------------------------------

struct ProgramRecordsPublisher::State {
  State(std::filesystem::path path, const std::string_view name)
      : root(std::move(path)), socket_name(name), stop(NewEventFd()) {}

  /// The acceptor: admits one subscriber at a time and drops it when it
  /// goes away (it sends nothing: input or a hangup ends it), also when
  /// nothing is sent. Holds the lock only to read or swap the subscriber.
  void Accept(const std::stop_token &token) {
    while (!token.stop_requested()) {
      std::shared_ptr<const Fd> held;
      {
        const std::lock_guard lock(mutex);
        held = subscriber;
      }
      pollfd ready[3]{{socket->get(), POLLIN, 0},
                      {stop.get(), POLLIN, 0},
                      {held != nullptr ? held->get() : -1, POLLIN | POLLRDHUP, 0}};
      const int count = ::poll(ready, 3, -1);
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
      if ((ready[0].revents & POLLIN) != 0)
        Admit(token);
    }
  }

  void Admit(const std::stop_token &token) {
    for (;;) {
      Fd client(::accept4(socket->get(), nullptr, nullptr,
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
        if (subscriber == nullptr && !closed) {
          subscriber = std::make_shared<const Fd>(std::move(client));
          admitted = true;
        }
      }
      if (!admitted)
        static_cast<void>(private_stream::SendFrame(
            client.get(),
            private_stream::ErrorFrame(
                kProgramRecordsStreamApiVersion, "program_runner_unavailable",
                "the Program engine serves one records subscription"),
            kMaximumProgramLivenessPacketBytes, kStatusSendDeadline, token));
    }
  }

  std::filesystem::path root;
  std::string socket_name;
  /// Written once at Close: ends the acceptor's poll and a waiting Send.
  Fd stop;
  std::unique_ptr<BoundSocket> socket;
  std::jthread acceptor;
  mutable std::mutex mutex;
  std::shared_ptr<const Fd> subscriber;
  bool started{false};
  bool closed{false};
};

ProgramRecordsPublisher::ProgramRecordsPublisher(
    std::filesystem::path socket_root, const std::string_view socket_name)
    : state_(std::make_shared<State>(std::move(socket_root), socket_name)) {}

ProgramRecordsPublisher::~ProgramRecordsPublisher() { Close(); }

void ProgramRecordsPublisher::Start() {
  {
    const std::lock_guard lock(state_->mutex);
    if (state_->started || state_->closed)
      throw std::runtime_error("the Program records publisher starts once");
    state_->started = true;
  }
  state_->socket =
      std::make_unique<BoundSocket>(state_->root, state_->socket_name);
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
    while (!token.stop_requested()) {
      pollfd ready[2]{{socket->get(), POLLIN, 0}, {stop.get(), POLLIN, 0}};
      const int count = ::poll(ready, 2, -1);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
          (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
        return;
      if ((ready[0].revents & POLLIN) == 0)
        continue;
      const Fd client(::accept4(socket->get(), nullptr, nullptr,
                                SOCK_CLOEXEC | SOCK_NONBLOCK));
      if (client.get() < 0 || !private_stream::PeerIsSameUser(client.get()))
        continue;
      Exchange(client.get());
    }
  }

  /// One exchange: waits for the request without a time limit (its arrival,
  /// the peer closing or Close end the wait), answers it at most once.
  void Exchange(const int client) {
    for (;;) {
      pollfd ready[2]{{client, POLLIN | POLLRDHUP, 0}, {stop.get(), POLLIN, 0}};
      const int count = ::poll(ready, 2, -1);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 || (ready[1].revents & POLLIN) != 0)
        return;
      if ((ready[0].revents & POLLIN) != 0)
        break;
      if (ready[0].revents != 0)
        return;  // The peer closed or failed before its request.
    }
    // SEQPACKET with MSG_TRUNC: the packet's real length; a longer one is
    // dropped whole.
    std::string packet(kMaximumProgramLivenessPacketBytes + 1U, '\0');
    const auto size = ::recv(client, packet.data(), packet.size(),
                             MSG_DONTWAIT | MSG_TRUNC);
    if (size <= 0 ||
        static_cast<std::size_t>(size) > kMaximumProgramLivenessPacketBytes)
      return;
    packet.resize(static_cast<std::size_t>(size));
    std::optional<std::string> reply;
    try {
      reply = handler(packet);
    } catch (...) {
      return;  // Refused: no reply (the handler logs its refusals).
    }
    if (!reply.has_value() || reply->empty() ||
        reply->size() > kMaximumProgramLivenessPacketBytes)
      return;
    // One packet on a fresh connection: the socket buffer holds it.
    static_cast<void>(::send(client, reply->data(), reply->size(),
                             MSG_NOSIGNAL | MSG_DONTWAIT));
  }

  std::filesystem::path path;
  Handler handler;
  Fd stop;
  std::unique_ptr<BoundSocket> socket;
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
  state_->socket = std::make_unique<BoundSocket>(path.parent_path(),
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
