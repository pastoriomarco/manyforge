// History in the Manager and Headless's link to it; see history_link.hpp.

#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/history_records.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <optional>
#include <cstring>
#include <ctime>
#include <exception>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

/// The remote writers that report losses, by component.
constexpr std::string_view kHeadlessLossWriter = "manyforge.headless";
constexpr std::string_view kExecutionHostLossWriter = "manyforge.execution_host";

[[noreturn]] void WireInvalid(const std::string &path) {
  throw EventHistorianError(
      core::ProblemError(path, core::ProblemKind::mismatch)
          .AsError("historian_wire_invalid"));
}

const CanonicalValue &Member(const CanonicalValue &object, const std::string_view name) {
  const auto *member = object.is_object() ? object.find_object_member(name) : nullptr;
  if (member == nullptr) WireInvalid(std::string(name));
  return *member;
}

const std::string &Text(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_string()) WireInvalid(std::string(name));
  return member.as_string();
}

CanonicalValue OptionalText(const std::optional<std::string> &value) {
  return value.has_value() ? CanonicalValue(*value) : CanonicalValue(nullptr);
}

std::optional<std::string> OptionalTextOf(const CanonicalValue &object,
                                          const std::string_view name) {
  const auto &member = Member(object, name);
  if (member.is_null()) return std::nullopt;
  if (!member.is_string()) WireInvalid(std::string(name));
  return member.as_string();
}

template <typename Integer> CanonicalValue IntegerText(const Integer value) {
  return CanonicalValue(std::to_string(value));
}

template <typename Integer>
Integer IntegerOf(const CanonicalValue &object, const std::string_view name) {
  const auto &text = Text(object, name);
  Integer value{};
  const auto end = text.data() + text.size();
  const auto [at, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc() || at != end || text.empty())
    WireInvalid(std::string(name));
  return value;
}

template <typename Integer>
CanonicalValue OptionalInteger(const std::optional<Integer> &value) {
  return value.has_value() ? IntegerText(*value) : CanonicalValue(nullptr);
}

template <typename Integer>
std::optional<Integer> OptionalIntegerOf(const CanonicalValue &object,
                                         const std::string_view name) {
  if (Member(object, name).is_null()) return std::nullopt;
  return IntegerOf<Integer>(object, name);
}

CanonicalValue Texts(const std::set<std::string> &values) {
  Array array;
  for (const auto &value : values) array.emplace_back(value);
  return CanonicalValue(std::move(array));
}

std::set<std::string> TextsOf(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_array()) WireInvalid(std::string(name));
  std::set<std::string> values;
  for (const auto &item : member.as_array()) {
    if (!item.is_string()) WireInvalid(std::string(name) + "[]");
    values.insert(item.as_string());
  }
  return values;
}

std::size_t SizeOf(const CanonicalValue &object, const std::string_view name) {
  const auto &member = Member(object, name);
  if (!member.is_number() || member.as_number() < 0.0 ||
      member.as_number() > 9007199254740991.0 ||
      member.as_number() != static_cast<double>(static_cast<std::size_t>(member.as_number())))
    WireInvalid(std::string(name));
  return static_cast<std::size_t>(member.as_number());
}

std::string Encode(const CanonicalValue &value) {
  return content_identity::canonical_json(value);
}

CanonicalValue Decode(const std::string &bytes) {
  return content_identity::parse_canonical_json(
      bytes, content_identity::CanonicalJsonParseLimits{
                 kMaximumHistoryMessageBytes,
                 content_identity::kMaximumCanonicalJsonDepth,
                 content_identity::kMaximumCanonicalJsonNodes});
}

bool SendValue(const int fd, const CanonicalValue &value) {
  const auto bytes = Encode(value);
  if (bytes.size() > kMaximumHistoryMessageBytes) return false;
  return private_stream::SendMessage(fd, -1, bytes, kMaximumHistoryMessageBytes,
                                     std::nullopt) == private_stream::MessageSent::kSent;
}

/// One whole message, or nullopt when the peer ended, the message was over
/// the bound or the read failed (or `wake` was written).
std::optional<std::string> ReceiveMessage(const int fd, const int wake = -1) {
  std::string bytes;
  bool over = false;
  if (private_stream::ReadMessage(fd, wake, bytes, kMaximumHistoryMessageBytes, over,
                                  std::nullopt) != private_stream::PacketRead::kLast ||
      over)
    return std::nullopt;
  return bytes;
}

CanonicalValue Request(const std::string_view command, Object members) {
  members.emplace_back("api_version", CanonicalValue(std::string(kHistoryCommandApiVersion)));
  members.emplace_back("command", CanonicalValue(std::string(command)));
  return CanonicalValue(std::move(members));
}

CanonicalValue Reply(CanonicalValue value) {
  return CanonicalValue(Object{
      {"api_version", CanonicalValue(std::string(kHistoryCommandResponseApiVersion))},
      {"ok", CanonicalValue(true)},
      {"value", std::move(value)}});
}

CanonicalValue Refusal(core::ErrorDTO error) {
  return CanonicalValue(Object{
      {"api_version", CanonicalValue(std::string(kHistoryCommandResponseApiVersion))},
      {"error", core::ErrorCanonicalValue(error)},
      {"ok", CanonicalValue(false)}});
}

/// A History answer past one message's bound (`peer_response` arm): where
/// and what was too large (OD-516 (3.1)).
[[nodiscard]] core::ErrorDTO ReplyOversized(const std::string_view label) {
  const std::string what(label);
  link::ErrorDetailsPeerResponseT details;
  details.label = what;
  details.problem = std::make_unique<core::ValidationProblem>(
      core::ProblemError::Problem(what, core::ProblemKind::too_large));
  return core::MakeError("headless_projection_response_oversized", std::move(details));
}

