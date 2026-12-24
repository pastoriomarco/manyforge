#include "execution_host_history_record.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_private_stream/history_record.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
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

/// The records of this process History did not take: how many, how many it was
/// told, and whether this episode's first was logged.
struct Losses final {
  std::atomic<std::uint64_t> lost{0U};
  std::atomic<std::uint64_t> told{0U};
  std::atomic<bool> logged{false};
};
[[nodiscard]] Losses &HostLosses() noexcept {
  static Losses losses;
  return losses;
}

/// A writer epoch as error references write it: 16 lowercase hex digits.
[[nodiscard]] std::string EpochText(const std::uint64_t epoch) {
  std::array<char, 17> text{};
  static_cast<void>(std::snprintf(text.data(), text.size(), "%016" PRIx64, epoch));
  return text.data();
}

/// Sends the loss count on an opened writes connection when History does not
/// know it yet. `writer` names whose cumulative count it is.
[[nodiscard]] bool SendLosses(const int fd, const private_stream::Deadline until) {
  auto &losses = HostLosses();
  const auto lost = losses.lost.load(std::memory_order_acquire);
  if (lost == losses.told.load(std::memory_order_acquire)) return true;
  const auto message = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"loss", CanonicalValue(std::to_string(lost))},
      {"writer", CanonicalValue(std::string(HostHistoryRecord::kComponent))},
      {"writer_epoch", CanonicalValue(EpochText(HostHistoryRecord::References().writer_epoch()))}}));
  if (private_stream::SendMessage(fd, -1, message, history::kMaximumHistoryMessageBytes, until) !=
      private_stream::MessageSent::kSent)
    return false;
  auto told = losses.told.load(std::memory_order_acquire);
  while (told < lost && !losses.told.compare_exchange_weak(told, lost, std::memory_order_acq_rel)) {
  }
  losses.logged.store(false, std::memory_order_release);
  return true;
}

[[nodiscard]] std::int64_t MonotonicNs() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

[[nodiscard]] std::string_view SeverityName(const core::LogSeverity severity) noexcept {
  switch (severity) {
    case core::LogSeverity::kInfo: return "INFO";
    case core::LogSeverity::kWarning: return "WARN";
    case core::LogSeverity::kError: break;
  }
  return "ERROR";
}

}  // namespace

std::uint64_t HostHistoryRecord::Lost() noexcept {
  return HostLosses().lost.load(std::memory_order_acquire);
}

void HostHistoryRecord::CountLost() noexcept {
  HostLosses().lost.fetch_add(1U, std::memory_order_acq_rel);
}

void HostHistoryRecord::NoteLost(const std::string_view what) noexcept {
  CountLost();
  LogLost(what);
}

void HostHistoryRecord::LogLost(const std::string_view what) noexcept {
  if (HostLosses().logged.exchange(true, std::memory_order_acq_rel)) return;
  try {
    core::LogLine(core::LogSeverity::kError,
                  core::LogText("History did not take a record of the execution host: ", what),
                  "history_records_lost");
  } catch (...) {
  }
}

bool HostHistoryRecord::TellLosses(const std::filesystem::path &manager_run_root) noexcept {
  auto &losses = HostLosses();
  if (losses.lost.load(std::memory_order_acquire) == losses.told.load(std::memory_order_acquire))
    return true;
  const int fd = ConnectNow(manager_run_root);
  if (fd < 0) return false;
  bool sent = false;
  try {
    const private_stream::Deadline until = private_stream::FramingClock::now();
    sent = private_stream::SendMessage(fd, -1, content_identity::canonical_json(history::HistoryWritesRequest()),
                                       history::kMaximumHistoryMessageBytes,
                                       until) == private_stream::MessageSent::kSent &&
           SendLosses(fd, until);
  } catch (...) {
  }
  ::close(fd);
  return sent;
}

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
    const auto code = whole.code;
    Mint(manager_run_root, code, "ERROR", MonotonicNs(),
         history::HistoryUtcNs(std::chrono::system_clock::now()),
         Fitted(producer, std::move(whole), reference, step_errors));
    if (kept_) core::SetReference(error, reference);
  } catch (...) {
    kept_ = false;
    if (!manager_run_root.empty()) NoteLost(error.code);
  }
}

