#include "manyforge_program_engine/engine_surface.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/p2_encode.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace catalog = link::catalog;
namespace ps = private_stream;
using Cause = engine_link::CloseCause;
static_assert(catalog::kP2FrameAnswerBytes <= std::numeric_limits<std::uint32_t>::max());  // PendingSends

}  // namespace

StatusPort::StatusPort(const int listener, EventLoop &loop, PublicationFaultLatch &latch,
                       std::string application_start_id, LogSink &log)
    : listener_(listener),
      loop_(loop),
      latch_(latch),
      application_start_id_(std::move(application_start_id)),
      log_(log),
      frames_(catalog::kP2FrameAnswerBytes, catalog::kP2FrameAnswerOffsets, false) {
  loop_.AddSource(*this);
}

StatusPort::~StatusPort() {
  Close();
  loop_.RemoveSource(*this);
}

void StatusPort::Close() noexcept { Drop(Cause::kClosedHere); }

void StatusPort::OnReadable(EventLoop &) {
  for (;;) {
    const int accepted = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (accepted < 0) {
      if (errno == EINTR || errno == ECONNABORTED)
        continue;
      return;  // EAGAIN: none left.
    }
    if (!ps::PeerIsSameUser(accepted)) {
      static_cast<void>(::close(accepted));
      continue;
    }
    if (connection_ >= 0) {
      // The Manager's one connection is open; this one is no Manager's.
      static_cast<void>(::close(accepted));
      log_.Warning(codes::kProgramEngineRequestInvalid,
                   "a second Program status connection was closed: the Manager's is open");
      continue;
    }
    Open(accepted);
  }
}

void StatusPort::Open(const int connection) {
  connection_ = connection;
  greeted_ = false;
  over_ = false;
  message_.clear();
  // Raises the send buffer toward the frame bound (the kernel caps it); a
  // packet is a quarter of what one send carries (packet_framing.hpp).
  // OD-498 (a) C-2: the connection's one buffer of kept messages, allocated
  // at link open and released with the link.
  pending_.Open(catalog::kP2FrameAnswerBytes);
  const std::size_t capacity = ps::AtomicResponseCapacity(connection_, catalog::kP2FrameAnswerBytes);
  packet_size_ = ps::PacketSize(capacity);
  loop_.AddSource(source_);
  if (capacity == 0U)
    Drop(Cause::kPeerClosed);
}

void StatusPort::Connection::OnReadable(EventLoop &) { port_.Read(); }
void StatusPort::Connection::OnWritable(EventLoop &) { port_.Write(); }

void StatusPort::Read() {
  while (connection_ >= 0) {
    // Never waits: the deadline is now (poll's timeout 0).
    switch (ps::ReadPacket(connection_, -1, message_, catalog::kP2FrameRequestBytes, over_,
                           ps::FramingClock::now())) {
      case ps::PacketRead::kMore:
        continue;
      case ps::PacketRead::kLast:
        Handle();
        message_.clear();
        over_ = false;
        return;  // One message per round.
      case ps::PacketRead::kTimedOut:
        return;  // The rest of the message at a later round.
      case ps::PacketRead::kEnd:
      case ps::PacketRead::kTruncated:
        Drop(Cause::kPeerClosed);
        return;
      case ps::PacketRead::kMalformed:
        // A packet without a framing marker is the Manager's protocol
        // violation (packet_framing.hpp PacketRead::kMalformed).
        Drop(Cause::kViolation);
        return;
      default:
        Drop(Cause::kReceiveFailed);
        return;
    }
  }
}

