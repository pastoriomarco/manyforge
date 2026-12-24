#pragma once

// The engine's end of its urgent link to the execution host (OD-541; the
// Engine cross-link): a source in the event loop's epoll set, read and
// written by the loop itself, like the link ports (engine_link_port.hpp).
//
// - The descriptor is the engine's end of the Manager's socketpair
//   (SOCK_SEQPACKET, inherited at exec, OD-541 (1)); main reads it once.
// - Hello once, the first frame both ways (link contract §8.1, C22): this
//   side's at construction (producer `engine`, the schema version); the
//   host's is checked first (its schema version).
// - Sending (the loop's thread, never waiting, C2): an engine Stop's
//   execution command is encoded in the command encoder (EncodeStop), then
//   sent as one UrgentRequest frame with its `request_seq` (monotonic on
//   this descriptor) and its UrgentEngineCorrelation (its logical L1
//   request id, the L1 session epoch, the run) by one non-blocking send.
//   Both encoders are reserved at construction. A full socket is the host
//   not reading: a link fault (the next read reports the link's end).
// - Reading: one datagram per round, `recv(MSG_DONTWAIT | MSG_TRUNC)` into
//   a buffer of kMaxUrgentFrameBytes; a longer, unverifiable or unexpected
//   frame is the host's defect: this side's UrgentClose (C21, non-blocking),
//   then the end. A reply goes to the loop by its `request_seq`
//   (EventLoop::UrgentAccepted / UrgentRefused); an unknown one is a defect.
// - The end (EOF, the host's UrgentClose, a defect, a send fault) is
//   reported once (EventLoop::UrgentLinkClosed, OD-541 (5): a component
//   fault, never reopened) and the descriptor leaves the epoll set.
//
// Event loop thread only.

#include "manyforge_program_engine/engine_link_port.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// The L1 session epoch an engine Stop's correlation names (OD-541 Engine
/// cross-link): L1 is one session per application start, never reopened
/// (OD-405), so its epoch is the application start `A` (its 16 hex digits
/// as a number). Nullopt when `application_start_id` is not 16 lowercase hex.
// W2-STOP-E3: the host's validation (urgent-host) must use the same value.
[[nodiscard]] std::optional<std::uint64_t> L1SessionEpochOf(std::string_view application_start_id) noexcept;

class UrgentStopPort final : public UrgentSender, public LoopSource {
 public:
  /// Takes the urgent descriptor `fd`, sends the hello and joins `loop`'s
  /// epoll set (start-up: the encoders and the read buffer are reserved
  /// here). `l1`: the L1 port whose request ids the Stops' logical routes
  /// take; `l1_session_epoch`: L1SessionEpochOf the application start.
  UrgentStopPort(int fd, EngineLinkPort &l1, std::uint64_t l1_session_epoch, EventLoop &loop);
  ~UrgentStopPort() override;
  UrgentStopPort(const UrgentStopPort &) = delete;
  UrgentStopPort &operator=(const UrgentStopPort &) = delete;

  [[nodiscard]] std::variant<std::uint64_t, TypedError> ReserveL1RequestId() override;
  [[nodiscard]] std::variant<std::span<const std::uint8_t>, TypedError> EncodeStop(
      const OutgoingRequest &request, std::uint64_t l1_request_id, std::optional<RunId> run) override;
  [[nodiscard]] std::variant<std::uint64_t, TypedError> SendStop(std::span<const std::uint8_t> command,
                                                                 std::uint64_t l1_request_id, RunId run) override;

  [[nodiscard]] int fd() const noexcept override { return fd_; }
  void OnReadable(EventLoop &loop) override;

  /// At shutdown: ends the link without a report.
  void Close() noexcept;

 private:
  /// One frame, at once, never waiting.
  [[nodiscard]] bool SendFrame(std::span<const std::uint8_t> bytes) noexcept;
  /// A failed send: the host stopped reading (EAGAIN) or is gone.
  void SendFailed() noexcept;
  void Fault(engine_link::CloseCause cause) noexcept;
  /// One verified-length frame read: checked, handed to the loop.
  void Handle(EventLoop &loop, std::span<const std::uint8_t> bytes);
  /// The host broke the link: this side's UrgentClose, then the end.
  void Violation(EventLoop &loop, std::string_view code, std::optional<ErrorReason> reason,
                 const LinkBreach *breach = nullptr);
  void Violation(EventLoop &loop, const link::LinkErrorIn &error);
  /// Ends the link once and reports it (`error_frame`: the error, the
  /// host's or this side's, as an L1 error frame; LinkLost reads it).
  void End(EventLoop &loop, engine_link::CloseCause cause, std::string error_frame);
  [[nodiscard]] TypedError Refusal(std::string_view code, std::optional<ErrorReason> reason) const;

  int fd_;
  EngineLinkPort &l1_;
  std::uint64_t l1_session_epoch_;
  EventLoop &loop_;
  /// A Stop's execution command (kMaxUrgentCommandBytes) and the frame
  /// around it (kMaxUrgentFrameBytes): reserved here (C2).
  link::Encoder command_encoder_;
  link::Encoder frame_encoder_;
  /// One datagram (kMaxUrgentFrameBytes).
  std::vector<std::uint8_t> received_;
  std::uint64_t next_request_seq_{1U};
  bool greeted_{false};
  bool open_{true};
  std::optional<engine_link::CloseCause> fault_;
  bool reported_{false};
};

}  // namespace manyforge::program_engine