/// A reply over one message (a page of many records): its value with its
/// largest list emptied, then that list in pages of at most one message
/// each, each sent when the client asks for it (`next`) on the same
/// connection; Headless puts the value together again. A reply that is not
/// a page of records (no list) is refused oversized.
void SendPaged(const int client, const CanonicalValue &reply) {
  const auto &value = *reply.find_object_member("value");
  const CanonicalValue::Array *largest = nullptr;
  std::string member;
  if (value.is_object())
    for (const auto &[name, item] : value.as_object())
      if (item.is_array() &&
          (largest == nullptr || item.as_array().size() > largest->size())) {
        largest = &item.as_array();
        member = name;
      }
  if (largest == nullptr) {
    static_cast<void>(SendValue(client, Refusal(ReplyOversized("history_reply"))));
    return;
  }
  Object header;
  for (const auto &[name, item] : value.as_object())
    header.emplace_back(name, name == member ? CanonicalValue(Array{}) : item);
  if (!SendValue(client, CanonicalValue(Object{
          {"api_version", CanonicalValue(std::string(kHistoryCommandResponseApiVersion))},
          {"ok", CanonicalValue(true)},
          {"pages", CanonicalValue(member)},
          {"value", CanonicalValue(std::move(header))}})))
    return;
  // One page at a time, each within one message (1 MiB left for its envelope).
  constexpr std::size_t kPageBytes = kMaximumHistoryMessageBytes - 1024U * 1024U;
  std::size_t next = 0U;
  do {
    const auto request = ReceiveMessage(client);
    if (!request.has_value()) return;  // The client went away.
    Array page;
    std::size_t bytes = 0U;
    while (next < largest->size()) {
      const auto size = Encode((*largest)[next]).size() + 1U;
      if (!page.empty() && bytes + size > kPageBytes) break;
      page.push_back((*largest)[next]);
      bytes += size;
      ++next;
    }
    if (!SendValue(client, CanonicalValue(Object{
            {"api_version", CanonicalValue(std::string(kHistoryCommandResponseApiVersion))},
            {"items", CanonicalValue(std::move(page))},
            {"last", CanonicalValue(next >= largest->size())},
            {"ok", CanonicalValue(true)}})))
      return;
  } while (next < largest->size());
}

[[noreturn]] void Unavailable(const std::string &path,
                             std::string external_text = {}) {
  throw EventHistorianError(
      core::ProblemError(path, core::ProblemKind::unavailable,
                         std::move(external_text))
          .AsError("historian_owner_unavailable"));
}

/// Connects to `manager-history.sock` in `root` (same user only).
int Connect(const std::filesystem::path &root) {
  const auto path = (root / std::string(kManagerHistorySocketName)).string();
  sockaddr_un address{};
  if (path.size() >= sizeof(address.sun_path)) Unavailable("history.socket");
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) Unavailable("history.socket", std::strerror(errno));
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
      !private_stream::PeerIsSameUser(fd)) {
    const int error = errno;
    ::close(fd);
    Unavailable("history.socket.connect", std::strerror(error));
  }
  return fd;
}

}  // namespace

// --- Wire values ----------------------------------------------------------------

CanonicalValue HistoryEventWire(const HistorianEvent &event) {
  auto wire = private_stream::history::HistoryEventWireValue(
      event.event_id, event.component, event.event_type, event.severity, event.occurred_at_ns,
      event.occurred_at_utc_ns, event.payload);
  if (event.operation_sequence == 0U) return wire;
  // OD-589 (c): an operation record carries its journal source position and
  // its predecessor's (never packet counters), so the Manager's writer
  // advances W only on a matching predecessor.
  Object members = wire.as_object();
  members.emplace_back("operation_sequence", IntegerText(event.operation_sequence));
  members.emplace_back("previous_operation_sequence",
                       IntegerText(event.previous_operation_sequence));
  return CanonicalValue(std::move(members));
}

HistorianEvent HistoryEventFromWire(const CanonicalValue &value) {
  const auto &payload = Member(value, "payload");
  // M13: the payload is encoded once here, where the event is made again.
  HistorianEvent event{Text(value, "event_id"),
                       Text(value, "component"),
                       Text(value, "event_type"),
                       Text(value, "severity"),
                       IntegerOf<std::int64_t>(value, "occurred_at_ns"),
                       OptionalIntegerOf<std::int64_t>(value, "occurred_at_utc_ns"),
                       payload,
                       content_identity::canonical_json(payload)};
  // Both or neither; preserved as sent (never synthesised across a gap).
  const bool operation = value.find_object_member("operation_sequence") != nullptr;
  if (operation != (value.find_object_member("previous_operation_sequence") != nullptr))
    WireInvalid("previous_operation_sequence");
  if (operation) {
    event.operation_sequence = IntegerOf<std::uint64_t>(value, "operation_sequence");
    event.previous_operation_sequence =
        IntegerOf<std::uint64_t>(value, "previous_operation_sequence");
    if (event.operation_sequence == 0U ||
        event.previous_operation_sequence >= event.operation_sequence)
      WireInvalid("operation_sequence");
  }
  return event;
}

CanonicalValue HistoryQueryWire(const HistorianQuery &query) {
  Object correlations;
  for (const auto &[name, value] : query.correlations)
    correlations.emplace_back(name, CanonicalValue(value));
  return CanonicalValue(Object{
      {"after_sequence", OptionalInteger(query.after_sequence)},
      {"alarm_phase", OptionalText(query.alarm_phase)},
      {"application_start_id", OptionalText(query.application_start_id)},
      {"before_sequence", OptionalInteger(query.before_sequence)},
      {"capture_id", OptionalInteger(query.capture_id)},
      {"clock_owner", OptionalText(query.clock_owner)},
      {"components", Texts(query.components)},
      {"correlations", CanonicalValue(std::move(correlations))},
      {"end_ns", OptionalInteger(query.end_ns)},
      {"end_utc_ns", OptionalInteger(query.end_utc_ns)},
      {"event_types", Texts(query.event_types)},
      {"limit", CanonicalValue(static_cast<double>(query.limit))},
      {"retention_class", OptionalText(query.retention_class)},
      {"search", CanonicalValue(query.search)},
      {"severities", Texts(query.severities)},
      {"start_ns", OptionalInteger(query.start_ns)},
      {"start_utc_ns", OptionalInteger(query.start_utc_ns)}});
}

HistorianQuery HistoryQueryFromWire(const CanonicalValue &value) {
  HistorianQuery query;
  query.start_ns = OptionalIntegerOf<std::int64_t>(value, "start_ns");
  query.end_ns = OptionalIntegerOf<std::int64_t>(value, "end_ns");
  query.components = TextsOf(value, "components");
  query.event_types = TextsOf(value, "event_types");
  query.before_sequence = OptionalIntegerOf<std::uint64_t>(value, "before_sequence");
  query.after_sequence = OptionalIntegerOf<std::uint64_t>(value, "after_sequence");
  query.limit = SizeOf(value, "limit");
  query.start_utc_ns = OptionalIntegerOf<std::int64_t>(value, "start_utc_ns");
  query.end_utc_ns = OptionalIntegerOf<std::int64_t>(value, "end_utc_ns");
  query.severities = TextsOf(value, "severities");
  const auto &correlations = Member(value, "correlations");
  if (!correlations.is_object()) WireInvalid("correlations");
  for (const auto &[name, item] : correlations.as_object()) {
    if (!item.is_string()) WireInvalid("correlations[]");
    query.correlations.emplace(name, item.as_string());
  }
  query.alarm_phase = OptionalTextOf(value, "alarm_phase");
  query.search = Text(value, "search");
  query.clock_owner = OptionalTextOf(value, "clock_owner");
  query.capture_id = OptionalIntegerOf<std::uint64_t>(value, "capture_id");
  query.application_start_id = OptionalTextOf(value, "application_start_id");
  query.retention_class = OptionalTextOf(value, "retention_class");
  return query;
}

