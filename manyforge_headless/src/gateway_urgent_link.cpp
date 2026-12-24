// The producer end of one urgent-control link (gateway_urgent_link.hpp;
// OD-541 (1), (2), (5); OD-540).

#include "manyforge_headless/gateway_urgent_link.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

#include "manyforge_headless/gateway_core.hpp"

#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>

#include <flatbuffers/flatbuffers.h>

namespace manyforge::headless::gateway {

namespace cat = link::catalog;

namespace {

constexpr std::size_t kRequestBytes = cat::kUrgentFrameRequestBytes;
constexpr std::size_t kAnswerBytes = cat::kUrgentFrameAnswerBytes;

/// The operating system's failure of `operation` on the link, as the loss's
/// cause (its text external, C19).
[[nodiscard]] core::ErrorDTO OsCause(const link::ErrorReason operation, const int error) {
  auto cause = core::MakeError("execution_owner_unavailable", operation);
  core::SetExternalText(cause, std::strerror(error));
  return cause;
}

/// A frame of the host that breaks the link's rules, as the loss's cause.
[[nodiscard]] core::ErrorDTO FrameCause(const link::ErrorReason reason) {
  return core::MakeError("execution_command_response_invalid", reason);
}

[[nodiscard]] std::unique_ptr<link::ErrorCauseT> Cause(core::ErrorDTO error) {
  return std::make_unique<link::ErrorCauseT>(core::AsCause(std::move(error)));
}

/// `code` (reason `link_lost`) with the loss as its cause.
[[nodiscard]] GatewayError LinkLost(const std::string_view code,
                                    const link::ErrorCauseT &loss) {
  auto failure = core::MakeError(code, link::ErrorReason::link_lost);
  core::SetCause(failure, core::ErrorOf(loss));
  return GatewayError(std::move(failure));
}

/// One send of a whole frame, never waiting (C17: the link's capacity is
/// qualified at startup; EAGAIN means the host does not read).
[[nodiscard]] int SendFrame(const int fd, const flatbuffers::FlatBufferBuilder &fbb) {
  ssize_t sent = -1;
  do {
    sent = ::send(fd, fbb.GetBufferPointer(), fbb.GetSize(), MSG_DONTWAIT | MSG_NOSIGNAL);
  } while (sent < 0 && errno == EINTR);
  if (sent < 0) return errno;
  return static_cast<std::size_t>(sent) == fbb.GetSize() ? 0 : EMSGSIZE;
}

}  // namespace

struct UrgentLink::Waiter {
  std::uint64_t seq{0};
  State state{State::kWaiting};
  /// The host's ExecutionReply; its capacity is reserved before the send.
  std::string reply;
  /// The speed request's exact selector (canonical), else empty.
  std::string selector;
  Waiter *next{nullptr};
};

UrgentLink::UrgentLink(const int fd, const std::uint8_t producer)
    : fd_(fd), producer_(producer), frame_(std::make_unique_for_overwrite<char[]>(kAnswerBytes)) {
  // The hand-off cleared close-on-exec for the exec only (OD-541 (1)).
  if (::fcntl(fd_, F_SETFD, FD_CLOEXEC) != 0) {
    const int error = errno;
    ::close(fd_);
    throw GatewayError(OsCause(link::ErrorReason::setsockopt, error));
  }
  wake_fd_ = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake_fd_ < 0) {
    const int error = errno;
    ::close(fd_);
    throw GatewayError(OsCause(link::ErrorReason::socket, error));
  }
  flatbuffers::FlatBufferBuilder fbb(64U);
  const auto hello = link::CreateUrgentHello(fbb, cat::kUrgentFrameSchemaVersion,
                                             static_cast<link::UrgentProducer>(producer));
  fbb.Finish(link::CreateUrgentFrame(fbb, link::UrgentBody::hello, hello.Union()),
             link::UrgentFrameIdentifier());
  if (const int error = SendFrame(fd_, fbb); error != 0) {
    ::close(wake_fd_);
    ::close(fd_);
    throw GatewayError(OsCause(link::ErrorReason::send, error));
  }
  reader_ = std::thread([this] { ReadReplies(); });
}

