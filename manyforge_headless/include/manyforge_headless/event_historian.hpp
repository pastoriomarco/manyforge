#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/signal_recording_limits.hpp>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/journal_record.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_headless/operator_alarm_owner.hpp>
#include <manyforge_private_stream/history_record.hpp>

namespace manyforge::headless {

/// v3 (stop state model): a Stop is recorded as the event kinds
/// `stop_event_accepted` and `stop_event_completed` with the
/// `manyforge.stop_event.v1` payload; pages, summaries and details carry
/// those events and are bumped with them. Each page and summary-page row
/// names the application start it belongs to (`application_start_id`).
inline constexpr std::string_view kHistorianEventSchemaVersion =
    "manyforge.historian_event.v3";
inline constexpr std::string_view kHistorianPageSchemaVersion =
    "manyforge.historian_page.v3";
inline constexpr std::string_view kHistorianSummaryPageSchemaVersion =
    "manyforge.historian_summary_page.v3";
inline constexpr std::string_view kHistorianEventSummarySchemaVersion =
    "manyforge.historian_event_summary.v4";
inline constexpr std::string_view kHistorianDetailSchemaVersion =
    "manyforge.historian_detail.v3";
inline constexpr std::string_view kHistorianCapturePageSchemaVersion =
    "manyforge.historian_capture_page.v1";
/// Program record versions whose producer-level (top-level) identity fields
/// alone are correlation attribution: the identities inside a flight
/// recorder's attempts and a count record's nodes stay in its payload
/// (detail, export) without filling the correlation index (OD-455).
inline constexpr std::array<std::string_view, 2> kProgramRecordTopLevelIdentitySchemaVersions{
    "manyforge.program_node_counts.v1", "manyforge.program_flight_recorder.v1"};
inline constexpr std::size_t kDefaultHistorianQueueCapacity = 1024U;
/// OD-495 (8 rule 2), C17: the writer queue holds, beyond its ordinary
/// capacity, a Stop share that only Stop records (IsHistorianStopRecord) take,
/// so a Stop record is never dropped for room ordinary records hold. Ordinary
/// records have no structural bound below the queue (a slow disk fills it), so
/// the share is held apart. Its size is the one shared constant
/// core::kJournalQueueStopReserve (OD-499 (49), C16): History records the
/// Kernel journal's Stop rows.
/// Minimum interval between the starts of two writer commits. Events that
/// arrive meanwhile wait in memory and share the next transaction.
inline constexpr std::chrono::milliseconds kDefaultHistorianCommitGap{50};
/// Upper bound of events in one writer transaction.
inline constexpr std::size_t kMaximumHistorianBatchEvents = 128U;
inline constexpr std::size_t kMaximumHistorianPageSize = 10000U;
/// OD-558 (2): a History read page examines at most this many rows below its
/// cursor (a process ceiling, twice the largest page). A page that ends there
/// before its limit is `truncated` with `next_before_sequence` at the oldest
/// row examined; it may be short or empty, and the reader continues at the
/// cursor until `truncated` is false. No read is bounded by time.
inline constexpr std::size_t kMaximumScannedRowsPerPage = 2U * kMaximumHistorianPageSize;
/// History's one record ceiling (a payload's canonical JSON), shared with
/// the writers (history_record.hpp; OD-510 (4)).
inline constexpr std::size_t kMaximumHistorianPayloadBytes =
    private_stream::history::kMaximumHistorianPayloadBytes;

/// A typed failure of History: the one error type, kept whole.
class EventHistorianError : public manyforge::core::TypedError {
public:
  explicit EventHistorianError(manyforge::core::ErrorDTO error);
  [[nodiscard]] const std::string &code() const noexcept;
};

struct HistorianEvent final {
  std::string event_id;
  std::string component;
  std::string event_type;
  std::string severity;
  std::int64_t occurred_at_ns;
  /// UTC nanoseconds since the epoch; nullopt: the record has no valid UTC
  /// time (a previous-session report whose marker held none).
  std::optional<std::int64_t> occurred_at_utc_ns;
  manyforge::content_identity::CanonicalValue payload;
  /// `payload`'s canonical JSON (RFC 8785), encoded once when the event is
  /// made (MakeHistorianEvent, HistoryEventFromWire): the size check, the
  /// identity, the payload digest and the stored text all use these bytes.
  std::string payload_json;
  /// An operation record's journal source position and its predecessor's
  /// (OD-571; carried on M5 since OD-589). Zero for every other record.
  std::uint64_t previous_operation_sequence{};
  std::uint64_t operation_sequence{};
};

[[nodiscard]] HistorianEvent
MakeHistorianEvent(std::string component, std::string event_type,
                   std::string severity, std::int64_t occurred_at_ns,
                   std::optional<std::int64_t> occurred_at_utc_ns,
                   manyforge::content_identity::CanonicalValue payload);
/// The same for a payload whose canonical JSON the caller already holds
/// (`payload_json` must be exactly `canonical_json(payload)`: a record
/// encoded for its own bound check, a stored row that parsed strictly).
[[nodiscard]] HistorianEvent
MakeHistorianEvent(std::string component, std::string event_type,
                   std::string severity, std::int64_t occurred_at_ns,
                   std::optional<std::int64_t> occurred_at_utc_ns,
                   manyforge::content_identity::CanonicalValue payload,
                   std::string payload_json);
[[nodiscard]] HistorianEvent
MakeAlarmLifecycleHistorianEvent(const AlarmLifecycleFact &fact);
/// A record's time of the host's own clocks, read back to back: its
/// CLOCK_MONOTONIC nanoseconds and its UTC nanoseconds, for a writer
/// outside the historian (the model receiver's refusal record).
struct HistorianRecordTime final {
  std::int64_t occurred_at_ns;
  std::int64_t occurred_at_utc_ns;
};
[[nodiscard]] HistorianRecordTime HostHistorianRecordTime();
[[nodiscard]] manyforge::content_identity::CanonicalValue
HistorianEventValue(const HistorianEvent &event);
/// Exact persisted digest form, as canonical JSON written around the
/// event's already encoded payload. Values written before the v2 wire
/// cutover keep their v1 numeric representation so an existing database
/// remains readable.
[[nodiscard]] std::string HistorianPersistenceJson(const HistorianEvent &event);
/// A Stop's own History record (`stop_event_accepted`,
/// `stop_event_completed`): it may take the writer queue's Stop share
/// (OD-495 (8 rule 2), C17).
[[nodiscard]] bool IsHistorianStopRecord(const HistorianEvent &event) noexcept;

struct HistorianStoredEvent final {
  std::uint64_t sequence;
  HistorianEvent event;
  std::optional<std::string> clock_owner{};
  bool wall_clock_regressed{};
  /// The application start the row belongs to (16 hex).
  std::string application_start_id{};
  /// The row's hash-chain link (OD-550 (6)): the digest of the row committed
  /// before it and its own. Set by a store read of a page; empty elsewhere.
  std::string chain_previous{};
  std::string chain_digest{};
};

/// Strict ISO-8601 UTC text as UTC nanoseconds, never a freshness or causal
/// clock: only where text times enter (a 0.4.x History file, a launcher's
/// marker file). Unknown, leap-second or out-of-int64 times remain
/// unavailable.
[[nodiscard]] std::optional<std::int64_t>
HistorianRecordedUtcNs(std::string_view wall) noexcept;
[[nodiscard]] std::string HistorianConditionSeverity(const HistorianEvent &event);

struct HistorianQuery final {
  std::optional<std::int64_t> start_ns;
  std::optional<std::int64_t> end_ns;
  std::set<std::string> components;
  std::set<std::string> event_types;
  std::optional<std::uint64_t> before_sequence;
  std::size_t limit{1000U};
  std::optional<std::int64_t> start_utc_ns{};
  std::optional<std::int64_t> end_utc_ns{};
  std::set<std::string> severities{};
  std::map<std::string, std::string> correlations{};
  std::optional<std::string> alarm_phase{};
  std::string search{};
  std::optional<std::string> clock_owner{};
  /// Restrict to one failure capture's protected sequence range.
  std::optional<std::uint64_t> capture_id{};
  /// One application start's rows (16 lowercase hex). Unset, a filter whose
  /// values restart at every start (run, operation, node attempt, Stop,
  /// action span) means the store's own start; other filters span all starts.
  std::optional<std::string> application_start_id{};
  /// One retention class's rows: `change_log`, `events` (routine, important
  /// and node attempts) or `signal_recordings` (OD-550 (7)).
  std::optional<std::string> retention_class{};
  /// Ascending exclusive cursor. Zero starts at the oldest kept row.
  std::optional<std::uint64_t> after_sequence{};
};

enum class HistorianPageGap { kHistoryCursorExpired };

struct HistorianPage final {
  std::vector<HistorianStoredEvent> events;
  bool truncated;
  std::optional<std::uint64_t> next_before_sequence;
  manyforge::content_identity::CanonicalValue retention{};
  /// The capture's evidence statement when the query selected one capture.
  manyforge::content_identity::CanonicalValue capture{};
  /// Oldest sequence in the store snapshot before filtering.
  std::optional<std::uint64_t> oldest_kept_sequence{};
  /// Exclusive continuation of a truncated ascending page, even if it is empty.
  std::optional<std::uint64_t> next_after_sequence{};
  /// A nonzero ascending cursor predates the oldest kept row.
  std::optional<HistorianPageGap> gap{};
};

/// Bounds of failure capture: protection of already-durable rows around an
/// ERROR/CRITICAL event, never a copied dump. Values are measured hypotheses;
/// the combined protection budget stays inside the page-image cap.
struct HistorianCaptureLimits final {
  std::size_t preceding_rows{1000U};
  std::int64_t preceding_bytes{2LL * 1024LL * 1024LL};
  std::size_t tail_rows{200U};
  std::chrono::milliseconds tail_duration{30000};
  std::int64_t capture_bytes{4LL * 1024LL * 1024LL};
  std::size_t live_captures{64U};
  std::int64_t protected_bytes{32LL * 1024LL * 1024LL};
  std::size_t recorded_triggers{32U};
};

/// The History file's ceiling (OD-591 Q-2): 7 days of continuous running,
/// measured as on-disk bytes with the search index, so it is the main file's
/// `max_page_count` (the write-ahead log comes on top). Reaching it is a full
/// disk (`historian_storage_full`).
inline constexpr std::int64_t kHistorianDatabaseByteLimit = 8LL * 1024LL * 1024LL * 1024LL;
/// On-disk bytes per record byte that sizes the record byte budgets under the
/// file ceiling (indexes, keys, summary and search index on top of the event
/// JSON). The sizing factor is pending measurement with a realistic mix.
inline constexpr std::int64_t kHistorianDiskBytesPerRecordByte = 4;
/// Maximum number of saved signal recordings.
inline constexpr std::int64_t kMaximumHistorianSignalRecordings = 64;
/// The change log's record byte budget (OD-597 D1: 512 MiB).
inline constexpr std::int64_t kDefaultHistorianChangeLogBytes = 512LL * 1024LL * 1024LL;
/// What the events classes share: the record bytes the ceiling allows, less
/// the failure capture budget, the change log and the signal recordings.
inline constexpr std::int64_t kDefaultHistorianEventBytes =
    kHistorianDatabaseByteLimit / kHistorianDiskBytesPerRecordByte - HistorianCaptureLimits{}.protected_bytes -
    kDefaultHistorianChangeLogBytes - kMaximumHistorianSignalRecordings * static_cast<std::int64_t>(core::kSignalRecordingBytes);

/// The record byte budget of each retention class (format 11, OD-550,
/// OD-591 Q-2), in class order: routine, important, node attempts, change
/// log, signal recordings. Each class prunes only its own unprotected rows,
/// oldest first. The store refuses a configuration whose budgets with the
/// capture budget could take the file past its ceiling.
struct HistorianClassBudgets final {
  /// Events share in the measured proportion 62/16/22; signal recordings
  /// hold the Q-8 count of the largest recordings.
  std::array<std::int64_t, 5> record_bytes{
      kDefaultHistorianEventBytes / 100 * 62, kDefaultHistorianEventBytes / 100 * 16,
      kDefaultHistorianEventBytes / 100 * 22, kDefaultHistorianChangeLogBytes,
      kMaximumHistorianSignalRecordings * static_cast<std::int64_t>(core::kSignalRecordingBytes)};
};

/// Monotonic nanoseconds of the writer process. Capture tails are timed only
/// on this clock; it is never compared across processes.
using HistorianWriterClock = std::function<std::int64_t()>;

/// OD-497 (19): called after each commit that stored a record, with the
/// newest committed sequence, on the committing thread and with no store
/// lock held. Commits on different threads may report out of order; the
/// value only rises within one call's view (LastCommittedSequence). Memory
/// work only: it must not block.
using HistorianCommitObserver = std::function<void(std::uint64_t last_sequence)>;

[[nodiscard]] manyforge::content_identity::CanonicalValue
HistorianPageValue(const HistorianPage &page);
/// Bounded list projection. Full event payloads remain available only through
/// HistorianDetailValue so a History list cannot make the Python control loop
/// parse and discard large nested records.
[[nodiscard]] manyforge::content_identity::CanonicalValue
HistorianSummaryPageValue(const HistorianPage &page);
/// Compact projection of an already validated original. Storage binds its
/// exact bytes to the original digest; list reads never decode full payloads.
/// It carries the record's one typed error as `code` and `reason` (C19,
/// OD-547), both absent when the record keeps none (C20). Built on the
/// History writer at append and on store open, never on a hot path.
[[nodiscard]] manyforge::content_identity::CanonicalValue HistorianSummaryEventValue(
    const HistorianEvent& event, std::optional<std::int64_t> occurred_at_utc_ns,
    const std::optional<std::string>& clock_owner, bool wall_clock_regressed);
[[nodiscard]] manyforge::content_identity::CanonicalValue HistorianSummaryEnvelopeValue(
    manyforge::content_identity::CanonicalValue::Array events, const HistorianPage& page);
[[nodiscard]] manyforge::content_identity::CanonicalValue
HistorianExportPageValue(const HistorianPage &page);
[[nodiscard]] manyforge::content_identity::CanonicalValue
HistorianDetailValue(const HistorianStoredEvent &stored);

class IEventHistoryStore {
public:
  enum class AppendStatus {
    kStored,
    kDuplicate,
    /// Handed to the store's owner, which writes it behind (Headless's link
    /// to the Manager): not written yet, so it does not advance this
    /// writer's committed operation position (OD-589 "written means
    /// written"; the owner returns its written watermark instead).
    kForwarded,
  };

