#include "manyforge_program_engine/urgent_stop_port.hpp"

#include <manyforge_link_schema/execution_command_encode.generated.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_encode.generated.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/urgent_control_generated.h>
#include <manyforge_private_stream/urgent_link.hpp>

#include <flatbuffers/flatbuffers.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace el = engine_link;
namespace cat = link::catalog;
namespace ul = urgent_link;

/// The urgent link's codes are L1's (the same peer, the execution owner):
/// its loss is `execution_owner_connection_lost`, a host frame it cannot
/// read `execution_command_response_*`, a Stop it cannot encode
/// `execution_command_*`.
constexpr const el::LinkProfile &kProfile = el::kExecutionHostLink;

/// The execution command of an urgent Stop row (the L1 row carries that
/// command's members, l1.fbs).
[[nodiscard]] link::Command CommandOf(const link::L1Request row) noexcept {
  switch (row) {
    case link::L1Request::run_stop_program_run:
      return link::Command::stop_program_run;
    case link::L1Request::run_stop_program_selection:
      return link::Command::stop_program_selection;
    case link::L1Request::cell_cell_stop:
      return link::Command::cell_stop;
    default:
      return link::Command::NONE;  // IsUrgentStop admits no other row
  }
}

/// `error` as an L1 error frame (LinkLost reads a closed link's error from
/// one; cold: the link's end).
[[nodiscard]] std::string L1ErrorFrameOf(const link::LinkError &error) {
  link::Encoder encoder(cat::kL1FrameAnswerBytes, cat::kL1FrameAnswerOffsets, false);
  encoder.Begin();
  link::LinkErrorIn copied;
  copied.built = link::Copy(encoder, error);
  link::ErrorFrameIn frame;
  frame.error = &copied;
  link::L1FrameIn root;
  root.message = {link::L1Message::error, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  return encoder.failed() ? std::string() : std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

}  // namespace

std::optional<std::uint64_t> L1SessionEpochOf(const std::string_view application_start_id) noexcept {
  if (application_start_id.size() != 16U)
    return std::nullopt;
  for (const char digit : application_start_id)
    if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f')))
      return std::nullopt;
  std::uint64_t epoch = 0U;
  std::from_chars(application_start_id.data(), application_start_id.data() + application_start_id.size(), epoch, 16);
  return epoch;
}

UrgentStopPort::UrgentStopPort(const int fd, EngineLinkPort &l1, const std::uint64_t l1_session_epoch,
                               EventLoop &loop)
    : fd_(fd),
      l1_(l1),
      l1_session_epoch_(l1_session_epoch),
      loop_(loop),
      command_encoder_(ul::kMaxUrgentCommandBytes, ul::kMaxUrgentCommandBytes / 4U, true),
      frame_encoder_(ul::kMaxUrgentFrameBytes, ul::kMaxUrgentFrameBytes / 4U, true),
      received_(ul::kMaxUrgentFrameBytes) {
  loop_.AddSource(*this);
  // Hello once, the first frame (link contract §8.1): the schema version
  // and this side's producer.
  frame_encoder_.Begin();
  link::UrgentHelloIn hello;
  hello.schema_version = cat::kUrgentFrameSchemaVersion;
  hello.producer = link::UrgentProducer::engine;
  link::UrgentFrameIn root;
  root.body = {link::UrgentBody::hello, &hello};
  if (!SendFrame(frame_encoder_.Finish(link::Encode(frame_encoder_, root), link::UrgentFrameIdentifier())))
    SendFailed();
}

UrgentStopPort::~UrgentStopPort() {
  Close();
  if (!reported_)
    loop_.RemoveSource(*this);
  ::close(fd_);
}

void UrgentStopPort::Close() noexcept {
  if (!open_ && fault_.has_value())
    return;
  open_ = false;
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
}

TypedError UrgentStopPort::Refusal(const std::string_view code, const std::optional<ErrorReason> reason) const {
  return TypedError::Make(code, reason, {.producer = kProfile.producer});
}

bool UrgentStopPort::SendFrame(const std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.empty())
    return false;
  for (;;) {
    const auto sent = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == static_cast<ssize_t>(bytes.size()))
      return true;
    if (sent < 0 && errno == EINTR)
      continue;
    return false;
  }
}