CanonicalValue HistoryStoredEventWire(const HistorianStoredEvent &stored) {
  return CanonicalValue(Object{
      {"application_start_id", CanonicalValue(stored.application_start_id)},
      {"chain_digest", CanonicalValue(stored.chain_digest)},
      {"chain_previous", CanonicalValue(stored.chain_previous)},
      {"clock_owner", OptionalText(stored.clock_owner)},
      {"event", HistoryEventWire(stored.event)},
      {"sequence", IntegerText(stored.sequence)},
      {"wall_clock_regressed", CanonicalValue(stored.wall_clock_regressed)}});
}

HistorianStoredEvent HistoryStoredEventFromWire(const CanonicalValue &value) {
  const auto &regressed = Member(value, "wall_clock_regressed");
  if (!regressed.is_bool()) WireInvalid("wall_clock_regressed");
  return HistorianStoredEvent{IntegerOf<std::uint64_t>(value, "sequence"),
                              HistoryEventFromWire(Member(value, "event")),
                              OptionalTextOf(value, "clock_owner"),
                              regressed.as_bool(),
                              Text(value, "application_start_id"),
                              Text(value, "chain_previous"),
                              Text(value, "chain_digest")};
}

CanonicalValue HistoryPageWire(const HistorianPage &page) {
  Array events;
  for (const auto &stored : page.events) events.push_back(HistoryStoredEventWire(stored));
  return CanonicalValue(Object{
      {"capture", page.capture},
      {"events", CanonicalValue(std::move(events))},
      {"gap", page.gap ? CanonicalValue("history_cursor_expired") : CanonicalValue(nullptr)},
      {"next_after_sequence", OptionalInteger(page.next_after_sequence)},
      {"next_before_sequence", OptionalInteger(page.next_before_sequence)},
      {"oldest_kept_sequence", OptionalInteger(page.oldest_kept_sequence)},
      {"retention", page.retention},
      {"truncated", CanonicalValue(page.truncated)}});
}

HistorianPage HistoryPageFromWire(const CanonicalValue &value) {
  const auto &events = Member(value, "events");
  const auto &truncated = Member(value, "truncated");
  if (!events.is_array() || !truncated.is_bool()) WireInvalid("page");
  HistorianPage page{{}, truncated.as_bool(),
                     OptionalIntegerOf<std::uint64_t>(value, "next_before_sequence"),
                     Member(value, "retention"), Member(value, "capture"),
                     OptionalIntegerOf<std::uint64_t>(value, "oldest_kept_sequence"),
                     OptionalIntegerOf<std::uint64_t>(value, "next_after_sequence"),
                     std::nullopt};
  if (const auto gap = OptionalTextOf(value, "gap")) {
    if (*gap != "history_cursor_expired") WireInvalid("gap");
    page.gap = HistorianPageGap::kHistoryCursorExpired;
  }
  for (const auto &stored : events.as_array())
    page.events.push_back(HistoryStoredEventFromWire(stored));
  return page;
}

// --- RemoteEventHistoryStore ----------------------------------------------------

RemoteEventHistoryStore::RemoteEventHistoryStore(std::filesystem::path manager_run_root,
                                                 const std::uint64_t writer_epoch)
    : root_(std::move(manager_run_root)), writer_epoch_(writer_epoch) {}

RemoteEventHistoryStore::~RemoteEventHistoryStore() { Close(); }

CanonicalValue RemoteEventHistoryStore::Call(const std::string_view command,
                                             Object members) {
  const int fd = Connect(root_);
  struct Closer {
    int fd;
    ~Closer() { ::close(fd); }
  } const closer{fd};
  const auto receive = [&] {
    const auto reply = ReceiveMessage(fd);
    if (!reply.has_value()) Unavailable("history.reply");
    try {
      return Decode(*reply);
    } catch (const std::exception &) {
      // The strict decoder's own problem is not text of outside ManyForge.
      WireInvalid("reply");
    }
  };
  if (!SendValue(fd, Request(command, std::move(members))))
    Unavailable("history.request");
  const auto value = receive();
  const auto &ok = Member(value, "ok");
  if (!ok.is_bool()) WireInvalid("ok");
  if (!ok.as_bool()) {
    // The owner's typed refusal, kept whole (its producer included).
    std::optional<core::ErrorDTO> refusal;
    try {
      refusal = core::ErrorFromCanonicalValue(Member(value, "error"));
    } catch (const std::exception &) {
      WireInvalid("error");
    }
    throw EventHistorianError(std::move(*refusal));
  }
  const auto *pages = value.find_object_member("pages");
  if (pages == nullptr) return Member(value, "value");
  // A reply in pages: asked for one by one and put together, within the
  // bound Headless's native reads keep (64 MiB).
  if (!pages->is_string()) WireInvalid("pages");
  Array items;
  std::size_t bytes = 0U;
  for (;;) {
    if (!SendValue(fd, Request("next", {})))
      Unavailable("history.request");
    const auto page = receive();
    const auto &list = Member(page, "items");
    const auto &last = Member(page, "last");
    if (!list.is_array() || !last.is_bool()) WireInvalid("page");
    for (const auto &item : list.as_array()) {
      bytes += Encode(item).size() + 1U;
      if (bytes > kMaximumHistoryAssembledBytes)
        throw EventHistorianError(ReplyOversized("history_reply"));
      items.push_back(item);
    }
    if (last.as_bool()) break;
  }
  Object assembled;
  for (const auto &[name, item] : Member(value, "value").as_object())
    assembled.emplace_back(name, name == pages->as_string() ? CanonicalValue(items) : item);
  return CanonicalValue(std::move(assembled));
}

IEventHistoryStore::AppendStatus
RemoteEventHistoryStore::Append(const HistorianEvent &event) {
  const auto value = Call("append", Object{{"event", HistoryEventWire(event)}});
  return Text(value, "status") == "duplicate" ? AppendStatus::kDuplicate
                                               : AppendStatus::kStored;
}

