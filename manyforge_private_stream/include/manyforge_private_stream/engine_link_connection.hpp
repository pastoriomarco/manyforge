#pragma once

// A receiver's end of one engine link (engine_link.hpp; contract §1), and the
// close report the engine's end (the event loop's EngineLinkPort,
// manyforge_program_engine) gives its loop.
//
// EngineLinkReceiver (the execution host's `execution-engine.sock`, the
// Manager's `manager-engine.sock`, the model receiver's `model-receiver.sock`):
// served by the receiver's own thread through `Serve` after its poll (or
// `Run`). It holds one link per lifetime: the first connection whose hello
// names the engine, this application start and the link's schema version.
// Any other connection is closed at once; after the held link closed, every
// later one is closed at once (no reconnect during an application start).
// When the link closes the receiver does nothing beyond dropping what is
// still queued for it (OD-122: the Manager ends the application on the
// engine's exit; OD-116).
//
// Each request is verified as the link's root (OD-470 (s): a frame that does
// not verify ends the link with the profile's error frame) and handed over
// as a ReceivedRequest: the bytes as read, moved, with typed views. Each
// answer and fact except a Stop selection is encoded by its producer, one
// encoder per producing thread (OD-470 (ax)). The link's one writer expands
// selections (OD-594) and sends all frames in queue order (the
// transport keeps that order, model §8.1: no sequence number on the wire).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One leaf lock per link guards the outgoing queue and the closed state;
//   under it only bounded memory work, never a socket call, an encode, a
//   handler call or a second lock.
// - Handlers run on the serving thread and must not block: they hand the
//   request on (an element's line, the planner pool).
// - No timer, no time limit after the first connect, no disk.

#include "manyforge_private_stream/engine_link.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::engine_link {

class SelectionStorage;

/// L1 Stop selection at acceptance. The link copies the borrowed group mask
/// before SendSelection returns. The capture and the writer's run-sized
/// encoder stay pinned until delivery, even if the run closes first. Only the
/// link writer calls encode, and sends its view before encoding another item.
struct SelectionAnswer {
  std::uint64_t request_id{};
  std::shared_ptr<const void> capture;
  std::optional<std::uint64_t> hold_revision;
  bool all{};
  std::span<const std::uint8_t> groups;
  std::string_view (*encode)(const SelectionAnswer &){};
  std::shared_ptr<void> encoding{};
  std::shared_ptr<SelectionStorage> storage{};
};

/// Payload storage for the existing L1 frame slots. A run can have one
/// selection acceptance per route outstanding. The one writer has its own
/// mask so that it can return a payload to the run before encoding it.
class SelectionStorage final {
 public:
  SelectionStorage(std::size_t routes, std::size_t mask_bytes);
  SelectionStorage(const SelectionStorage &) = delete;
  SelectionStorage &operator=(const SelectionStorage &) = delete;

 private:
  friend struct SelectionSlot;
  friend struct SelectionStorageTestAccess;
  std::vector<SelectionAnswer> answers_;
  std::vector<std::uint8_t> masks_;
  std::vector<std::uint8_t> writer_mask_;
  std::vector<std::size_t> free_;
};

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
  /// A non-blocking send found the peer's socket buffer full: the peer
  /// stopped reading, a link fault (OD-470 (aw), (w)).
  kPeerStoppedReading,
};

[[nodiscard]] std::string_view CloseCauseName(CloseCause cause) noexcept;
/// The same as the connection-lost code's reason (OD-517 E-5: the link's
/// typed error, the cause of every request it held).
[[nodiscard]] link::ErrorReason CloseCauseReason(CloseCause cause) noexcept;

/// The engine's report of its closed link: a component fault (OD-405). Every
/// request of the link without its result has outcome `unknown` with `code`
/// and is never re-sent; the engine's routes hold those requests (design N5).
struct LinkClosed {
  /// The profile's connection-lost code: `execution_owner_connection_lost`,
  /// `manager_connection_lost` or `model_receiver_connection_lost`.
  std::string code;
  CloseCause cause{CloseCause::kPeerClosed};
  /// The verified error frame of the peer (kPeerError) or the one this side
  /// sent for the defect it found (kViolation); empty otherwise. Read its
  /// typed error zero-copy with ErrorOf(link, error_frame).
  std::string error_frame;
};

