#pragma once

// The engine's end of one kept link (contract §1; OD-470 (aw) N1, N2): a
// source in the event loop's epoll set, read and written by the loop itself.
// No reader thread, no writer thread, no queue.
//
// - Reading (N1, N2): when the socket is readable the loop calls OnReadable,
//   which reads the packets of at most one message (non-blocking) into the
//   link's one reassembly buffer, reserved at its frame bound: it holds the
//   message in progress only (state, not a queue). A whole message is
//   verified as its link's root (engine_link::Verify, OD-470 (s)), checked
//   (the hello first, with its schema version, OD-470 (j), (v); no sequence
//   number: the connection keeps the order, model §8.1, OD-487) and handed to
//   the loop as its typed view (EventLoop::Admit, Arrive), which reads it
//   within the call: the buffer is reused only after.
// - Writing: Send encodes the request with the link's one encoder (OD-470
//   (ax): the loop is its one producing thread; L1's reserved at
//   construction, C2) and sends its packets at once with a non-blocking send;
//   the socket buffer is the only buffer. Engine Stops leave on the urgent
//   link (OD-541): they only take a request id here (ReserveRequestId), and
//   L1's frame for a Stop whose urgent acceptance was not read yet stays in
//   the reassembly buffer, L1 unread behind it, until the loop releases it
//   (EventLoop::HoldForUrgent). A send that would block means the
//   receiver stopped reading: a link fault (`kPeerStoppedReading`, OD-470
//   (aw), (w)); the request is refused with the link's connection-lost code.
// - A closed link (the peer closed or sent its error frame, a defect found
//   here, a fault) is reported to the loop once (EventLoop::LinkClosed:
//   OD-405, a component fault; nothing is re-sent, nothing reconnects) and
//   the link leaves the epoll set.
//
// Event loop thread only.

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace manyforge::program_engine {

class EngineLinkPort final : public RequestSender, public LoopSource {
 public:
  /// Takes the connected SEQPACKET socket `connected` (its first connect was
  /// made with gateway::PinnedRunRoot::Connect), sends the hello (role
  /// `program_runner`, the link's schema version, `owner_routes =
  /// kOwnerRoutes`) and joins `loop`'s epoll set. Start-up or run start
  /// (L3): it allocates the reassembly buffer and the encoder.
  EngineLinkPort(LinkId link, int connected, engine_link::LinkProfile profile,
                 std::string application_start_id, EventLoop &loop);
  ~EngineLinkPort() override;
  EngineLinkPort(const EngineLinkPort &) = delete;
  EngineLinkPort &operator=(const EngineLinkPort &) = delete;

  [[nodiscard]] std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request,
                                                             std::optional<RunId> run,
                                                             const link::NodeAddressIn *node) override;
  void SendRunCapacity(RunId run, std::uint32_t routes, bool closed) override;
  /// OD-541: the next request id, taken without a frame (an engine Stop's
  /// logical L1 route, its command on the urgent link), or the link's
  /// refusal once it is closed.
  [[nodiscard]] std::variant<std::uint64_t, TypedError> ReserveRequestId();

  [[nodiscard]] int fd() const noexcept override { return fd_; }
  void OnReadable(EventLoop &loop) override;
  /// The held frame (EventLoop::HoldForUrgent) goes to the loop; reading
  /// resumes.
  void OnHeldReleased(EventLoop &loop) override;

  /// At shutdown: ends the link without a report.
  void Close() noexcept;

 private:
  /// Sends one encoded message, all its packets, without waiting.
  [[nodiscard]] bool SendMessage(std::string_view bytes) noexcept;
  /// A failed send: the receiver stopped reading (EAGAIN) or is gone.
  void SendFailed() noexcept;
  /// The message read whole: verified, checked, handed to the loop.
  void Handle(EventLoop &loop);
  /// A defect in the receiver's frames: this side's error frame
  /// (`code`, `message`), then the end.
  /// The peer broke the link (`code`, typed by `reason`; `breach`: the link
  /// rule a frame broke, its problem): the error frame, then the end.
  void Violation(EventLoop &loop, std::string_view code, std::optional<ErrorReason> reason,
                 const LinkBreach *breach = nullptr);
  void Violation(EventLoop &loop, const link::LinkErrorIn &error);
  /// Ends the link once and reports it (its cause and the error frame, the
  /// peer's or this side's, when there was one).
  void End(EventLoop &loop, engine_link::CloseCause cause, std::string error_frame);
  /// A send found the receiver not reading (or gone): the link ends at the
  /// next read (OnReadable sees the shut-down socket).
  void Fault(engine_link::CloseCause cause) noexcept;
  [[nodiscard]] TypedError Refusal(std::string_view code, std::optional<ErrorReason> reason) const;
  /// The encoded message, or the encoder's refusal.
  [[nodiscard]] std::variant<std::string_view, TypedError> Encode(const OutgoingRequest &request,
                                                                  std::uint64_t request_id,
                                                                  std::optional<RunId> run,
                                                                  const link::NodeAddressIn *node);

  LinkId link_;
  engine_link::Link wire_;
  int fd_;
  engine_link::LinkProfile profile_;
  std::string application_start_id_;
  EventLoop &loop_;
  /// The link's one encoder (the loop's thread, OD-470 (ax)).
  link::Encoder encoder_;
  /// The packet size of this connection (packet_framing.hpp).
  std::size_t packet_size_{0U};
  /// N2: the message in progress, reserved at the frame bound.
  std::string message_;
  bool over_{false};
  /// `message_` is a frame the loop holds for a Stop's urgent acceptance:
  /// the link is out of the epoll set and reads nothing until its release.
  bool held_{false};
  bool greeted_{false};
  std::uint64_t next_request_id_{1U};
  bool open_{true};
  /// Set by a send that found the receiver not reading (or gone).
  std::optional<engine_link::CloseCause> fault_;
  bool reported_{false};
};

}  // namespace manyforge::program_engine