  /// Result of a batch append: one status per committed leading event.
  /// When ``failure`` is set, ``events[statuses.size()]`` failed and was not
  /// committed; no later event of the batch was attempted. Without a failure,
  /// fewer statuses than events means the store's transaction bound deferred
  /// the rest (at least one event is always committed).
  struct AppendBatchResult {
    std::vector<AppendStatus> statuses;
    std::exception_ptr failure;
  };

  virtual ~IEventHistoryStore() = default;
  /// Cumulative events this writer could not deliver (queue overflow, store
  /// failures and events that could not be made into a History entry).
  /// Dropped events have no sequence; a store may only use this to mark
  /// coverage uncertain, never to place a loss exactly.
  virtual void ObserveDeliveryLoss(std::uint64_t cumulative_losses) {
    static_cast<void>(cumulative_losses);
  }
  /// OD-598 (6): this writer lost the operation record at `position` (its
  /// projection or its forwarding failed) for `cause`. A store whose owner
  /// writes the records (Headless's link to the Manager) passes it on, so
  /// the owner latches `writer_loss` with this writer's own cause; a local
  /// store ignores it (the writer latched it already).
  virtual void ObserveOperationLoss(std::uint64_t position, const manyforge::core::ErrorDTO &cause) {
    static_cast<void>(position);
    static_cast<void>(cause);
  }
  [[nodiscard]] virtual AppendStatus Append(const HistorianEvent &event) = 0;
  /// Append events in order. The default appends them one by one; a store
  /// may commit them together. A failure of the whole write may also be
  /// thrown, in which case nothing of the batch was committed.
  [[nodiscard]] virtual AppendBatchResult
  AppendBatch(std::span<const HistorianEvent> events);
  [[nodiscard]] virtual HistorianPage Query(const HistorianQuery &query) = 0;
  [[nodiscard]] virtual std::optional<HistorianStoredEvent>
  Read(std::uint64_t sequence) = 0;
  /// OD-589: a store whose owner writes behind (Headless's link) returns
  /// the owner's written watermark W on its writes connection. The writer
  /// thread polls this descriptor (-1: none) with its work wake and then
  /// calls ServiceOwnerReplies, which reads every reply waiting without
  /// blocking and returns the latest W (nullopt: none read).
  [[nodiscard]] virtual int OwnerReplyFd() const { return -1; }
  [[nodiscard]] virtual std::optional<std::uint64_t> ServiceOwnerReplies() {
    return std::nullopt;
  }
};

/// The whole retained History a process reads and writes (industrial
/// execution S1.10b, OD-416 D4): the store in the Manager
/// (SqliteEventHistoryStore), or Headless's link to it
/// (RemoteEventHistoryStore, history_link.hpp).
class IRetainedHistoryStore : public IEventHistoryStore {
public:
  /// Bounded newest-first list of failure captures (at most 32 per page).
  [[nodiscard]] virtual manyforge::content_identity::CanonicalValue Captures(
      std::optional<std::uint64_t> before_capture_id, std::size_t limit) = 0;
  [[nodiscard]] virtual manyforge::content_identity::CanonicalValue
  QuerySummaries(const HistorianQuery &query) = 0;
  /// Apply the export byte budget before decoding full retained records.
  [[nodiscard]] virtual HistorianPage QueryExport(const HistorianQuery &query) = 0;
  [[nodiscard]] virtual manyforge::content_identity::CanonicalValue Discover(
      const std::string &kind, const std::string &after, std::size_t limit,
      const std::optional<std::string> &application_start_id = std::nullopt) = 0;
  /// The record of one `event_id` (OD-547 (1)); nullopt when none is retained.
  [[nodiscard]] virtual std::optional<HistorianStoredEvent> ReadEvent(const std::string &event_id) = 0;
  /// The newest record of `event_type` keyed `kind` = `value` (a correlation
  /// key whose values do not restart at every start), by one seek of the key
  /// index; nullopt when none is retained.
  [[nodiscard]] virtual std::optional<HistorianStoredEvent>
  ReadNewestKeyed(const std::string &kind, const std::string &value, const std::string &event_type) = 0;
  virtual void Close() = 0;
  /// The store owner's writer health (`AsyncHistorianHealthValue`) and disk
  /// signals (`{queue_full, storage_full}`, OD-215) when the store is another
  /// process's; nullopt: this process's writer is the store's.
  [[nodiscard]] virtual std::optional<manyforge::content_identity::CanonicalValue>
  OwnerHealth() {
    return std::nullopt;
  }
  [[nodiscard]] virtual std::optional<manyforge::content_identity::CanonicalValue>
  OwnerDiskSignals() {
    return std::nullopt;
  }
  /// The owner's writer was in a loss episode at its last reading (memory;
  /// read each time the owner's disk signals or health are read).
  [[nodiscard]] virtual bool OwnerLosing() const { return false; }
  /// OD-589 restart seed: opens the kept writes connection for this
  /// application start's operation records and returns the owner's written
  /// watermark W at once (no wait for outstanding writes); nullopt when this
  /// process's writer is the store's (the chain then starts at 0).
  [[nodiscard]] virtual std::optional<std::uint64_t>
  OpenOperationWrites(const std::string &application_start_id) {
    static_cast<void>(application_start_id);
    return std::nullopt;
  }
};

/// History store in a directory. Its file is named by its format version,
/// ``history.v<N>.sqlite3``, and only that file is opened or created; a file
/// holding another format is refused (``historian_storage_foreign``). Earlier
/// History files in the directory are listed once at open, never opened, and
/// reported in the retention document.
class SqliteEventHistoryStore final : public IRetainedHistoryStore {
public:
  /// The current-format History file in ``directory``.
  [[nodiscard]] static std::filesystem::path DatabasePath(
      const std::filesystem::path &directory);
  /// The History format (the `<N>` of the file name) and each retention
  /// class's default record byte budget (HistorianClassBudgets{}), by class
  /// name.
  [[nodiscard]] static std::uint64_t FormatVersion() noexcept;
  [[nodiscard]] static std::vector<std::pair<std::string, std::uint64_t>> RetentionBudgets();