void UrgentStopPort::SendFailed() noexcept {
  // A full socket buffer: the host stopped reading (components never stall,
  // OD-541 (5)). Anything else: the host is gone.
  Fault(errno == EAGAIN || errno == EWOULDBLOCK ? el::CloseCause::kPeerStoppedReading : el::CloseCause::kPeerClosed);
}

void UrgentStopPort::Fault(const el::CloseCause cause) noexcept {
  if (fault_.has_value())
    return;
  fault_ = cause;
  open_ = false;
  // The loop's next read sees the end and reports it with this cause
  // (never from inside the step that sent).
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
}

std::variant<std::uint64_t, TypedError> UrgentStopPort::ReserveL1RequestId() { return l1_.ReserveRequestId(); }

std::variant<std::span<const std::uint8_t>, TypedError> UrgentStopPort::EncodeStop(const OutgoingRequest &request,
                                                                                   const std::uint64_t l1_request_id,
                                                                                   const std::optional<RunId> run) {
  static_cast<void>(l1_request_id);
  static_cast<void>(run);
  const auto &l1 = std::get<OutgoingRequest::L1>(request.frame);  // IsUrgentStop
  command_encoder_.Begin();
  link::ExecutionCommandIn command;
  command.schema_version = cat::kExecutionCommandSchemaVersion;
  command.command = {CommandOf(l1.body.type), l1.body.value};
  const auto bytes =
      command_encoder_.Finish(link::Encode(command_encoder_, command), link::ExecutionCommandIdentifier());
  if (command_encoder_.error() == link::EncodeError::kOversized)
    return Refusal(kProfile.request_oversized_code, ErrorReason::member_over_capacity);
  if (command_encoder_.failed() || bytes.empty())
    return Refusal(kProfile.request_invalid_code, ErrorReason::request_not_encodable);
  return bytes;
}

std::variant<std::uint64_t, TypedError> UrgentStopPort::SendStop(const std::span<const std::uint8_t> command,
                                                                 const std::uint64_t l1_request_id, const RunId run) {
  if (!open_)
    return Refusal(kProfile.connection_lost_code, ErrorReason::link_closed);
  frame_encoder_.Begin();
  link::UrgentEngineCorrelationIn correlation;
  correlation.l1_request_id = l1_request_id;
  correlation.l1_session_epoch = l1_session_epoch_;
  correlation.program_run_id = run;
  link::UrgentRequestIn urgent;
  urgent.request_seq = next_request_seq_;
  urgent.command = {command.data(), command.size()};
  urgent.engine = &correlation;
  link::UrgentFrameIn root;
  root.body = {link::UrgentBody::request, &urgent};
  const auto bytes = frame_encoder_.Finish(link::Encode(frame_encoder_, root), link::UrgentFrameIdentifier());
  // The command is within kMaxUrgentCommandBytes: the frame fits its bound.
  if (frame_encoder_.failed() || bytes.empty())
    return Refusal(kProfile.request_invalid_code, ErrorReason::request_not_encodable);
  if (!SendFrame(bytes)) {
    const bool stopped_reading = errno == EAGAIN || errno == EWOULDBLOCK;
    SendFailed();
    return Refusal(kProfile.connection_lost_code,
                   stopped_reading ? ErrorReason::peer_stopped_reading : ErrorReason::peer_closed_link);
  }
  return next_request_seq_++;
}

void UrgentStopPort::OnReadable(EventLoop &loop) {
  if (reported_)
    return;
  for (;;) {
    // SEQPACKET: one datagram; MSG_TRUNC gives its real length (0 at the
    // host's end; the host never sends an empty frame).
    const auto size = ::recv(fd_, received_.data(), received_.size(), MSG_DONTWAIT | MSG_TRUNC);
    if (size < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      End(loop, fault_.value_or(errno == ECONNRESET ? el::CloseCause::kPeerClosed : el::CloseCause::kReceiveFailed),
          {});
      return;
    }
    if (size == 0) {
      End(loop, fault_.value_or(!open_ ? el::CloseCause::kClosedHere : el::CloseCause::kPeerClosed), {});
      return;
    }
    if (static_cast<std::size_t>(size) > received_.size()) {
      Violation(loop, kProfile.frame_oversized_code, ErrorReason::member_over_capacity);
      return;
    }
    Handle(loop, {received_.data(), static_cast<std::size_t>(size)});
    return;  // One frame per round.
  }
}

