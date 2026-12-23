#pragma once

// The Program engine's sockets in the Manager run root (OD-380 D5) and the
// Manager's relay of P1/P2 to Headless (M1, M2): their names, their bounds,
// the one listening-socket binder and Headless's client of M1/M2.
//
// Every socket is a same-user SEQPACKET socket of mode 0600 in one private
// root. Every message is one or more packets of at most a quarter of the
// sending connection's atomic send size (so a poll that reports room always
// has room for one). Every packet starts with one marker byte, which is not
// part of the message: more follows, or the message's last packet
// (OD-470 (bl) 139). The framing is
// `manyforge_private_stream/packet_framing.hpp`, shared with the engine link.
//
// The messages are FlatBuffers frames (OD-470 (p), (bd) 95/96): P1 and M1
// carry `P1Request` / `P1Reply` (manyforge_link_schema p1.fbs,
// p1_reply.fbs), P2 and M2 carry `P2Frame` (p2.fbs). This file moves bytes
// only; the engine encodes and decodes P1/P2 on its loop, the Manager in
// manager_run_relay_internal.hpp, Headless in Python (generated package).
//
// program-command.sock (P1): ONE persistent connection from the Manager
//   (N8): Hello each way, then requests with request_id {relay slot,
//   generation}, one reply per request naming it.
// program-status.sock (P2): ONE subscriber (the Manager): its Hello; the
//   engine's Hello, a snapshot, then one delta per publication point.
// manager-run.sock (M1): one request per connection: Headless's Hello and
//   its request back to back, the Manager's Hello and its reply (or an error
//   frame). The request is at most 1 MiB, the reply at most 32 MiB.
// manager-run-status.sock (M2): Headless's Hello; the Manager's Hello, a
//   snapshot of its state, then P2's deltas unchanged.
//
// Each listening socket has one server: its binder holds `.<socket
// name>.lock` in the root (flock) for the socket's life, and a second one is
// refused with GatewayError(program_runner_socket_unavailable).

#include <manyforge_link_schema/p1_generated.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::headless::gateway {

class PinnedRunRoot;

inline constexpr std::string_view kProgramCommandSocketName =
    "program-command.sock";
inline constexpr std::string_view kProgramStatusSocketName =
    "program-status.sock";
/// The Manager's relay of both sockets to Headless (industrial execution
/// S1.10, OD-416: links M1 and M2), served by the Manager, which is the only
/// client of the engine's two sockets.
inline constexpr std::string_view kManagerRunSocketName = "manager-run.sock";
inline constexpr std::string_view kManagerRunStatusSocketName =
    "manager-run-status.sock";

/// The request bound (P1Request request_bytes; the runner's former HTTP body
/// bound).
inline constexpr std::size_t kMaximumProgramCommandRequestBytes = 1024U * 1024U;
/// The reply bound (P1Reply answer_bytes; Headless's former HTTP client
/// bound).
inline constexpr std::size_t kMaximumProgramCommandReplyBytes =
    32U * 1024U * 1024U;
/// The largest status message (P2Frame request/answer bytes).
inline constexpr std::size_t kMaximumProgramStatusMessageBytes =
    16U * 1024U * 1024U + 1024U;
/// M1 connections whose request is still arriving; one more is refused at
/// once (the relay's workers, OD-470 (ay)): P1's slot bound, one constant
/// shared with the engine (p1.fbs P1Bound, OD-498 (f)).
inline constexpr std::size_t kMaximumQueuedProgramCommands = static_cast<std::size_t>(::manyforge::link::P1Bound::slots);
/// M2 subscriptions held at once; one more is refused with an error frame.
inline constexpr std::size_t kMaximumProgramStatusSubscribers = 4U;

