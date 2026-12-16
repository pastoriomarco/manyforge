#include "manager_urgent_link.hpp"

#include "manager_link_error_internal.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/urgent_control_encode.generated.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {
namespace {

namespace cat = link::catalog;

// One frame each way (urgent_control.fbs: request_bytes == answer_bytes).
constexpr std::size_t kFrameBytes =
    std::max(cat::kUrgentFrameRequestBytes, cat::kUrgentFrameAnswerBytes);

// The link's element name, as the execution host names it.
constexpr std::string_view kElement = "urgent_link.manager";

// The loss's typed error (OD-541 (5)): `reason` says how the link ended.
[[nodiscard]] core::ErrorDTO LinkLost(const link::ErrorReason reason) {
  link::ErrorDetailsExecutionTimingT details;
  details.element = std::string(kElement);
  auto error = core::MakeError(core::error_codes::kUrgentLinkLost, reason, std::move(details));
  error.producer = "manager";
  return error;
}

[[nodiscard]] const link::UrgentFrame *VerifiedFrame(const std::uint8_t *bytes,
                                                     const std::size_t size) {
  flatbuffers::Verifier::Options options;
  options.max_depth = cat::kUrgentFrameVerifierMaxDepth;
  options.max_tables = cat::kUrgentFrameVerifierMaxTables;
  flatbuffers::Verifier verifier(bytes, size, options);
  if (!link::VerifyUrgentFrameBuffer(verifier)) return nullptr;
  return link::GetUrgentFrame(bytes);
}

[[nodiscard]] const link::ExecutionReply *
VerifiedReply(const flatbuffers::Vector<std::uint8_t> &bytes) {
  flatbuffers::Verifier::Options options;
  options.max_depth = cat::kExecutionReplyVerifierMaxDepth;
  options.max_tables = cat::kExecutionReplyVerifierMaxTables;
  flatbuffers::Verifier verifier(bytes.data(), bytes.size(), options);
  if (!link::VerifyExecutionReplyBuffer(verifier)) return nullptr;
  return link::GetExecutionReply(bytes.data());
}

}  // namespace

ManagerUrgentLink::ManagerUrgentLink(const int fd, Settled settled, Lost lost)
    : fd_(fd), stop_fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)),
      settled_(std::move(settled)), lost_(std::move(lost)),
      received_(kFrameBytes),
      encoder_(cat::kUrgentFrameRequestBytes, cat::kUrgentFrameRequestOffsets,
               cat::kUrgentFrameReservedUpFront),
      senders_(1U) {
  if (stop_fd_ < 0)
    throw core::ProblemError("urgent_control.stop_signal", core::ProblemKind::not_allowed);
}

ManagerUrgentLink::~ManagerUrgentLink() {
  Stop();
  ::close(stop_fd_);
  ::close(fd_);
}

void ManagerUrgentLink::Start() {
  int send_bytes = 0;
  int receive_bytes = 0;
  socklen_t size = sizeof(int);
  if (::getsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &send_bytes, &size) != 0 ||
      ::getsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_bytes, &size) != 0)
    throw core::TypedError(LinkLost(link::ErrorReason::link_lost));
  // C16, C17: the link holds at most 1 + N frames each way; only the
  // measured socket buffer limits N. Not even the Halt's frame: refused.
  frame_capacity_ =
      static_cast<std::size_t>(std::max(0, std::min(send_bytes, receive_bytes))) / kFrameBytes;
  if (frame_capacity_ < 1U) {
    link::ErrorDetailsSizeLimitT details;
    details.bound_bytes = static_cast<std::uint64_t>(std::max(0, std::min(send_bytes, receive_bytes)));
    details.actual_bytes = kFrameBytes;
    details.instance_id = std::string(kElement);
    auto error = core::MakeError(core::error_codes::kUrgentLinkCapacityExceeded, std::move(details));
    error.producer = "manager";
    throw core::TypedError(std::move(error));
  }
  {
    std::lock_guard lock(mutex_);
    link::UrgentHelloIn hello;
    hello.schema_version = cat::kUrgentFrameSchemaVersion;
    hello.producer = link::UrgentProducer::manager;
    link::UrgentFrameIn frame;
    frame.body = {link::UrgentBody::hello, &hello};
    encoder_.Begin();
    const auto bytes = encoder_.Finish(link::Encode(encoder_, frame), link::UrgentFrameIdentifier());
    // C22: the first frame each way is the Hello. A fresh socket takes it.
    if (encoder_.failed() || bytes.empty() ||
        ::send(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL) !=
            static_cast<ssize_t>(bytes.size()))
      throw core::TypedError(LinkLost(link::ErrorReason::link_lost));
  }
  reader_ = std::thread([this] { Read(); });
}