  /// ``application_start_id`` is the start whose Headless writes through
  /// this store (16 hex). Every appended row records it (the previous-session
  /// report and the alarm rows that embed it record the start the report
  /// describes), and a filter by an id minted inside a start (Program run,
  /// operation, node attempt, Stop, action span) that names no start matches
  /// only rows of this start.
  SqliteEventHistoryStore(
      const std::filesystem::path &directory, std::string application_start_id,
      HistorianCaptureLimits capture_limits = {},
      HistorianWriterClock writer_clock = {},
      HistorianCommitObserver commit_observer = {},
      HistorianClassBudgets class_budgets = {});
  ~SqliteEventHistoryStore() override;

  SqliteEventHistoryStore(const SqliteEventHistoryStore &) = delete;
  SqliteEventHistoryStore &operator=(const SqliteEventHistoryStore &) = delete;

  /// OD-497 (19): the sequence of the newest committed record (0: none),
  /// an atomic set after each commit; never reads the database.
  [[nodiscard]] std::uint64_t LastCommittedSequence() const noexcept;

  /// OD-553: whether the newest commit held a change-log record and so ran
  /// with synchronous=FULL (every other commit runs at NORMAL).
  [[nodiscard]] bool LastCommitDurable() const noexcept;

  /// OD-497 (20) M14: one read connection for one reading thread, for that
  /// thread's lifetime (a History server worker). Its reads take no lock:
  /// readers never wait for each other or for the writer (WAL). Answers
  /// and refusals are the store's own (Query ... Read). Closed before the
  /// store; one thread at a time.
  class Reader final {
  public:
    ~Reader();
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    [[nodiscard]] HistorianPage Query(const HistorianQuery &query);
    [[nodiscard]] manyforge::content_identity::CanonicalValue
    QuerySummaries(const HistorianQuery &query);
    [[nodiscard]] HistorianPage QueryExport(const HistorianQuery &query);
    [[nodiscard]] manyforge::content_identity::CanonicalValue
    Captures(std::optional<std::uint64_t> before_capture_id, std::size_t limit);
    [[nodiscard]] manyforge::content_identity::CanonicalValue Discover(
        const std::string &kind, const std::string &after, std::size_t limit,
        const std::optional<std::string> &application_start_id);
    [[nodiscard]] std::optional<HistorianStoredEvent> Read(std::uint64_t sequence);
    [[nodiscard]] std::optional<HistorianStoredEvent> ReadEvent(const std::string &event_id);
    [[nodiscard]] std::optional<HistorianStoredEvent>
    ReadNewestKeyed(const std::string &kind, const std::string &value, const std::string &event_type);