std::optional<std::uint64_t> RemoteEventHistoryStore::OpenOperationWrites(
    const std::string &application_start_id) {
  application_start_id_ = application_start_id;
  if (writes_fd_ >= 0) ::close(writes_fd_);
  writes_fd_ = -1;
  writes_fd_ = Connect(root_);
  if (!SendValue(writes_fd_,
                 Request("writes", {{"application_start_id", CanonicalValue(application_start_id)}})))
    Unavailable("history.writes");
  // The Manager answers the open at once (no wait for outstanding writes).
  const auto reply = ReceiveMessage(writes_fd_);
  if (!reply.has_value()) Unavailable("history.writes");
  CanonicalValue value;
  try {
    value = Decode(*reply);
  } catch (const std::exception &) {
    WireInvalid("reply");
  }
  const auto &ok = Member(value, "ok");
  if (!ok.is_bool()) WireInvalid("ok");
  if (!ok.as_bool()) {
    std::optional<core::ErrorDTO> refusal;
    try {
      refusal = core::ErrorFromCanonicalValue(Member(value, "error"));
    } catch (const std::exception &) {
      WireInvalid("error");
    }
    throw EventHistorianError(std::move(*refusal));
  }
  return IntegerOf<std::uint64_t>(Member(value, "value"), "committed_operation_sequence");
}

std::optional<std::uint64_t> RemoteEventHistoryStore::ServiceOwnerReplies() {
  std::optional<std::uint64_t> latest;
  while (writes_fd_ >= 0) {
    std::string bytes;
    bool over = false;
    const auto read = private_stream::ReadMessage(writes_fd_, -1, bytes, kMaximumHistoryMessageBytes,
                                                  over, std::chrono::steady_clock::now());
    if (read == private_stream::PacketRead::kTimedOut) break;
    if (read != private_stream::PacketRead::kLast || over) {
      // The connection is lost: the next batch reopens it (and is answered
      // with W again).
      ::close(writes_fd_);
      writes_fd_ = -1;
      break;
    }
    const auto value = Decode(bytes);
    const auto &ok = Member(value, "ok");
    if (!ok.is_bool() || !ok.as_bool()) WireInvalid("ok");
    const auto written =
        IntegerOf<std::uint64_t>(Member(value, "value"), "committed_operation_sequence");
    latest = std::max(latest.value_or(0U), written);
  }
  return latest;
}

bool RemoteEventHistoryStore::SendWrite(const CanonicalValue &message) {
  if (writes_fd_ < 0) {
    writes_fd_ = Connect(root_);
    Object open;
    if (!application_start_id_.empty())
      open.emplace_back("application_start_id", CanonicalValue(application_start_id_));
    if (!SendValue(writes_fd_, Request("writes", std::move(open)))) {
      ::close(writes_fd_);
      writes_fd_ = -1;
      return false;
    }
  }
  if (SendValue(writes_fd_, message)) return true;
  ::close(writes_fd_);
  writes_fd_ = -1;
  return false;
}

IEventHistoryStore::AppendBatchResult
RemoteEventHistoryStore::AppendBatch(const std::span<const HistorianEvent> events) {
  AppendBatchResult result;
  try {
    for (const auto &event : events) {
      if (!SendWrite(CanonicalValue(Object{{"event", HistoryEventWire(event)}})))
        Unavailable("history.writes");
      // Sent is not written (OD-589): the Manager's W answers say that.
      result.statuses.push_back(AppendStatus::kForwarded);
    }
  } catch (...) {
    result.failure = std::current_exception();
  }
  return result;
}

void RemoteEventHistoryStore::ObserveDeliveryLoss(const std::uint64_t cumulative_losses) {
  try {
    // Lost with the connection: the next count carries it.
    static_cast<void>(SendWrite(CanonicalValue(
        Object{{"loss", IntegerText(cumulative_losses)},
               {"writer", CanonicalValue(std::string(kHeadlessLossWriter))},
               {"writer_epoch", IntegerText(writer_epoch_)}})));
  } catch (...) {
  }
}

void RemoteEventHistoryStore::ObserveOperationLoss(const std::uint64_t position,
                                                   const core::ErrorDTO &cause) {
  static_cast<void>(SendWrite(CanonicalValue(Object{
      {"operation_loss", CanonicalValue(Object{{"error", core::ErrorCanonicalValue(cause)},
                                               {"position", IntegerText(position)}})}})));
}

HistorianPage RemoteEventHistoryStore::Query(const HistorianQuery &query) {
  return HistoryPageFromWire(Call("query", Object{{"query", HistoryQueryWire(query)}}));
}

std::optional<HistorianStoredEvent>
RemoteEventHistoryStore::Read(const std::uint64_t sequence) {
  const auto value = Call("read", Object{{"sequence", IntegerText(sequence)}});
  const auto &event = Member(value, "event");
  if (event.is_null()) return std::nullopt;
  return HistoryStoredEventFromWire(event);
}

std::optional<HistorianStoredEvent>
RemoteEventHistoryStore::ReadEvent(const std::string &event_id) {
  const auto value = Call("read_event", Object{{"event_id", CanonicalValue(event_id)}});
  const auto &event = Member(value, "event");
  if (event.is_null()) return std::nullopt;
  return HistoryStoredEventFromWire(event);
}

std::optional<HistorianStoredEvent> RemoteEventHistoryStore::ReadNewestKeyed(
    const std::string &kind, const std::string &value, const std::string &event_type) {
  const auto answer = Call("read_newest_keyed", Object{{"event_type", CanonicalValue(event_type)},
                                                       {"kind", CanonicalValue(kind)},
                                                       {"value", CanonicalValue(value)}});
  const auto &event = Member(answer, "event");
  if (event.is_null()) return std::nullopt;
  return HistoryStoredEventFromWire(event);
}

CanonicalValue RemoteEventHistoryStore::Captures(
    const std::optional<std::uint64_t> before_capture_id, const std::size_t limit) {
  return Call("captures", Object{{"before_capture_id", OptionalInteger(before_capture_id)},
                                 {"limit", CanonicalValue(static_cast<double>(limit))}});
}

CanonicalValue RemoteEventHistoryStore::QuerySummaries(const HistorianQuery &query) {
  return Call("query_summaries", Object{{"query", HistoryQueryWire(query)}});
}

HistorianPage RemoteEventHistoryStore::QueryExport(const HistorianQuery &query) {
  return HistoryPageFromWire(
      Call("query_export", Object{{"query", HistoryQueryWire(query)}}));
}

