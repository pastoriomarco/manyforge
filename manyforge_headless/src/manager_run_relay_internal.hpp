#pragma once

// The Manager's run path to the Program engine (industrial execution S1.10,
// OD-416; contract §1 links P1, P2, M1, M2; OD-470 (w), (ay), (aw) N8,
// (bd) 95/96; OD-497 (21) M9). The Manager is the only client of the
// engine's command socket P1 and status socket P2 and serves Headless the
// same frames (p1.fbs, p1_reply.fbs, p2.fbs). ManagerRunRelay is one event
// loop on one thread (`mf_run_relay`); every socket is non-blocking and the
// loop never waits on anything but its poll:
//
// - The engine link: ONE persistent P1 connection and the one P2
//   subscription, opened together at the first need (an M1 request, an M2
//   subscriber, a readiness read: today's relays connected on demand too)
//   and never reopened once lost (OD-405; the engine's exit ends the
//   application, OD-122). A failed connect answers that need with
//   `program_runner_unavailable` (`connect_failed`) and the next need tries
//   again, as each request connected before.
//   * P1: the Manager's Hello, then each relayed request with request_id
//     {its slot, the slot's generation} (decision 95), sent in slot turn with
//     non-blocking sends, a request the socket has no room for continuing as
//     it drains. Each reply is routed by request_id to its slot (a fixed
//     array of kMaximumRelayedRequests); a reply no slot waits for (another
//     generation) is dropped and logged once.
//   * P2: the Manager's Hello; the engine's Hello, its snapshot, then its
//     deltas, applied to the ProgramStatus (decision 96). Before a P1 reply
//     is handed on, P2 is read up to the reply's `status_sequence` (M10): a
//     non-blocking read of what is already in the socket buffer.
//   * Link loss (an end, a frame that does not verify, a P2 gap, a P2 behind
//     a reply): both connections close, every waiting slot is answered with
//     the loss (`program_runner_unavailable` with its transport_error, or
//     `program_runner_response_invalid`), M2 subscribers get the error
//     frame, and every later need gets the same answer.
// - M2 (`manager-run-status.sock`): each subscriber gets the Manager's Hello
//   and a snapshot of the ProgramStatus (its sequence the last P2 one
//   applied), then every P2 delta's bytes unchanged. A subscriber whose
//   socket has no room is closed (OD-470 (w); logged `peer_stopped_reading`);
//   one past kMaximumProgramStatusSubscribers gets an error frame. A
//   subscriber sends only its Hello; anything else, or its end, ends it.
// - M1 (`manager-run.sock`): one request per connection (Headless's Hello
//   and its request). At most kMaximumQueuedProgramCommands connections are
//   arriving at once (one more is refused `execution_control_ingress_busy`),
//   a slow or silent client holding only its own place. Each whole request
//   takes a free slot, or is refused `execution_control_ingress_busy` at once
//   (OD-470 (z) W11's limit: kMaximumRelayedRequests in flight). In its slot
//   the request is checked, gated by its P1 command (the silence gate,
//   OD-418), a status read is answered from the ProgramStatus (once the link
//   is open), and every other request is relayed on P1; the engine's reply
//   bytes are answered without request_id. The answer (the Hello, encoded
//   once, then the reply) is sent without waiting: what the client's socket
//   has no room for continues when it has, and the slot is freed once the
//   answer is sent or the client is gone. The Manager keeps no run state: it
//   is not a work queue for run commands.
//
// Stop never passes here (OD-416 D2): Headless sends it to the host. The
// loop's state is its own; other threads only read the ProgramStatus (its
// own leaf lock) and ask for the link to open (an atomic and the wake).

#include "engine_silence_internal.hpp"
#include "manager_program_state_internal.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/program_link.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace manyforge::headless::detail {

/// The relay's slots (OD-470 (ay), OD-497 (21)): P1RequestId.slot <
/// P1Bound.slots, the one constant shared with the engine's kP1Slots
/// (p1.fbs, OD-498 (f)); at most this many M1 requests in flight.
inline constexpr std::size_t kMaximumRelayedRequests =
    static_cast<std::size_t>(link::P1Bound::slots);