UrgentLink::~UrgentLink() {
  const std::uint64_t one = 1U;
  const auto written = ::write(wake_fd_, &one, sizeof(one));
  static_cast<void>(written);
  if (reader_.joinable()) reader_.join();
  ::close(wake_fd_);
  ::close(fd_);
}

std::size_t UrgentLink::SendCapacityBytes() const {
  int bytes = 0;
  socklen_t length = sizeof(bytes);
  if (::getsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &bytes, &length) != 0)
    throw GatewayError(OsCause(link::ErrorReason::getsockopt, errno));
  return static_cast<std::size_t>(bytes);
}

void UrgentLink::Unlink(Waiter **head, const Waiter *waiter) noexcept {
  for (auto **at = head; *at != nullptr; at = &(*at)->next)
    if (*at == waiter) {
      *at = waiter->next;
      return;
    }
}

std::string UrgentLink::SendAndWait(Waiter &waiter, const std::string_view command) {
  // The frame first (its seq, its bound); the waiter is listed before the
  // send, so the reply finds it whenever it comes.
  std::uint64_t seq = 0;
  {
    std::lock_guard lock(mutex_);
    if (lost_) throw LinkLost("execution_owner_unavailable", *lost_);
    seq = next_seq_++;
  }
  flatbuffers::FlatBufferBuilder fbb(command.size() + 128U);
  const auto bytes = fbb.CreateVector(reinterpret_cast<const std::uint8_t *>(command.data()),
                                      command.size());
  const auto request = link::CreateUrgentRequest(fbb, seq, bytes);
  fbb.Finish(link::CreateUrgentFrame(fbb, link::UrgentBody::request, request.Union()),
             link::UrgentFrameIdentifier());
  if (fbb.GetSize() > kRequestBytes)
    // W2-STOP-3: the largest legal Stop request (4,096 selector targets or
    // group ids) is larger than a small fixed urgent frame.
    throw GatewayError("execution_command_oversized", link::ErrorReason::member_over_capacity);
  {
    std::lock_guard lock(mutex_);
    if (lost_) throw LinkLost("execution_owner_unavailable", *lost_);
    waiter.seq = seq;
    waiter.state = State::kSent;
    waiter.next = sent_;
    sent_ = &waiter;
  }
  if (const int error = SendFrame(fd_, fbb); error != 0)
    Lose(Cause(OsCause(link::ErrorReason::send, error)));
  std::unique_lock lock(mutex_);
  changed_.wait(lock, [&] { return waiter.state != State::kSent; });
  if (waiter.state == State::kLost)
    // Sent and not answered: its outcome is unknown, never resent (OD-214).
    throw LinkLost("execution_control_delivery_uncertain", *lost_);
  return std::move(waiter.reply);
}

std::string UrgentLink::Request(const std::string_view command) {
  Waiter waiter;
  waiter.reply.reserve(kAnswerBytes);
  return SendAndWait(waiter, command);
}

std::string UrgentLink::RequestSpeed(const std::string_view command, std::string selector) {
  Waiter waiter;
  waiter.reply.reserve(kAnswerBytes);
  waiter.selector = std::move(selector);
  {
    std::unique_lock lock(mutex_);
    if (lost_) throw LinkLost("execution_owner_unavailable", *lost_);
    // OD-540 (2): the older unsent value of this exact selector leaves; this
    // one goes to the tail, so the survivors keep their order.
    auto **tail = &speed_waiting_;
    while (*tail != nullptr) {
      if ((*tail)->selector == waiter.selector) {
        Waiter *displaced = *tail;
        displaced->state = State::kSuperseded;
        *tail = displaced->next;
        continue;
      }
      tail = &(*tail)->next;
    }
    *tail = &waiter;
    changed_.notify_all();
    changed_.wait(lock, [&] {
      return waiter.state == State::kSuperseded || lost_ ||
             (!speed_in_flight_ && speed_waiting_ == &waiter);
    });
    if (waiter.state == State::kSuperseded)
      throw GatewayError("runtime_scale_control_superseded");
    if (lost_) {
      Unlink(&speed_waiting_, &waiter);
      throw LinkLost("execution_owner_unavailable", *lost_);
    }
    speed_waiting_ = waiter.next;
    waiter.next = nullptr;
    speed_in_flight_ = true;
  }
  const auto release = [this] {
    std::lock_guard lock(mutex_);
    speed_in_flight_ = false;
    changed_.notify_all();
  };
  try {
    auto reply = SendAndWait(waiter, command);
    release();
    return reply;
  } catch (...) {
    release();
    throw;
  }
}