void ManagerUrgentLink::Stop() noexcept {
  if (!reader_.joinable()) return;
  const std::uint64_t one = 1U;
  const auto written = ::write(stop_fd_, &one, sizeof(one));
  static_cast<void>(written);
  reader_.join();
}

std::uint64_t ManagerUrgentLink::CarrierLossSenderCeiling() const noexcept {
  return frame_capacity_ == 0U ? 0U : frame_capacity_ - 1U;
}

bool ManagerUrgentLink::AttachedObjectLimitsFit(
    const std::vector<core::CarriedObjectTargetLimitDTO> &limits) const noexcept {
  return core::SumAttachedObjectLimits(limits) <= CarrierLossSenderCeiling();
}

void ManagerUrgentLink::ConfigureCarrierLossSenders(const std::uint64_t total) {
  // As core::RequireAttachedObjectLimits refuses it at Apply (C16).
  if (total > CarrierLossSenderCeiling())
    throw core::ProblemError("max_attached_objects", core::ProblemKind::too_large);
  std::lock_guard lock(mutex_);
  carrier_senders_ = static_cast<std::size_t>(total);
  // Configuration time: storage for the new senders (C3); none is removed,
  // so no request in flight loses its sender.
  if (senders_.size() < carrier_senders_ + 1U) senders_.resize(carrier_senders_ + 1U);
}

void ManagerUrgentLink::SubmitHalt(const std::uint64_t token, std::string command) {
  std::unique_lock lock(mutex_);
  Submit(kHaltSender, token, std::move(command), lock);
}

void ManagerUrgentLink::SubmitCarrierStop(const std::string_view attachment,
                                          const std::uint64_t token, std::string command) {
  std::unique_lock lock(mutex_);
  std::size_t chosen = 0U;
  std::size_t free = 0U;
  for (std::size_t index = 1U; index < senders_.size() && chosen == 0U; ++index) {
    if (senders_[index].attachment == attachment) chosen = index;
    else if (free == 0U && index <= carrier_senders_ && senders_[index].attachment.empty())
      free = index;
  }
  if (chosen == 0U) chosen = free;
  // Each attached object has its sender (the attach limit, OD-537): none
  // free is a sum the Apply did not configure.
  if (chosen == 0U)
    throw core::ProblemError("urgent_control.carrier_loss_senders", core::ProblemKind::cardinality);
  if (senders_[chosen].attachment.empty()) senders_[chosen].attachment.assign(attachment);
  Submit(chosen, token, std::move(command), lock);
}

void ManagerUrgentLink::Submit(const std::size_t index, const std::uint64_t token,
                               std::string command, std::unique_lock<std::mutex> &lock) {
  if (link_lost_) throw core::TypedError(LinkLost(link::ErrorReason::link_lost));
  auto &sender = senders_[index];
  if (sender.awaiting_seq.has_value()) {
    // OD-541 (2): one awaiting acceptance per sender; this one waits.
    if (sender.queued.has_value())
      throw core::ProblemError("urgent_control.sender_queue", core::ProblemKind::cardinality);
    sender.queued = Request{token, std::move(command)};
    return;
  }
  if (TransmitLocked(sender, token, command)) return;
  // The host stopped reading (EAGAIN) or the link broke: this request was
  // not sent, so it is refused here; the others settle unknown.
  sender.awaiting_seq.reset();
  if (index != kHaltSender && !sender.queued.has_value()) sender.attachment.clear();
  auto orphans = LoseLocked();
  lock.unlock();
  auto error = LinkLost(link::ErrorReason::peer_stopped_reading);
  Lose(error, true, std::move(orphans));
  throw core::TypedError(std::move(error));
}