CanonicalValue RemoteEventHistoryStore::Discover(
    const std::string &kind, const std::string &after, const std::size_t limit,
    const std::optional<std::string> &application_start_id) {
  return Call("discover",
              Object{{"after", CanonicalValue(after)},
                     {"application_start_id", OptionalText(application_start_id)},
                     {"kind", CanonicalValue(kind)},
                     {"limit", CanonicalValue(static_cast<double>(limit))}});
}

void RemoteEventHistoryStore::Close() {
  if (writes_fd_ >= 0) ::close(writes_fd_);
  writes_fd_ = -1;
}

CanonicalValue RemoteEventHistoryStore::CommitModelAttempt(CanonicalValue record) {
  return Call("commit_model_attempt", Object{{"record", std::move(record)}});
}

std::optional<CanonicalValue> RemoteEventHistoryStore::OwnerHealth() {
  auto health = Call("health", {});
  const auto *available = health.find_object_member("available");
  if (available != nullptr && available->is_bool())
    owner_losing_.store(!available->as_bool());
  return health;
}

std::optional<CanonicalValue> RemoteEventHistoryStore::OwnerDiskSignals() {
  auto signals = Call("disk_signals", {});
  const auto *losing = signals.find_object_member("losing");
  if (losing != nullptr && losing->is_bool()) owner_losing_.store(losing->as_bool());
  // The disk check's reading keeps its shape: {queue_full, storage_full}.
  Object reading;
  for (const auto &[name, value] : signals.as_object())
    if (name != "losing") reading.emplace_back(name, value);
  return CanonicalValue(std::move(reading));
}

// --- HistoryServer ---------------------------------------------------------------

HistoryServer::HistoryServer(const int listening,
                             std::shared_ptr<SqliteEventHistoryStore> store,
                             AsyncEventHistorian &historian,
                             std::string application_start_id)
    : listening_(listening), store_(std::move(store)), historian_(historian),
      application_start_id_(std::move(application_start_id)),
      stop_fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)),
      time_fd_(::timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK)) {
  const auto unavailable = [](const char *path) {
    const core::ProblemError problem(path, core::ProblemKind::unavailable,
                                     std::strerror(errno));
    return EventHistorianError(problem.AsError("historian_internal_failure"));
  };
  try {
    if (stop_fd_ < 0) throw unavailable("history.stop_event");
    if (time_fd_ < 0) throw unavailable("history.time_timer");
    // G slice 2: a time-set timer that cannot be set fails the start closed.
    if (!ArmTimeTimer()) throw unavailable("history.time_timer");
    // M14: each worker's own read connection and its writes wake, made here
    // (configuration).
    for (auto &worker : workers_) {
      worker.reader = store_->OpenReader();
      worker.writes_wake = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
      if (worker.writes_wake < 0) throw unavailable("history.writes_wake");
    }
  } catch (...) {
    for (auto &worker : workers_)
      if (worker.writes_wake >= 0) ::close(worker.writes_wake);
    if (stop_fd_ >= 0) ::close(stop_fd_);
    if (time_fd_ >= 0) ::close(time_fd_);
    throw;
  }
}

HistoryServer::~HistoryServer() {
  Close();
  for (auto &worker : workers_)
    if (worker.writes_wake >= 0) ::close(worker.writes_wake);
  ::close(stop_fd_);
  ::close(time_fd_);
}

void HistoryServer::WakeWriters() noexcept {
  const std::uint64_t one = 1U;
  // A full counter (EAGAIN) still reads as raised; an idle worker's raise
  // is drained when it next serves a writes connection.
  for (auto &worker : workers_)
    [[maybe_unused]] const auto written = ::write(worker.writes_wake, &one, sizeof(one));
}

namespace {
std::int64_t ClockNs(const clockid_t clock) noexcept {
  timespec now{};
  ::clock_gettime(clock, &now);
  return static_cast<std::int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
}
} // namespace

SystemTimeChange ComputeSystemTimeChange(const std::int64_t known_offset_ns,
                                         const std::int64_t monotonic_ns,
                                         const std::int64_t realtime_ns) noexcept {
  const auto before = monotonic_ns + known_offset_ns;
  return {monotonic_ns, before, realtime_ns, realtime_ns - before};
}

HistorianEvent SystemTimeChangedEvent(const SystemTimeChange &change) {
  const auto time = HostHistorianRecordTime();
  return MakeHistorianEvent(
      "manyforge.manager", "system_time_changed", "WARN", time.occurred_at_ns, time.occurred_at_utc_ns,
      CanonicalValue(Object{
          {"schema_version", CanonicalValue("manyforge.system_time_changed.v1")},
          {"monotonic_ns", CanonicalValue(std::to_string(change.monotonic_ns))},
          {"utc_before_ns", CanonicalValue(std::to_string(change.utc_before_ns))},
          {"utc_after_ns", CanonicalValue(std::to_string(change.utc_after_ns))},
          {"offset_change_ns", CanonicalValue(std::to_string(change.offset_change_ns))},
      }));
}

std::optional<core::ErrorDTO> IncompleteFinalRecording(IEventHistoryStore &store,
                                                       const std::uint64_t after_sequence) {
  constexpr std::string_view kKey = "signal_recording_id";
  // The headers committed after the mark, newest first, a page at a time.
  HistorianQuery headers;
  headers.event_types = {"signal_recording_saved"};
  headers.limit = 64U;
  for (;;) {
    const auto page = store.Query(headers);
    for (const auto &stored : page.events) {
      if (stored.sequence <= after_sequence) return std::nullopt;
      const auto &payload = stored.event.payload;
      const auto *id = payload.find_object_member(kKey);
      const auto *digests = payload.find_object_member("segment_digests");
      const auto incomplete = [&](std::string actual) {
        return core::ProblemError("signal_recording.segments", core::ProblemKind::incomplete)
            .WithActual(std::move(actual))
            .AsError("historian_store_failure");
      };
      if (id == nullptr || !id->is_string() || digests == nullptr || !digests->is_array())
        return incomplete(stored.event.event_id);
      const auto expected = digests->as_array().size();
      // Its committed segments (one more than expected is enough to tell).
      HistorianQuery segments;
      segments.event_types = {"signal_recording_segment"};
      segments.correlations = {{std::string(kKey), id->as_string()}};
      segments.limit = std::min(expected + 1U, kMaximumHistorianPageSize);
      const auto committed = store.Query(segments).events.size();
      if (committed != expected)
        return incomplete(id->as_string() + ": " + std::to_string(committed) + " of " +
                          std::to_string(expected) + " segments");
    }
    if (!page.truncated || !page.next_before_sequence.has_value()) return std::nullopt;
    headers.before_sequence = page.next_before_sequence;
  }
}

