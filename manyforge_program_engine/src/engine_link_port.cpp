#include "manyforge_program_engine/engine_link_port.hpp"

#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <string_view>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace el = engine_link;
namespace cat = link::catalog;

/// The link's request encoder: its request bound and offset stack, reserved
/// at construction where the catalog says the link is hot (L1).
[[nodiscard]] link::Encoder RequestEncoder(const el::Link wire) {
  switch (wire) {
    case el::Link::kL1:
      return link::Encoder(cat::kL1FrameRequestBytes, cat::kL1FrameRequestOffsets, cat::kL1FrameReservedUpFront);
    case el::Link::kL2:
      return link::Encoder(cat::kL2FrameRequestBytes, cat::kL2FrameRequestOffsets, cat::kL2FrameReservedUpFront);
    case el::Link::kL3:
      break;
  }
  return link::Encoder(cat::kL3FrameRequestBytes, cat::kL3FrameRequestOffsets, cat::kL3FrameReservedUpFront);
}

[[nodiscard]] std::string_view View(const std::span<const std::uint8_t> bytes) noexcept {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

}  // namespace

EngineLinkPort::EngineLinkPort(const LinkId link, const int connected, const el::LinkProfile profile,
                               std::string application_start_id, EventLoop &loop)
    : link_(link),
      wire_(WireLink(link)),
      fd_(connected),
      profile_(profile),
      application_start_id_(std::move(application_start_id)),
      loop_(loop),
      encoder_(RequestEncoder(wire_)) {
  const std::size_t capacity = private_stream::AtomicResponseCapacity(fd_, profile_.maximum_request_bytes);
  packet_size_ = private_stream::PacketSize(capacity);
  // N2: one message in progress, at most the frame bound (markers are read
  // apart, packet_framing.hpp).
  message_.reserve(profile_.maximum_receiver_frame_bytes);
  loop_.AddSource(*this);
  if (capacity == 0U) {
    Fault(el::CloseCause::kPeerClosed);
    return;
  }
  // OD-470 (j), (bo): the hello carries the link's schema version and the
  // owner routes the engine holds at most (the receiver sizes its writer's
  // frame slots from it).
  if (!SendMessage(el::EncodeHello(wire_, el::Role::program_runner, application_start_id_, kOwnerRoutes)))
    SendFailed();
}

EngineLinkPort::~EngineLinkPort() {
  Close();
  if (!reported_)
    loop_.RemoveSource(*this);
  ::close(fd_);
}

void EngineLinkPort::Close() noexcept {
  if (!open_ && fault_.has_value())
    return;
  open_ = false;
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
}

TypedError EngineLinkPort::Refusal(const std::string_view code, const std::optional<ErrorReason> reason) const {
  // The link's own codes, typed by their reason; the producer is the link's
  // sending side, as today.
  return TypedError::Make(code, reason, {.producer = profile_.producer});
}