namespace relay {

using Clock = private_stream::FramingClock;
using Read = private_stream::PacketRead;

inline void Wake(const int fd) noexcept {
  const std::uint64_t one = 1U;
  // Fails only when the counter is already non-zero: woken either way.
  [[maybe_unused]] const auto written = ::write(fd, &one, sizeof(one));
}

inline void Drain(const int fd) noexcept {
  std::uint64_t count = 0U;
  // Fails only when already drained (EAGAIN).
  [[maybe_unused]] const auto read = ::read(fd, &count, sizeof(count));
}

[[nodiscard]] inline private_stream::Fd NewWake() {
  private_stream::Fd wake(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.get() < 0)
    throw std::runtime_error(std::string("eventfd failed: ") + std::strerror(errno));
  return wake;
}

/// Sends `bytes` as its packets without waiting: false when the socket has
/// no room for all of them, or the send fails.
[[nodiscard]] inline bool SendNow(const int fd, const std::string_view bytes,
                                  const std::size_t packet_size) noexcept {
  if (bytes.empty()) return false;
  return private_stream::ForEachPacket(
      bytes, packet_size, [fd](const char marker, const std::string_view part) {
        for (;;) {
          const auto sent =
              private_stream::SendPacket(fd, marker, part, MSG_NOSIGNAL | MSG_DONTWAIT);
          if (sent == static_cast<ssize_t>(part.size() + 1U)) return true;
          if (sent < 0 && errno == EINTR) continue;
          return false;
        }
      });
}

enum class Sent : std::uint8_t { kDone, kBlocked, kFailed };

/// Sends the rest of `bytes` (one message; `sent` of it already went out)
/// as its packets without waiting, advancing `sent`: kBlocked when the
/// socket has no room for the next packet (POLLOUT continues it).
[[nodiscard]] inline Sent SendFrom(const int fd, const std::string_view bytes, std::size_t &sent,
                                   const std::size_t packet_size) noexcept {
  const std::size_t part_size = packet_size - 1U;
  while (sent < bytes.size()) {
    const std::size_t part = std::min(part_size, bytes.size() - sent);
    const char marker =
        sent + part < bytes.size() ? private_stream::kMorePacket : private_stream::kLastPacket;
    const auto result = private_stream::SendPacket(fd, marker, bytes.substr(sent, part),
                                                   MSG_NOSIGNAL | MSG_DONTWAIT);
    if (result == static_cast<ssize_t>(part + 1U)) {
      sent += part;
      continue;
    }
    if (result < 0 && errno == EINTR) continue;
    if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return Sent::kBlocked;
    return Sent::kFailed;
  }
  return Sent::kDone;
}

/// The engine's independent runner is unavailable: `reason` names the
/// operation that found it (the connect, the read, the loss).
[[nodiscard]] inline LinkError Unavailable(const link::ErrorReason reason) {
  return ErrorOf(core::error_codes::kProgramRunnerUnavailable, reason, kRunnerProducer);
}

/// An engine message that breaks the link's rules: `program_runner_response_
/// invalid` with the typed problem of the check (`path` in the message).
[[nodiscard]] inline LinkError Invalid(const std::string_view path, const core::ProblemKind kind,
                                       const link::ErrorReason reason) {
  return core::ProblemError(std::string(path), kind)
      .AsError<link::ErrorDetailsValidationProblemT>(
          core::error_codes::kProgramRunnerResponseInvalid, reason, kRunnerProducer);
}

}  // namespace relay

class ManagerRunRelay final {
 public:
  /// `application_start_id`: the Manager's (its Hellos). `gate`: a silent
  /// engine's refusals (OD-418), or null. `cycle_idle`: called on the relay's
  /// thread when a cycle becomes `idle_after_reset`; it must not block.
  /// Throws
  /// GatewayError(program_runner_unavailable) for an absent or unsafe root.
  ManagerRunRelay(const std::filesystem::path &run_root, const std::chrono::milliseconds connect_limit,
                  std::string application_start_id, RelayGate *gate = nullptr,
                  std::function<void()> cycle_idle = {})
      : root_(run_root, std::string(core::error_codes::kProgramRunnerUnavailable)),
        connect_limit_(connect_limit),
        start_id_(std::move(application_start_id)),
        m1_hello_(EncodeP1ReplyHello(start_id_)),
        m2_hello_(EncodeP2Hello(start_id_)),
        gate_(gate),
        cycle_idle_(std::move(cycle_idle)),
        wake_(relay::NewWake()) {}

  ~ManagerRunRelay() { Close(); }
  ManagerRunRelay(const ManagerRunRelay &) = delete;
  ManagerRunRelay &operator=(const ManagerRunRelay &) = delete;

  /// Binds `manager-run.sock` and `manager-run-status.sock` and starts the
  /// relay's thread.
  void Start() {
    m1_.emplace(root_.path(), gateway::kManagerRunSocketName);
    m2_.emplace(root_.path(), gateway::kManagerRunStatusSocketName);
    thread_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
  }

  /// Ends the thread; every connection closes unanswered (its client sees
  /// the Program owner gone; the engine sees the Manager gone). Idempotent.
  void Close() noexcept {
    if (closed_.exchange(true)) return;
    if (thread_.joinable()) {
      thread_.request_stop();
      relay::Wake(wake_.get());
      thread_.join();
    }
  }

  [[nodiscard]] const ProgramStatus &status() const noexcept { return status_; }

  /// Opens the link when it is not open yet (a readiness read that found no
  /// state; any thread).
  void RequestOpen() noexcept {
    demand_.store(true, std::memory_order_release);
    relay::Wake(wake_.get());
  }

 private:
  enum class Phase : std::uint8_t { kIdle, kOpening, kOpen, kLost };

  /// One M1 connection whose Hello and request are still arriving.
  struct Arriving {
    std::optional<private_stream::Fd> connection;
    std::string hello;
    std::string request;
    bool over{false};
    /// Its Hello arrived whole.
    bool greeted{false};
  };