bool RecordTimeTimerRead(const int read_errno, const std::int64_t known_offset_ns,
                         AsyncEventHistorian &historian) noexcept {
  if (read_errno != ECANCELED) return false;
  const auto monotonic = ClockNs(CLOCK_MONOTONIC);
  const auto realtime = ClockNs(CLOCK_REALTIME);
  try {
    return historian.TryEnqueue(
        SystemTimeChangedEvent(ComputeSystemTimeChange(known_offset_ns, monotonic, realtime)));
  } catch (...) {
    // Allocation or a closed History: the record is lost, as any other.
    return false;
  }
}

bool HistoryServer::ArmTimeTimer() noexcept {
  static_assert(sizeof(time_t) == 8U, "the far expiry needs a 64-bit time_t");
  // Absolute, at the end of the 64-bit clock: it never expires (no 2038
  // wrap); a set of the clock cancels it.
  itimerspec far{};
  far.it_value.tv_sec = std::numeric_limits<time_t>::max();
  if (::timerfd_settime(time_fd_, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &far,
                        nullptr) != 0)
    return false;
  // Armed first, then the offset every later set is measured against, read
  // back to back: a set from here on cancels the armed timer, none is missed.
  const auto monotonic = ClockNs(CLOCK_MONOTONIC);
  const auto realtime = ClockNs(CLOCK_REALTIME);
  known_offset_ns_ = realtime - monotonic;
  return true;
}

bool HistoryServer::OnTimerReady() noexcept {
  std::uint64_t expirations = 0U;
  const auto result = ::read(time_fd_, &expirations, sizeof(expirations));
  static_cast<void>(RecordTimeTimerRead(result < 0 ? errno : 0, known_offset_ns_, historian_));
  // Re-armed for the next set (also after any other wake).
  return ArmTimeTimer();
}

void HistoryServer::Start() {
  for (auto &worker : workers_)
    worker.thread = std::jthread(
        [this, &worker](const std::stop_token stop) { Work(stop, worker); });
  acceptor_ = std::jthread([this](const std::stop_token stop) { Accept(stop); });
}

void HistoryServer::Close() noexcept {
  if (closed_.exchange(true)) return;
  const std::uint64_t one = 1U;
  [[maybe_unused]] const auto written = ::write(stop_fd_, &one, sizeof(one));
  if (acceptor_.joinable()) acceptor_.join();
  {
    // Ends a waiting read (the kept writes connection, a request arriving);
    // one non-waiting call per connection under the leaf lock, so a
    // descriptor is never shut down after its worker closed it.
    const std::lock_guard lock(mutex_);
    for (auto &worker : workers_) {
      // A writes connection drains what is readable first (OD-589: an
      // exited writer's last records), then ends on `closed_`.
      if (worker.serving >= 0 && !worker.writes) ::shutdown(worker.serving, SHUT_RDWR);
      if (worker.handed >= 0) ::shutdown(worker.handed, SHUT_RDWR);
    }
  }
  WakeWriters();
  for (auto &worker : workers_) {
    if (!worker.thread.joinable()) continue;
    worker.thread.request_stop();
    worker.thread.join();
    // A connection handed over but never taken.
    if (worker.handed >= 0) ::close(worker.handed);
    worker.handed = -1;
  }
}

void HistoryServer::Work(const std::stop_token &stop, Worker &worker) noexcept {
  while (true) {
    int client = -1;
    {
      std::unique_lock lock(mutex_);
      if (!worker.wake.wait(lock, stop, [&] { return worker.handed >= 0; })) return;
      client = std::exchange(worker.handed, -1);
      worker.serving = client;
    }
    Serve(client, worker);
    {
      const std::lock_guard lock(mutex_);
      worker.serving = -1;
      worker.writes = false;
    }
    ::close(client);
  }
}

void HistoryServer::Accept(const std::stop_token &stop) noexcept {
  // The time-set timer is watched while it can be set again (a timer that
  // cannot be re-armed would read ready forever: a busy loop).
  int time_watch = time_fd_;
  while (!stop.stop_requested() && !closed_.load()) {
    pollfd ready[3]{{listening_, POLLIN, 0}, {stop_fd_, POLLIN, 0}, {time_watch, POLLIN, 0}};
    const int count = ::poll(ready, 3, -1);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || (ready[1].revents & POLLIN) != 0) return;
    if ((ready[2].revents & POLLIN) != 0 && !OnTimerReady()) time_watch = -1;
    if ((ready[0].revents & POLLIN) == 0) continue;
    // Counted before it leaves the backlog (RecordWritersDrained); its
    // worker ends the intake once its command is read.
    intake_.fetch_add(1U);
    const int client = ::accept4(listening_, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) {
      EndIntake();
      continue;
    }
    const auto connection = ++accepted_;
    if (!private_stream::PeerIsSameUser(client)) {
      ::close(client);
      EndIntake();
      continue;
    }
    Worker *idle = nullptr;
    {
      const std::lock_guard lock(mutex_);
      for (auto &worker : workers_)
        if (worker.handed < 0 && worker.serving < 0) {
          idle = &worker;
          idle->handed = client;
          idle->connection = connection;
          break;
        }
    }
    if (idle != nullptr) {
      idle->wake.notify_one();
      continue;
    }
    // Answered at once, never queued behind the others.
    try {
      static_cast<void>(SendValue(
          client, Refusal(core::ProblemError("history.connections",
                                             core::ProblemKind::not_allowed)
                              .AsError("historian_owner_busy"))));
    } catch (const std::exception &) {
    }
    CountRefusedWrites(client, connection);
    ::close(client);
    EndIntake();
  }
}

void HistoryServer::CountRefusedWrites(const int client,
                                       const std::uint64_t connection) noexcept {
  // From here on the writer's sends fail; what it sent before stays readable
  // and ends with an end of file, so no read waits and each record is counted
  // by exactly one side.
  if (::shutdown(client, SHUT_RD) != 0) return;
  bool writes = false;
  while (true) {
    try {
      std::string bytes;
      bool over = false;
      const auto read = private_stream::ReadMessage(client, -1, bytes, kMaximumHistoryMessageBytes,
                                                    over, std::nullopt);
      if (read != private_stream::PacketRead::kLast || over) return;
      const auto message = Decode(bytes);
      if (!std::exchange(writes, true)) {
        // Only a record writer: a request reads its refusal, and Headless's
        // operation writer (opened with its start) keeps its own account.
        const auto *command = message.find_object_member("command");
        if (command == nullptr || !command->is_string() || command->as_string() != "writes" ||
            message.find_object_member("application_start_id") != nullptr)
          return;
        continue;
      }
      if (TakeLoss(message, connection)) continue;
      historian_.ReportDeliveryFailure(
          core::ProblemError("history.connections", core::ProblemKind::not_allowed)
              .AsError("historian_owner_busy", std::nullopt, "component_manager"));
    } catch (const std::exception &error) {
      if (!writes) return;
      historian_.ReportDeliveryFailure(
          core::CauseOf(error, "historian_wire_invalid", "component_manager"));
    }
  }
}