bool EngineLinkPort::SendMessage(const std::string_view bytes) noexcept {
  if (bytes.empty())
    return false;
  // Every packet at once, never waiting: the socket buffer is the only
  // buffer. Each packet is its marker and a view of `bytes` (no copy).
  return private_stream::ForEachPacket(bytes, packet_size_, [this](const char marker, const std::string_view part) {
    for (;;) {
      const auto sent = private_stream::SendPacket(fd_, marker, part, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (sent == static_cast<ssize_t>(part.size() + 1U))
        return true;
      if (sent < 0 && errno == EINTR)
        continue;
      return false;
    }
  });
}

void EngineLinkPort::SendFailed() noexcept {
  // A full socket buffer: the receiver stopped reading (components never
  // stall). Anything else: the receiver is gone.
  Fault(errno == EAGAIN || errno == EWOULDBLOCK ? el::CloseCause::kPeerStoppedReading
                                                : el::CloseCause::kPeerClosed);
}

void EngineLinkPort::Fault(const el::CloseCause cause) noexcept {
  if (fault_.has_value())
    return;
  fault_ = cause;
  open_ = false;
  // The loop's next read sees the end and reports the link closed with this
  // cause (never from inside the step that sent).
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
}

std::variant<std::string_view, TypedError> EngineLinkPort::Encode(const OutgoingRequest &request,
                                                                  const std::uint64_t request_id,
                                                                  const std::optional<RunId> run,
                                                                  const link::NodeAddressIn *node) {
  encoder_.Begin();
  std::span<const std::uint8_t> bytes;
  bool matches = true;
  switch (wire_) {
    case el::Link::kL1:
      if (const auto *out = std::get_if<OutgoingRequest::L1>(&request.frame)) {
        const link::L1RequestFrameIn frame{request_id, run, node, &out->element, out->body};
        link::L1FrameIn root;
        root.message = {link::L1Message::request, &frame};
        bytes = encoder_.Finish(link::Encode(encoder_, root), link::L1FrameIdentifier());
      } else {
        matches = false;
      }
      break;
    case el::Link::kL2:
      if (const auto *out = std::get_if<OutgoingRequest::L2>(&request.frame)) {
        const link::L2RequestFrameIn frame{request_id, run, node, &out->element, out->body};
        link::L2FrameIn root;
        root.message = {link::L2Message::request, &frame};
        bytes = encoder_.Finish(link::Encode(encoder_, root), link::L2FrameIdentifier());
      } else {
        matches = false;
      }
      break;
    case el::Link::kL3:
      if (const auto *out = std::get_if<OutgoingRequest::L3>(&request.frame)) {
        const link::L3RequestFrameIn frame{request_id, run, node, &out->element, out->body};
        link::L3FrameIn root;
        root.message = {link::L3Message::request, &frame};
        bytes = encoder_.Finish(link::Encode(encoder_, root), link::L3FrameIdentifier());
      } else {
        matches = false;
      }
      break;
  }
  if (!matches)
    return Refusal(profile_.request_invalid_code, ErrorReason::not_link_frame);
  if (encoder_.error() == link::EncodeError::kOversized)
    return Refusal(profile_.request_oversized_code, ErrorReason::member_over_capacity);
  if (encoder_.failed() || bytes.empty())
    return Refusal(profile_.request_invalid_code, ErrorReason::request_not_encodable);
  return View(bytes);
}

std::variant<std::uint64_t, TypedError> EngineLinkPort::Send(const OutgoingRequest &request,
                                                             const std::optional<RunId> run,
                                                             const link::NodeAddressIn *node) {
  if (!open_)
    return Refusal(profile_.connection_lost_code, ErrorReason::link_closed);
  auto encoded = Encode(request, next_request_id_, run, node);
  if (auto *refused = std::get_if<TypedError>(&encoded))
    return std::move(*refused);
  if (!SendMessage(std::get<std::string_view>(encoded))) {
    const bool stopped_reading = errno == EAGAIN || errno == EWOULDBLOCK;
    SendFailed();
    return Refusal(profile_.connection_lost_code,
                   stopped_reading ? ErrorReason::peer_stopped_reading : ErrorReason::peer_closed_link);
  }
  return next_request_id_++;
}

std::variant<std::uint64_t, TypedError> EngineLinkPort::ReserveRequestId() {
  if (!open_)
    return Refusal(profile_.connection_lost_code, ErrorReason::link_closed);
  return next_request_id_++;
}

void EngineLinkPort::SendRunCapacity(const RunId run, const std::uint32_t routes, const bool closed) {
  if (!open_ || wire_ == el::Link::kL1)
    return;  // L1 carries it in `open_run` (route_capacity).
  const link::RunCapacityNoticeIn notice{run, routes, closed};
  encoder_.Begin();
  std::span<const std::uint8_t> bytes;
  if (wire_ == el::Link::kL2) {
    link::L2FrameIn root;
    root.message = {link::L2Message::run_capacity, &notice};
    bytes = encoder_.Finish(link::Encode(encoder_, root), link::L2FrameIdentifier());
  } else {
    link::L3FrameIn root;
    root.message = {link::L3Message::run_capacity, &notice};
    bytes = encoder_.Finish(link::Encode(encoder_, root), link::L3FrameIdentifier());
  }
  // A notice is three scalars: far inside the request bound.
  if (!SendMessage(View(bytes)))
    SendFailed();
}

void EngineLinkPort::OnReadable(EventLoop &loop) {
  if (reported_ || held_)
    return;
  const std::size_t limit = profile_.maximum_receiver_frame_bytes;
  for (;;) {
    // SEQPACKET: the next packet's real length (0 at the peer's end) and its
    // marker (packet_framing.hpp).
    char first = 0;
    const auto size = ::recv(fd_, &first, sizeof(first), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    if (size < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;  // The rest of the message at a later round.
      // A peer that closed with frames of ours unread resets the connection:
      // it closed all the same.
      End(loop, fault_.value_or(errno == ECONNRESET ? el::CloseCause::kPeerClosed : el::CloseCause::kReceiveFailed),
          {});
      return;
    }
    if (size == 0) {
      static_cast<void>(::recv(fd_, &first, sizeof(first), MSG_DONTWAIT));
      End(loop, fault_.value_or(fault_.has_value() || !open_ ? el::CloseCause::kClosedHere : el::CloseCause::kPeerClosed),
          {});
      return;
    }
    if (first != private_stream::kMorePacket && first != private_stream::kLastPacket) {
      // A packet without a valid marker: the peer broke the framing.
      static_cast<void>(::recv(fd_, &first, sizeof(first), MSG_TRUNC | MSG_DONTWAIT));
      message_.clear();
      Violation(loop, profile_.frame_invalid_code, ErrorReason::framing_marker_invalid);
      return;
    }
    const bool continued = first == private_stream::kMorePacket;
    const auto bytes = static_cast<std::size_t>(size) - 1U;
    if (over_ || bytes > limit - std::min(limit, message_.size())) {
      over_ = true;
      // A one-byte read with MSG_TRUNC dequeues the whole packet.
      if (::recv(fd_, &first, sizeof(first), MSG_TRUNC | MSG_DONTWAIT) < 0) {
        End(loop, el::CloseCause::kReceiveFailed, {});
        return;
      }
    } else {
      const std::size_t offset = message_.size();
      message_.resize(offset + bytes);  // Within the reserved bound.
      iovec pieces[2]{{&first, 1U}, {message_.data() + offset, bytes}};
      msghdr packet{};
      packet.msg_iov = pieces;
      packet.msg_iovlen = 2;
      if (::recvmsg(fd_, &packet, MSG_DONTWAIT) != size) {
        End(loop, el::CloseCause::kReceiveFailed, {});
        return;
      }
    }
    if (continued)
      continue;
    Handle(loop);
    if (!held_)
      message_.clear();  // Keeps its reserved room; read within Handle only.
    return;              // One message per round.
  }
}

void EngineLinkPort::Handle(EventLoop &loop) {
  if (over_) {
    over_ = false;
    Violation(loop, profile_.frame_oversized_code, ErrorReason::member_over_capacity);
    return;
  }
  // OD-470 (s): a frame that does not verify as the link's root is a defect.
  if (!el::Verify(wire_, message_)) {
    Violation(loop, profile_.frame_invalid_code, ErrorReason::frame_not_verified);
    return;
  }
  if (el::ErrorOf(wire_, message_) != nullptr) {
    End(loop, el::CloseCause::kPeerError, message_);  // The peer's error frame, kept for the report.
    return;
  }
  const link::Hello *hello = el::HelloOf(wire_, message_);
  if (!greeted_) {
    const auto check = hello == nullptr ? el::HelloCheck::kWrongRole
                                        : el::CheckHello(wire_, *hello, profile_.peer_role, application_start_id_);
    switch (check) {
      case el::HelloCheck::kAccepted:
        greeted_ = true;
        return;
      case el::HelloCheck::kSchemaVersionMismatch: {
        link::ErrorDetailsLinkVersionIn versions;
        versions.expected_version = el::SchemaVersion(wire_);
        versions.received_version = hello->schema_version();
        link::LinkErrorIn error = TypedError::In(el::kSchemaVersionMismatchCode, std::nullopt, versions);
        error.producer = profile_.producer;
        Violation(loop, error);
        return;
      }
      case el::HelloCheck::kOtherApplicationStart:
        Violation(loop, el::kStaleApplicationStartCode, std::nullopt);
        return;
      case el::HelloCheck::kWrongRole:
        break;
    }
    Violation(loop, profile_.frame_invalid_code, ErrorReason::hello_invalid);
    return;
  }
  if (hello != nullptr) {
    Violation(loop, profile_.frame_invalid_code, ErrorReason::second_hello);
    return;
  }
  const auto frame = LinkFrame::Of(link_, message_);
  if (!frame.has_value()) {
    // A request or a notice: a frame a receiver never sends.
    Violation(loop, profile_.frame_invalid_code, ErrorReason::frame_never_sent);
    return;
  }
  if (auto broken = loop.Admit(*frame)) {
    Violation(loop, profile_.frame_invalid_code, ErrorReason::link_rule_broken, &*broken);
    return;
  }
  // OD-541: a frame for a Stop whose urgent acceptance was not read yet
  // waits for it here (the loop took this link out of its epoll set).
  if (loop.HoldForUrgent(*frame, *this)) {
    held_ = true;
    return;
  }
  loop.Arrive(*frame);
}

void EngineLinkPort::OnHeldReleased(EventLoop &loop) {
  held_ = false;
  loop.AddSource(*this);
  // Verified and admitted when it was read; the buffer was kept.
  const auto frame = LinkFrame::Of(link_, message_);
  loop.Arrive(*frame);
  message_.clear();
}

void EngineLinkPort::Violation(EventLoop &loop, const std::string_view code, const std::optional<ErrorReason> reason,
                               const LinkBreach *breach) {
  link::LinkErrorIn error = el::CodeError(code, reason, profile_.producer);
  link::ValidationProblemIn problem;
  link::ErrorDetailsValidationProblemIn details;
  if (breach != nullptr) {
    problem.path = breach->path;
    problem.problem = breach->problem;
    details.problem = &problem;
    error.details = {link::ErrorDetails::validation_problem, &details};
  }
  Violation(loop, error);
}

void EngineLinkPort::Violation(EventLoop &loop, const link::LinkErrorIn &error) {
  // The error frame is a courtesy to the peer and the report's record; the
  // link ends either way (an error too large for the bound sends none).
  std::string frame = el::EncodeErrorFrame(wire_, error).value_or(std::string());
  if (!reported_ && !frame.empty())
    static_cast<void>(SendMessage(frame));
  End(loop, el::CloseCause::kViolation, std::move(frame));
}

void EngineLinkPort::End(EventLoop &loop, const el::CloseCause cause, std::string error_frame) {
  if (reported_)
    return;
  reported_ = true;
  open_ = false;
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
  loop.RemoveSource(*this);
  loop.LinkClosed(link_, el::LinkClosed{std::string(profile_.connection_lost_code), cause, std::move(error_frame)});
}

}  // namespace manyforge::program_engine
