// History in the Manager and Headless's link to it; see history_link.hpp.

#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/history_records.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <exception>
#include <iterator>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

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
  return private_stream::history::HistoryEventWireValue(event.event_id, event.component, event.event_type,
                                                        event.severity, event.occurred_at_ns,
                                                        event.occurred_at_wall, event.payload);
}

HistorianEvent HistoryEventFromWire(const CanonicalValue &value) {
  const auto &payload = Member(value, "payload");
  // M13: the payload is encoded once here, where the event is made again.
  return HistorianEvent{Text(value, "event_id"),
                        Text(value, "component"),
                        Text(value, "event_type"),
                        Text(value, "severity"),
                        IntegerOf<std::int64_t>(value, "occurred_at_ns"),
                        Text(value, "occurred_at_wall"),
                        payload,
                        content_identity::canonical_json(payload)};
}

CanonicalValue HistoryQueryWire(const HistorianQuery &query) {
  Object correlations;
  for (const auto &[name, value] : query.correlations)
    correlations.emplace_back(name, CanonicalValue(value));
  return CanonicalValue(Object{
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
  return query;
}

CanonicalValue HistoryStoredEventWire(const HistorianStoredEvent &stored) {
  return CanonicalValue(Object{
      {"application_start_id", CanonicalValue(stored.application_start_id)},
      {"clock_owner", OptionalText(stored.clock_owner)},
      {"event", HistoryEventWire(stored.event)},
      {"occurred_at_utc_ns", OptionalInteger(stored.occurred_at_utc_ns)},
      {"sequence", IntegerText(stored.sequence)},
      {"wall_clock_regressed", CanonicalValue(stored.wall_clock_regressed)}});
}

HistorianStoredEvent HistoryStoredEventFromWire(const CanonicalValue &value) {
  const auto &regressed = Member(value, "wall_clock_regressed");
  if (!regressed.is_bool()) WireInvalid("wall_clock_regressed");
  return HistorianStoredEvent{IntegerOf<std::uint64_t>(value, "sequence"),
                              HistoryEventFromWire(Member(value, "event")),
                              OptionalIntegerOf<std::int64_t>(value, "occurred_at_utc_ns"),
                              OptionalTextOf(value, "clock_owner"),
                              regressed.as_bool(),
                              Text(value, "application_start_id")};
}

CanonicalValue HistoryPageWire(const HistorianPage &page) {
  Array events;
  for (const auto &stored : page.events) events.push_back(HistoryStoredEventWire(stored));
  return CanonicalValue(Object{
      {"capture", page.capture},
      {"events", CanonicalValue(std::move(events))},
      {"next_before_sequence", OptionalInteger(page.next_before_sequence)},
      {"retention", page.retention},
      {"truncated", CanonicalValue(page.truncated)}});
}

HistorianPage HistoryPageFromWire(const CanonicalValue &value) {
  const auto &events = Member(value, "events");
  const auto &truncated = Member(value, "truncated");
  if (!events.is_array() || !truncated.is_bool()) WireInvalid("page");
  HistorianPage page{{}, truncated.as_bool(),
                     OptionalIntegerOf<std::uint64_t>(value, "next_before_sequence"),
                     Member(value, "retention"), Member(value, "capture")};
  for (const auto &stored : events.as_array())
    page.events.push_back(HistoryStoredEventFromWire(stored));
  return page;
}

// --- RemoteEventHistoryStore ----------------------------------------------------

RemoteEventHistoryStore::RemoteEventHistoryStore(std::filesystem::path manager_run_root)
    : root_(std::move(manager_run_root)) {}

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

bool RemoteEventHistoryStore::SendWrite(const CanonicalValue &message) {
  if (writes_fd_ < 0) {
    writes_fd_ = Connect(root_);
    if (!SendValue(writes_fd_, Request("writes", {}))) {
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
      result.statuses.push_back(AppendStatus::kStored);
    }
  } catch (...) {
    result.failure = std::current_exception();
  }
  return result;
}

void RemoteEventHistoryStore::ObserveDeliveryLoss(const std::uint64_t cumulative_losses) {
  try {
    // Lost with the connection: the next count carries it.
    static_cast<void>(SendWrite(CanonicalValue(Object{{"loss", IntegerText(cumulative_losses)}})));
  } catch (...) {
  }
}

void ManagerHistoryStore::ObserveDeliveryLoss(const std::uint64_t cumulative_losses) {
  std::uint64_t total = 0U;
  {
    const std::lock_guard lock(mutex_);
    own_ = cumulative_losses;
    total = own_ + remote_;
  }
  store_->ObserveDeliveryLoss(total);
}

void ManagerHistoryStore::ObserveRemoteLoss(const std::uint64_t cumulative_losses) {
  std::uint64_t total = 0U;
  {
    const std::lock_guard lock(mutex_);
    remote_ = std::max(remote_, cumulative_losses);
    total = own_ + remote_;
  }
  store_->ObserveDeliveryLoss(total);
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
                             std::shared_ptr<ManagerHistoryStore> losses)
    : listening_(listening), store_(std::move(store)), historian_(historian),
      losses_(std::move(losses)),
      stop_fd_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (stop_fd_ < 0) {
    const core::ProblemError problem("history.stop_event",
                                     core::ProblemKind::unavailable,
                                     std::strerror(errno));
    throw EventHistorianError(problem.AsError("historian_internal_failure"));
  }
  try {
    // M14: each worker's own read connection, opened here (configuration).
    for (auto &worker : workers_) worker.reader = store_->OpenReader();
  } catch (...) {
    ::close(stop_fd_);
    throw;
  }
}

HistoryServer::~HistoryServer() {
  Close();
  ::close(stop_fd_);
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
      if (worker.serving >= 0) ::shutdown(worker.serving, SHUT_RDWR);
      if (worker.handed >= 0) ::shutdown(worker.handed, SHUT_RDWR);
    }
  }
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
    Serve(client, *worker.reader);
    {
      const std::lock_guard lock(mutex_);
      worker.serving = -1;
    }
    ::close(client);
  }
}