  private:
    friend class SqliteEventHistoryStore;
    struct Connection;
    Reader(SqliteEventHistoryStore &store, std::unique_ptr<Connection> connection);
    SqliteEventHistoryStore &store_;
    std::unique_ptr<Connection> connection_;
  };
  /// Opens a read connection (at configuration: a server worker's start).
  [[nodiscard]] std::unique_ptr<Reader> OpenReader();

  void ObserveDeliveryLoss(std::uint64_t cumulative_losses) override;
  [[nodiscard]] AppendStatus Append(const HistorianEvent &event) override;
  /// One transaction for the whole batch, one savepoint per event.
  [[nodiscard]] AppendBatchResult
  AppendBatch(std::span<const HistorianEvent> events) override;
  [[nodiscard]] HistorianPage Query(const HistorianQuery &query) override;
  /// Bounded newest-first list of failure captures (at most 32 per page).
  [[nodiscard]] manyforge::content_identity::CanonicalValue Captures(
      std::optional<std::uint64_t> before_capture_id, std::size_t limit) override;
  [[nodiscard]] manyforge::content_identity::CanonicalValue QuerySummaries(
      const HistorianQuery& query) override;
  /// Apply the export byte budget before decoding full retained records.
  [[nodiscard]] HistorianPage QueryExport(const HistorianQuery& query) override;
  /// A start-scoped kind (``program_run_id`` and the other ids minted
  /// inside a start) lists one start's values (``application_start_id``,
  /// else this store's start) in number order; other kinds span all starts.
  [[nodiscard]] manyforge::content_identity::CanonicalValue Discover(
      const std::string& kind, const std::string& after, std::size_t limit,
      const std::optional<std::string>& application_start_id = std::nullopt) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  Read(std::uint64_t sequence) override;
  [[nodiscard]] std::optional<HistorianStoredEvent> ReadEvent(const std::string &event_id) override;
  [[nodiscard]] std::optional<HistorianStoredEvent>
  ReadNewestKeyed(const std::string &kind, const std::string &value, const std::string &event_type) override;
  void Close() override;

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

/// History's writer health. A record History cannot take or write is dropped
/// and counted; nothing waits for it and nothing else is gated by it. (A full
/// queue or a full disk stops operation through the disk check, OD-215,
/// which reads `AsyncEventHistorian::DiskSignals`, not this health.)
struct AsyncHistorianHealth final {
  std::string schema_version;
  /// False during a loss episode: from the first dropped record until a
  /// successful write leaves the queue empty again.
  bool available;
  bool accepting;
  /// Advances whenever the loss cause or the episode changes.
  std::uint64_t health_generation;
  /// The latest loss cause of the current episode; empty outside one.
  std::optional<manyforge::core::ErrorDTO> error;
  std::size_t queue_depth;
  /// Ordinary capacity plus the Stop share: the most queue_depth can reach
  /// (OD-499 (49)).
  std::size_t queue_capacity;
  bool write_in_flight;
  std::uint64_t accepted_count;
  std::uint64_t delivered_count;
  std::uint64_t duplicate_count;
  /// Records dropped because the queue was full.
  std::uint64_t overflow_count;
  /// Records dropped because they could not be made into a History entry or
  /// their write failed, and those a remote writer lost.
  std::uint64_t delivery_failure_count;
};

[[nodiscard]] manyforge::content_identity::CanonicalValue
AsyncHistorianHealthValue(const AsyncHistorianHealth &health);

/// What the Headless disk check (OD-215) reads from History's writer, under
/// the writer's own lock only.
struct AsyncHistorianDiskSignals final {
  /// Set when a record is dropped because the queue is full; cleared when a
  /// batch, written or not, leaves the queue empty.
  bool queue_full;
  /// The current loss episode's latest cause is a write that found the disk
  /// full (`historian_storage_full`).
  bool storage_full;
};

class AsyncEventHistorian final {
public:
  explicit AsyncEventHistorian(
      std::shared_ptr<IEventHistoryStore> store,
      std::size_t queue_capacity = kDefaultHistorianQueueCapacity,
      std::chrono::milliseconds commit_gap = kDefaultHistorianCommitGap);
  ~AsyncEventHistorian();

