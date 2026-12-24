#pragma once

// P1 program-command.sock on the engine's loop (OD-470 (aw) N8, (bd) 95;
// p1.fbs, p1_reply.fbs): one persistent SEQPACKET connection from the
// Manager, read and written by the event loop itself. No thread, no table of
// pending connections or requests; one fixed buffer of unsent replies.
//
// - The listening socket (bound by the gateway in the Manager run root) and
//   the one accepted connection are LoopSources. A second connection while
//   one is open is closed at once, without a Hello: the Manager holds one P1
//   connection for its life (N8; its exit ends the application, OD-122), so a
//   second one is no Manager's.
// - Reading: one message per OnReadable, non-blocking, its packets gathered
//   in the one reassembly buffer, reserved once at the request bound
//   (catalog::kP1RequestRequestBytes, today's 1 MiB; N2). The first frame each
//   way is a Hello (role `manager` expected); another schema version is an
//   error frame `link_schema_version_mismatch` and the close (OD-470 (j), (v)).
//   A frame that does not verify, has no `request_id`, or is not a request is
//   an error frame `program_engine_request_invalid` and the close (OD-470 (s)):
//   its reply could not name it.
// - Decoding (OD-470 (bj) 130): each request becomes its typed
//   OperatorCommand (operator_command.hpp), read with the generated
//   accessors (DecodeOperatorCommand): the kind, request key, run and
//   members today's JSON intake gave (engine_surface.cpp:450-656), the same
//   refusals in the same order.
// - Answers: health and diagnostic_health from the surface facts;
//   read_runtime_blackboard and read_persistent_values fresh from the cycle
//   owner's values (OD-470 (w)); the Manager's four status reads are refused
//   (the Manager answers them from its P2 state); every other command goes to
//   EventLoop::OperatorCommandArrived and its reply comes back through
//   CommandReplies. Each answer and refusal is encoded with the generated
//   encoders (OD-470 (bj) 130): a command's row with P2's row encoder
//   (link_input::RunnerCommandRow), the others from the known shapes of the
//   engine's values; an OperationIntent is typed (OD-470 (bl) 137:
//   operation_intent.hpp), read into the typed intent from the request and
//   encoded from the typed intent in the preview's answer.
// - Writing (OD-470 (bj) 132): each reply is encoded into the one reused
//   encoder, kept at the end of the one pending buffer (its length, then its
//   bytes; sized to the reply bound plus one length, allocated at link
//   open, released with the link, never grown) and sent from the buffer's
//   head at once, packet by packet with non-blocking sends, never waiting.
//   What the socket has no room for stays, in order (E5), and goes out as the
//   connection becomes writable (OnWritable; the loop watches that only while
//   something is kept). A reply that does not fit the buffer's free room means
//   the Manager stopped reading: a link fault, the connection is closed with
//   its typed cause and logged (as P2, OD-470 (w)). A reply for a closed
//   connection is dropped (as today's reply to a closed connection).
//
// Event loop thread only. Cold path (p1.fbs `path: "cold"`).

#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/p1_reply_generated.h>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstddef>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace manyforge::program_engine {

/// A P1 request's identity: the Manager's relay slot and generation
/// (P1RequestId, echoed unchanged, the full 64-bit generation) and the
/// command (its answer's kind).
struct P1ReplyTag {
  std::uint8_t slot{};
  link::P1Command command{link::P1Command::NONE};
  std::uint64_t generation{};
};
/// OD-470 (bj) 130: the typed command of one verified P1 command table
/// (`table`, the request's `command` value), read with the generated
/// accessors: its kind, members, request key (when it names a non-empty
/// one) and, for a scoped command, its run; or today's refusal, in today's
/// order: a member p1.fbs does not have a value for (an enum value, a union
/// type) `program_engine_request_invalid`, text that is not NFC UTF-8 or a
/// number JSON cannot hold `program_runner_response_invalid`, then the
/// scoped checks ({program_run_id, body}, `program_run_path_invalid`).
/// `reply_id` is left 0. The table is read only during the call.
[[nodiscard]] std::variant<OperatorCommand, TypedError> DecodeOperatorCommand(link::P1Command command,
                                                                             const void *table);

/// The Manager's fixed relay workers (OD-470 (ay), (bd) 95): a slot is one
/// worker, which waits for its reply before it sends again, so each slot has
/// at most one request in the engine. OperatorCommand::reply_id is the slot;
/// the port keeps each slot's current request (fixed, 64 records).
inline constexpr std::size_t kP1Slots = static_cast<std::size_t>(link::P1Bound::slots);  // OD-498 (f)

class ProgramCommandPort final : public CommandReplies, public LoopSource {
 public:
  /// The cycle owner's values (CycleOwner::CurrentValues), read at each
  /// value read on the loop.
  using CurrentValues = std::function<CanonicalValue::Object()>;