void HistoryServer::EndIntake() noexcept {
  if (intake_.fetch_sub(1U) == 1U && writer_end_wake_) writer_end_wake_();
}

bool HistoryServer::RecordWritersDrained() const noexcept {
  // In the order a connection passes them: the listen backlog, the intake
  // (accepted, its command not yet read), an open record writer. Each is
  // counted in the next before it leaves the one before, so a connection
  // moving on while these are read is still seen.
  pollfd pending{listening_, POLLIN, 0};
  if (::poll(&pending, 1, 0) > 0 && (pending.revents & POLLIN) != 0) return false;
  return intake_.load() == 0U && record_writers_open_.load() == 0U;
}

void HistoryServer::Serve(const int client, Worker &worker) noexcept {
  auto &reader = *worker.reader;
  // The intake ends once the command is read (or the connection ends
  // without one).
  struct Intake final {
    HistoryServer &server;
    bool open{true};
    void End() noexcept {
      if (std::exchange(open, false)) server.EndIntake();
    }
    ~Intake() { End(); }
  } intake{*this};
  try {
    const auto bytes = ReceiveMessage(client);
    if (!bytes.has_value()) return;
    const auto request = Decode(*bytes);
    const auto *version = request.find_object_member("api_version");
    const auto *command = request.find_object_member("command");
    if (version == nullptr || !version->is_string() ||
        version->as_string() != kHistoryCommandApiVersion || command == nullptr ||
        !command->is_string()) {
      static_cast<void>(SendValue(
          client, Refusal(core::ProblemError("api_version",
                                             core::ProblemKind::version_unsupported)
                              .AsError("historian_request_invalid"))));
      return;
    }
    if (command->as_string() == "writes") {
      // A writes connection without a start is a record writer (the
      // execution host's records and signal recordings, Q-9): counted
      // until its EOF is read, so the stop can drain it.
      const bool record_writer = request.find_object_member("application_start_id") == nullptr;
      if (record_writer) record_writers_open_.fetch_add(1U);
      intake.End();
      {
        const std::lock_guard lock(mutex_);
        worker.writes = true;
      }
      ServeWrites(client, request, worker);
      if (record_writer) {
        record_writers_open_.fetch_sub(1U);
        if (writer_end_wake_) writer_end_wake_();
      }
      return;
    }
    intake.End();
    CanonicalValue reply;
    try {
      reply = Reply(Answer(command->as_string(), request, reader));
    } catch (const std::exception &error) {
      // A typed owner refusal keeps its error whole; an empty producer is
      // the Manager's historian (C19: producer always set).
      reply = Refusal(core::CauseOf(error, "historian_request_invalid",
                                    "component_manager"));
    }
    if (Encode(reply).size() <= kMaximumHistoryMessageBytes)
      static_cast<void>(SendValue(client, reply));
    else
      SendPaged(client, reply);
  } catch (const std::exception &) {
    // A request that does not decode: the connection closes unanswered.
  }
}

bool HistoryServer::TakeLoss(const CanonicalValue &message, const std::uint64_t connection) {
  if (message.find_object_member("loss") == nullptr) return false;
  const auto count = IntegerOf<std::uint64_t>(message, "loss");
  const auto &epoch = Text(message, "writer_epoch");
  if (epoch.empty()) WireInvalid("writer_epoch");
  const auto &writer = Text(message, "writer");
  const bool headless = writer == kHeadlessLossWriter;
  if (!headless && writer != kExecutionHostLossWriter) WireInvalid("writer");
  std::uint64_t increase = 0U;
  {
    const std::lock_guard lock(remote_losses_mutex_);
    auto &known = headless ? headless_loss_ : execution_host_loss_;
    if (known.epoch != epoch) {
      if (connection < known.since) return true;
      known = {epoch, 0U, connection};
    }
    if (count <= known.count) return true;
    increase = count - known.count;
    known.count = count;
  }
  // Headless's own historian raises the alarm and writes the loss row, with
  // the cause; the execution host has no historian, so this one does.
  historian_.ReportRemoteLosses(
      increase, headless ? std::nullopt
                         : std::optional(core::ProblemError("history.writes",
                                                            core::ProblemKind::unavailable)
                                             .AsError("historian_owner_unavailable", std::nullopt,
                                                      "execution_host")));
  return true;
}

bool HistoryServer::TakeWrite(const CanonicalValue &message,
                              const std::uint64_t connection,
                              std::optional<HistorianEvent> &held) noexcept {
  std::uint64_t position = 0U;
  try {
    if (TakeLoss(message, connection)) return true;
    if (const auto *loss = message.find_object_member("operation_loss")) {
      // OD-598 (6): the writer's own lost operation record and its cause.
      position = IntegerOf<std::uint64_t>(*loss, "position");
      historian_.ReportOperationLoss(position,
                                     core::ErrorFromCanonicalValue(Member(*loss, "error")));
      return true;
    }
    auto event = HistoryEventFromWire(Member(message, "event"));
    position = event.operation_sequence;
    if (historian_.TryEnqueueOrKeep(event) || position == 0U) return true;
    // OD-589 (f): an operation record is never dropped; the full queue
    // holds this one and the connection's intake pauses for room.
    held = std::move(event);
    return false;
  } catch (const std::exception &error) {
    // The record could not be made into an entry: its failure is the loss
    // cause, a typed error of this boundary (C18); an operation record's
    // loss is the chain's writer loss at its position.
    auto cause = core::CauseOf(error, "historian_wire_invalid", "component_manager");
    if (position != 0U)
      historian_.ReportOperationLoss(position, std::move(cause));
    else
      historian_.ReportDeliveryFailure(std::move(cause));
    return true;
  }
}