  AsyncEventHistorian(const AsyncEventHistorian &) = delete;
  AsyncEventHistorian &operator=(const AsyncEventHistorian &) = delete;

  /// Non-blocking with respect to durable storage. Returns false when the
  /// bounded in-memory delivery queue cannot accept the event: it is dropped
  /// and counted.
  [[nodiscard]] bool TryEnqueue(HistorianEvent event);
  /// As TryEnqueue, but `event` is moved from only when taken: an operation
  /// record the full queue refuses stays with the caller, who holds it and
  /// pauses its intake until room (OD-589 (f), the Manager's M5 writes).
  [[nodiscard]] bool TryEnqueueOrKeep(HistorianEvent &event);
  /// One journal cursor per start. Capacity, handoff and advancing it are
  /// one decision. On kAwaitingRoom the journal keeps the row at that
  /// cursor and the writer wakes the pump when its class has room.
  enum class OperationIngest { kIngested, kAlreadyIngested, kIdentityConflict, kAwaitingRoom };
  [[nodiscard]] OperationIngest IngestOperation(
      std::uint64_t sequence, std::string digest,
      std::variant<HistorianEvent, core::ErrorDTO> projected);
  [[nodiscard]] std::uint64_t IngestedOperationSequence() const;
  void SetOperationRoomWake(std::function<void()> wake);
  /// OD-589 restart seed: before the first operation record, both the
  /// ingested and the committed position start at the owner's written
  /// watermark W (the pump then resumes strictly after it).
  void SeedOperationChain(std::uint64_t written);
  /// OD-589 (c): called once per finished batch, outside the lock, when the
  /// committed position moved, a chain failure was latched, the queue had
  /// room again or a batch left it empty (the Manager's M5 transport and
  /// shutdown coordinator).
  void SetProgressWake(std::function<void()> wake);
  /// A failure of the operation record chain, latched once (the first):
  /// `chain_break` a written record whose predecessor is not the committed
  /// position (expected) but another (received); `writer_loss` an operation
  /// record this writer could not write (its position and the historian
  /// cause). W never advances after it (OD-589 (e)).
  struct OperationChainFailure final {
    enum class Kind { kChainBreak, kWriterLoss };
    Kind kind{};
    /// The operation position of the record concerned.
    std::uint64_t position{};
    std::uint64_t expected_predecessor{};
    std::uint64_t received_predecessor{};
    std::optional<manyforge::core::ErrorDTO> cause;
  };
  [[nodiscard]] std::optional<OperationChainFailure> ChainFailure() const;
  /// An operation record could not be made into an entry before it reached
  /// the queue (the Manager's M5 decode): counted as a delivery failure and
  /// latched as writer loss at `position`.
  void ReportOperationLoss(std::uint64_t position, manyforge::core::ErrorDTO error);
  /// A committed fact could not be made into a History entry (for example
  /// during encoding): it is counted as dropped like any other lost record.
  void ReportDeliveryFailure(manyforge::core::ErrorDTO error);
  /// `lost` more records another process's writer lost, counted like this
  /// writer's own. With `cause` they are part of a loss episode here (health,
  /// alarm, `historian_records_lost` row); without, that writer has a
  /// historian that does both, so they are only counted.
  void ReportRemoteLosses(std::uint64_t lost, std::optional<manyforge::core::ErrorDTO> cause);
  [[nodiscard]] std::uint64_t CommittedOperationSequence() const noexcept {
    return committed_operation_sequence_.load();
  }
  [[nodiscard]] AsyncHistorianHealth Health() const;
  /// The disk check's reading; takes only this writer's lock (memory only).
  [[nodiscard]] AsyncHistorianDiskSignals DiskSignals() const;
  [[nodiscard]] bool WaitUntilIdle(std::chrono::milliseconds timeout) const;
  void Shutdown();

private:
  void Run();
  /// Moves from `event` only when it is queued.
  [[nodiscard]] bool EnqueueLocked(HistorianEvent &&event);
  /// Starts or continues the loss episode with this cause. The writer logs
  /// one line per episode, outside the lock.
  void MarkLossLocked(manyforge::core::ErrorDTO error);