HostHistoryRecord::HostHistoryRecord(const std::filesystem::path &manager_run_root, const std::string_view producer,
                                     const core::ErrorDTO &error, const Taken &taken,
                                     const std::optional<core::ErrorDTO> &source) {
  try {
    core::ErrorDTO whole = error;
    core::SetReference(whole, taken.reference);
    const std::array<std::optional<core::ErrorDTO>, 1U> steps{source};
    Mint(manager_run_root, error.code, SeverityName(taken.severity), taken.occurred_at_ns,
         taken.occurred_at_utc_ns, Fitted(producer, std::move(whole), taken.reference, steps));
  } catch (...) {
    kept_ = false;
    if (!manager_run_root.empty()) NoteLost(error.code);
  }
}

CanonicalValue HostHistoryRecord::Fitted(const std::string_view producer, core::ErrorDTO whole,
                                         const core::ErrorReference &reference,
                                         const std::span<const std::optional<core::ErrorDTO>> step_errors) {
  auto payload = Payload(producer, whole, reference, step_errors);
  auto json = content_identity::canonical_json(payload);
  // Each pass shortens the kept text by the overshoot (its JSON form is at
  // least as long as its bytes), so the loop ends within one pass.
  while (json.size() > history::kMaximumHistorianPayloadBytes && whole.external_text != nullptr &&
         !whole.external_text->text.empty()) {
    const auto over = json.size() - history::kMaximumHistorianPayloadBytes;
    auto &text = whole.external_text->text;
    const auto limit = text.size() > over ? text.size() - over : 0U;
    const auto cut = whole.code == "fault_process_exited" ? link::CutToSuffixCeiling(text, limit)
                                                          : link::CutToCeiling(text, limit);
    text = std::string(cut.text);
    whole.external_text->cut = true;
    payload = Payload(producer, whole, reference, step_errors);
    json = content_identity::canonical_json(payload);
  }
  return payload;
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
                             const std::string_view severity, const std::int64_t occurred_at_ns,
                             const std::int64_t utc_ns, CanonicalValue payload) noexcept {
  try {
    const auto json = content_identity::canonical_json(payload);
    auto event_id = history::HistoryEventId(kComponent, code, severity, occurred_at_ns, utc_ns, json);
    request_ = content_identity::canonical_json(history::HistoryWritesRequest());
    event_ = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
        {"event", history::HistoryEventWireValue(event_id, std::string(kComponent), std::string(code),
                                                 std::string(severity), occurred_at_ns, utc_ns,
                                                 std::move(payload))}}));
    fd_ = ConnectNow(manager_run_root);
    kept_ = fd_ >= 0;
  } catch (...) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    kept_ = false;
  }
  // Without a Manager there is no History to lose the record.
  if (!kept_ && !manager_run_root.empty()) NoteLost(event_.empty() ? code : std::string_view(event_));
}

HostHistoryRecord::~HostHistoryRecord() {
  if (fd_ < 0) return;
  // Never sent, though its error may carry the reference.
  ::close(fd_);
  NoteLost(event_);
}

bool HostHistoryRecord::Write(const std::chrono::milliseconds deadline) noexcept {
  if (fd_ < 0) return false;
  bool sent = false;
  try {
    const private_stream::Deadline until = private_stream::FramingClock::now() + deadline;
    sent = private_stream::SendMessage(fd_, -1, request_, history::kMaximumHistoryMessageBytes, until) ==
               private_stream::MessageSent::kSent &&
           SendLosses(fd_, until) &&
           private_stream::SendMessage(fd_, -1, event_, history::kMaximumHistoryMessageBytes, until) ==
               private_stream::MessageSent::kSent;
  } catch (...) {
  }
  ::close(fd_);
  fd_ = -1;
  if (!sent) NoteLost(event_);
  return sent;
}

HostErrorHistory::HostErrorHistory(std::filesystem::path manager_run_root,
                                   const std::chrono::nanoseconds quiet)
    : root_(std::move(manager_run_root)), quiet_(quiet) {
  waiting_.reserve(kCapacity);
  thread_ = std::jthread([this](const std::stop_token stop) {
    ::pthread_setname_np(::pthread_self(), "mf_host_errors");
    Run(stop);
  });
}

HostErrorHistory::~HostErrorHistory() { Close(); }

