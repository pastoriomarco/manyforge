#pragma once

// The engine's process surface toward the Manager (slice S2.5; contract §1
// P1 and P2, §6): what the P1 port (program_command_port.hpp) and the P2
// port below share, and the P2 port itself.
//
// P2 program-status.sock (OD-467 (f), (g); OD-470 (f), (w), (bb), (bn) 140;
// worktrees/N-INDEPENDENT-REACTION-042.md rev. 2 §3; p2.fbs): one
// SEQPACKET connection from the Manager, read and written by the event loop
// itself. No thread; one fixed buffer of unsent messages (OD-498 (a) C-2):
// - The listening socket (bound by the gateway's ProgramSocket in the Manager
//   run root, kept by its owner) and the one accepted connection are
//   LoopSources. A second connection while one is open is closed at once,
//   without a Hello: the Manager holds one P2 connection for its life (its
//   exit ends the application, OD-122), so a second one is no Manager's (as
//   P1's, N8).
// - The first frame each way is a Hello (OD-470 (j)): the Manager's first
//   (role `manager`, P2's schema version; another version is an error frame
//   `link_schema_version_mismatch` and the close, (v)); then the engine's
//   Hello and the snapshot (sequence 1, StatusStream::Snapshot) of the
//   cycle owner's state now. A frame that does not verify, a first frame that
//   is not the Manager's Hello or a later frame that is not an error frame is
//   an error frame `program_engine_request_invalid` and the close (OD-470
//   (s)); the Manager's error frame ends the connection.
// - Publication points (the cycle owner, StatusPublisher): Prepare says what
//   differs since the previous message and its class; Publish sends that
//   delta (the next sequence; OD-487 deletes only L1-L3's per-frame
//   sequence, P2 keeps its own). Before the Manager's Hello nothing is
//   prepared: its snapshot carries the state.
// - Sending: each message's packets (packet_framing.hpp) with non-blocking
//   sends (PendingSends, as P1's replies, OD-470 (bj) 132): what the socket
//   has no room for is kept in the connection's one buffer, allocated at link
//   open and sized for the largest P2 message, and sent when the connection
//   is writable (OD-498 (a) C-2). A message the buffer has no room for means
//   the Manager stopped reading: a P2 link fault, never a wait, a retry or a
//   coalesced delta (OD-470 (w); approval 15).
// - A lost connection is the Manager link's fault (OD-470 (bd): engine link
//   loss latches a component fault with the link's existing connection-lost
//   code, `manager_connection_lost`, as P1's and L2's), logged with its
//   cause.
//
// Event loop thread only. Cold path for the Hello and the snapshot; a delta
// encodes into the stream's reservation (OD-470 (bn) 140).

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/status_stream.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

/// The runner's identity in its own answers (runtime.py `owner_id`).
inline constexpr std::string_view kEngineOwnerId = "program-runner";

/// What refuses every operator command at once (the liveness fence and the
/// engine's internal fault, P3). Any thread; memory only.
class CommandFence {
 public:
  virtual ~CommandFence() = default;
  [[nodiscard]] virtual std::optional<TypedError> Refusal() const = 0;
};

/// The engine-side facts of P1's `health` and `diagnostic_health` reads.
struct SurfaceFacts {
  std::string application_start_id;
  /// diagnostics.py `health()` of the node-attempt and the standalone
  /// record deliveries (the RecordsWriter in production).
  std::function<DeliveryHealth()> attempt_health;
  std::function<DeliveryHealth()> record_health;
};

/// The P2 sequence each P1 reply carries (M10, p1_reply.fbs
/// `status_sequence`): the sequence of the last message the engine sent on
/// P2 (0 before the first snapshot). The P2 port implements it.
class StatusSequence {
 public:
  virtual ~StatusSequence() = default;
  [[nodiscard]] virtual std::uint64_t last_sent() const noexcept = 0;
};

/// One connection's messages the socket had no room for yet, in order, each
/// its length (4 bytes) then its bytes: a ring of the link's message bound
/// plus one length, allocated at link open, never grown (OD-470 (bj) 132 for
/// P1, OD-498 (a) C-2 for P2). Event loop thread only; no lock, no wait.
class PendingSends {
 public:
  enum class Outcome : std::uint8_t {
    /// Nothing is kept.
    kSent,
    /// Some of it waits for the connection to be writable.
    kKept,
    /// The message does not fit what is kept: the peer stopped reading.
    kNoRoom,
    /// A send failed (`error()`): the peer is gone.
    kFailed,
  };
  /// Link open: the buffer for messages of at most `message_bytes`.
  void Open(std::size_t message_bytes);
  /// Link closed: what was kept goes with it.
  void Close() noexcept;
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  /// Keeps `bytes` behind the kept messages (E5), then sends what `fd`
  /// takes, in packets of `packet_size` (packet_framing.hpp).
  [[nodiscard]] Outcome Send(int fd, std::size_t packet_size, std::span<const std::uint8_t> bytes) noexcept;
  /// Sends kept packets from the head until the socket is full or nothing
  /// is kept.
  [[nodiscard]] Outcome Flush(int fd, std::size_t packet_size) noexcept;
  [[nodiscard]] int error() const noexcept { return error_; }