void StatusPort::Handle() {
  if (over_) {
    SendErrorFrame(TypedError::Make(codes::kProgramEngineRequestInvalid, ErrorReason::frame_over_bound,
                                    {.producer = kEngineProducer}));
    return;
  }
  const auto *data = reinterpret_cast<const std::uint8_t *>(message_.data());
  flatbuffers::Verifier::Options options;
  options.max_depth = catalog::kP2FrameVerifierMaxDepth;
  options.max_tables = catalog::kP2FrameVerifierMaxTables;
  flatbuffers::Verifier verifier(data, message_.size(), options);
  if (!link::VerifyP2FrameBuffer(verifier)) {
    SendErrorFrame(TypedError::Make(codes::kProgramEngineRequestInvalid, ErrorReason::frame_not_verified,
                                    {.producer = kEngineProducer}));
    return;
  }
  const link::P2Frame *root = link::GetP2Frame(data);
  if (const link::ErrorFrame *peer = root->message_as_error()) {
    // The Manager's own typed error (C18): the link's error, kept as cause.
    const TypedError refused = TypedError::Of(message_, *peer->error());
    Drop(Cause::kPeerError, &refused);
    return;
  }
  if (greeted_) {
    // The Manager sends nothing after its Hello but its error frame.
    SendErrorFrame(TypedError::Make(codes::kProgramEngineRequestInvalid, ErrorReason::frame_after_hello,
                                    {.producer = kEngineProducer}));
    return;
  }
  const link::Hello *hello = root->message_as_hello();
  if (hello == nullptr || hello->role() != link::Role::manager) {
    SendErrorFrame(TypedError::Make(codes::kProgramEngineRequestInvalid, ErrorReason::first_frame_not_hello,
                                    {.producer = kEngineProducer}));
    return;
  }
  if (hello->schema_version() != catalog::kP2FrameSchemaVersion) {
    link::ErrorDetailsLinkVersionIn details;
    details.expected = static_cast<std::int64_t>(catalog::kP2FrameSchemaVersion);
    details.received = static_cast<std::int64_t>(hello->schema_version());
    SendErrorFrame(TypedError::Encode(codes::kLinkSchemaVersionMismatch, details, {.producer = kEngineProducer}));
    return;
  }
  Greet();
}

void StatusPort::Greet() {
  link::HelloIn hello;
  hello.role = link::Role::program_runner;
  hello.application_start_id = application_start_id_;
  hello.schema_version = catalog::kP2FrameSchemaVersion;
  link::P2FrameIn root;
  root.message = {link::P2Message::hello, &hello};
  frames_.Begin();
  Send(frames_.Finish(link::Encode(frames_, root), link::P2FrameIdentifier()), 0U);
  if (connection_ < 0)
    return;
  // C8: the snapshot of the state now (sequence 1); every later delta is
  // against it. An encoding the stream refuses is an engine defect (thrown,
  // the loop's internal error).
  greeted_ = true;
  const auto snapshot = stream_.Snapshot(*cycle_);
  Send(snapshot, stream_.sequence());
}

std::optional<StatusChange> StatusPort::Prepare() {
  if (!greeted_)
    return std::nullopt;
  return stream_.Prepare(*cycle_);
}

void StatusPort::Publish() {
  if (!greeted_)
    return;
  const auto delta = stream_.Encode();
  Send(delta, stream_.sequence());
}

void StatusPort::Send(const std::span<const std::uint8_t> bytes, const std::uint64_t sequence) {
  if (connection_ < 0)
    return;
  if (bytes.empty()) {
    Drop(Cause::kViolation);
    return;
  }
  const bool watched = !pending_.empty();
  const PendingSends::Outcome outcome = pending_.Send(connection_, packet_size_, bytes);
  if ((outcome == PendingSends::Outcome::kSent || outcome == PendingSends::Outcome::kKept) && sequence != 0U)
    last_sent_ = sequence;  // In order behind the kept ones (E5).
  Sent(outcome, watched);
}

void StatusPort::Write() {
  if (connection_ >= 0 && !pending_.empty())
    Sent(pending_.Flush(connection_, packet_size_), true);
}

void StatusPort::Sent(const PendingSends::Outcome outcome, const bool watched) {
  switch (outcome) {
    case PendingSends::Outcome::kSent:
      if (watched)
        loop_.WatchWritable(source_, false);
      return;
    case PendingSends::Outcome::kKept:
      if (!watched)
        loop_.WatchWritable(source_, true);
      return;
    case PendingSends::Outcome::kNoRoom:
      // OD-470 (w), OD-498 (a) C-2: the kept messages leave no room for
      // this one: the Manager stopped reading (components never stall).
      Drop(Cause::kPeerStoppedReading);
      return;
    case PendingSends::Outcome::kFailed:
      Drop(Cause::kPeerClosed, nullptr, std::strerror(pending_.error()));  // The Manager is gone.
      return;
  }
}

void StatusPort::SendErrorFrame(const TypedError &error) {
  // The refusal as the engine's error frame, its typed error copied whole.
  link::ErrorFrameIn frame;
  link::LinkErrorIn in;
  link::P2FrameIn root;
  frames_.Begin();
  in.built = link::Copy(frames_, error.error());
  frame.error = &in;
  root.message = {link::P2Message::error, &frame};
  Send(frames_.Finish(link::Encode(frames_, root), link::P2FrameIdentifier()), 0U);
  Drop(Cause::kViolation);
}