/// A receiver's end of its link.
class EngineLinkReceiver {
 public:
  /// Each request in send order, on the serving thread. Must not block:
  /// apply at once what is a short state change, hand the rest to its line.
  /// The Manager's link thread serves its manager element inline and hands
  /// scene requests to its command lane (OD-470 (bh) 113).
  using RequestHandler = std::function<void(ReceivedRequest)>;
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

  // The connection's one queue (OD-470 (bo), (bp)): a fixed set of slots in
  // send order, its storage sized only at configuration (the hello, a run's
  // open, the declared subjects), never on a send:
  // - frame slots: the engine's outstanding routes x 2 (`accepted` +
  //   `result`): the hello's `owner_routes` and each run's `route_capacity`
  //   (L1 `open_run`, L2/L3 run-capacity notices), plus the frames of
  //   "queued" facts (catalog::FactEdgeCapacity per subject) and, until
  //   decision 157, "pending" ones, which their producer adds
  //   (AddFrameSlots / RemoveFrameSlots);
  // - one slot per declared subject (DeclareSubject), holding its latest
  //   fact and, for an "ordered" fact, its edges since its last delivery.
  // A frame with no free slot means the engine has more answers pending
  // than its routes allow: it stopped reading, a link fault (the link ends);
  // never a loss, never growth.

  /// Any thread; memory only. Queues one answer frame (`accepted` or
  /// `result` of the profile's link) on the held link, sent in the order of
  /// these calls. False when no link is held: the frame is dropped (before
  /// the hello or after the link closed), and when no frame slot is free: the
  /// link ends.
  bool Send(std::string frame);
  /// As Send, in the same frame slots and send order.
  bool SendSelection(const SelectionAnswer &answer);
  /// Any thread; memory only after one read of the frame (the producer's own
  /// bytes). A fact by its generated form (catalog::FactFormOf):
  /// - "latest": replaces the subject's fact not yet sent;
  /// - "ordered" (encoded with catalog::FactEdgeCapacity placeholder entries,
  ///   every field ~0, and `edge_count = ~0u`): also records its deciding
  ///   members in the subject's entries (first-seen, row and scope ordinals,
  ///   WIRE-SWITCH-042.md §8b);
  /// - "queued" and "pending": a frame slot each, as Send (`subject` unused).
  /// A subject's fact moves to the end of the queue: it never goes ahead of a
  /// frame queued before it. OD-470 (bp): no decisive transient is missed.
  bool Publish(std::uint32_t subject, std::string fact_frame);
  /// Whether `subject` has a fact not yet sent (a per-request subject slot
  /// is reused only when it has none).
  [[nodiscard]] bool SubjectPending(std::uint32_t subject) const;
  /// Configuration time, any thread: frame slots added or removed (a run's
  /// routes x 2, a queued fact's frames). Removed slots stay admitted until
  /// the frames queued before the removal have been taken: a closed scope's
  /// last frames never take the room of another scope's (C3, C17).
  void AddFrameSlots(std::size_t frames);
  void RemoveFrameSlots(std::size_t frames);
  /// Configuration time, any thread: subject `subject` (index chosen by the
  /// producer) with room for `edge_capacity` entries (an "ordered" fact's
  /// catalog::FactEdgeCapacity; 0 for a "latest" fact): exactly the declared
  /// form, also for a reused index (taken only once SubjectPending is false;
  /// a pending subject is redeclared only to grow). Storage never shrinks.
  void DeclareSubject(std::uint32_t subject, std::uint32_t edge_capacity);
  /// Any thread. A refused request's result: EncodeReceiverRefusal (a cold
  /// path; the profile's `frame_too_large_code` only for a producer defect,
  /// OD-499 (50)). Then as Send.
  bool SendRefusal(std::uint64_t request_id, const LinkErrorIn &error);
  /// The same with a verified typed error copied whole (one built by another
  /// component: pack it into its own buffer, verify, pass the root).
  bool SendRefusal(std::uint64_t request_id, const link::LinkError &error);

 private:
  struct State;
  struct Serving;
  std::shared_ptr<State> state_;
  std::unique_ptr<Serving> serving_;
};

}  // namespace manyforge::engine_link