  std::shared_ptr<IEventHistoryStore> store_;
  std::size_t queue_capacity_;
  std::chrono::milliseconds commit_gap_;
  mutable std::mutex mutex_;
  mutable std::condition_variable condition_;
  mutable std::condition_variable idle_condition_;
  std::uint64_t ingested_operation_sequence_{};
  std::string operation_record_digest_;
  std::atomic<std::uint64_t> committed_operation_sequence_{};
  std::function<void()> operation_room_wake_;
  std::function<void()> progress_wake_;
  std::optional<OperationChainFailure> chain_failure_;
  /// The latched writer loss not yet passed to the store
  /// (ObserveOperationLoss), sent by the writer thread before its next write.
  bool operation_loss_unobserved_{};
  /// The writer's work wake (an eventfd), polled with the store's reply
  /// descriptor when the store has one (OD-589); raised with `condition_`.
  int work_wake_fd_{-1};
  void NotifyWorkLocked();
  std::size_t awaiting_queue_limit_{};
  std::deque<HistorianEvent> queue_;
  /// The batch being written, moved out of `queue_` under the lock and read
  /// by the writer outside it (producers only read it, in the rare duplicate
  /// check); written only by the writer under the lock. Its records count
  /// against the queue's capacity until confirmed.
  std::vector<HistorianEvent> in_flight_;
  /// The writer's spare batch buffer, swapped with `in_flight_` once a batch
  /// is confirmed: the confirmed records are freed after the lock is
  /// released. Writer only.
  std::vector<HistorianEvent> spent_;
  /// Identities of the queued events (in flight included): the duplicate
  /// check is one lookup.
  std::unordered_set<std::string> queued_ids_;
  std::optional<std::chrono::steady_clock::time_point> last_commit_;
  bool accepting_{true};
  bool stop_requested_{};
  bool write_in_flight_{};
  /// A loss episode: from the first dropped record until a successful write
  /// leaves the queue empty.
  bool loss_active_{};
  /// OD-215: a record was dropped because the queue was full, and no batch
  /// has left the queue empty since.
  bool queue_full_{};
  /// The episode's one log line, until the writer writes it.
  std::optional<std::string> unlogged_loss_;
  /// The current episode's first and last loss: host CLOCK_MONOTONIC and UTC
  /// nanoseconds. When the episode ends, the writer appends one
  /// `historian_records_lost` row with them.
  std::pair<std::int64_t, std::int64_t> first_loss_{};
  std::pair<std::int64_t, std::int64_t> last_loss_{};
  /// Losses counted when the previous episode ended, and those another
  /// writer's historian reports.
  std::uint64_t reported_losses_{};
  std::uint64_t health_generation_{};
  std::optional<manyforge::core::ErrorDTO> error_;
  std::uint64_t accepted_count_{};
  std::uint64_t delivered_count_{};
  std::uint64_t duplicate_count_{};
  std::uint64_t overflow_count_{};
  std::uint64_t delivery_failure_count_{};
  std::thread worker_;
};

} // namespace manyforge::headless