bool HostErrorHistory::Report(HostErrorReport report) noexcept {
  using Kind = HostErrorReport::Kind;
  // Everything that allocates is made before the lock.
  auto id = std::move(report.key);
  if (report.kind == Kind::kOccurred) {
    // The same failure again; another cause under the same key is its own record.
    const auto add = [&id](const std::string &code, const std::optional<core::ErrorReason> &reason) {
      id += '|';
      id += code;
      if (reason) id += '/' + std::to_string(static_cast<unsigned>(*reason));
    };
    add(report.error.code, report.error.reason);
    if (report.error.cause) add(report.error.cause->code, report.error.cause->reason);
  }
  std::optional<std::uint64_t> late_by_ns;
  if (const auto *const details = core::DetailsOf<link::ErrorDetailsHostEventT>(report.error);
      details != nullptr && details->late_by_ns.has_value())
    late_by_ns = *details->late_by_ns;
  const auto at_ns = MonotonicNs();
  const auto at_utc_ns = history::HistoryUtcNs(std::chrono::system_clock::now());
  bool lost = false;
  {
    const std::lock_guard lock(mutex_);
    if (closed_) return false;
    const auto now = Clock::now();  // under the lock: in the order of the reports
    const auto open = std::find_if(open_.begin(), open_.end(), [&](const Open &entry) {
      return entry.used && entry.id == id;
    });
    if (report.kind == Kind::kCleared) {
      if (open == open_.end() || open->gone_at) return true;
      open->gone_at = now;
    } else if (open != open_.end()) {
      open->count += report.occurrences;
      open->late_by_ns = std::max(open->late_by_ns, late_by_ns);
      open->gone_at = open->condition ? std::nullopt : std::optional(now);
      return true;
    } else if (const auto free = std::find_if(open_.begin(), open_.end(),
                                              [](const Open &entry) { return !entry.used; });
               free != open_.end()) {
      free->used = true;
      free->id = std::move(id);
      free->condition = report.kind == Kind::kRaised;
      free->count = report.occurrences;
      free->late_by_ns = late_by_ns;
      free->first_at = now;
      free->gone_at = free->condition ? std::nullopt : std::optional(now);
      waiting_.push_back({std::move(report), at_ns, at_utc_ns,
                          static_cast<std::size_t>(free - open_.begin())});
    } else {
      lost = true;
      if (!overflow_) overflow_.emplace(std::move(report));
    }
  }
  if (lost) HostHistoryRecord::CountLost();
  changed_.notify_one();
  return true;
}

std::optional<core::ErrorReference> HostErrorHistory::Record(const core::ErrorDTO &error,
                                                             const core::LogSeverity severity) noexcept {
  const auto reference = HostHistoryRecord::References().Next();
  const std::string_view producer = error.producer.empty() ? std::string_view("kernel") : error.producer;
  HostHistoryRecord record(root_, producer, error,
                           {reference, MonotonicNs(),
                            history::HistoryUtcNs(std::chrono::system_clock::now()), severity},
                           std::nullopt);
  return record.Write(std::chrono::milliseconds::zero()) ? std::optional(reference) : std::nullopt;
}

void HostErrorHistory::TakeEndedLocked(const Clock::time_point now, const bool final,
                                       std::vector<Ended> &ended) noexcept {
  for (std::size_t index = 0U; index < open_.size(); ++index) {
    auto &entry = open_[index];
    if (!entry.used || !entry.gone_at || (!final && now - *entry.gone_at < quiet_)) continue;
    ended.push_back({index, std::move(entry.id), entry.condition || entry.count > 1U, entry.count,
                     entry.late_by_ns, *entry.gone_at - entry.first_at});
    entry.used = false;
  }
}

void HostErrorHistory::Write(Waiting &waiting, const std::chrono::milliseconds deadline) noexcept {
  const auto &report = waiting.report;
  const auto reference = HostHistoryRecord::References().Next();
  HostHistoryRecord record(root_, report.error.producer, report.error,
                           {reference, waiting.occurred_at_ns, waiting.occurred_at_utc_ns, report.severity},
                           report.source);
  const bool sent = record.Write(deadline);
  auto &first = first_[waiting.open];
  first = {};
  first.code = report.error.code;
  first.reason = report.error.reason;
  first.producer = report.error.producer;
  if (sent) first.reference = std::make_unique<core::ErrorReference>(reference);
}

void HostErrorHistory::WriteEnd(const Ended &ended, const std::chrono::milliseconds deadline) noexcept {
  link::ErrorDetailsHostEventT details;
  details.count = ended.count;
  details.duration_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(ended.lasted).count());
  details.late_by_ns = ended.late_by_ns;
  auto error = core::MakeError("execution_host_condition_ended", std::move(details));
  error.producer = "kernel";
  error.cause = std::make_unique<core::ErrorCause>(std::move(first_[ended.open]));
  HostHistoryRecord record(root_, error.producer, error,
                           {HostHistoryRecord::References().Next(), MonotonicNs(),
                            history::HistoryUtcNs(std::chrono::system_clock::now()),
                            core::LogSeverity::kInfo},
                           std::nullopt);
  record.Write(deadline);
}