/// One listening socket bound in a private root through its directory
/// descriptor (the root is checked: a directory of this user, not writable
/// by group or others), held under the socket's single-server lock
/// `.<leaf>.lock` (flock), mode 0600, non-blocking, listening. A stale
/// socket of this user is replaced; the socket is removed again on
/// destruction when it is still the one bound here. Throws
/// GatewayError(program_runner_socket_unavailable) when another server holds
/// the socket, the root is unsafe or the socket cannot be bound. Used by the
/// engine (P1, P2) and the Manager (M1, M2).
class ProgramSocket final {
 public:
  ProgramSocket(const std::filesystem::path &root, std::string_view leaf);
  ~ProgramSocket();
  ProgramSocket(const ProgramSocket &) = delete;
  ProgramSocket &operator=(const ProgramSocket &) = delete;

  /// The listening descriptor (accept4 with SOCK_NONBLOCK).
  [[nodiscard]] int fd() const noexcept;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

/// Headless's side of M1/M2 (and the Manager's P4 reader's subscription).
class ProgramRunnerLink {
 public:
  /// One status subscription. `Next` and `Close` may be called from
  /// different threads; `Close` ends a waiting `Next`.
  class Subscription {
   public:
    explicit Subscription(int fd);
    ~Subscription();
    Subscription(const Subscription &) = delete;
    Subscription &operator=(const Subscription &) = delete;
    /// The next stream message's bytes, or nullopt after `timeout` (a
    /// message whose packets are still arriving is kept for the next call).
    /// Throws GatewayError(program_runner_unavailable) when the server closed
    /// the subscription or it was closed here. One caller at a time.
    [[nodiscard]] std::optional<std::string> Next(
        std::chrono::milliseconds timeout);
    /// Sends one message (its marked packets) to the server, waiting only
    /// for socket room (`Close` ends the wait). False when it was not sent
    /// whole (the peer went away, or Close).
    [[nodiscard]] bool Send(std::string_view message);
    void Close() noexcept;

   private:
    int fd_{-1};
    int wake_{-1};
    /// The packets received of the message in progress.
    std::string partial_;
    bool over_{false};
  };

  /// The server's two messages of one M1 exchange.
  struct Exchange {
    /// The server's Hello.
    std::string hello;
    /// Its reply (or the error frame that ended the connection).
    std::string reply;
  };

  ProgramRunnerLink(std::filesystem::path socket_root,
                    std::chrono::milliseconds connect_limit,
                    std::string_view command_socket = kManagerRunSocketName,
                    std::string_view status_socket = kManagerRunStatusSocketName);
  ~ProgramRunnerLink();
  ProgramRunnerLink(const ProgramRunnerLink &) = delete;
  ProgramRunnerLink &operator=(const ProgramRunnerLink &) = delete;

  /// Sends `hello` and `request` (two messages) and returns the server's two
  /// messages' bytes. Without `limit` only the connect is limited (by the
  /// connect limit); with it the whole exchange ends within `limit`. Throws
  /// GatewayError (producer `program_runner`): program_runner_unavailable
  /// (no connection, the server closed it without a whole reply, or the
  /// limit passed: details.transport_error names which),
  /// program_runner_response_oversized.
  [[nodiscard]] Exchange Call(
      std::string_view hello, std::string_view request,
      std::optional<std::chrono::milliseconds> limit = std::nullopt) const;
  /// Connects to the status socket and sends `hello` first (none when
  /// empty: the P4 records stream).
  [[nodiscard]] std::unique_ptr<Subscription> SubscribeStatus(
      std::string_view hello = {}) const;

