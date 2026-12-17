// The execution host's event-stream follower, its mirrors and the
// subscriptions (EXECUTION_PATH plan S1/S2, OD-380): the typed MFEV client
// (execution_events.fbs; the host's side is manyforge_roboplan/src/
// execution_event_stream.hpp) and the pushed tables of
// `manyforge_behavior/kernel_client.py`.

#include "manyforge_headless/gateway_events.hpp"

#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/execution_events_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace manyforge::headless::gateway {
namespace {

using Clock = std::chrono::steady_clock;
namespace cat = link::catalog;

constexpr std::string_view kInvalid = "execution_event_stream_invalid";
constexpr std::string_view kUnavailable = "execution_owner_unavailable";
constexpr std::string_view kVersionMismatch = "link_schema_version_mismatch";
constexpr double kMaximumSafe = 9007199254740991.0;

/// `_counter`: an integer in [0, 2^53 - 1].
std::optional<std::uint64_t> Counter(const CanonicalValue *value) {
  if (value == nullptr || !value->is_number()) return std::nullopt;
  const double number = value->as_number();
  if (number < 0.0 || number > kMaximumSafe || std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

const CanonicalValue *Member(const CanonicalValue &object,
                             std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

/// The Python port's `KeyError`/`TypeError`: the member must exist.
const CanonicalValue &Required(const CanonicalValue &object,
                               std::string_view name, std::string_view what) {
  const auto *member = Member(object, name);
  if (member == nullptr)
    throw core::ProblemError(std::string(what), core::ProblemKind::missing);
  return *member;
}

class Fd {
 public:
  explicit Fd(int value = -1) noexcept : value_(value) {}
  ~Fd() {
    if (value_ >= 0) ::close(value_);
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  [[nodiscard]] int get() const noexcept { return value_; }

 private:
  int value_;
};

constexpr std::string_view kProducer = "headless_api";

/// A failure of this core: `code` with the reason naming it, produced here.
[[nodiscard]] core::ErrorDTO Failure(const std::string_view code,
                                     const link::ErrorReason reason) {
  auto error = core::MakeError(code, reason);
  error.producer = std::string(kProducer);
  return error;
}

/// The same, with the operating system's text for the failed call.
[[nodiscard]] core::ErrorDTO OsFailure(const std::string_view code,
                                       const link::ErrorReason reason) {
  auto error = Failure(code, reason);
  core::SetExternalText(error, std::strerror(errno));
  return error;
}

[[nodiscard]] std::shared_ptr<const core::ErrorDTO> Shared(core::ErrorDTO error) {
  return std::make_shared<const core::ErrorDTO>(std::move(error));
}

/// Another schema version on the link: the versions carried as members.
[[nodiscard]] core::ErrorDTO SchemaVersionMismatch(const std::string_view link_name,
                                                   const std::uint32_t expected,
                                                   const std::uint32_t received) {
  link::ErrorDetailsLinkVersionT details;
  details.link = std::string(link_name);
  details.expected_version = static_cast<std::uint64_t>(expected);
  details.received_version = static_cast<std::uint64_t>(received);
  auto error = core::MakeError("link_schema_version_mismatch", std::move(details));
  error.producer = std::string(kProducer);
  return error;
}

/// `error` with outside text the canonical form cannot carry replaced (a
/// system message is not necessarily NFC UTF-8).
[[nodiscard]] core::ErrorDTO Shown(core::ErrorDTO error) {
  if (error.external_text != nullptr &&
      !content_identity::is_utf8_nfc(error.external_text->text))
    error.external_text->text =
        "event stream failed (the cause is not printable text)";
  return error;
}

int PollMilliseconds(Clock::duration remaining) {
  const auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
  return static_cast<int>(std::clamp<long long>(ms, 0, 1000LL * 60 * 60));
}

}  // namespace

// ---------------------------------------------------------------------------
// The typed frames (execution_events.fbs), shared with the Manager.
// ---------------------------------------------------------------------------

namespace {

/// One client frame with the schema's generated
/// codec, within the request bound.
template <class In>
std::string EncodeClientFrame(const link::ExecutionEventMessage type, const In &in) {
  link::Encoder encoder(cat::kExecutionEventFrameRequestBytes,
                        cat::kExecutionEventFrameRequestOffsets, false);
  encoder.Begin();
  link::ExecutionEventFrameIn frame;
  frame.message = {type, &in};
  const auto bytes =
      encoder.Finish(link::Encode(encoder, frame), link::ExecutionEventFrameIdentifier());
  if (encoder.failed() || bytes.empty())
    throw GatewayError(Failure(kInvalid,
                               link::ErrorReason::stream_opening_over_bound));
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

}  // namespace

std::string EncodeEventStreamHello(const link::Role role,
                                   const std::string_view application_start_id) {
  link::HelloIn hello;
  hello.role = role;
  hello.application_start_id = application_start_id;
  hello.schema_version = cat::kExecutionEventFrameSchemaVersion;
  return EncodeClientFrame(link::ExecutionEventMessage::hello, hello);
}

std::string EncodeEventStreamSubscribe(const std::uint64_t after_cursor) {
  link::ExecutionEventSubscribeIn subscribe;
  subscribe.after_cursor = after_cursor;
  return EncodeClientFrame(link::ExecutionEventMessage::subscribe, subscribe);
}

const link::ExecutionEventFrame *VerifiedEventFrame(const std::string_view bytes) {
  flatbuffers::Verifier::Options options;
  options.max_depth = cat::kExecutionEventFrameVerifierMaxDepth;
  options.max_tables = cat::kExecutionEventFrameVerifierMaxTables;
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                 bytes.size(), options);
  if (!link::VerifyExecutionEventFrameBuffer(verifier)) return nullptr;
  return link::GetExecutionEventFrame(bytes.data());
}

// ---------------------------------------------------------------------------
// PushedOperationMirror (PushedOperationTable + PushedPlanningJobs).
// ---------------------------------------------------------------------------

namespace {

constexpr std::size_t kMaximumPlanningJobs = 8U;

bool IsPlanningJobState(const std::string &state) {
  return state == "accepted" || state == "planning" || state == "done" ||
         state == "failed" || state == "cancelled";
}

/// A resident row's `recovery_assessment` (v5, OD-396): null, or its
/// revision, status and reason code.
bool IsRecoveryAssessmentRow(const CanonicalValue &value) {
  if (value.is_null()) return true;
  if (!value.is_object() || value.as_object().size() != 3U) return false;
  const auto *revision = Member(value, "assessment_revision");
  const auto *status = Member(value, "status");
  const auto *reason = Member(value, "reason_code");
  return Counter(revision).has_value() && status != nullptr && status->is_string() &&
         !status->as_string().empty() && reason != nullptr && reason->is_string();
}

void ReadOperations(const CanonicalValue &state, PushedOperationMirror::Table &table) {
  const auto &operations = Required(state, "operations", "operations");
  const auto change = Counter(&Required(operations, "change", "change"));
  const auto &resident = Required(operations, "resident", "resident");
  const auto total = Counter(&Required(operations, "resident_total", "resident_total"));
  if (!change || !resident.is_array() || !total)
    throw core::ProblemError("operations", core::ProblemKind::mismatch);
  if (resident.as_array().size() > *total)
    throw core::ProblemError("operations.resident",
                             core::ProblemKind::cardinality);
  for (const auto &entry : resident.as_array()) {
    const auto operation_id =
        Counter(&Required(entry, "operation_id", "operation_id"));
    const auto &operation = Required(entry, "operation", "operation");
    const auto &control_pending =
        Required(entry, "control_pending", "control_pending");
    const auto &last_control = Required(entry, "last_control", "last_control");
    const auto &assessment =
        Required(entry, "recovery_assessment", "recovery_assessment");
    const auto *own_id = Member(operation, "operation_id");
    if (!operation_id || *operation_id < 1 || table.entries.count(*operation_id) ||
        !control_pending.is_bool() ||
        !(last_control.is_null() || last_control.is_object()) ||
        !IsRecoveryAssessmentRow(assessment) ||
        !(operation.is_null() ||
          (operation.is_object() && own_id != nullptr && own_id->is_number() &&
           own_id->as_number() == static_cast<double>(*operation_id))))
      throw core::ProblemError("operations.resident",
                               core::ProblemKind::mismatch);
    table.entries.emplace(*operation_id, entry);
  }
  table.change = *change;
  const auto *active_tcp = state.find_object_member("active_tcp_baseline");
  table.active_tcp = active_tcp != nullptr ? *active_tcp : CanonicalValue(nullptr);
}

void ReadPlanningJobs(const CanonicalValue &state, PushedOperationMirror::Table &table) {
  const auto &rows = Required(state, "planning_jobs", "planning_jobs");
  if (!rows.is_array() || rows.as_array().size() > kMaximumPlanningJobs)
    throw core::ProblemError("planning_jobs", core::ProblemKind::cardinality);
  for (const auto &row : rows.as_array()) {
    const auto &job_id = Required(row, "job_id", "job_id");
    const auto &kind = Required(row, "kind", "kind");
    const auto &job_state = Required(row, "state", "state");
    const auto &run = Required(row, "program_run_id", "program_run_id");
    const auto run_id = Counter(&run);
    if (!job_id.is_string() || job_id.as_string().empty() ||
        table.planning_jobs.count(job_id.as_string()) || !kind.is_string() ||
        (kind.as_string() != "pick" && kind.as_string() != "place") ||
        !job_state.is_string() || !IsPlanningJobState(job_state.as_string()) ||
        !(run.is_null() || (run_id && *run_id >= 1)))
      throw core::ProblemError("planning_jobs", core::ProblemKind::mismatch);
    table.planning_jobs.emplace(job_id.as_string(), job_state.as_string());
  }
}

}  // namespace

void PushedOperationMirror::ApplyState(const CanonicalValue &state) {
  auto table = std::make_shared<Table>();
  try {
    ReadOperations(state, *table);
  } catch (const core::ProblemError &error) {
    StreamLost();
    throw GatewayError(
        error.AsError("execution_event_stream_invalid",
                      link::ErrorReason::stream_operations_table_invalid));
  }
  try {
    ReadPlanningJobs(state, *table);
  } catch (const core::ProblemError &error) {
    StreamLost();
    throw GatewayError(
        error.AsError("execution_event_stream_invalid",
                      link::ErrorReason::stream_planning_jobs_invalid));
  }
  std::lock_guard lock(mutex_);
  table_ = std::move(table);
}

void PushedOperationMirror::StreamLost() {
  std::lock_guard lock(mutex_);
  table_ = nullptr;
}

std::shared_ptr<const PushedOperationMirror::Table> PushedOperationMirror::Current() const {
  std::lock_guard lock(mutex_);
  return table_;
}

std::optional<CanonicalValue> PushedOperationMirror::Envelope(
    std::uint64_t operation_id, std::uint64_t after_change) const {
  const auto table = Current();
  if (table == nullptr)
    throw GatewayError(
        Failure(kEventMirrorUnavailable,
                link::ErrorReason::operations_table_unavailable));
  if (table->change < after_change)
    throw GatewayError(Failure(kEventMirrorBehind,
                               link::ErrorReason::predates_acceptance));
  const auto found = table->entries.find(operation_id);
  if (found == table->entries.end()) return std::nullopt;
  const auto &entry = found->second;
  const auto &operation = *entry.find_object_member("operation");
  if (operation.is_null()) return std::nullopt;
  return CanonicalValue(CanonicalValue::Object{
      {"ok", CanonicalValue(true)},
      {"command", CanonicalValue("read")},
      {"operation", operation},
      {"resident", CanonicalValue(true)},
      {"last_control", *entry.find_object_member("last_control")},
      {"control_pending", *entry.find_object_member("control_pending")},
      {"active_tcp", table->active_tcp},
  });
}

std::optional<std::uint64_t> PushedOperationMirror::RecoveryAssessmentRevision(
    std::uint64_t operation_id) const {
  const auto table = Current();
  if (table == nullptr)
    throw GatewayError(
        Failure(kEventMirrorUnavailable,
                link::ErrorReason::operations_table_unavailable));
  const auto found = table->entries.find(operation_id);
  if (found == table->entries.end()) return std::nullopt;
  const auto &assessment = *found->second.find_object_member("recovery_assessment");
  if (assessment.is_null()) return std::nullopt;
  return Counter(assessment.find_object_member("assessment_revision"));
}

std::optional<std::string> PushedOperationMirror::PlanningJobState(
    std::string_view job_id) const {
  const auto table = Current();
  if (table == nullptr)
    throw GatewayError(Failure(kEventMirrorUnavailable,
                               link::ErrorReason::planning_jobs_unavailable));
  const auto found = table->planning_jobs.find(std::string(job_id));
  if (found == table->planning_jobs.end()) return std::nullopt;
  return found->second;
}

// ---------------------------------------------------------------------------
// FollowerSignal and EventSubscription.
// ---------------------------------------------------------------------------

FollowerSignal::FollowerSignal() : fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (fd_ < 0)
    throw GatewayError(Failure(kUnavailable,
                               link::ErrorReason::event_follower_signal_unavailable));
}

FollowerSignal::~FollowerSignal() { ::close(fd_); }

void FollowerSignal::Raise() noexcept {
  const std::uint64_t one = 1;
  // A non-blocking eventfd write fails only at the counter's maximum, which
  // still reads as raised.
  [[maybe_unused]] const auto written = ::write(fd_, &one, sizeof(one));
}

void FollowerSignal::Clear() noexcept {
  std::uint64_t count = 0;
  // Nothing to read (EAGAIN) is already clear.
  [[maybe_unused]] const auto read = ::read(fd_, &count, sizeof(count));
}

namespace {

/// A link loss as the subscription's `disconnected` message: its type and the
/// typed error's whole canonical form (code, reason, details, producer,
/// external_text, cause; OD-516 (3.5)).
EventMessage Disconnected(const core::ErrorDTO &error) {
  CanonicalValue::Object members{{"type", CanonicalValue("disconnected")}};
  const auto shown = core::ErrorCanonicalValue(Shown(error));
  for (const auto &[name, value] : shown.as_object())
    members.emplace_back(name, value);
  return std::make_shared<const CanonicalValue>(CanonicalValue(std::move(members)));
}

}  // namespace

EventSubscription::EventSubscription(std::size_t capacity,
                                     std::shared_ptr<FollowerSignal> signal,
                                     std::uint64_t cursor)
    : capacity_(capacity),
      signal_(std::move(signal)),
      pushed_cursor_(cursor),
      taken_cursor_(cursor),
      applied_cursor_(cursor),
      feed_cursor_(cursor) {}

EventMessage EventSubscription::Next(std::chrono::nanoseconds timeout) {
  std::unique_lock lock(mutex_);
  // Asking again: the last message taken was applied.
  applied_cursor_ = taken_cursor_;
  if (std::exchange(last_taken_applies_, false)) resyncs_ = 0;
  changed_.wait_for(lock, timeout, [this] {
    return closed_.load() || history_room_ || !queue_.empty();
  });
  if (closed_.load()) return nullptr;
  if (std::exchange(history_room_, false)) {
    lock.unlock();
    static const auto room = std::make_shared<const CanonicalValue>(
        CanonicalValue::Object{{"type", CanonicalValue("history_room")}});
    return room;
  }
  if (queue_.empty()) return nullptr;
  const bool was_full = queue_.size() >= capacity_;
  auto entry = std::move(queue_.front());
  queue_.pop_front();
  taken_cursor_ = entry.cursor;
  last_taken_applies_ =
      entry.message->find_object_member("type")->as_string() != "disconnected";
  lock.unlock();
  // An own feed waits for this room.
  if (was_full) signal_->Raise();
  return std::move(entry.message);
}

void EventSubscription::HistoryCommitted(std::uint64_t cursor) noexcept {
  if (cursor > signal_->history_committed.load()) {
    signal_->history_committed.store(cursor);
    signal_->Raise();
  }
}

void EventSubscription::HistoryRoom() noexcept {
  history_room_pending_.store(true);
  signal_->Raise();
}

void EventSubscription::PublishHistoryRoom() {
  if (!history_room_pending_.exchange(false)) return;
  std::lock_guard lock(mutex_);
  history_room_ = true;
  changed_.notify_all();
}

bool EventSubscription::WaitForHistoryRoom(std::chrono::nanoseconds timeout) {
  std::unique_lock lock(mutex_);
  changed_.wait_for(lock, timeout, [this] { return closed_.load() || history_room_; });
  return !closed_.load() && std::exchange(history_room_, false);
}

void EventSubscription::Close() {
  {
    std::lock_guard lock(mutex_);
    closed_.store(true);
    queue_.clear();
    changed_.notify_all();
  }
  // The follower drops this subscription's own connection at once.
  signal_->Raise();
}

void EventSubscription::Resync() {
  auto disconnected = Disconnected(
      Failure(kInvalid, link::ErrorReason::subscriber_resynced));
  {
    std::lock_guard lock(mutex_);
    if (closed_.load()) return;
    // The last message taken was not applied.
    last_taken_applies_ = false;
    RestartLocked(std::move(disconnected), applied_cursor_, ++resyncs_);
  }
  signal_->Raise();
}

void EventSubscription::PushDisconnected(EventMessage disconnected) {
  std::lock_guard lock(mutex_);
  if (closed_.load() || epoch_.load() != 0 || queue_.size() > capacity_) return;
  queue_.push_back(Entry{std::move(disconnected), pushed_cursor_});
  changed_.notify_all();
}

void EventSubscription::RestartLocked(EventMessage disconnected,
                                      std::uint64_t after_cursor,
                                      std::uint32_t resyncs) {
  queue_.clear();
  queue_.push_back(Entry{std::move(disconnected), after_cursor});
  pushed_cursor_ = taken_cursor_ = feed_cursor_ = after_cursor;
  feed_resyncs_ = resyncs;
  epoch_.store(epoch_.load() + 1);
  changed_.notify_all();
}

EventSubscription::PushResult EventSubscription::Push(
    EventMessage message, std::optional<std::uint64_t> cursor, std::uint64_t epoch) {
  std::lock_guard lock(mutex_);
  if (closed_.load()) return PushResult::kPushed;
  if (epoch != epoch_.load()) return PushResult::kStale;
  if (queue_.size() >= capacity_) return PushResult::kFull;
  pushed_cursor_ = cursor.value_or(pushed_cursor_);
  queue_.push_back(Entry{std::move(message), pushed_cursor_});
  changed_.notify_all();
  return PushResult::kPushed;
}

EventSubscription::Feed EventSubscription::CurrentFeed() const {
  std::lock_guard lock(mutex_);
  return Feed{epoch_.load(), feed_cursor_, feed_resyncs_};
}

bool EventSubscription::HasRoom() const {
  std::lock_guard lock(mutex_);
  return closed_.load() || queue_.size() < capacity_;
}

// ---------------------------------------------------------------------------
// ExecutionEvents.
// ---------------------------------------------------------------------------

struct ExecutionEvents::Link {
  Link(std::uint64_t after_cursor, std::uint64_t feed_epoch,
       std::chrono::milliseconds initial_delay)
      : cursor(after_cursor), epoch(feed_epoch), delay(initial_delay) {}
  ~Link() { Disconnect(); }
  Link(Link &&other) noexcept
      : cursor(other.cursor),
        epoch(other.epoch),
        fd(std::exchange(other.fd, -1)),
        delay(other.delay),
        due(other.due),
        held(other.held),
        over(other.over),
        partial(std::move(other.partial)) {}
  Link &operator=(Link &&other) noexcept {
    if (this != &other) {
      Disconnect();
      cursor = other.cursor;
      epoch = other.epoch;
      fd = std::exchange(other.fd, -1);
      delay = other.delay;
      due = other.due;
      held = other.held;
      over = other.over;
      partial = std::move(other.partial);
    }
    return *this;
  }

  [[nodiscard]] bool open() const noexcept { return fd >= 0; }
  void Disconnect() noexcept {
    if (fd >= 0) ::close(fd);
    fd = -1;
    held = false;
    over = false;
    partial.clear();
  }
  /// Closed; the next connect after the current delay, which doubles.
  void Lost(std::chrono::milliseconds maximum) {
    Disconnect();
    due = Clock::now() + delay;
    delay = std::min(delay * 2, maximum);
  }
  /// A message arrived: the delay starts over, the dead-link clock too.
  void Delivered(const ExecutionEventsOptions &options) {
    delay = options.backoff_initial;
    due = Clock::now() + options.dead_link;
  }

  /// Events continue strictly after this cursor (the last one delivered).
  std::uint64_t cursor;
  /// The subscription feed this link serves (0: the shared connection).
  std::uint64_t epoch;
  int fd{-1};
  std::chrono::milliseconds delay;
  /// Open: the dead-link deadline; closed: the next connect.
  Clock::time_point due{};
  /// The host's hello arrived on this connection.
  bool held{false};
  /// The message being gathered passed the frame bound.
  bool over{false};
  /// The packets of the message being gathered (its capacity kept).
  std::string partial;
};

struct ExecutionEvents::OwnFeed {
  std::shared_ptr<EventSubscription> subscription;
  Link link;
};

ExecutionEvents::ExecutionEvents(std::filesystem::path execution_run_root,
                                 const std::string_view application_start_id,
                                 ExecutionEventsOptions options)
    : root_(std::move(execution_run_root)),
      hello_(EncodeEventStreamHello(link::Role::headless, application_start_id)),
      options_(options),
      signal_(std::make_shared<FollowerSignal>()),
      stop_fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (stop_fd_ < 0)
    throw GatewayError(OsFailure(kUnavailable,
                                 link::ErrorReason::event_follower_signal_unavailable));
}

ExecutionEvents::~ExecutionEvents() {
  Close();
  ::close(stop_fd_);
}

void ExecutionEvents::Start(const std::uint64_t after_cursor) {
  std::lock_guard lock(lifecycle_mutex_);
  if (started_ || stopping_.load()) return;
  started_ = true;
  cursor_.store(after_cursor);
  follower_ = std::thread([this] {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_ev_follower"));
    Run();
  });
}

void ExecutionEvents::Close() {
  std::thread follower;
  {
    std::lock_guard lock(lifecycle_mutex_);
    if (!stopping_.exchange(true)) {
      const std::uint64_t one = 1;
      // An eventfd write of 1 cannot fail short of a closed descriptor.
      [[maybe_unused]] const auto written = ::write(stop_fd_, &one, sizeof(one));
    }
    follower.swap(follower_);
  }
  // Joined with no lock held; the follower sees the eventfd at once.
  if (follower.joinable()) follower.join();
  std::vector<std::shared_ptr<EventSubscription>> subscribers;
  {
    std::lock_guard lock(subscribers_mutex_);
    subscribers.swap(subscribers_);
  }
  for (const auto &subscriber : subscribers) subscriber->Close();
}

std::shared_ptr<EventSubscription> ExecutionEvents::Subscribe() {
  auto subscriber = std::make_shared<EventSubscription>(
      options_.subscription_capacity, signal_, cursor_.load());
  {
    std::lock_guard lock(subscribers_mutex_);
    if (!stopping_.load()) {
      subscribers_.push_back(subscriber);
      return subscriber;
    }
  }
  subscriber->Close();
  return subscriber;
}

bool ExecutionEvents::Connected() const noexcept { return connected_.load(); }

// `closed()` and `epoch()` are atomics: no lock nests in the list's.
std::vector<std::shared_ptr<EventSubscription>> ExecutionEvents::Subscribers() {
  std::vector<std::shared_ptr<EventSubscription>> shared;
  std::lock_guard lock(subscribers_mutex_);
  for (const auto &subscriber : subscribers_)
    if (subscriber->epoch() == 0) shared.push_back(subscriber);
  return shared;
}

void ExecutionEvents::Rescan(std::vector<OwnFeed> &own) {
  std::vector<std::shared_ptr<EventSubscription>> detached;
  std::shared_ptr<EventSubscription> history_room;
  {
    std::lock_guard lock(subscribers_mutex_);
    std::erase_if(subscribers_, [](const auto &subscriber) { return subscriber->closed(); });
    for (const auto &subscriber : subscribers_) {
      if (subscriber->epoch() != 0) detached.push_back(subscriber);
      if (subscriber->history_room_pending_.load()) history_room = subscriber;
    }
  }
  if (history_room) history_room->PublishHistoryRoom();
  std::erase_if(own, [](const OwnFeed &feed) { return feed.subscription->closed(); });
  for (auto &subscriber : detached)
    if (std::none_of(own.begin(), own.end(), [&](const OwnFeed &feed) {
          return feed.subscription == subscriber;
        }))
      own.push_back(OwnFeed{std::move(subscriber), Link(0, 0, options_.backoff_initial)});
  const auto now = Clock::now();
  for (auto &feed : own) {
    const auto current = feed.subscription->CurrentFeed();
    if (current.epoch == feed.link.epoch) continue;
    feed.link = Link(current.after_cursor, current.epoch, options_.backoff_initial);
    if (current.resyncs == 0) continue;
    // The consumer could not apply a message: its feed opens after the
    // current delay of its consecutive resyncs (0.1 s doubling to 2 s), with
    // the poll timeout as the wait.
    auto delay = options_.backoff_initial;
    for (std::uint32_t step = 1; step < current.resyncs && delay < options_.backoff_maximum;
         ++step)
      delay *= 2;
    delay = std::min(delay, options_.backoff_maximum);
    feed.link.due = now + delay;
    feed.link.delay = std::min(delay * 2, options_.backoff_maximum);
  }
}

void ExecutionEvents::Run() {
  Link shared(cursor_.load(), 0, options_.backoff_initial);
  std::uint64_t reported = 0;
  // The received message no subscription had room for (the shared socket is
  // not read meanwhile), and a hang-up seen while holding.
  std::optional<Received> hold;
  bool hang_up = false;
  std::vector<OwnFeed> own;
  std::vector<OwnFeed *> polled;
  std::vector<pollfd> watched;
  const LinkFailure dead{Shared(Failure("execution_event_stream_dead",
                                        link::ErrorReason::no_message_in_time))};
  while (!stopping_.load()) {
    signal_->Clear();
    Rescan(own);
    auto now = Clock::now();
    if (!shared.open()) hang_up = false;
    // Room came: the held message goes out, then the socket is read again.
    if (hold && Deliver(shared, *hold)) {
      hold.reset();
      hang_up = false;
    }
    if (!shared.open() && now >= shared.due)
      if (auto failure = Open(shared)) SharedLost(shared, *failure);
    // A held message stops the dead-link clock, as a full own feed does.
    if (hold && shared.open()) shared.due = now + options_.dead_link;
    auto wake_at = shared.due;
    polled.clear();
    for (auto &feed : own) {
      // An own feed connects and reads only while its subscription has room;
      // its dead-link clock waits with it.
      if (!feed.subscription->HasRoom()) {
        if (feed.link.open()) feed.link.due = now + options_.dead_link;
        continue;
      }
      if (!feed.link.open() && now >= feed.link.due)
        if (auto failure = Open(feed.link)) OwnLost(feed, *failure);
      wake_at = std::min(wake_at, feed.link.due);
      if (feed.link.open()) polled.push_back(&feed);
    }
    watched.assign({pollfd{stop_fd_, POLLIN, 0}, pollfd{signal_->fd(), POLLIN, 0}});
    const bool shared_polled = shared.open();
    // One cumulative report on the shared socket. Re-send after a new
    // opening even if no more events arrive. Never wait behind a full socket.
    if (!shared.held) reported = 0;
    const auto committed = signal_->history_committed.load();
    // While holding the socket is not read; a hang-up is reported whatever
    // is asked, so after one it is not polled until the message went out.
    short interests = hold ? short{0} : POLLIN;
    if (shared.held && committed > reported && !hang_up) interests |= POLLOUT;
    const bool shared_watched = shared_polled && interests != 0 && !(hold && hang_up);
    if (shared_watched) watched.push_back(pollfd{shared.fd, interests, 0});
    for (const auto *feed : polled) watched.push_back(pollfd{feed->link.fd, POLLIN, 0});
    if (::poll(watched.data(), watched.size(), PollMilliseconds(wake_at - Clock::now())) < 0)
      continue;  // EINTR.
    if (watched[0].revents != 0) return;
    now = Clock::now();
    std::size_t index = 2;
    if (shared_watched) {
      const auto ready = watched[index++].revents;
      if (hold) {
        if ((ready & (POLLERR | POLLHUP | POLLNVAL)) != 0) hang_up = true;
      } else if ((ready & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
        // Data queued before a hang-up is read first: the end is only
        // reported once no packet is left.
        Received received;
        if (auto failure = Receive(shared, received))
          SharedLost(shared, *failure);
        else if (received.message != nullptr && !Deliver(shared, received))
          hold = std::move(received);
      } else if (now >= shared.due) {
        SharedLost(shared, dead);
      }
      if (shared.open() && !hang_up && (ready & POLLOUT) != 0 &&
          (ready & (POLLERR | POLLHUP | POLLNVAL)) == 0) {
        link::ExecutionEventHistoryCommittedIn report;
        report.cursor = committed;
        const auto bytes = EncodeClientFrame(link::ExecutionEventMessage::history_committed, report);
        const auto sent = private_stream::SendPacket(
            shared.fd, private_stream::kLastPacket, bytes, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(bytes.size() + 1U)) {
          reported = committed;
        } else if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
          // The peer is gone; the packets it sent before are read first.
          hang_up = true;
        }
      }
    }
    for (auto *feed : polled) {
      if (watched[index++].revents != 0) {
        Received received;
        if (auto failure = Receive(feed->link, received))
          OwnLost(*feed, *failure);
        else if (received.message != nullptr)
          FeedOwn(*feed, received);
      } else if (now >= feed->link.due) {
        OwnLost(*feed, dead);
      }
    }
  }
}

std::optional<ExecutionEvents::LinkFailure> ExecutionEvents::Open(Link &link) {
  try {
    link.fd = root_.Connect(kExecutionEventsSocketFile, options_.connect_limit,
                            static_cast<int>(cat::kExecutionEventFrameAnswerBytes));
  } catch (const GatewayError &error) {
    // The stream is unavailable; the socket root's own failure is the cause.
    auto unavailable = Failure(kUnavailable, link::ErrorReason::event_stream_connect_failed);
    core::SetCause(unavailable, error.error());
    return LinkFailure{Shared(std::move(unavailable))};
  } catch (const std::exception &error) {
    return LinkFailure{Shared(core::CauseOf(
        error, std::string(kUnavailable), kProducer,
        link::ErrorReason::event_stream_connect_failed))};
  }
  // OD-470 (j): the hello, then the subscribe, at once (the host reads both
  // within its subscribe limit); a fresh connection has room for both.
  const auto deadline = Clock::now() + options_.connect_limit;
  const auto subscribe = EncodeEventStreamSubscribe(link.cursor);
  for (const std::string_view request : {std::string_view(hello_), std::string_view(subscribe)}) {
    const auto sent = private_stream::SendMessage(
        link.fd, stop_fd_, request, cat::kExecutionEventFrameRequestBytes, deadline);
    if (sent != private_stream::MessageSent::kSent)
      return LinkFailure{Shared(Failure(kUnavailable,
                                        link::ErrorReason::event_stream_open_not_sent))};
  }
  link.due = Clock::now() + options_.dead_link;
  return std::nullopt;
}

std::optional<ExecutionEvents::LinkFailure> ExecutionEvents::Receive(
    Link &link, Received &received) {
  // One packet (poll found the link readable; a zero wait takes none).
  const auto read = private_stream::ReadPacket(
      link.fd, -1, link.partial, cat::kExecutionEventFrameAnswerBytes, link.over,
      Clock::now());
  switch (read) {
    case private_stream::PacketRead::kMore:
    case private_stream::PacketRead::kTimedOut:
      return std::nullopt;
    case private_stream::PacketRead::kLast:
      break;
    case private_stream::PacketRead::kEnd:
      return LinkFailure{Shared(Failure(kUnavailable,
                                        link::ErrorReason::closed_by_peer))};
    case private_stream::PacketRead::kMalformed:
    default:
      return LinkFailure{Shared(Failure(kUnavailable,
                                        link::ErrorReason::stream_read_failed))};
  }
  if (link.over)
    return LinkFailure{Shared(Failure(kInvalid,
                                      link::ErrorReason::stream_message_oversized))};
  const auto *frame = VerifiedEventFrame(link.partial);
  if (frame == nullptr)
    return LinkFailure{Shared(Failure(kInvalid,
                                      link::ErrorReason::stream_message_invalid))};
  const auto type = frame->message_type();
  if (type == link::ExecutionEventMessage::error) {
    // The host's own typed error ends the link, whole and with its own
    // producer and text (C18, C21).
    auto failure = std::make_shared<core::ErrorDTO>();
    frame->message_as_error()->error()->UnPackTo(failure.get());
    return LinkFailure{std::move(failure)};
  }
  if (!link.held) {
    // The host's hello first, of this schema version (OD-470 (j), (v); C22).
    const auto *hello = frame->message_as_hello();
    if (hello == nullptr)
      return LinkFailure{Shared(Failure(kInvalid,
                                        link::ErrorReason::stream_hello_missing))};
    if (hello->schema_version() != cat::kExecutionEventFrameSchemaVersion)
      return LinkFailure{Shared(SchemaVersionMismatch(
          "execution_events", cat::kExecutionEventFrameSchemaVersion,
          hello->schema_version()))};
    link.held = true;
    link.partial.clear();
    link.due = Clock::now() + options_.dead_link;
    return std::nullopt;
  }
  received.type = type;
  switch (type) {
    case link::ExecutionEventMessage::snapshot:
      received.cursor = frame->message_as_snapshot()->cursor();
      break;
    case link::ExecutionEventMessage::heartbeat:
      received.cursor = frame->message_as_heartbeat()->cursor();
      break;
    case link::ExecutionEventMessage::event:
      received.cursor = frame->message_as_event()->event()->sequence();
      break;
    case link::ExecutionEventMessage::state:
    case link::ExecutionEventMessage::progress:
      break;
    default:
      return LinkFailure{Shared(Failure(kInvalid,
                                        link::ErrorReason::stream_message_invalid))};
  }
  // The consumers' JSON view, by the link schemas' one converter.
  static const int frame_table = link::schema_json::TableIndex("ExecutionEventFrame");
  try {
    received.message = std::make_shared<const CanonicalValue>(link::schema_json::ToCanonicalValue(
        reinterpret_cast<const flatbuffers::Table *>(frame), frame_table));
  } catch (const link::schema_json::SchemaJsonError &) {
    return LinkFailure{Shared(Failure(kInvalid,
                                      link::ErrorReason::stream_message_invalid))};
  }
  link.partial.clear();
  return std::nullopt;
}

bool ExecutionEvents::Deliver(Link &link, const Received &received) {
  const auto &message = received.message;
  // Only this thread pushes to the shared feed, so room seen now stays (a
  // consumer only takes; a resync moves the subscription off the feed).
  const auto subscribers = Subscribers();
  if (!std::all_of(subscribers.begin(), subscribers.end(),
                   [](const auto &subscriber) { return subscriber->HasRoom(); }))
    return false;
  if (received.type == link::ExecutionEventMessage::snapshot ||
      received.type == link::ExecutionEventMessage::state) {
    try {
      operations_.ApplyState(*message->find_object_member("state"));
    } catch (const GatewayError &error) {
      SharedLost(link, LinkFailure{Shared(error.error())});
      return true;
    }
    if (received.type == link::ExecutionEventMessage::snapshot) connected_.store(true);
  }
  const auto cursor = received.cursor;
  for (const auto &subscriber : subscribers) subscriber->Push(message, cursor, 0);
  // Advance only after the message was applied.
  if (cursor) {
    link.cursor = *cursor;
    cursor_.store(*cursor);
  }
  link.Delivered(options_);
  return true;
}

void ExecutionEvents::FeedOwn(OwnFeed &feed, const Received &received) {
  const auto cursor = received.cursor;
  if (feed.subscription->Push(received.message, cursor, feed.link.epoch) !=
      EventSubscription::PushResult::kPushed) {
    // A resync moved the subscription to a newer feed (this feed is read only
    // with room, so it is not full): the next rescan starts that one.
    feed.link.Disconnect();
    return;
  }
  if (cursor) feed.link.cursor = *cursor;
  feed.link.Delivered(options_);
}

void ExecutionEvents::SharedLost(Link &link, const LinkFailure &failure) {
  link.Lost(options_.backoff_maximum);
  // Unavailable, never stale, until the next snapshot.
  operations_.StreamLost();
  connected_.store(false);
  const auto message = Disconnected(*failure.error);
  // Behind the queued messages, which are all kept.
  for (const auto &subscriber : Subscribers()) subscriber->PushDisconnected(message);
}

void ExecutionEvents::OwnLost(OwnFeed &feed, const LinkFailure &failure) {
  feed.link.Lost(options_.backoff_maximum);
  // There is room: an own feed connects and reads only with room. A resync
  // in between makes it stale, and its own `disconnected` stands.
  static_cast<void>(feed.subscription->Push(
      Disconnected(*failure.error), std::nullopt, feed.link.epoch));
}

}  // namespace manyforge::headless::gateway