bool ManagerUrgentLink::TransmitLocked(Sender &sender, const std::uint64_t token,
                                       const std::string_view command) {
  const auto seq = ++last_seq_;
  link::UrgentRequestIn request;
  request.request_seq = seq;
  request.command = {reinterpret_cast<const std::uint8_t *>(command.data()), command.size()};
  link::UrgentFrameIn frame;
  frame.body = {link::UrgentBody::request, &request};
  encoder_.Begin();
  const auto bytes = encoder_.Finish(link::Encode(encoder_, frame), link::UrgentFrameIdentifier());
  if (encoder_.failed() || bytes.empty())
    throw core::ProblemError("urgent_control.request", core::ProblemKind::too_large);
  sender.awaiting_seq = seq;
  sender.awaiting_token = token;
  // One non-blocking send (the leaf lock's one call): the capacity check
  // keeps room for every awaiting frame, so a full socket is a defect.
  ssize_t sent = -1;
  do {
    sent = ::send(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
  } while (sent < 0 && errno == EINTR);
  return sent == static_cast<ssize_t>(bytes.size());
}

std::vector<ManagerUrgentLink::Orphan> ManagerUrgentLink::LoseLocked() {
  std::vector<Orphan> orphans;
  if (link_lost_) return orphans;
  link_lost_ = true;
  for (std::size_t index = 0U; index < senders_.size(); ++index) {
    auto &sender = senders_[index];
    if (sender.awaiting_seq.has_value()) orphans.push_back({index, sender.awaiting_token});
    if (sender.queued.has_value()) orphans.push_back({index, sender.queued->token});
    sender = Sender{};
  }
  return orphans;
}

void ManagerUrgentLink::Lose(core::ErrorDTO error, const bool peer_defect,
                             std::vector<Orphan> orphans) {
  if (peer_defect) {
    // C21: one typed close frame, never waited on; then the host reads EOF.
    try {
      std::lock_guard lock(mutex_);
      link::LinkErrorIn close_error;
      encoder_.Begin();
      close_error.built = encoder_.Adopt(link::LinkError::Pack(encoder_.builder(), &error));
      link::UrgentCloseIn close;
      close.error = &close_error;
      link::UrgentFrameIn frame;
      frame.body = {link::UrgentBody::close, &close};
      const auto bytes =
          encoder_.Finish(link::Encode(encoder_, frame), link::UrgentFrameIdentifier());
      if (!encoder_.failed() && !bytes.empty())
        static_cast<void>(::send(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL));
    } catch (...) {
      // The close frame is best effort; the link ends either way.
    }
  }
  static_cast<void>(::shutdown(fd_, SHUT_RDWR));
  // OD-214: each request without its acceptance settles once, as unknown.
  for (const auto &orphan : orphans)
    settled_(Settlement{orphan.sender, orphan.token, nullptr, &error});
  if (lost_) lost_(error);
}

void ManagerUrgentLink::Read() noexcept {
  static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_mgr_urgent"));
  std::optional<std::pair<core::ErrorDTO, bool>> loss;
  try {
    while (!loss.has_value()) {
      pollfd ready[2]{{stop_fd_, POLLIN, 0}, {fd_, POLLIN, 0}};
      if (::poll(ready, 2U, -1) < 0) {
        if (errno == EINTR) continue;
        loss.emplace(LinkLost(link::ErrorReason::link_lost), false);
        break;
      }
      if ((ready[0].revents & POLLIN) != 0) return;  // Stop().
      if (ready[1].revents == 0) continue;
      const auto count = ::recv(fd_, received_.data(), received_.size(), MSG_DONTWAIT | MSG_TRUNC);
      if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (count <= 0) {
        // EOF (the host's end closed) or a failed socket.
        loss.emplace(LinkLost(link::ErrorReason::link_lost), false);
      } else if (static_cast<std::size_t>(count) > received_.size()) {
        loss.emplace(LinkLost(link::ErrorReason::frame_over_bound), true);
      } else {
        loss = Dispatch(static_cast<std::size_t>(count));
      }
    }
  } catch (...) {
    // Allocation only (the settlement's work): the link cannot be followed.
    loss.emplace(LinkLost(link::ErrorReason::link_lost), false);
  }
  std::vector<Orphan> orphans;
  {
    std::lock_guard lock(mutex_);
    if (link_lost_) return;  // A sender found it lost first.
    orphans = LoseLocked();
  }
  Lose(std::move(loss->first), loss->second, std::move(orphans));
}

std::optional<std::pair<core::ErrorDTO, bool>> ManagerUrgentLink::Dispatch(const std::size_t size) {
  const auto *frame = VerifiedFrame(received_.data(), size);
  if (frame == nullptr) return std::pair{LinkLost(link::ErrorReason::frame_not_verified), true};
  if (!hello_seen_) {
    // C22: the host's Hello first, for this link's producer and version.
    const auto *hello = frame->body_as_hello();
    if (hello == nullptr) return std::pair{LinkLost(link::ErrorReason::first_frame_not_hello), true};
    if (hello->schema_version() != cat::kUrgentFrameSchemaVersion ||
        hello->producer() != link::UrgentProducer::manager)
      return std::pair{LinkLost(link::ErrorReason::hello_invalid), true};
    hello_seen_ = true;
    return std::nullopt;
  }
  if (const auto *close = frame->body_as_close()) {
    // C18: the host's typed error is the loss's cause.
    auto error = LinkLost(link::ErrorReason::closed_by_peer);
    core::SetCause(error, detail::Unpacked(*close->error()));
    return std::pair{std::move(error), false};
  }
  const auto *reply = frame->body_as_reply();
  if (reply == nullptr) return std::pair{LinkLost(link::ErrorReason::link_rule_broken), true};
  const auto *answer = VerifiedReply(*reply->reply());
  if (answer == nullptr) return std::pair{LinkLost(link::ErrorReason::frame_not_verified), true};
  Settlement settlement{};
  bool resent_lost = false;
  std::vector<Orphan> orphans;
  {
    std::lock_guard lock(mutex_);
    if (link_lost_) return std::nullopt;
    const auto found =
        std::find_if(senders_.begin(), senders_.end(), [&](const Sender &sender) {
          return sender.awaiting_seq == reply->request_seq();
        });
    // A reply to no awaiting request breaks the link's order.
    if (found == senders_.end())
      return std::pair{LinkLost(link::ErrorReason::link_rule_broken), true};
    const auto index = static_cast<std::size_t>(found - senders_.begin());
    settlement = Settlement{index, found->awaiting_token, answer, nullptr};
    found->awaiting_seq.reset();
    if (found->queued.has_value()) {
      // OD-541 (2): the sender's next request goes now.
      auto next = std::move(*found->queued);
      found->queued.reset();
      if (!TransmitLocked(*found, next.token, next.command)) {
        // Not sent: it settles unknown with the rest.
        found->queued = std::move(next);
        found->awaiting_seq.reset();
        orphans = LoseLocked();
        resent_lost = true;
      }
    } else if (index != kHaltSender) {
      found->attachment.clear();
    }
  }
  settled_(settlement);
  if (resent_lost) {
    Lose(LinkLost(link::ErrorReason::peer_stopped_reading), true, std::move(orphans));
    return std::nullopt;  // Lost already: Read() sees link_lost_ and ends.
  }
  return std::nullopt;
}

}  // namespace manyforge::headless
