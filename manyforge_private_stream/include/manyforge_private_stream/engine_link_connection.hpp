#pragma once

// The two ends of one engine link (engine_link.hpp; contract §1).
//
// EngineLink, the engine's end: one per receiver (L1, L2, L3), one reader
// thread and one writer thread (contract §1, "Threads and rules"). The reader
// decodes each receiver frame, checks the sequence rules and hands the frame
// to the engine; the writer sends the queued frames and waits only for socket
// room. A closed link is reported once, with every request that has no
// result: their outcome is unknown, they are never re-sent, and the link is
// not reopened (OD-405).
//
// EngineLinkReceiver, a receiver's end (the execution host's
// `execution-engine.sock`, the Manager's `manager-engine.sock`): served by
// the receiver's own thread through `Serve` after its poll (or `Run`), so the
// Manager's command lane can poll it beside its one-shot socket. It holds one
// link per lifetime: the first connection whose hello names the engine and
// this application start. Any other connection is closed at once; after the
// held link closed, every later one is closed at once (no reconnect during an
// application start). When the link closes the receiver does nothing beyond
// dropping what is still queued for it (OD-122: the Manager ends the
// application on the engine's exit; OD-116).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One leaf lock per link guards the outgoing queue, the closed state and
//   the sequence state; under it only bounded memory work, never a socket
//   call, an encode of a frame body, a handler call or a second lock.
// - Handlers run on the reader (engine) or serving (receiver) thread and must
//   not block: they hand the frame on (the run's inbox, an element's line).
// - No timer, no time limit after the first connect (which the caller makes,
//   e.g. gateway::PinnedRunRoot::Connect with its connect limit), no disk.
// TODO(S1.5, S2.1): the outgoing queues are bounded by the capacities sized at
// `open_run` (contract §1, "Capacities"); until then by the outstanding
// requests the engine holds and the frames the receiver hands over.

#include "manyforge_private_stream/engine_link.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace manyforge::engine_link {

/// Why a link closed.
enum class CloseCause {
  /// The peer closed the connection (it exited or crashed), seen by a
  /// receive or a send.
  kPeerClosed,
  /// The peer sent an error frame (it found a defect), then closed.
  kPeerError,
  /// This side found a defect in the peer's frames, sent its error frame and
  /// closed.
  kViolation,
  kReceiveFailed,
  /// Closed by this side (`Close`, the process stopping).
  kClosedHere,
};

[[nodiscard]] std::string_view CloseCauseName(CloseCause cause) noexcept;

/// The engine's report of its closed link: a component fault (OD-405).
struct LinkClosed {
  /// The profile's connection-lost code: `execution_owner_connection_lost`,
  /// `manager_connection_lost` or `model_receiver_connection_lost`.
  std::string code;
  CloseCause cause{CloseCause::kPeerClosed};
  /// The peer's error frame (kPeerError) or the defect found here
  /// (kViolation).
  std::optional<LinkError> error;
  /// Every request without its result, in request-id order: each is
  /// recorded with outcome `unknown` and `code`, and never re-sent.
  // TODO(S2.1, S2.4): the engine ends every run and records these.
  std::vector<OutstandingRequest> outstanding;
};

/// The engine's end of one link.
class EngineLink {
 public:
  struct Handlers {
    /// Every receiver frame after the hello, in `seq` order, on the reader
    /// thread. Must not block.
    // TODO(S2.1): post to the run's inbox and set its wake flag.
    std::function<void(ReceiverFrame)> frame;
    /// Once, on the reader thread, when the link closed. Must not block.
    std::function<void(LinkClosed)> closed;
  };

  /// Takes the connected SEQPACKET socket `connected`, queues the hello
  /// (role `program_runner`, `application_start_id`) and starts the reader
  /// and the writer.
  EngineLink(int connected, LinkProfile profile,
             std::string application_start_id, Handlers handlers);
  /// Close().
  ~EngineLink();
  EngineLink(const EngineLink &) = delete;
  EngineLink &operator=(const EngineLink &) = delete;

  /// Hands `request` to the writer, memory only, and returns its request id,
  /// which is assigned here (the `request_id` passed in is ignored). Called
  /// from one thread only (the engine's event loop). A request that cannot be
  /// encoded or is over its bound is refused with the profile's code and
  /// nothing is sent; once the link closed every request is refused with the
  /// connection-lost code.
  [[nodiscard]] std::variant<std::uint64_t, LinkError> Send(Request request);

  /// Ends the link: the reader reports it closed (kClosedHere) unless it
  /// already did, and both threads end. Not from a handler.
  void Close() noexcept;

 private:
  struct State;
  std::shared_ptr<State> state_;
  std::jthread writer_;
  std::jthread reader_;
};

/// A receiver's end of its link.
class EngineLinkReceiver {
 public:
  /// Each request in send order, on the serving thread. Must not block:
  /// apply at once what is a short state change, hand the rest to its line.
  /// The Manager's serving thread is its scene element's one line (contract
  /// §1, §5.6), so its handler runs the scene request there.
  // TODO(S1.5): the execution host's element routing.
  using RequestHandler = std::function<void(Request)>;
  /// Called once, on the serving thread with no lock held, when the link is
  /// held (the engine's hello answered): frames queued from then on reach
  /// the engine. Must not block.
  using HeldHandler = std::function<void()>;

  EngineLinkReceiver(ReceiverProfile profile, std::string application_start_id,
                     RequestHandler handler, HeldHandler held = {});
  /// Ends the held link (its writer drops what is queued) and closes it.
  ~EngineLinkReceiver();
  EngineLinkReceiver(const EngineLinkReceiver &) = delete;
  EngineLinkReceiver &operator=(const EngineLinkReceiver &) = delete;

  /// The connection to poll for POLLIN beside the listening socket, or -1.
  /// Serving thread only.
  [[nodiscard]] int connection() const noexcept;

  /// One serving step after a poll; never waits. Reads what the connection
  /// sent (`connection_revents`), then accepts what waits on `listening`
  /// (`listening_revents`, a non-blocking listening socket).
  void Serve(int listening, short listening_revents, short connection_revents);

  /// Polls and serves until `stop` (a receiver's own link thread).
  void Run(int listening, std::stop_token stop);

  /// Any thread; memory only. Queue one frame on the held link, in the order
  /// of these calls (its `seq` order). False when no link is held: the frame
  /// is dropped (before the hello or after the link closed).
  bool SendAccepted(std::uint64_t request_id, CanonicalValue::Object value);
  bool SendResult(std::uint64_t request_id, CanonicalValue::Object value);
  bool SendRefusal(std::uint64_t request_id, LinkError error);
  // TODO(S1.6): facts are read from the Kernel's change signal in Kernel
  // order; this hand-off is their one way onto the link.
  bool SendFact(std::string fact, CanonicalValue::Object subject,
                CanonicalValue::Object value);

 private:
  struct State;
  struct Serving;
  std::shared_ptr<State> state_;
  std::unique_ptr<Serving> serving_;
};

}  // namespace manyforge::engine_link
