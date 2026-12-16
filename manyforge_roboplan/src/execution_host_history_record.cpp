#include "execution_host_history_record.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <utility>

namespace manyforge::roboplan_backend::host_detail {
namespace {

namespace history = private_stream::history;
using content_identity::CanonicalValue;

/// A connection to `manager-history.sock` in `root` made without waiting, or
/// -1 (no root, no listener, a full backlog, another user's socket).
[[nodiscard]] int ConnectNow(const std::filesystem::path &root) noexcept {
  if (root.empty()) return -1;
  const auto path = (root / std::string(history::kManagerHistorySocketName)).string();
  sockaddr_un address{};
  if (path.size() >= sizeof(address.sun_path)) return -1;
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
      !private_stream::PeerIsSameUser(fd)) {
    ::close(fd);
    return -1;
  }
  return fd;
}

}  // namespace

core::ErrorReferenceSource &HostHistoryRecord::References() {
  static core::ErrorReferenceSource references(core::DrawWriterEpoch());
  return references;
}

HostHistoryRecord::HostHistoryRecord(const std::filesystem::path &manager_run_root, const std::string_view producer,
                                     core::ErrorDTO &error, const std::string_view whole_text,
                                     const std::span<const std::optional<core::ErrorDTO>> step_errors) {
  try {
    const auto reference = References().Next();
    // The record holds the error as it will leave, with its reference.
    core::ErrorDTO whole = error;
    core::SetReference(whole, reference);
    if (!whole_text.empty() && whole.external_text != nullptr) {
      whole.external_text->text = std::string(whole_text);
      whole.external_text->cut = false;
    }
    auto payload = Payload(producer, whole, reference, step_errors);
    auto json = content_identity::canonical_json(payload);
    // Each pass shortens the kept text by the overshoot (its JSON form is at
    // least as long as its bytes), so the loop ends within one pass.
    while (json.size() > history::kMaximumHistorianPayloadBytes && whole.external_text != nullptr &&
           !whole.external_text->text.empty()) {
      const auto over = json.size() - history::kMaximumHistorianPayloadBytes;
      auto &text = whole.external_text->text;
      const auto cut = link::CutToCeiling(text, text.size() > over ? text.size() - over : 0U);
      text = std::string(cut.text);
      whole.external_text->cut = true;
      payload = Payload(producer, whole, reference, step_errors);
      json = content_identity::canonical_json(payload);
    }
    Mint(manager_run_root, whole.code, std::move(payload));
    if (kept_) core::SetReference(error, reference);
  } catch (...) {
    kept_ = false;
  }
}

CanonicalValue HostHistoryRecord::Payload(const std::string_view producer, const core::ErrorDTO &error,
                                          const core::ErrorReference &reference,
                                          const std::span<const std::optional<core::ErrorDTO>> step_errors) {
  CanonicalValue::Object payload{{"code", CanonicalValue(error.code)},
                                 {"producer", CanonicalValue(std::string(producer))},
                                 {"error", core::ErrorCanonicalValue(error)},
                                 {"error_reference", CanonicalValue(core::ErrorReferenceText(reference))}};
  CanonicalValue::Array steps;
  for (std::size_t index = 0U; index < step_errors.size(); ++index)
    if (step_errors[index])
      steps.emplace_back(CanonicalValue::Object{{"index", CanonicalValue(static_cast<double>(index))},
                                                {"error", core::ErrorCanonicalValue(*step_errors[index])}});
  if (!steps.empty()) payload.emplace_back("step_errors", CanonicalValue(std::move(steps)));
  return CanonicalValue(std::move(payload));
}

void HostHistoryRecord::Mint(const std::filesystem::path &manager_run_root, const std::string_view code,
                             CanonicalValue payload) noexcept {
  try {
    const auto occurred_at_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    auto wall = history::HistoryWallText(std::chrono::system_clock::now());
    const auto json = content_identity::canonical_json(payload);
    const auto event_id = history::HistoryEventId(kComponent, code, "ERROR", occurred_at_ns, wall, json);
    request_ = content_identity::canonical_json(history::HistoryWritesRequest());
    event_ = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
        {"event", history::HistoryEventWireValue(event_id, std::string(kComponent), std::string(code), "ERROR",
                                                 occurred_at_ns, std::move(wall), std::move(payload))}}));
    fd_ = ConnectNow(manager_run_root);
    kept_ = fd_ >= 0;
  } catch (...) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    kept_ = false;
  }
}

HostHistoryRecord::~HostHistoryRecord() {
  if (fd_ >= 0) ::close(fd_);
}

void HostHistoryRecord::Write(const std::chrono::milliseconds deadline) noexcept {
  if (fd_ < 0) return;
  const private_stream::Deadline until = private_stream::FramingClock::now() + deadline;
  if (private_stream::SendMessage(fd_, -1, request_, history::kMaximumHistoryMessageBytes, until) ==
      private_stream::MessageSent::kSent)
    static_cast<void>(
        private_stream::SendMessage(fd_, -1, event_, history::kMaximumHistoryMessageBytes, until));
  ::close(fd_);
  fd_ = -1;
}

}  // namespace manyforge::roboplan_backend::host_detail