void HistoryServer::Accept(const std::stop_token &stop) noexcept {
  while (!stop.stop_requested() && !closed_.load()) {
    pollfd ready[2]{{listening_, POLLIN, 0}, {stop_fd_, POLLIN, 0}};
    const int count = ::poll(ready, 2, -1);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || (ready[1].revents & POLLIN) != 0) return;
    if ((ready[0].revents & POLLIN) == 0) continue;
    const int client = ::accept4(listening_, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) continue;
    if (!private_stream::PeerIsSameUser(client)) {
      ::close(client);
      continue;
    }
    Worker *idle = nullptr;
    {
      const std::lock_guard lock(mutex_);
      for (auto &worker : workers_)
        if (worker.handed < 0 && worker.serving < 0) {
          idle = &worker;
          idle->handed = client;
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
    ::close(client);
  }
}

void HistoryServer::Serve(const int client, SqliteEventHistoryStore::Reader &reader) noexcept {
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
      ServeWrites(client);
      return;
    }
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

void HistoryServer::ServeWrites(const int client) noexcept {
  // Headless's records, taken by the historian queue in arrival order; a
  // full queue drops and counts (the historian's own loss accounting).
  while (const auto bytes = ReceiveMessage(client)) {
    try {
      const auto message = Decode(*bytes);
      if (const auto *loss = message.find_object_member("loss")) {
        static_cast<void>(loss);
        if (losses_ != nullptr)
          losses_->ObserveRemoteLoss(IntegerOf<std::uint64_t>(message, "loss"));
        continue;
      }
      static_cast<void>(historian_.TryEnqueue(HistoryEventFromWire(Member(message, "event"))));
    } catch (const std::exception &error) {
      // The record could not be made into an entry: its failure is the loss
      // cause, a typed error of this boundary (C18).
      historian_.ReportDeliveryFailure(
          core::CauseOf(error, "historian_wire_invalid", "component_manager"));
    }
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
