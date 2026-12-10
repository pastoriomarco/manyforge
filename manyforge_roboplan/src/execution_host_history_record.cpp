#include "execution_host_history_record.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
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

/// The longest prefix of `text` within `limit` bytes that ends at a UTF-8
/// character boundary.
[[nodiscard]] std::string_view Utf8Prefix(const std::string_view text, const std::size_t limit) noexcept {
  if (text.size() <= limit) return text;
  std::size_t end = limit;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
  return text.substr(0U, end);
}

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

HostHistoryRecord::HostHistoryRecord(const std::filesystem::path &manager_run_root, const std::string_view code,
                                     const std::string_view producer, const std::string_view message) {
  try {
    const auto occurred_at_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    auto wall = history::HistoryWallText(std::chrono::system_clock::now());
    // The whole text up to the record ceiling: past it, cut by the overshoot
    // (its JSON form is at least as long as its bytes) and marked.
    std::string_view text = message;
    bool truncated = false;
    const auto payload = [&] {
      CanonicalValue::Object members{{"code", CanonicalValue(std::string(code))},
                                     {"message", CanonicalValue(std::string(text))},
                                     {"producer", CanonicalValue(std::string(producer))}};
      if (truncated) members.emplace_back("truncated", CanonicalValue(true));
      return CanonicalValue(std::move(members));
    };
    auto value = payload();
    auto json = content_identity::canonical_json(value);
    while (json.size() > history::kMaximumHistorianPayloadBytes && !text.empty()) {
      const auto over = json.size() - history::kMaximumHistorianPayloadBytes;
      text = Utf8Prefix(text, text.size() > over ? text.size() - over : 0U);
      truncated = true;
      value = payload();
      json = content_identity::canonical_json(value);
    }
    auto event_id = history::HistoryEventId(kComponent, code, "ERROR", occurred_at_ns, wall, json);
    request_ = content_identity::canonical_json(history::HistoryWritesRequest());
    event_ = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
        {"event", history::HistoryEventWireValue(event_id, std::string(kComponent), std::string(code), "ERROR",
                                                 occurred_at_ns, std::move(wall), std::move(value))}}));
    fd_ = ConnectNow(manager_run_root);
    if (fd_ >= 0) event_id_ = std::move(event_id);
  } catch (...) {
    // Allocation or an invalid text: the failure is sent without an id.
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    event_id_.clear();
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