void UrgentStopPort::Handle(EventLoop &loop, const std::span<const std::uint8_t> bytes) {
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!link::VerifyUrgentFrameBuffer(verifier)) {
    Violation(loop, kProfile.frame_invalid_code, ErrorReason::frame_not_verified);
    return;
  }
  const link::UrgentFrame *frame = link::GetUrgentFrame(bytes.data());
  if (const auto *hello = frame->body_as_hello()) {
    if (greeted_) {
      Violation(loop, kProfile.frame_invalid_code, ErrorReason::second_hello);
      return;
    }
    if (hello->schema_version() != cat::kUrgentFrameSchemaVersion) {
      link::ErrorDetailsLinkVersionIn versions;
      versions.expected_version = cat::kUrgentFrameSchemaVersion;
      versions.received_version = hello->schema_version();
      link::LinkErrorIn error = TypedError::In(el::kSchemaVersionMismatchCode, std::nullopt, versions);
      error.producer = kProfile.producer;
      Violation(loop, error);
      return;
    }
    greeted_ = true;
    return;
  }
  if (const auto *close = frame->body_as_close()) {
    // The host found a defect in this side's frames (C21): its error is
    // the link's end's cause.
    End(loop, el::CloseCause::kPeerError, L1ErrorFrameOf(*close->error()));
    return;
  }
  if (!greeted_) {
    Violation(loop, kProfile.frame_invalid_code, ErrorReason::hello_invalid);
    return;
  }
  const auto *reply = frame->body_as_reply();
  if (reply == nullptr) {
    // A request: a frame the host never sends.
    Violation(loop, kProfile.frame_invalid_code, ErrorReason::frame_never_sent);
    return;
  }
  // The nested reply is its own root (ExecutionReply, "MFXR"), verified here
  // (within the frame's kMaxUrgentFrameBytes).
  flatbuffers::Verifier nested(reply->reply()->data(), reply->reply()->size());
  if (!link::VerifyExecutionReplyBuffer(nested)) {
    Violation(loop, kProfile.frame_invalid_code, ErrorReason::frame_not_verified);
    return;
  }
  const link::ExecutionReply *answer = link::GetExecutionReply(reply->reply()->data());
  bool known = false;
  if (answer->ok())
    known = loop.UrgentAccepted(reply->request_seq());
  else if (const link::ExecutionRefusal *refusal = answer->refusal())
    known = loop.UrgentRefused(reply->request_seq(), *refusal->error());
  if (!known) {
    // An acceptance no Stop awaits (or a refusal without its error).
    const LinkBreach breach{"reply.request_seq", link::ProblemKind::unknown_reference};
    Violation(loop, kProfile.frame_invalid_code, ErrorReason::link_rule_broken, &breach);
  }
}

void UrgentStopPort::Violation(EventLoop &loop, const std::string_view code, const std::optional<ErrorReason> reason,
                               const LinkBreach *breach) {
  link::LinkErrorIn error = el::CodeError(code, reason, kProfile.producer);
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

void UrgentStopPort::Violation(EventLoop &loop, const link::LinkErrorIn &error) {
  // C21: one typed error frame, non-blocking, then the end; the same error
  // is the link's end's cause.
  if (!reported_) {
    frame_encoder_.Begin();
    link::LinkErrorIn built;
    built.built = el::EncodeError(frame_encoder_, error);
    link::UrgentCloseIn close;
    close.error = &built;
    link::UrgentFrameIn root;
    root.body = {link::UrgentBody::close, &close};
    static_cast<void>(
        SendFrame(frame_encoder_.Finish(link::Encode(frame_encoder_, root), link::UrgentFrameIdentifier())));
  }
  End(loop, el::CloseCause::kViolation, el::EncodeErrorFrame(el::Link::kL1, error).value_or(std::string()));
}

void UrgentStopPort::End(EventLoop &loop, const el::CloseCause cause, std::string error_frame) {
  if (reported_)
    return;
  reported_ = true;
  open_ = false;
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
  loop.RemoveSource(*this);
  loop.UrgentLinkClosed(el::LinkClosed{std::string(kProfile.connection_lost_code), cause, std::move(error_frame)});
}

}  // namespace manyforge::program_engine