void HostErrorHistory::Run(const std::stop_token &stop) noexcept {
  std::vector<Waiting> batch;
  batch.reserve(kCapacity);
  std::vector<Ended> ended;
  ended.reserve(kCapacity);
  // Once the stop came, all sends share one deadline.
  std::optional<Clock::time_point> close_by;
  const auto room = [&] {
    if (!stop.stop_requested()) return kSendDeadline;
    if (!close_by) close_by = Clock::now() + kSendDeadline;
    return std::max(std::chrono::milliseconds::zero(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(*close_by - Clock::now()));
  };
  const auto reported = [this] { return !waiting_.empty() || overflow_.has_value(); };
  while (true) {
    const bool last = stop.stop_requested();
    std::optional<HostErrorReport> overflow;
    {
      std::unique_lock lock(mutex_);
      std::optional<Clock::time_point> due;
      const auto gone = [](const Open &entry) { return entry.used && entry.gone_at.has_value(); };
      for (const auto &entry : open_)
        if (gone(entry)) due = due ? std::min(*due, *entry.gone_at + quiet_) : *entry.gone_at + quiet_;
      // An untold loss count is offered again; otherwise only a report, an end
      // due or the stop wakes the thread.
      if (!last && !reported()) {
        if (HostHistoryRecord::Lost() != HostLosses().told.load(std::memory_order_acquire)) {
          const auto retry = Clock::now() + kLossRetry;
          due = due ? std::min(*due, retry) : retry;
        }
        // A later clear's end is due after the one waited for.
        if (due)
          static_cast<void>(changed_.wait_until(lock, stop, *due, reported));
        else
          static_cast<void>(changed_.wait(lock, stop, [&] {
            return reported() || std::any_of(open_.begin(), open_.end(), gone);
          }));
      }
      batch.swap(waiting_);
      overflow.swap(overflow_);
      TakeEndedLocked(Clock::now(), last, ended);
    }
    for (auto &waiting : batch) Write(waiting, room());
    batch.clear();
    for (const auto &entry : ended)
      if (entry.recorded) WriteEnd(entry, room());
    ended.clear();
    if (overflow)
      HostHistoryRecord::LogLost(core::ErrorJson(overflow->source ? *overflow->source : overflow->error));
    const bool told = HostHistoryRecord::TellLosses(root_);
    if (!last) continue;
    if (!told)
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("The Manager's History was not told of lost execution host records: ",
                                  HostHistoryRecord::Lost()),
                    "history_records_lost");
    return;
  }
}

void HostErrorHistory::Close() noexcept {
  std::call_once(close_once_, [this] {
    {
      const std::lock_guard lock(mutex_);
      closed_ = true;
    }
    thread_.request_stop();
    thread_.join();
  });
}

HostHistoryStream::~HostHistoryStream() {
  if (fd_ >= 0) ::close(fd_);
}

bool HostHistoryStream::Send(const std::string_view event_type, const std::string_view severity,
                             CanonicalValue payload, const std::chrono::milliseconds deadline) noexcept {
  try {
    const auto json = content_identity::canonical_json(payload);
    if (json.size() > history::kMaximumHistorianPayloadBytes) return false;
    const private_stream::Deadline until = private_stream::FramingClock::now() + deadline;
    if (fd_ < 0) {
      fd_ = ConnectNow(root_);
      if (fd_ < 0) return false;
      const auto request = content_identity::canonical_json(history::HistoryWritesRequest());
      if (private_stream::SendMessage(fd_, -1, request, history::kMaximumHistoryMessageBytes, until) !=
          private_stream::MessageSent::kSent) {
        ::close(fd_);
        fd_ = -1;
        return false;
      }
    }
    const auto occurred_at_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const auto utc_ns = history::HistoryUtcNs(std::chrono::system_clock::now());
    const auto event_id = history::HistoryEventId(HostHistoryRecord::kComponent, event_type, severity, occurred_at_ns, utc_ns, json);
    const auto message = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
        {"event", history::HistoryEventWireValue(event_id, std::string(HostHistoryRecord::kComponent), std::string(event_type),
                                                 std::string(severity), occurred_at_ns, utc_ns,
                                                 std::move(payload))}}));
    if (private_stream::SendMessage(fd_, -1, message, history::kMaximumHistoryMessageBytes, until) ==
        private_stream::MessageSent::kSent)
      return true;
    ::close(fd_);
    fd_ = -1;
    return false;
  } catch (...) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    return false;
  }
}

}  // namespace manyforge::roboplan_backend::host_detail