  /// One M1 request in flight (OD-497 (21)): the slot index is its P1
  /// request_id slot.
  struct Slot {
    enum class State : std::uint8_t {
      kFree,
      /// A status read waiting for the link to open (`request`: its M1 frame).
      kAwaitingStatus,
      /// Waiting for its turn on P1 (`request`: its P1 frame with request_id).
      kQueued,
      /// Its P1 frame is being sent.
      kSending,
      /// Sent; waiting for the engine's reply.
      kAwaitingReply,
      /// Its answer is being sent to the client.
      kAnswering,
    };
    State state{State::kFree};
    std::optional<private_stream::Fd> client;
    link::P1Command command{};
    std::string request;
    /// Raised by one for each request the slot relays (decision 95).
    std::uint64_t generation{0U};
    // The answer: the Hello (stage 0), then `reply` (stage 1).
    std::string reply;
    std::size_t packet_size{2U};
    std::uint8_t stage{0U};
    std::size_t sent{0U};
  };

  struct Subscriber {
    std::optional<private_stream::Fd> fd;
    std::size_t packet_size{};
    /// Its Hello and snapshot were sent: it gets the deltas.
    bool live{};
    /// Its Hello arrived.
    bool greeted{};
    std::string input;
    bool over{};
  };

  static constexpr std::size_t kFixedDescriptors = 5U;
  static constexpr std::size_t kSubscribersAt = kFixedDescriptors;
  static constexpr std::size_t kArrivingAt =
      kSubscribersAt + gateway::kMaximumProgramStatusSubscribers;
  static constexpr std::size_t kSlotsAt = kArrivingAt + gateway::kMaximumQueuedProgramCommands;
  static constexpr std::size_t kDescriptors = kSlotsAt + kMaximumRelayedRequests;

  // --- The loop ----------------------------------------------------------------

  void Run(const std::stop_token &stop) noexcept {
    std::array<pollfd, kDescriptors> ready{};
    while (!stop.stop_requested()) {
      if (demand_.exchange(false, std::memory_order_acq_rel) && phase_ == Phase::kIdle) Connect();
      ready[0] = pollfd{wake_.get(), POLLIN, 0};
      ready[1] = pollfd{m1_->fd(), POLLIN, 0};
      ready[2] = pollfd{m2_->fd(), POLLIN, 0};
      ready[3] = pollfd{p2_.has_value() ? p2_->get() : -1, POLLIN, 0};
      ready[4] = pollfd{p1_.has_value() ? p1_->get() : -1,
                        static_cast<short>(POLLIN | (sending_.has_value() ? POLLOUT : 0)), 0};
      for (std::size_t index = 0U; index < subscribers_.size(); ++index)
        ready[kSubscribersAt + index] =
            pollfd{subscribers_[index].fd.has_value() ? subscribers_[index].fd->get() : -1,
                   POLLIN | POLLRDHUP, 0};
      for (std::size_t index = 0U; index < arriving_.size(); ++index)
        ready[kArrivingAt + index] = pollfd{
            arriving_[index].connection.has_value() ? arriving_[index].connection->get() : -1,
            POLLIN, 0};
      for (std::size_t index = 0U; index < slots_.size(); ++index)
        ready[kSlotsAt + index] = pollfd{
            slots_[index].state == Slot::State::kAnswering ? slots_[index].client->get() : -1,
            POLLOUT, 0};
      if (::poll(ready.data(), ready.size(), -1) < 0) {
        if (errno == EINTR) continue;
        Lose(relay::Unavailable(link::ErrorReason::receive_failed));
        return;
      }
      if (ready[0].revents != 0) relay::Drain(wake_.get());
      if (ready[3].revents != 0) ReadP2();
      if (ready[4].revents != 0) ReadP1();
      for (std::size_t index = 0U; index < arriving_.size(); ++index)
        if (ready[kArrivingAt + index].revents != 0) Receive(arriving_[index]);
      if ((ready[1].revents & POLLIN) != 0) AcceptRequests();
      SendRequests();
      if ((ready[2].revents & POLLIN) != 0) AcceptSubscribers();
      for (std::size_t index = 0U; index < subscribers_.size(); ++index)
        if (ready[kSubscribersAt + index].revents != 0) SubscriberInput(subscribers_[index]);
      for (std::size_t index = 0U; index < slots_.size(); ++index)
        if (ready[kSlotsAt + index].revents != 0 && slots_[index].state == Slot::State::kAnswering)
          SendAnswer(slots_[index]);
    }
  }

  /// A need for the link while it is not open (the loop's own: it connects
  /// before its next poll).
  void Demand() noexcept {
    if (phase_ == Phase::kIdle) demand_.store(true, std::memory_order_release);
  }

  // --- The engine link -----------------------------------------------------------