  /// `listener`: the bound, listening, non-blocking SEQPACKET socket (the
  /// gateway's, kept by its owner). Joins `loop`'s epoll set; reserves the
  /// reassembly buffer.
  /// `latch`: a lost connection is the Manager link's fault (OD-470 (bd),
  /// `manager_connection_lost`, as L2's).
  ProgramCommandPort(int listener, EventLoop &loop, const CommandFence &fence,
                     PublicationFaultLatch &latch, const StatusSequence &status, SurfaceFacts facts,
                     CurrentValues values, LogSink &log);
  ~ProgramCommandPort() override;
  ProgramCommandPort(const ProgramCommandPort &) = delete;
  ProgramCommandPort &operator=(const ProgramCommandPort &) = delete;

  // --- LoopSource (the listener): accepts. ---
  [[nodiscard]] int fd() const noexcept override { return listener_; }
  void OnReadable(EventLoop &loop) override;

  // --- CommandReplies (the cycle owner, on the loop): sent at once. ---
  void Accepted(std::uint64_t reply_id, const CycleOwner::Row &row) override;
  void Refused(std::uint64_t reply_id, TypedError refusal) override;
  void Answered(std::uint64_t reply_id, CanonicalValue value) override;
  void Previewed(std::uint64_t reply_id, NodePreviewReply reply) override;

  /// At shutdown: closes the connection without a log line and leaves the
  /// epoll set.
  void Close() noexcept;

 private:
  /// The accepted connection's place in the epoll set.
  class Connection final : public LoopSource {
   public:
    explicit Connection(ProgramCommandPort &port) : port_(port) {}
    [[nodiscard]] int fd() const noexcept override { return port_.connection_; }
    void OnReadable(EventLoop &loop) override;
    void OnWritable(EventLoop &loop) override;

   private:
    ProgramCommandPort &port_;
  };

  void Open(int connection);
  /// Reads the packets of at most one message; a whole one is handled.
  void Read();
  void Handle();
  void Dispatch(const P1ReplyTag &tag, const void *request);
  /// The connection ends (cause logged and latched unless closed here);
  /// `peer` is the Manager's error frame, the link error's cause, and
  /// `external_text` the operating system's own text.
  void Drop(engine_link::CloseCause cause, const TypedError *peer = nullptr,
            std::string_view external_text = {}) noexcept;
  /// An error frame, then the close (kViolation).
  void SendErrorFrame(const TypedError &error) noexcept;

  void ReplyHealth(const P1ReplyTag &tag);
  void ReplyDiagnosticHealth(const P1ReplyTag &tag);
  /// The answer `arm` from its input views (the generated encoders); one
  /// `unmapped` (a member its schema has no form for) or not encodable:
  /// `program_runner_response_invalid`, as today.
  template <class In>
  void ReplyAnswer(const P1ReplyTag &tag, link::P1Answer arm, const In &in, bool unmapped);
  /// preview_node_correction's answer: typed, its OperationIntent's views
  /// filled from the typed intent (decision 137).
  void ReplyPreview(const P1ReplyTag &tag, const NodePreviewReply &reply);
  void ReplyRefusal(const P1ReplyTag &tag, const TypedError &refusal);
  /// Builds the reply frame around `payload` and sends it.
  void SendReply(const P1ReplyTag &tag, bool ok, link::P1Answer arm, flatbuffers::Offset<void> payload);
  /// Keeps one encoded message behind the pending ones and sends what the
  /// socket takes; a message the buffer has no room for (or a failed send)
  /// drops the connection.
  void Send(std::span<const std::uint8_t> bytes) noexcept;
  /// The connection is writable: sends what is kept.
  void Write() noexcept;
  /// A send's outcome: the writability watch, or the connection's end.
  void Sent(PendingSends::Outcome outcome, bool watched) noexcept;

  const int listener_;
  EventLoop &loop_;
  const CommandFence &fence_;
  PublicationFaultLatch &latch_;
  const StatusSequence &status_;
  const SurfaceFacts facts_;
  const CurrentValues values_;
  LogSink &log_;
  Connection source_{*this};
  int connection_{-1};
  std::size_t packet_size_{0U};
  /// N2: the message in progress, reserved once at the request bound.
  std::string message_;
  bool over_{false};
  bool greeted_{false};
  /// Each relay slot's request in the engine (reply_id = the slot).
  std::array<P1ReplyTag, kP1Slots> requests_{};
  /// The one encoder (cold: it grows within the reply bound, then is reused).
  link::Encoder encoder_;
  /// OD-470 (bj) 132: the replies the socket had no room for yet
  /// (engine_surface.hpp PendingSends, sized for the reply bound).
  PendingSends pending_;
};

}  // namespace manyforge::program_engine