 private:
  using Length = std::uint32_t;
  void Put(const void *bytes, std::size_t size) noexcept;
  void Take(void *bytes, std::size_t size) noexcept;
  void Skip(std::size_t size) noexcept;

  std::unique_ptr<std::uint8_t[]> ring_;
  std::size_t capacity_{0U};
  std::size_t head_{0U};
  std::size_t size_{0U};
  /// The head message's bytes not sent yet (0: its length is next).
  std::size_t head_left_{0U};
  int error_{0};
};

/// P2's engine side (see the header).
class StatusPort final : public StatusPublisher, public StatusSequence, public LoopSource {
 public:
  /// `listener`: the bound, listening, non-blocking SEQPACKET socket (the
  /// gateway's ProgramSocket, kept by its owner). Joins `loop`'s epoll set.
  /// `latch`: a lost connection is the Manager link's fault.
  StatusPort(int listener, EventLoop &loop, PublicationFaultLatch &latch, std::string application_start_id,
             LogSink &log);
  ~StatusPort() override;
  StatusPort(const StatusPort &) = delete;
  StatusPort &operator=(const StatusPort &) = delete;

  /// Configuration, before the loop's first turn: the cycle owner whose
  /// state (and its run owner's) the snapshot and the deltas carry.
  void Attach(const CycleOwner &cycle) noexcept { cycle_ = &cycle; }

  // --- LoopSource (the listener): accepts. ---
  [[nodiscard]] int fd() const noexcept override { return listener_; }
  void OnReadable(EventLoop &loop) override;

  // --- StatusPublisher (the cycle owner, on the loop). ---
  /// Nothing while no greeted Manager is connected (its snapshot will carry
  /// the state).
  [[nodiscard]] std::optional<StatusChange> Prepare() override;
  void Publish() override;

  // --- StatusSequence (P1's replies). ---
  [[nodiscard]] std::uint64_t last_sent() const noexcept override { return last_sent_; }

  /// At shutdown: closes the connection without a log line and leaves the
  /// epoll set.
  void Close() noexcept;

 private:
  /// The accepted connection's place in the epoll set.
  class Connection final : public LoopSource {
   public:
    explicit Connection(StatusPort &port) : port_(port) {}
    [[nodiscard]] int fd() const noexcept override { return port_.connection_; }
    void OnReadable(EventLoop &loop) override;
    void OnWritable(EventLoop &loop) override;

   private:
    StatusPort &port_;
  };

  void Open(int connection);
  /// Reads the packets of at most one message; a whole one is handled.
  void Read();
  void Handle();
  /// The engine's Hello, then the snapshot.
  void Greet();
  /// One message, behind the kept ones (PendingSends); `sequence` becomes
  /// last_sent() once it is sent or kept whole (0: not a status message).
  void Send(std::span<const std::uint8_t> bytes, std::uint64_t sequence);
  /// The connection is writable: sends what is kept.
  void Write();
  /// A send's outcome: the writability watch, or the connection's end.
  void Sent(PendingSends::Outcome outcome, bool watched);
  /// An error frame, then the close (kViolation).
  void SendErrorFrame(const TypedError &error);
  /// The connection ends (cause logged and latched unless closed here);
  /// `peer` is the Manager's error frame, the link error's cause, and
  /// `external_text` the operating system's own text.
  void Drop(engine_link::CloseCause cause, const TypedError *peer = nullptr,
            std::string_view external_text = {}) noexcept;

  const int listener_;
  EventLoop &loop_;
  PublicationFaultLatch &latch_;
  const std::string application_start_id_;
  LogSink &log_;
  const CycleOwner *cycle_{nullptr};
  Connection source_{*this};
  int connection_{-1};
  std::size_t packet_size_{0U};
  /// The Manager's message in progress (its Hello; then only its error
  /// frame), within P2's request bound.
  std::string message_;
  bool over_{false};
  bool greeted_{false};
  /// The status's encoder and its reservation (status_stream.hpp).
  StatusStream stream_;
  /// The Hello and the error frame (cold: grows to their size once).
  link::Encoder frames_;
  std::uint64_t last_sent_{0U};
  /// OD-498 (a) C-2: what the socket had no room for yet.
  PendingSends pending_;
};

}  // namespace manyforge::program_engine