 private:
  std::unique_ptr<PinnedRunRoot> root_;
  std::chrono::milliseconds connect_limit_;
  std::string command_socket_;
  std::string status_socket_;
};

// ---------------------------------------------------------------------------
// The Program engine's records socket P4 and liveness socket P3
// (engine-receiver contract §1; industrial execution S2.5).
// ---------------------------------------------------------------------------

/// P4 (O13, O24): a kept subscription the engine serves in the Manager run
/// root; the Manager is its only client. Each message is one `P4Frame`
/// (p4.fbs "MFP4"), in the marked packets above and P2's bound. The first
/// message each way is a Hello (OD-470 (j)): the Manager's (role manager,
/// P4's schema version), then the engine's; then the records in the order
/// the engine's records writer sent them. Another first message gets one P4
/// `error` frame (`program_records_frame_invalid`, or
/// `link_schema_version_mismatch` for another schema version) and is closed.
/// A second subscriber while one is held or greeted gets one P4 `error`
/// frame (`program_runner_unavailable`) and is closed. The Manager reads it
/// with `ProgramRunnerLink(root, limit, kProgramCommandSocketName,
/// kProgramRecordsSocketName).SubscribeStatus()` and sends its Hello with
/// Subscription::Send.
inline constexpr std::string_view kProgramRecordsSocketName =
    "program-records.sock";
/// P4 uses P2's bound (O24).
inline constexpr std::size_t kMaximumProgramRecordMessageBytes =
    16U * 1024U * 1024U;

/// Serves program-records.sock in the engine.
class ProgramRecordsPublisher {
 public:
  /// `hello`: the engine's Hello (its P4Frame bytes), sent to each
  /// subscriber after the Manager's.
  ProgramRecordsPublisher(
      std::filesystem::path socket_root, std::string hello,
      std::string_view socket_name = kProgramRecordsSocketName);
  ~ProgramRecordsPublisher();
  ProgramRecordsPublisher(const ProgramRecordsPublisher &) = delete;
  ProgramRecordsPublisher &operator=(const ProgramRecordsPublisher &) = delete;

  /// Binds the socket (ProgramSocket) and starts the acceptor; throws as
  /// ProgramSocket does.
  void Start();
  /// Ends the subscription, ends a waiting Send and removes the socket.
  /// Idempotent.
  void Close();
  /// From now on Send takes only the room there is, and a waiting one ends:
  /// the engine's last records go out without a wait. No new subscriber is
  /// admitted; the held one stays until Close. Any thread.
  void EndWaits() noexcept;

  /// Sends one message to the subscriber, waiting only for socket room
  /// (no time limit, OD-240; Close and EndWaits end the wait). False when no subscriber
  /// is connected, it went away, the message is empty or above its bound,
  /// or the publisher is closed: the caller counts the record lost
  /// (OD-215). One caller at a time (the records writer's thread).
  [[nodiscard]] bool Send(std::string_view message);
  /// True while a subscriber is connected and greeted (any thread).
  [[nodiscard]] bool subscribed() const;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

/// P3: the Manager's liveness exchanges (`manyforge.program_runner_liveness`):
/// on each connection, requests answered in order, one reply packet per
/// request packet, each at most kMaximumProgramLivenessPacketBytes. A
/// connection is held as long as its peer keeps it (link transport contract
/// §8.1: one ordered connection; OD-497 (21) M3, the Manager's heartbeat).
/// The socket is the absolute `socket_path` (mode 0600, in a private root of
/// this user, held under its `.<leaf>.lock`). Up to
/// kMaximumProgramLivenessConnections connections are served on one thread
/// (the Manager holds two: its heartbeat and its planned-maintenance
/// probe); a further one waits in the backlog until one closes. A wait for
/// a connection or a request has no time limit (OD-296 (a)) and ends on the
/// request, on the peer closing or on Close. An empty, oversized or
/// truncated packet, or a packet the handler refuses (nullopt), closes its
/// connection without a reply.
inline constexpr std::size_t kMaximumProgramLivenessPacketBytes = 16U * 1024U;
inline constexpr std::size_t kMaximumProgramLivenessConnections = 4U;

class ProgramLivenessServer {
 public:
  /// Memory only; called on the server's thread, never concurrently.
  using Handler =
      std::function<std::optional<std::string>(std::string_view packet)>;

  ProgramLivenessServer(std::filesystem::path socket_path, Handler handler);
  ~ProgramLivenessServer();
  ProgramLivenessServer(const ProgramLivenessServer &) = delete;
  ProgramLivenessServer &operator=(const ProgramLivenessServer &) = delete;

  /// Binds the socket and starts the thread. Throws
  /// GatewayError(program_runner_socket_unavailable) as ProgramSocket does,
  /// and for a relative path.
  void Start();
  /// Ends a waiting exchange, joins the thread, removes the socket.
  /// Idempotent.
  void Close();

 private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace manyforge::headless::gateway