void StatusPort::Drop(const Cause cause, const TypedError *peer, const std::string_view external_text) noexcept {
  if (connection_ < 0)
    return;
  loop_.RemoveSource(source_);
  static_cast<void>(::shutdown(connection_, SHUT_RDWR));
  static_cast<void>(::close(connection_));
  connection_ = -1;
  greeted_ = false;
  over_ = false;
  message_.clear();
  pending_.Close();  // Leaving the epoll set ended its writability watch.
  if (cause == Cause::kClosedHere)
    return;
  // OD-517 E-5: the link's connection-lost error, the close cause its
  // reason, the peer's error frame (when it sent one) the cause, and only
  // the operating system's text the outside text.
  ErrorParts parts;
  parts.producer = kEngineProducer;
  parts.external_text = external_text;
  if (peer != nullptr)
    parts.cause = &peer->error();
  const TypedError lost = TypedError::Make(codes::kManagerConnectionLost, engine_link::CloseCauseReason(cause), parts);
  log_.Warning(codes::kManagerConnectionLost, ErrorJson(lost));
  latch_.LatchLinkFault(LinkId::kManager, lost);
}

// --- PendingSends ---

void PendingSends::Open(const std::size_t message_bytes) {
  // Not zeroed: its pages are taken as messages are kept.
  capacity_ = message_bytes + sizeof(Length);
  ring_ = std::make_unique_for_overwrite<std::uint8_t[]>(capacity_);
  head_ = size_ = head_left_ = 0U;
  error_ = 0;
}

void PendingSends::Close() noexcept {
  ring_.reset();
  capacity_ = head_ = size_ = head_left_ = 0U;
}

PendingSends::Outcome PendingSends::Send(const int fd, const std::size_t packet_size,
                                         const std::span<const std::uint8_t> bytes) noexcept {
  if (sizeof(Length) + bytes.size() > capacity_ - size_)
    return Outcome::kNoRoom;
  const auto length = static_cast<Length>(bytes.size());
  Put(&length, sizeof(length));
  Put(bytes.data(), bytes.size());
  return Flush(fd, packet_size);
}

PendingSends::Outcome PendingSends::Flush(const int fd, const std::size_t packet_size) noexcept {
  while (size_ > 0U) {
    if (head_left_ == 0U) {
      Length length = 0U;
      Take(&length, sizeof(length));
      head_left_ = length;
    }
    // The head message's next packet (packet_framing.hpp): every packet
    // starts with its marker, more or last.
    const bool continued = head_left_ > packet_size - 1U;
    const std::size_t part = continued ? packet_size - 1U : head_left_;
    const std::size_t first = std::min(part, capacity_ - head_);
    char marker = continued ? ps::kMorePacket : ps::kLastPacket;
    std::array<iovec, 3> packet{{{&marker, 1U}, {ring_.get() + head_, first}, {ring_.get(), part - first}}};
    msghdr message{};
    message.msg_iov = packet.data();
    message.msg_iovlen = packet.size();
    for (;;) {
      if (::sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT) >= 0)
        break;  // SEQPACKET: the whole packet.
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return Outcome::kKept;  // The rest when the connection is writable.
      error_ = errno;
      return Outcome::kFailed;
    }
    Skip(part);
    head_left_ -= part;
  }
  head_ = 0U;
  return Outcome::kSent;
}

void PendingSends::Put(const void *bytes, const std::size_t size) noexcept {
  const std::size_t at = (head_ + size_) % capacity_;
  const std::size_t first = std::min(size, capacity_ - at);
  const auto *from = static_cast<const std::uint8_t *>(bytes);
  std::memcpy(ring_.get() + at, from, first);
  std::memcpy(ring_.get(), from + first, size - first);
  size_ += size;
}

void PendingSends::Take(void *bytes, const std::size_t size) noexcept {
  const std::size_t first = std::min(size, capacity_ - head_);
  auto *to = static_cast<std::uint8_t *>(bytes);
  std::memcpy(to, ring_.get() + head_, first);
  std::memcpy(to + first, ring_.get(), size - first);
  Skip(size);
}

void PendingSends::Skip(const std::size_t size) noexcept {
  head_ = (head_ + size) % capacity_;
  size_ -= size;
}

}  // namespace manyforge::program_engine