void HistoryServer::ServeWrites(const int client, const CanonicalValue &request,
                                Worker &worker) noexcept {
  // Records taken by the historian queue in arrival order. The operation
  // writer (opened with this start) is answered with W at once and again
  // whenever it moves (the latest only, never queued); its intake pauses on
  // a held operation record (OD-589 (c), (f)).
  const auto *start = request.find_object_member("application_start_id");
  const bool operation_writer = start != nullptr;
  if (operation_writer &&
      (!start->is_string() || start->as_string() != application_start_id_)) {
    try {
      static_cast<void>(SendValue(
          client, Refusal(core::ProblemError("application_start_id", core::ProblemKind::mismatch)
                              .AsError("historian_request_invalid"))));
    } catch (const std::exception &) {
    }
    return;
  }
  struct OpenWriter final {
    HistoryServer &server;
    bool counted;
    ~OpenWriter() {
      if (!counted) return;
      server.operation_writers_open_.fetch_sub(1U);
      if (server.writer_end_wake_) server.writer_end_wake_();
    }
  } const open_writer{*this, operation_writer};
  if (operation_writer) {
    operation_writers_open_.fetch_add(1U);
    operation_writer_opened_.store(true);
  }
  std::optional<std::uint64_t> answered;
  std::optional<std::string> answer;
  std::optional<HistorianEvent> held;
  // The answer could not be sent (the writer is gone): no more answers; what
  // it sent is still read through its EOF.
  bool silent = false;
  while (true) {
    const bool closing = closed_.load();
    if (held.has_value() && historian_.TryEnqueueOrKeep(*held)) held.reset();
    if (operation_writer && !silent && !answer.has_value()) {
      const auto written = historian_.CommittedOperationSequence();
      if (written != answered) {
        answer = Encode(Reply(CanonicalValue(
            Object{{"committed_operation_sequence", IntegerText(written)}})));
        answered = written;
      }
    }
    if (answer.has_value()) {
      const auto sent = private_stream::SendPacket(client, private_stream::kLastPacket, *answer,
                                                   MSG_DONTWAIT | MSG_NOSIGNAL);
      if (sent == static_cast<ssize_t>(answer->size() + 1U))
        answer.reset();
      else if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        silent = true;
        answer.reset();
      }
    }
    // Ends after the last readable record: at the writer's EOF, or once the
    // server closes and nothing more is readable (a live writer is never
    // waited for).
    short interest = 0;
    if (!held.has_value()) interest |= POLLIN;
    if (answer.has_value()) interest |= POLLOUT;
    std::array<pollfd, 2U> ready{{{client, interest, 0}, {worker.writes_wake, POLLIN, 0}}};
    const int count = ::poll(ready.data(), ready.size(), closing && !held.has_value() ? 0 : -1);
    if (count < 0 && errno != EINTR) return;
    if ((ready[1].revents & POLLIN) != 0) {
      std::uint64_t value = 0U;
      [[maybe_unused]] const auto drained = ::read(worker.writes_wake, &value, sizeof(value));
    }
    if (held.has_value()) continue;
    if ((ready[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      // Readable packets before the hang-up are read first.
      std::string bytes;
      bool over = false;
      const auto read = private_stream::ReadMessage(client, -1, bytes, kMaximumHistoryMessageBytes,
                                                    over, std::nullopt);
      if (read != private_stream::PacketRead::kLast || over) return;
      std::optional<CanonicalValue> message;
      try {
        message = Decode(bytes);
      } catch (const std::exception &error) {
        historian_.ReportDeliveryFailure(
            core::CauseOf(error, "historian_wire_invalid", "component_manager"));
      }
      if (message.has_value()) static_cast<void>(TakeWrite(*message, worker.connection, held));
      continue;
    }
    if (count == 0 && closing) return;  // Nothing more readable.
  }
}

CanonicalValue HistoryServer::Answer(const std::string &command,
                                     const CanonicalValue &request,
                                     SqliteEventHistoryStore::Reader &reader) {
  if (command == "append") {
    const auto status = store_->Append(HistoryEventFromWire(Member(request, "event")));
    return CanonicalValue(Object{
        {"status", CanonicalValue(status == IEventHistoryStore::AppendStatus::kStored
                                      ? "stored"
                                      : "duplicate")}});
  }
  // The reads: on this worker's own connection (M14).
  if (command == "query")
    return HistoryPageWire(reader.Query(HistoryQueryFromWire(Member(request, "query"))));
  if (command == "query_export")
    return HistoryPageWire(
        reader.QueryExport(HistoryQueryFromWire(Member(request, "query"))));
  if (command == "query_summaries")
    return reader.QuerySummaries(HistoryQueryFromWire(Member(request, "query")));
  if (command == "captures")
    return reader.Captures(OptionalIntegerOf<std::uint64_t>(request, "before_capture_id"),
                           SizeOf(request, "limit"));
  if (command == "discover")
    return reader.Discover(Text(request, "kind"), Text(request, "after"),
                           SizeOf(request, "limit"),
                           OptionalTextOf(request, "application_start_id"));
  if (command == "read") {
    const auto stored = reader.Read(IntegerOf<std::uint64_t>(request, "sequence"));
    return CanonicalValue(Object{{"event", stored.has_value()
                                               ? HistoryStoredEventWire(*stored)
                                               : CanonicalValue(nullptr)}});
  }
  if (command == "read_event") {
    const auto stored = reader.ReadEvent(Text(request, "event_id"));
    return CanonicalValue(Object{{"event", stored.has_value()
                                               ? HistoryStoredEventWire(*stored)
                                               : CanonicalValue(nullptr)}});
  }
  if (command == "read_newest_keyed") {
    const auto stored = reader.ReadNewestKeyed(Text(request, "kind"), Text(request, "value"),
                                               Text(request, "event_type"));
    return CanonicalValue(Object{{"event", stored.has_value()
                                               ? HistoryStoredEventWire(*stored)
                                               : CanonicalValue(nullptr)}});
  }
  if (command == "commit_model_attempt") {
    // The model receiver's audit (Q-S4): committed before the receipt.
    const auto attempt = ProgramModelAttemptEvent(Member(request, "record"));
    return ProgramModelAttemptReceipt(attempt, store_->Append(attempt.event));
  }
  if (command == "health") return AsyncHistorianHealthValue(historian_.Health());
  if (command == "disk_signals") {
    const auto signals = historian_.DiskSignals();
    return CanonicalValue(Object{
        // The owner's loss episode, for Headless's History alarm.
        {"losing", CanonicalValue(!historian_.Health().available)},
        {"queue_full", CanonicalValue(signals.queue_full)},
        {"storage_full", CanonicalValue(signals.storage_full)}});
  }
  throw EventHistorianError(core::ProblemError("command", core::ProblemKind::unsupported)
                                .WithActual(command)
                                .AsError("historian_request_invalid"));
}

} // namespace manyforge::headless