  void Connect() {
    int status_fd = -1;
    int command_fd = -1;
    try {
      status_fd = root_.Connect(gateway::kProgramStatusSocketName, connect_limit_);
      command_fd = root_.Connect(gateway::kProgramCommandSocketName, connect_limit_);
    } catch (const std::exception &) {
    }
    if (command_fd < 0) {
      if (status_fd >= 0) ::close(status_fd);
      FailOpen(relay::Unavailable(link::ErrorReason::connect_failed));
      return;
    }
    p2_.emplace(status_fd);
    p1_.emplace(command_fd);
    for (const int fd : {status_fd, command_fd})
      static_cast<void>(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK));
    p1_packet_ = private_stream::PacketSize(
        private_stream::AtomicResponseCapacity(command_fd, link::catalog::kP1RequestRequestBytes));
    const std::size_t p2_packet = private_stream::PacketSize(
        private_stream::AtomicResponseCapacity(status_fd, link::catalog::kP2FrameRequestBytes));
    p1_in_.clear();
    p2_in_.clear();
    p1_over_ = p2_over_ = p1_greeted_ = p2_greeted_ = false;
    sending_.reset();
    phase_ = Phase::kOpening;
    // Fresh connections: their send buffers hold the Hellos.
    if (!relay::SendNow(status_fd, EncodeP2Hello(start_id_), p2_packet) ||
        !relay::SendNow(command_fd, EncodeP1RequestHello(start_id_), p1_packet_))
      Lose(relay::Unavailable(link::ErrorReason::closed_without_reply));
  }

  /// A connect failed: the needs waiting now are answered; the link stays
  /// unopened, and the next need tries again.
  void FailOpen(const LinkError &error) {
    AnswerWaiting(error);
    for (auto &subscriber : subscribers_)
      if (subscriber.fd.has_value()) End(subscriber, error);
  }

  /// Both connections end, for good (OD-405).
  void Lose(const LinkError &error) {
    p1_.reset();
    p2_.reset();
    sending_.reset();
    status_.Lose(error);
    phase_ = Phase::kLost;
    failure_ = error;
    AnswerWaiting(error);
    for (auto &subscriber : subscribers_)
      if (subscriber.fd.has_value()) End(subscriber, error);
    core::LogLine(core::LogSeverity::kError,
                  "the Manager's link to the Program engine ended: " + core::ErrorJson(error),
                  error.code);
  }

  /// Every slot that waits for the link (its opening, its turn, its reply)
  /// is answered with `error`.
  void AnswerWaiting(const LinkError &error) {
    for (auto &slot : slots_)
      if (slot.state != Slot::State::kFree && slot.state != Slot::State::kAnswering)
        Answer(slot, EncodeP1Refusal(error, status_.sequence()));
  }

  /// A defect in the engine's frames: its error frame on `fd`, then the loss.
  void Violation(const int fd, const std::string &frame, const LinkError &error) {
    static_cast<void>(relay::SendNow(fd, frame, p1_packet_));
    Lose(error);
  }

  /// The link is open once both Hellos and the snapshot arrived.
  void MaybeOpen() {
    if (phase_ != Phase::kOpening || !p1_greeted_ || !status_.held()) return;
    phase_ = Phase::kOpen;
    for (auto &slot : slots_)
      if (slot.state == Slot::State::kAwaitingStatus) AnswerStatusRead(slot);
    for (auto &subscriber : subscribers_)
      if (subscriber.fd.has_value() && !subscriber.live) Admit(subscriber);
  }

  void ReadP2() {
    while (p2_.has_value()) {
      switch (private_stream::ReadPacket(p2_->get(), -1, p2_in_, link::catalog::kP2FrameAnswerBytes,
                                         p2_over_, relay::Clock::now())) {
        case relay::Read::kMore:
          continue;
        case relay::Read::kTimedOut:
          return;
        case relay::Read::kLast: {
          const bool kept = HandleP2();
          p2_in_.clear();
          p2_over_ = false;
          if (!kept) return;
          continue;
        }
        case relay::Read::kEnd:
        case relay::Read::kTruncated:
          Lose(relay::Unavailable(link::ErrorReason::closed_by_runner));
          return;
        case relay::Read::kMalformed: {
          // A packet without this link's framing marker: a protocol
          // violation, as a frame that does not verify (G-9).
          const auto error = relay::Invalid("packet", core::ProblemKind::syntax,
                                            link::ErrorReason::malformed_packet);
          Violation(p2_->get(), EncodeP2Error(error), error);
          return;
        }
        default:
          Lose(relay::Unavailable(link::ErrorReason::receive_failed));
          return;
      }
    }
  }

  /// One whole P2 message; false once the link is lost.
  [[nodiscard]] bool HandleP2() {
    const int fd = p2_->get();
    if (p2_over_) {
      Lose(ProgramError(core::error_codes::kProgramRunnerResponseOversized));
      return false;
    }
    const link::P2Frame *frame = VerifiedP2Frame(p2_in_);
    if (frame == nullptr) {
      const auto error = relay::Invalid("status_frame", core::ProblemKind::syntax,
                                        link::ErrorReason::frame_not_verified);
      Violation(fd, EncodeP2Error(error), error);
      return false;
    }
    if (const auto *peer = frame->message_as_error()) {
      Lose(Unpacked(*peer->error()));
      return false;
    }
    if (!p2_greeted_) {
      const link::Hello *hello = frame->message_as_hello();
      if (hello == nullptr || hello->role() != link::Role::program_runner) {
        const auto error = relay::Invalid("status_frame.hello", core::ProblemKind::mismatch,
                                          link::ErrorReason::first_frame_not_hello);
        Violation(fd, EncodeP2Error(error), error);
        return false;
      }
      if (hello->schema_version() != link::catalog::kP2FrameSchemaVersion) {
        const auto error = Mismatch("P2", link::catalog::kP2FrameSchemaVersion, hello->schema_version());
        Violation(fd, EncodeP2Error(error), error);
        return false;
      }
      status_.Opened(hello->application_start_id()->str());
      p2_greeted_ = true;
      return true;
    }
    if (frame->message_as_hello() != nullptr || !status_.Apply(*frame)) {
      const auto error = relay::Invalid("status_frame", core::ProblemKind::stale,
                                        link::ErrorReason::frame_out_of_sequence);
      Violation(fd, EncodeP2Error(error), error);
      return false;
    }
    const auto idle = status_.IdleCycleGeneration();
    if (idle && idle != idle_generation_ && cycle_idle_) cycle_idle_();
    idle_generation_ = idle;
    if (frame->message_type() == link::P2Message::snapshot) {
      MaybeOpen();
      return true;
    }
    // M2: the delta's bytes unchanged.
    for (auto &subscriber : subscribers_)
      if (subscriber.live && !relay::SendNow(subscriber.fd->get(), p2_in_, subscriber.packet_size))
        StoppedReading(subscriber);
    return true;
  }

  void ReadP1() {
    while (p1_.has_value()) {
      switch (private_stream::ReadPacket(p1_->get(), -1, p1_in_, link::catalog::kP1ReplyAnswerBytes,
                                         p1_over_, relay::Clock::now())) {
        case relay::Read::kMore:
          continue;
        case relay::Read::kTimedOut:
          return;
        case relay::Read::kLast: {
          const bool kept = HandleP1();
          p1_in_.clear();
          p1_over_ = false;
          if (!kept) return;
          continue;
        }
        case relay::Read::kEnd:
        case relay::Read::kTruncated:
          Lose(relay::Unavailable(link::ErrorReason::closed_without_reply));
          return;
        case relay::Read::kMalformed: {
          // A packet without this link's framing marker: a protocol
          // violation, as a frame that does not verify (G-9).
          const auto error = relay::Invalid("packet", core::ProblemKind::syntax,
                                            link::ErrorReason::malformed_packet);
          Violation(p1_->get(), EncodeP1RequestError(error), error);
          return;
        }
        default:
          Lose(relay::Unavailable(link::ErrorReason::receive_failed));
          return;
      }
    }
  }

  /// One whole P1 message; false once the link is lost.
  [[nodiscard]] bool HandleP1() {
    const int fd = p1_->get();
    if (p1_over_) {
      Lose(ProgramError(core::error_codes::kProgramRunnerResponseOversized));
      return false;
    }
    const link::P1Reply *root = VerifiedP1Reply(p1_in_);
    if (root == nullptr) {
      const auto error = relay::Invalid("command_reply", core::ProblemKind::syntax,
                                        link::ErrorReason::frame_not_verified);
      Violation(fd, EncodeP1RequestError(error), error);
      return false;
    }
    if (const auto *peer = root->message_as_error()) {
      Lose(Unpacked(*peer->error()));
      return false;
    }
    if (!p1_greeted_) {
      const link::Hello *hello = root->message_as_hello();
      if (hello == nullptr || hello->role() != link::Role::program_runner) {
        const auto error = relay::Invalid("command_reply.hello", core::ProblemKind::mismatch,
                                          link::ErrorReason::first_frame_not_hello);
        Violation(fd, EncodeP1RequestError(error), error);
        return false;
      }
      if (hello->schema_version() != link::catalog::kP1ReplySchemaVersion) {
        const auto error = Mismatch("P1", link::catalog::kP1ReplySchemaVersion, hello->schema_version());
        Violation(fd, EncodeP1RequestError(error), error);
        return false;
      }
      p1_greeted_ = true;
      MaybeOpen();
      return true;
    }
    const link::P1ReplyFrame *reply = root->message_as_reply();
    if (reply == nullptr || reply->request_id() == nullptr ||
        reply->request_id()->slot() >= kMaximumRelayedRequests) {
      const auto error = relay::Invalid("command_reply.request_id",
                                        core::ProblemKind::invalid_identifier,
                                        link::ErrorReason::reply_slot_unknown);
      Violation(fd, EncodeP1RequestError(error), error);
      return false;
    }
    // M10: the reply's row is in the status first.
    if (status_.sequence() < reply->status_sequence()) {
      ReadP2();
      if (!p1_.has_value()) return false;
      if (status_.sequence() < reply->status_sequence()) {
        const auto error = relay::Invalid("status_frame", core::ProblemKind::stale,
                                          link::ErrorReason::status_behind_reply);
        Violation(fd, EncodeP1RequestError(error), error);
        return false;
      }
    }
    const std::uint8_t index = reply->request_id()->slot();
    const std::uint64_t generation = reply->request_id()->generation();
    Slot &slot = slots_[index];
    if (slot.state != Slot::State::kAwaitingReply || slot.generation != generation) {
      if (!stale_logged_) {
        stale_logged_ = true;
        core::LogLine(core::LogSeverity::kWarning,
                      "a Program command reply that no relay slot waits for was dropped (slot " +
                          std::to_string(index) + ", generation " + std::to_string(generation) + ")",
                      core::error_codes::kProgramRunnerResponseInvalid);
      }
      return true;
    }
    if (gate_ != nullptr && slot.command == link::P1Command::reset_cycle)
      gate_->Relayed(slot.command, reply->ok());
    // The engine's reply bytes, verified above, without request_id.
    Answer(slot, WithoutRequestId(p1_in_, *reply));
    return true;
  }

  /// Sends the queued requests: the one in progress, then each queued slot's
  /// in turn, until the socket has no room (POLLOUT continues it).
  void SendRequests() {
    if (!p1_.has_value() || phase_ != Phase::kOpen) return;
    for (;;) {
      if (!sending_.has_value()) {
        std::size_t index = 0U;
        for (; index < slots_.size(); ++index)
          if (slots_[(next_slot_ + index) % slots_.size()].state == Slot::State::kQueued) break;
        if (index == slots_.size()) return;
        sending_ = (next_slot_ + index) % slots_.size();
        next_slot_ = (*sending_ + 1U) % slots_.size();
        slots_[*sending_].state = Slot::State::kSending;
        sending_sent_ = 0U;
      }
      Slot &slot = slots_[*sending_];
      switch (relay::SendFrom(p1_->get(), slot.request, sending_sent_, p1_packet_)) {
        case relay::Sent::kDone:
          slot.request = std::string();
          slot.state = Slot::State::kAwaitingReply;
          sending_.reset();
          continue;
        case relay::Sent::kBlocked:
          return;
        case relay::Sent::kFailed:
          Lose(relay::Unavailable(link::ErrorReason::closed_without_reply));
          return;
      }
    }
  }

  // --- M1 ----------------------------------------------------------------------

  /// Accepts every waiting connection; one past the bound of arriving
  /// requests is refused at once.
  void AcceptRequests() {
    for (;;) {
      const int raw = ::accept4(m1_->fd(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (raw < 0) {
        if (errno == EINTR || errno == ECONNABORTED) continue;
        return;  // EAGAIN: none left.
      }
      private_stream::Fd client(raw);
      if (!private_stream::PeerIsSameUser(raw)) continue;
      const auto place = std::find_if(arriving_.begin(), arriving_.end(),
                                      [](const Arriving &entry) { return !entry.connection.has_value(); });
      if (place == arriving_.end()) {
        AnswerOnce(raw, Busy());
        continue;
      }
      place->connection.emplace(std::move(client));
      place->hello.clear();
      place->request.clear();
      place->over = false;
      place->greeted = false;
    }
  }

  /// Reads the packets `client` has sent so far (never waits). Its place is
  /// freed once its request was taken or answered, or it ended or failed
  /// (dropped).
  void Receive(Arriving &client) {
    for (;;) {
      std::string &into = client.greeted ? client.request : client.hello;
      const auto read = private_stream::ReadPacket(client.connection->get(), -1, into,
                                                   link::catalog::kP1RequestRequestBytes, client.over,
                                                   relay::Clock::now());
      if (read == relay::Read::kMore) continue;
      if (read == relay::Read::kTimedOut) return;
      if (read == relay::Read::kLast && !client.greeted && !client.over) {
        client.greeted = true;
        continue;
      }
      if (read == relay::Read::kLast) Complete(client);
      client.connection.reset();
      client.hello = std::string();
      client.request = std::string();
      return;
    }
  }

  /// A whole exchange: it takes a free slot, or is answered with its
  /// refusal.
  void Complete(Arriving &client) {
    const int connection = client.connection->get();
    if (client.over) {
      // Today's refusal of a request over the bound (the runner's).
      AnswerOnce(connection,
                 EncodeP1Refusal(ProgramError(core::error_codes::kProgramRunnerRequestBodyOversized),
                                 status_.sequence()));
      return;
    }
    const auto free = std::find_if(slots_.begin(), slots_.end(),
                                   [](const Slot &slot) { return slot.state == Slot::State::kFree; });
    if (free == slots_.end()) {
      AnswerOnce(connection, Busy());
      return;
    }
    free->client.emplace(std::move(*client.connection));
    client.connection.reset();
    Serve(*free, static_cast<std::uint8_t>(free - slots_.begin()), client);
  }

  /// One request in its slot: answered, waiting for the link, or queued on
  /// P1.
  void Serve(Slot &slot, const std::uint8_t index, Arriving &exchange) {
    const link::P1Request *greeting = VerifiedP1Request(exchange.hello);
    const link::Hello *hello = greeting != nullptr ? greeting->message_as_hello() : nullptr;
    if (hello == nullptr) {
      Answer(slot, EncodeP1Refusal(Malformed(link::ErrorReason::first_frame_not_hello),
                                   status_.sequence()));
      return;
    }
    if (hello->schema_version() != link::catalog::kP1RequestSchemaVersion) {
      LinkError error = Mismatch("M1", link::catalog::kP1RequestSchemaVersion,
                                 hello->schema_version());
      Answer(slot, EncodeP1ReplyError(error));
      return;
    }
    const link::P1Request *root = VerifiedP1Request(exchange.request);
    if (root != nullptr && root->message_as_error() != nullptr) {
      // The client ended its exchange: no answer.
      Free(slot);
      return;
    }
    const link::P1RequestFrame *request = root != nullptr ? root->message_as_request() : nullptr;
    if (request == nullptr) {
      Answer(slot, EncodeP1Refusal(Malformed(link::ErrorReason::frame_after_hello),
                                   status_.sequence()));
      return;
    }
    if (request->request_id() != nullptr) {
      Answer(slot, EncodeP1Refusal(Malformed(link::ErrorReason::request_shape_invalid),
                                   status_.sequence()));
      return;
    }
    slot.command = request->request_type();
    if (gate_ != nullptr)
      if (auto refusal = gate_->Refusal(slot.command)) {
        Answer(slot, EncodeP1Refusal(*refusal, status_.sequence()));
        return;
      }
    if (phase_ == Phase::kLost) {
      Answer(slot, EncodeP1Refusal(*failure_, status_.sequence()));
      return;
    }
    if (IsStatusRead(slot.command)) {
      slot.request = std::move(exchange.request);
      if (phase_ == Phase::kOpen) {
        AnswerStatusRead(slot);
        return;
      }
      slot.state = Slot::State::kAwaitingStatus;
      Demand();
      return;
    }
    ++slot.generation;
    slot.request = WithRequestId(exchange.request, *request, index, slot.generation);
    slot.state = Slot::State::kQueued;
    Demand();
  }

  /// A status read's answer from the held status (its M1 frame verified at
  /// arrival; read in place).
  void AnswerStatusRead(Slot &slot) {
    Answer(slot, status_.Answer(*link::GetP1Request(slot.request.data())->message_as_request()));
  }

  /// The slot's answer: the Manager's Hello, then `reply` (a reply frame or
  /// an error frame), sent without waiting.
  void Answer(Slot &slot, std::string reply) {
    slot.request = std::string();
    const std::size_t capacity =
        private_stream::AtomicResponseCapacity(slot.client->get(), link::catalog::kP1ReplyAnswerBytes);
    if (capacity == 0U) {
      Free(slot);
      return;
    }
    slot.reply = std::move(reply);
    slot.packet_size = private_stream::PacketSize(capacity);
    slot.stage = 0U;
    slot.sent = 0U;
    slot.state = Slot::State::kAnswering;
    SendAnswer(slot);
  }

  /// Continues the slot's answer as far as the client's socket has room;
  /// frees the slot once it is sent, or once the client is gone (the answer
  /// is dropped).
  void SendAnswer(Slot &slot) {
    while (slot.stage < 2U) {
      const std::string_view bytes = slot.stage == 0U ? std::string_view(m1_hello_) : slot.reply;
      switch (relay::SendFrom(slot.client->get(), bytes, slot.sent, slot.packet_size)) {
        case relay::Sent::kDone:
          ++slot.stage;
          slot.sent = 0U;
          continue;
        case relay::Sent::kBlocked:
          return;
        case relay::Sent::kFailed:
          Free(slot);
          return;
      }
    }
    Free(slot);
  }

  /// Closes the slot's connection; the slot is free.
  static void Free(Slot &slot) {
    slot.client.reset();
    slot.request = std::string();
    slot.reply = std::string();
    slot.state = Slot::State::kFree;
  }

  /// An answer given without a slot (a refusal at arrival): the Manager's
  /// Hello and `reply`, sent once without waiting on a fresh connection,
  /// whose empty send buffer holds both; the connection then closes.
  void AnswerOnce(const int connection, const std::string &reply) const {
    const std::size_t capacity =
        private_stream::AtomicResponseCapacity(connection, link::catalog::kP1ReplyAnswerBytes);
    if (capacity == 0U) return;
    const std::size_t packet_size = private_stream::PacketSize(capacity);
    if (relay::SendNow(connection, m1_hello_, packet_size))
      static_cast<void>(relay::SendNow(connection, reply, packet_size));
  }

  [[nodiscard]] std::string Busy() const {
    // Its own details shape (decision 8): the admission bound it reached.
    link::ErrorDetailsExecutionControlT details;
    details.busy = true;
    details.maximum_admitted = static_cast<std::int64_t>(kMaximumRelayedRequests);
    auto busy = core::MakeError(core::error_codes::kExecutionControlIngressBusy,
                                std::move(details));
    busy.producer = std::string(kRunnerProducer);
    return EncodeP1Refusal(busy, status_.sequence());
  }

  /// The engine's refusal of a malformed request (0.4.1 engine_surface.cpp
  /// `Malformed()`), given by the Manager before it reaches P1: the request
  /// frame breaks the rules `reason` names.
  [[nodiscard]] static LinkError Malformed(const link::ErrorReason reason) {
    return ProgramError(core::error_codes::kProgramEngineRequestInvalid, reason);
  }

  // --- M2 ----------------------------------------------------------------------

  void AcceptSubscribers() {
    for (;;) {
      const int raw = ::accept4(m2_->fd(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (raw < 0) {
        if (errno == EINTR || errno == ECONNABORTED) continue;
        return;  // EAGAIN: none left.
      }
      private_stream::Fd client(raw);
      if (!private_stream::PeerIsSameUser(raw)) continue;
      const std::size_t capacity =
          private_stream::AtomicResponseCapacity(raw, link::catalog::kP2FrameAnswerBytes);
      if (capacity == 0U) continue;
      const std::size_t packet_size = private_stream::PacketSize(capacity);
      Subscriber *place = nullptr;
      for (auto &subscriber : subscribers_)
        if (!subscriber.fd.has_value()) {
          place = &subscriber;
          break;
        }
      if (place == nullptr) {
        static_cast<void>(
            relay::SendNow(raw, m2_hello_, packet_size) &&
            relay::SendNow(raw,
                           EncodeP2Error(ProgramError(
                               core::error_codes::kProgramRunnerUnavailable,
                               link::ErrorReason::status_subscribers_full, "manager")),
                           packet_size));
        continue;
      }
      place->fd.emplace(std::move(client));
      place->packet_size = packet_size;
      place->live = false;
      place->greeted = false;
      place->input.clear();
      place->over = false;
      if (phase_ == Phase::kOpen) {
        Admit(*place);
      } else if (phase_ == Phase::kLost) {
        End(*place, *failure_);
      } else {
        Demand();
      }
    }
  }

  /// The Manager's Hello and its snapshot; then the deltas.
  void Admit(Subscriber &subscriber) {
    if (!relay::SendNow(subscriber.fd->get(), m2_hello_, subscriber.packet_size) ||
        !relay::SendNow(subscriber.fd->get(), status_.Snapshot(), subscriber.packet_size)) {
      StoppedReading(subscriber);
      return;
    }
    subscriber.live = true;
  }

  /// Its error frame (after the Manager's Hello when it has none yet), then
  /// the close.
  void End(Subscriber &subscriber, const LinkError &error) {
    const int fd = subscriber.fd->get();
    if (subscriber.live || relay::SendNow(fd, m2_hello_, subscriber.packet_size))
      static_cast<void>(relay::SendNow(fd, EncodeP2Error(error), subscriber.packet_size));
    subscriber.fd.reset();
    subscriber.live = false;
  }

  /// OD-470 (w): a Headless that does not read is closed, with its typed
  /// reason in the log (it reconnects and gets a snapshot).
  void StoppedReading(Subscriber &subscriber) {
    subscriber.fd.reset();
    subscriber.live = false;
    core::LogLine(core::LogSeverity::kWarning,
                  "a Program status subscription was closed: its socket had no room",
                  engine_link::CloseCauseName(engine_link::CloseCause::kPeerStoppedReading));
  }

  /// Its Hello; anything after it, or its end, ends the subscription.
  void SubscriberInput(Subscriber &subscriber) {
    while (subscriber.fd.has_value()) {
      const auto read = private_stream::ReadPacket(subscriber.fd->get(), -1, subscriber.input,
                                                   link::catalog::kP2FrameRequestBytes, subscriber.over,
                                                   relay::Clock::now());
      if (read == relay::Read::kMore) continue;
      if (read == relay::Read::kTimedOut) return;
      if (read != relay::Read::kLast || subscriber.greeted || subscriber.over) {
        subscriber.fd.reset();
        subscriber.live = false;
        return;
      }
      const link::P2Frame *frame = VerifiedP2Frame(subscriber.input);
      const link::Hello *hello = frame != nullptr ? frame->message_as_hello() : nullptr;
      if (hello == nullptr) {
        subscriber.fd.reset();
        subscriber.live = false;
        return;
      }
      if (hello->schema_version() != link::catalog::kP2FrameSchemaVersion) {
        End(subscriber, Mismatch("M2", link::catalog::kP2FrameSchemaVersion, hello->schema_version()));
        return;
      }
      subscriber.greeted = true;
      subscriber.input.clear();
    }
  }

  /// The Manager's and the peer's schema versions of `link_name` differ: the
  /// one typed version mismatch (PD-520 link_version arm).
  [[nodiscard]] static LinkError Mismatch(const std::string_view link_name, const std::uint32_t expected,
                                          const std::uint32_t received) {
    link::ErrorDetailsLinkVersionT details;
    details.link = std::string(link_name);
    details.expected_version = expected;
    details.received_version = received;
    auto error = core::MakeError(core::error_codes::kLinkSchemaVersionMismatch,
                                 std::move(details));
    error.producer = std::string(kSilenceProducer);
    return error;
  }

  gateway::PinnedRunRoot root_;
  const std::chrono::milliseconds connect_limit_;
  const std::string start_id_;
  /// The M1 and M2 Hellos, encoded once.
  const std::string m1_hello_;
  const std::string m2_hello_;
  RelayGate *const gate_;
  const std::function<void()> cycle_idle_;
  /// The idle cycle last reported (this thread only). A Reset of the stored
  /// values alone starts a new cycle without leaving idle.
  std::optional<std::uint64_t> idle_generation_;
  ProgramStatus status_;
  private_stream::Fd wake_;
  /// Another thread's (or the loop's own) need for the link.
  std::atomic<bool> demand_{false};
  std::atomic<bool> closed_{false};

  // The loop's thread only.
  std::optional<gateway::ProgramSocket> m1_;
  std::optional<gateway::ProgramSocket> m2_;
  Phase phase_{Phase::kIdle};
  /// The last failed connect, or the loss.
  std::optional<LinkError> failure_;
  std::optional<private_stream::Fd> p1_;
  std::optional<private_stream::Fd> p2_;
  std::size_t p1_packet_{2U};
  std::string p1_in_;
  std::string p2_in_;
  bool p1_over_{false};
  bool p2_over_{false};
  bool p1_greeted_{false};
  bool p2_greeted_{false};
  /// The slot whose request is being sent and how much of it went out.
  std::optional<std::size_t> sending_;
  std::size_t sending_sent_{0U};
  std::size_t next_slot_{0U};
  bool stale_logged_{false};
  std::array<Subscriber, gateway::kMaximumProgramStatusSubscribers> subscribers_;
  std::array<Arriving, gateway::kMaximumQueuedProgramCommands> arriving_;
  std::array<Slot, kMaximumRelayedRequests> slots_;
  /// Declared last: it stops first.
  std::jthread thread_;
};

}  // namespace manyforge::headless::detail