void UrgentLink::Lose(std::unique_ptr<link::ErrorCauseT> cause) noexcept {
  std::lock_guard lock(mutex_);
  if (lost_) return;
  lost_ = std::move(cause);
  for (auto *waiter = sent_; waiter != nullptr; waiter = waiter->next)
    waiter->state = State::kLost;
  sent_ = nullptr;
  changed_.notify_all();
}

void UrgentLink::ReadReplies() noexcept {
  std::array<pollfd, 2U> waits{{{fd_, POLLIN, 0}, {wake_fd_, POLLIN, 0}}};
  bool hello = false;
  for (;;) {
    int ready = -1;
    do {
      ready = ::poll(waits.data(), waits.size(), -1);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) return Lose(Cause(OsCause(link::ErrorReason::poll, errno)));
    if (waits[1].revents != 0) return;
    ssize_t received = -1;
    do {
      received = ::recv(fd_, frame_.get(), kAnswerBytes, MSG_DONTWAIT | MSG_TRUNC);
    } while (received < 0 && errno == EINTR);
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (received < 0) return Lose(Cause(OsCause(link::ErrorReason::recvmsg, errno)));
    if (received == 0)
      return Lose(Cause(core::MakeError("execution_owner_unavailable",
                                        link::ErrorReason::closed_by_peer)));
    if (static_cast<std::size_t>(received) > kAnswerBytes)
      return Lose(Cause(FrameCause(link::ErrorReason::response_oversized)));
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(frame_.get());
    flatbuffers::Verifier::Options options;
    options.max_depth = cat::kUrgentFrameVerifierMaxDepth;
    options.max_tables = cat::kUrgentFrameVerifierMaxTables;
    flatbuffers::Verifier verifier(bytes, static_cast<std::size_t>(received), options);
    if (!link::VerifyUrgentFrameBuffer(verifier))
      return Lose(Cause(FrameCause(link::ErrorReason::frame_not_verified)));
    const auto *frame = link::GetUrgentFrame(bytes);
    switch (frame->body_type()) {
      case link::UrgentBody::close: {
        // The host's one typed error before it closed (C21), as the cause.
        core::ErrorDTO error;
        frame->body_as_close()->error()->UnPackTo(&error);
        return Lose(Cause(std::move(error)));
      }
      case link::UrgentBody::hello: {
        if (hello) return Lose(Cause(FrameCause(link::ErrorReason::second_hello)));
        // The host names the producer it serves on this link: this one.
        if (static_cast<std::uint8_t>(frame->body_as_hello()->producer()) != producer_)
          return Lose(Cause(FrameCause(link::ErrorReason::hello_invalid)));
        const auto version = frame->body_as_hello()->schema_version();
        if (version != cat::kUrgentFrameSchemaVersion) {
          link::ErrorDetailsLinkVersionT details;
          details.link = "urgent_control";
          details.expected_version = cat::kUrgentFrameSchemaVersion;
          details.received_version = version;
          return Lose(Cause(core::MakeError("link_schema_version_mismatch", std::move(details))));
        }
        hello = true;
        continue;
      }
      case link::UrgentBody::reply: {
        if (!hello) return Lose(Cause(FrameCause(link::ErrorReason::hello_invalid)));
        const auto *reply = frame->body_as_reply();
        const auto *answer = reply->reply();
        std::lock_guard lock(mutex_);
        Waiter *waiter = sent_;
        while (waiter != nullptr && waiter->seq != reply->request_seq()) waiter = waiter->next;
        if (waiter == nullptr) break;  // a reply nobody asked for: below
        // Within the reserved capacity: no allocation on this thread.
        waiter->reply.assign(reinterpret_cast<const char *>(answer->data()), answer->size());
        waiter->state = State::kReplied;
        Unlink(&sent_, waiter);
        changed_.notify_all();
        continue;
      }
      default:
        break;
    }
    return Lose(Cause(FrameCause(link::ErrorReason::link_rule_broken)));
  }
}

}  // namespace manyforge::headless::gateway
