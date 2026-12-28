#include "manyforge_headless/event_historian.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <span>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/application_identity.hpp>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr int kHistorianApplicationId = 0x4D464548;
constexpr int kHistorianUserVersion = 11;
/// A maximal record (256-KiB payload plus its bounded envelope) always fits
/// one capture, so a trigger is never dropped for its size.
constexpr std::int64_t kMinimumCaptureBytes = 512LL * 1024LL;
/// Log pages after which the writer checkpoints (SQLite's default cadence).
constexpr std::int64_t kWalCheckpointPages = 1000;
/// Unreclaimed log above this refuses new writes until a checkpoint succeeds.
constexpr std::int64_t kMaximumWalBacklogBytes = 64LL * 1024LL * 1024LL;
/// Record bytes after which a batch stops taking further events, so one
/// transaction's log overshoot past the reclaim threshold stays bounded.
constexpr std::int64_t kMaximumBatchRecordBytes = 4LL * 1024LL * 1024LL;
/// Log file size kept after a checkpoint resets the log.
constexpr std::int64_t kWalRetainedBytes = 4LL * 1024LL * 1024LL;
constexpr int kBusyTimeoutMilliseconds = 1000;
constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
// Six <=1024-byte identities, a <=256-byte node type, the integer times and
// fixed fields fit below 48 KiB even with 6-byte JSON escapes.
constexpr std::size_t kMaximumSummaryBytes = 64U * 1024U;

/// Retention classes (format 11), in partition order. Each class keeps at
/// most its own record byte budget
/// (HistorianClassBudgets: OD-550, OD-591 Q-2); a class prunes only its own
/// rows, oldest first, so a long run's node rows never prune the Applies,
/// Enables and moves before them, and events and signal recordings never
/// prune the change log. A signal recording is its `signal_recording_saved`
/// header and its segments; class 4 prunes whole recordings, oldest first, by
/// its byte budget and by the incident count bound (Q-8).
constexpr std::array<std::string_view, 5> kRetentionClasses{
    "routine", "important", "node_attempts", "change_log", "signal_recordings"};
constexpr std::int64_t kNodeAttemptClass = 2;
constexpr std::int64_t kChangeLogClass = 3;
constexpr std::int64_t kSignalRecordingClass = 4;
/// The change log: the closed list of record kinds that are changes of the
/// cell (OD-550 (1)). The class is derived from the event type; producers
/// carry no class.
constexpr std::array<std::string_view, 6> kChangeLogEventTypes{
    "application_started", "apply_finished", "applied_content", "applied_content_segment",
    "system_time_changed", "history_exported"};
constexpr std::array<std::string_view, 2> kSignalRecordingEventTypes{
    "signal_recording_saved", "signal_recording_segment"};
/// An applied document's segment is keyed by its document and its place,
/// `<content_digest>/<segment_index>`, derived by the store from the payload
/// (G slice 2): a re-Apply finds a segment already kept by one index seek.
/// `p` is the payload JSON as SQL.
std::string ContentSegmentKey(const std::string &p) {
  return "json_extract(" + p + ",'$.content_digest')||'/'||json_extract(" + p + ",'$.segment_index')";
}
std::string IsContentSegment(const std::string &p) {
  return "json_type(" + p + ",'$.content_digest')='text' AND json_type(" + p + ",'$.segment_index')='integer'";
}

// ``historian_events.application_start_id`` is the start a row belongs to
// (format 7): the start whose Headless wrote it, or, for the previous-session
// report and the alarm rows that embed it, the start the report describes. It
// is a filter of its own and scopes filters by ids minted inside a start.
// Format 7 also keys a Stop by its event id (``stop_event_id``, stop state
// model): the two rows of one Stop event and the operations it stopped share it.
constexpr std::string_view kSchema = R"sql(
CREATE TABLE historian_metadata (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  schema_id TEXT NOT NULL,
  schema_version INTEGER NOT NULL
) STRICT;
CREATE TABLE historian_events (
  sequence INTEGER PRIMARY KEY AUTOINCREMENT,
  event_id TEXT NOT NULL UNIQUE,
  component TEXT NOT NULL,
  event_type TEXT NOT NULL,
  severity TEXT NOT NULL,
  occurred_at_ns INTEGER NOT NULL,
  payload_json TEXT NOT NULL,
  payload_digest TEXT NOT NULL,
  event_digest TEXT NOT NULL,
  application_start_id TEXT NOT NULL,
  chain_previous TEXT NOT NULL,
  chain_digest TEXT NOT NULL
) STRICT;
CREATE INDEX historian_events_time_idx
  ON historian_events(occurred_at_ns DESC, sequence DESC);
CREATE INDEX historian_events_component_idx
  ON historian_events(component, sequence DESC);
CREATE INDEX historian_events_type_idx
  ON historian_events(event_type, sequence DESC);
CREATE INDEX historian_events_start_idx
  ON historian_events(application_start_id, sequence DESC);
)sql";

// Secondary indexes live with the immutable event, never in another service.
constexpr std::string_view kQueryIndexSchema = R"sql(
ALTER TABLE historian_metadata ADD COLUMN prior_pruning_known INTEGER NOT NULL DEFAULT 0;
ALTER TABLE historian_events ADD COLUMN occurred_at_utc_ns INTEGER;
ALTER TABLE historian_events ADD COLUMN clock_owner TEXT;
ALTER TABLE historian_events ADD COLUMN wall_clock_regressed INTEGER NOT NULL DEFAULT 0;
ALTER TABLE historian_events ADD COLUMN condition_severity TEXT NOT NULL DEFAULT 'INFO';
ALTER TABLE historian_events ADD COLUMN retention_class INTEGER NOT NULL DEFAULT 0;
ALTER TABLE historian_events ADD COLUMN record_bytes INTEGER NOT NULL DEFAULT 0;
CREATE INDEX historian_events_utc_idx ON historian_events(occurred_at_utc_ns,sequence DESC);
CREATE INDEX historian_events_clock_idx ON historian_events(clock_owner,occurred_at_ns DESC,sequence DESC);
CREATE INDEX historian_events_severity_idx ON historian_events(condition_severity,sequence DESC);
CREATE INDEX historian_events_retention_idx ON historian_events(retention_class,sequence);
CREATE INDEX historian_events_coverage_idx ON historian_events(retention_class,occurred_at_utc_ns);
CREATE TABLE historian_retention (
  partition INTEGER PRIMARY KEY CHECK(partition IN (0,1,2,3,4)),
  pruned_count INTEGER NOT NULL DEFAULT 0,
  pruned_bytes INTEGER NOT NULL DEFAULT 0,
  last_pruned_sequence INTEGER
) STRICT;
INSERT INTO historian_retention(partition) VALUES(0),(1),(2),(3),(4);
CREATE TABLE historian_event_keys (
  sequence INTEGER NOT NULL REFERENCES historian_events(sequence) ON DELETE CASCADE,
  kind TEXT NOT NULL,
  value TEXT NOT NULL,
  application_start_id TEXT NOT NULL,
  PRIMARY KEY(sequence,kind,value)
) STRICT, WITHOUT ROWID;
CREATE INDEX historian_event_keys_lookup_idx ON historian_event_keys(kind,value,sequence DESC);
CREATE INDEX historian_event_keys_run_idx ON historian_event_keys(application_start_id,length(value),value)
  WHERE kind='program_run_id';
)sql";

// Storage revision 4: failure capture protects already-durable rows by
// reference, never by copying them. ``capture_refs`` is a derived index
// validated against the capture table on every open.
constexpr std::string_view kCaptureSchema = R"sql(
ALTER TABLE historian_events ADD COLUMN capture_refs INTEGER NOT NULL DEFAULT 0 CHECK(capture_refs >= 0);
CREATE INDEX historian_events_prune_idx ON historian_events(retention_class,capture_refs,sequence);
CREATE TABLE historian_captures (
  capture_id INTEGER PRIMARY KEY AUTOINCREMENT,
  state TEXT NOT NULL CHECK(state IN ('open','closed','truncated','closed_by_restart')),
  close_reason TEXT CHECK(close_reason IS NULL OR close_reason IN ('tail_rows','tail_duration','capture_bytes','restart')),
  first_sequence INTEGER NOT NULL,
  trigger_sequence INTEGER NOT NULL,
  last_sequence INTEGER NOT NULL,
  trigger_event_id TEXT NOT NULL,
  opened_utc_ns INTEGER,
  writer_epoch TEXT NOT NULL,
  tail_deadline_ns INTEGER NOT NULL,
  preceding_rows INTEGER NOT NULL CHECK(preceding_rows >= 0),
  preceding_limit TEXT NOT NULL CHECK(preceding_limit IN ('rows','bytes','history_start','pruned')),
  tail_rows INTEGER NOT NULL CHECK(tail_rows >= 0),
  capture_bytes INTEGER NOT NULL CHECK(capture_bytes >= 0),
  trigger_count INTEGER NOT NULL CHECK(trigger_count >= 1),
  trigger_overflow INTEGER NOT NULL CHECK(trigger_overflow >= 0),
  loss_at_open INTEGER NOT NULL CHECK(loss_at_open >= 0),
  loss_at_last INTEGER NOT NULL CHECK(loss_at_last >= loss_at_open),
  spans_restart INTEGER NOT NULL CHECK(spans_restart IN (0,1)),
  CHECK(first_sequence > 0 AND first_sequence <= trigger_sequence AND trigger_sequence <= last_sequence)
) STRICT;
CREATE TABLE historian_capture_triggers (
  capture_id INTEGER NOT NULL REFERENCES historian_captures(capture_id) ON DELETE CASCADE,
  sequence INTEGER NOT NULL,
  event_id TEXT NOT NULL,
  PRIMARY KEY(capture_id,sequence)
) STRICT, WITHOUT ROWID;
CREATE TABLE historian_capture_retention (
  singleton INTEGER PRIMARY KEY CHECK(singleton = 1),
  retired_count INTEGER NOT NULL DEFAULT 0,
  released_rows INTEGER NOT NULL DEFAULT 0,
  released_bytes INTEGER NOT NULL DEFAULT 0,
  last_retired_capture_id INTEGER
) STRICT;
INSERT INTO historian_capture_retention(singleton) VALUES(1);
)sql";

// List summaries stored with each event, digest-bound to its original.
constexpr std::string_view kSummarySchema = R"sql(
ALTER TABLE historian_events ADD COLUMN summary_json TEXT NOT NULL DEFAULT '';
ALTER TABLE historian_events ADD COLUMN summary_digest TEXT NOT NULL DEFAULT '';
)sql";

// `error_reference` (OD-547 (4)): the record that holds an error whole names
// the error's reference at its top level (core::ErrorReferenceText); only
// there is it keyed, so a reference resolves to its one record.
constexpr std::string_view kCorrelationNames =
    "'program_run_id','operation_id','action_span_id','node_instance_id','node_attempt_id',"
    "'intervention_session_id','rule_id','incident_id','condition_id','alarm_condition_id',"
    "'activation_id','stop_event_id','resource_id','phase','parent_node_attempt_id','error_reference','content_digest',"
    "'signal_recording_id'";
// Error and reason codes at any depth are keyed for search only (revision 5;
// revision 6 adds the incident cause and closure codes); they are not
// correlation filters or discovery kinds. Revision 9 keys `rule_id` (the
// collision rule or global rule an event names) in place of the contact
// policy id; the filter has the same name.
constexpr std::string_view kSearchCodeNames = "'code','reason','reason_code','cause_class','closure_reason'";
const std::string kIndexedKeyNames = std::string(kCorrelationNames) + "," + std::string(kSearchCodeNames);
// Ids minted inside one application start are integers (contract 1.5). They
// are keyed as decimal text.
constexpr std::string_view kStartMintedIdNames =
    "'program_run_id','operation_id','node_attempt_id','parent_node_attempt_id','stop_event_id'";
// Filters whose values restart at every start: the start-minted ids and the
// action span (a node attempt's number as text). They match only rows of one
// start (``historian_events.application_start_id``): the query's start, or
// this store's own start when the query names none.
const std::set<std::string> kStartScopedKeys{
    "program_run_id", "operation_id", "action_span_id", "node_attempt_id", "parent_node_attempt_id",
    "stop_event_id"};
/// SQL condition on a ``json_tree`` row (columns prefixed by ``prefix``) that
/// selects an indexed key: any indexed name with a text value, or a
/// start-minted id with an integer value. Resolved inputs are Program data;
/// normalize json_tree's optional label quotes before excluding that subtree.
std::string IndexedKeyCondition(const std::string &prefix) {
  return "(" + prefix + "type='text' OR (" + prefix + "type='integer' AND " + prefix + "key IN (" +
         std::string(kStartMintedIdNames) + "))) AND " + prefix + "key IN (" + kIndexedKeyNames +
         ") AND (" + prefix + "key<>'error_reference' OR " + prefix + "path='$') AND length(CAST(" + prefix +
         "value AS BLOB)) BETWEEN 1 AND 1024 AND "
         "instr(replace(" + prefix +
         "path,char(34),'')||'.','$.attempt.resolved_inputs.')<>1 ";
}
// Storage revisions 5-6: search covers only human-readable text, never the
// payload JSON. Its trigram index was most of the database; kind, subject and
// time filters use the b-tree indexes above. External content keeps no copy:
// ``details`` is derived from fixed message/subject paths and the indexed
// identities and codes (inserted before, deleted after the text row).
const std::string kSearchSchema = [] {
  std::string details;
  // ``details.reason`` covers Program diagnostics, whose keys are top-level only.
  // ``details.vendor_codes`` is a component incident's vendor code list (revision 6).
  for (const auto *path : {"$.message", "$.title", "$.incident_kind", "$.definition_id", "$.source_label",
                           "$.subject.subject_id", "$.subject.resource_ids", "$.details.reason", "$.details.reasons",
                           "$.details.vendor_codes"}) {
    details += std::string("ifnull(CASE WHEN json_type(e.payload_json,'") + path + "') IN ('text','array') "
               "THEN json_extract(e.payload_json,'" + path + "')||char(10) END,'')||";
  }
  return "CREATE VIEW historian_search_content AS SELECT e.sequence,e.component,e.event_type," + details +
         "ifnull((SELECT group_concat(k.value,char(10)) FROM historian_event_keys k WHERE k.sequence=e.sequence "
         "AND k.kind<>'content_segment'),'') "
         "AS details FROM historian_events e;"
         "CREATE VIRTUAL TABLE historian_search USING fts5(component,event_type,details,"
         "content='historian_search_content',content_rowid='sequence',tokenize='trigram');";
}();
// SQL list of the Program record versions whose correlation attribution is
// producer-level (top-level) only (event_historian.hpp).
const std::string kProgramRecordTopLevelIdentitySchemaList = [] {
  std::string list;
  for (const auto version : kProgramRecordTopLevelIdentitySchemaVersions)
    list += (list.empty() ? "'" : ",'") + std::string(version) + "'";
  return list;
}();
const std::set<std::string> kCorrelationKeys{
    "program_run_id", "operation_id", "action_span_id", "node_instance_id", "node_attempt_id",
    "intervention_session_id", "rule_id", "incident_id", "condition_id", "alarm_condition_id",
    "activation_id", "stop_event_id", "resource_id", "channel", "phase", "parent_node_attempt_id",
    "error_reference", "signal_recording_id"};

std::optional<std::string> RecordedClockOwner(const HistorianEvent &event) {
  if (!event.payload.is_object()) return std::nullopt;
  const auto text = [&](std::string_view name) -> std::optional<std::string> {
    const auto *value = event.payload.find_object_member(name);
    if (value == nullptr || !std::holds_alternative<std::string>(value->storage())) return std::nullopt;
    const auto &result = value->as_string();
    return result.empty() || result.size() > 1024U ? std::nullopt : std::optional(result);
  };
  if (auto explicit_owner = text("clock_owner")) return explicit_owner;
  // Only this versioned native adapter proves which clock stamped the event:
  // the Kernel of the application start it names. Arbitrary nested
  // owner/session IDs are not a clock-domain assertion.
  if (text("schema_version") == "manyforge.operation_history_event.v2" ||
      text("schema_version") == "manyforge.operation_history_event.v3") {
    if (auto start = text("application_start_id")) return "kernel:" + *start;
  }
  return std::nullopt;
}

/// The start a row belongs to. The previous-session report and the
/// ``previous_session_unclean`` alarm rows that embed it describe the previous
/// start and are filed under the start the report names; a report that names
/// none (its journal was unreadable, so it lists no operations) and every
/// other row belong to the writing start.
std::string RowStart(const HistorianEvent &event, const std::string &writing_start) {
  const auto member = [](const CanonicalValue *object, std::string_view name) -> const CanonicalValue * {
    return object != nullptr && object->is_object() ? object->find_object_member(name) : nullptr;
  };
  const auto text = [](const CanonicalValue *value) -> const std::string * {
    return value == nullptr ? nullptr : std::get_if<std::string>(&value->storage());
  };
  const CanonicalValue *report = nullptr;
  if (event.component == "manyforge.workbench" && event.event_type == "previous_session_report") {
    report = &event.payload;
  } else if (event.component == "manyforge.alarm") {
    const auto *definition = text(member(&event.payload, "definition_id"));
    if (definition != nullptr && *definition == "manyforge.runtime.previous_session_unclean")
      report = member(member(&event.payload, "details"), "previous_session");
  }
  const auto *start = text(member(report, "application_start_id"));
  return start != nullptr ? *start : writing_start;
}

/// A refused store condition: `code` with the typed problem naming the
/// schema path that failed (OD-516 (3.1)). `external_text` is text from
/// outside ManyForge (the SQLite library's own), cut once at the error.
[[noreturn]] void StoreFail(const std::string &code,
                            const std::string_view path,
                            const core::ProblemKind kind,
                            std::string external_text = {}) {
  throw EventHistorianError(
      core::ProblemError(std::string(path), kind, std::move(external_text))
          .AsError(code));
}

void Require(const bool condition, const std::string &code,
             const std::string_view path, const core::ProblemKind kind) {
  if (!condition) StoreFail(code, path, kind);
}

std::string SqliteDetail(sqlite3 *database, const int result) {
  return database == nullptr ? sqlite3_errstr(result)
                             : sqlite3_errmsg(database);
}

const char *SqliteCapacityCode(const int result, const char *fallback) {
  return result == SQLITE_FULL ? "historian_storage_full" : fallback;
}

void Check(sqlite3 *database, const int result,
           const std::string_view operation) {
  if (result != SQLITE_OK) {
    StoreFail(SqliteCapacityCode(result, "historian_storage_failure"), operation,
              result == SQLITE_FULL ? core::ProblemKind::too_large
                                    : core::ProblemKind::unavailable,
              SqliteDetail(database, result));
  }
}

void Exec(sqlite3 *database, const std::string &sql) {
  char *error = nullptr;
  const auto result =
      sqlite3_exec(database, sql.c_str(), nullptr, nullptr, &error);
  if (result != SQLITE_OK) {
    const std::string detail =
        error == nullptr ? SqliteDetail(database, result) : error;
    sqlite3_free(error);
    const std::string_view code =
        SqliteCapacityCode(result, result == SQLITE_BUSY || result == SQLITE_LOCKED
                                       ? "historian_storage_busy"
                                       : "historian_storage_failure");
    throw EventHistorianError(
        core::ProblemError("sql.execute", core::ProblemKind::unavailable, detail)
            .AsError(code));
  }
}

sqlite3_stmt *Prepare(sqlite3 *database, const std::string &sql) {
  sqlite3_stmt *statement = nullptr;
  Check(database,
        sqlite3_prepare_v3(database, sql.c_str(), static_cast<int>(sql.size()),
                           SQLITE_PREPARE_PERSISTENT, &statement, nullptr),
        "sqlite.prepare");
  return statement;
}

/// Prepared statements of the fixed write-path SQL, reused across appends.
/// A borrowed statement is reset and unbound when its ``Statement`` ends, so
/// it never keeps a read open or old values; a statement already in use is
/// never shared (a nested use prepares its own). ``Clear`` finalizes all and
/// must precede closing the connection.
class StatementCache final {
public:
  struct Entry {
    sqlite3_stmt *statement{};
    bool in_use{};
  };

  explicit StatementCache(sqlite3 *const &database) : database_(database) {}
  ~StatementCache() { Clear(); }
  StatementCache(const StatementCache &) = delete;
  StatementCache &operator=(const StatementCache &) = delete;

  Entry *Borrow(const std::string &sql) {
    auto found = entries_.find(sql);
    if (found == entries_.end()) {
      found = entries_.emplace(sql, Entry{Prepare(database_, sql), false}).first;
    }
    if (found->second.in_use) return nullptr;
    found->second.in_use = true;
    return &found->second;
  }

  [[nodiscard]] sqlite3 *database() const { return database_; }

  void Clear() {
    for (auto &[sql, entry] : entries_) sqlite3_finalize(entry.statement);
    entries_.clear();
  }

private:
  sqlite3 *const &database_;
  std::unordered_map<std::string, Entry> entries_;
};

class Statement final {
public:
  Statement(sqlite3 *database, const std::string &sql)
      : database_(database), statement_(Prepare(database, sql)) {}

  Statement(StatementCache &cache, const std::string &sql)
      : database_(cache.database()), borrowed_(cache.Borrow(sql)) {
    statement_ = borrowed_ != nullptr ? borrowed_->statement : Prepare(database_, sql);
  }

  ~Statement() {
    if (borrowed_ == nullptr) {
      sqlite3_finalize(statement_);
      return;
    }
    sqlite3_reset(statement_);
    sqlite3_clear_bindings(statement_);
    borrowed_->in_use = false;
  }
  Statement(const Statement &) = delete;
  Statement &operator=(const Statement &) = delete;

  void Bind(const int index, const std::string_view value) {
    Check(database_,
          sqlite3_bind_text(statement_, index, value.data(),
                            static_cast<int>(value.size()), SQLITE_TRANSIENT),
          "sqlite.bind.text");
  }

  void Bind(const int index, const std::int64_t value) {
    Check(database_, sqlite3_bind_int64(statement_, index, value),
          "sqlite.bind.integer");
  }

  void BindNull(const int index) {
    Check(database_, sqlite3_bind_null(statement_, index), "sqlite.bind.null");
  }

  [[nodiscard]] bool IsNull(const int column) const {
    return sqlite3_column_type(statement_, column) == SQLITE_NULL;
  }

  [[nodiscard]] bool Step() {
    const auto result = sqlite3_step(statement_);
    if (result == SQLITE_ROW) {
      return true;
    }
    if (result == SQLITE_DONE) {
      return false;
    }
    const std::string code(
        SqliteCapacityCode(result, result == SQLITE_BUSY || result == SQLITE_LOCKED
                                       ? "historian_storage_busy"
                                       : "historian_storage_failure"));
    StoreFail(code, "sqlite.step",
              code == "historian_storage_full" ? core::ProblemKind::too_large
                                               : core::ProblemKind::unavailable,
              SqliteDetail(database_, result));
  }

  [[nodiscard]] std::string Text(const int column) const {
    Require(sqlite3_column_type(statement_, column) == SQLITE_TEXT,
            "historian_storage_corrupt",
            "historian_events.column", core::ProblemKind::wrong_type);
    const auto *bytes = sqlite3_column_text(statement_, column);
    const auto size = sqlite3_column_bytes(statement_, column);
    Require(bytes != nullptr && size >= 0, "historian_storage_corrupt",
            "historian_events.column", core::ProblemKind::integrity_failed);
    return std::string(reinterpret_cast<const char *>(bytes),
                       static_cast<std::size_t>(size));
  }

  [[nodiscard]] std::int64_t Integer(const int column) const {
    Require(sqlite3_column_type(statement_, column) == SQLITE_INTEGER,
            "historian_storage_corrupt",
            "historian_events.column", core::ProblemKind::wrong_type);
    return sqlite3_column_int64(statement_, column);
  }

private:
  sqlite3 *database_{};
  StatementCache::Entry *borrowed_{};
  sqlite3_stmt *statement_{};
};

class Transaction final {
public:
  explicit Transaction(sqlite3 *database) : database_(database) {
    Exec(database_, "BEGIN IMMEDIATE");
  }
  ~Transaction() {
    if (!committed_) {
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }
  void Commit() {
    Exec(database_, "COMMIT");
    committed_ = true;
  }

private:
  sqlite3 *database_{};
  bool committed_{};
};

/// OD-454: a reader's snapshot on the read-only connection: a deferred
/// transaction sees the last committed state for every statement in it and
/// never takes the write lock.
class ReadSnapshot final {
public:
  explicit ReadSnapshot(sqlite3 *database) : database_(database) { Exec(database_, "BEGIN"); }
  ~ReadSnapshot() { sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr); }
  ReadSnapshot(const ReadSnapshot &) = delete;
  ReadSnapshot &operator=(const ReadSnapshot &) = delete;

private:
  sqlite3 *database_{};
};

/// OD-553: the commit of a batch holding change-log records is synced to
/// stable storage. ``synchronous`` cannot change inside a transaction, so the
/// scope is opened before BEGIN and ends after COMMIT (or the rollback) with
/// the connection back at NORMAL.
class DurableCommitScope final {
public:
  DurableCommitScope(sqlite3 *database, const bool durable) : database_(database), durable_(durable) {
    if (durable_) Exec(database_, "PRAGMA synchronous=FULL");
  }
  ~DurableCommitScope() {
    if (durable_) sqlite3_exec(database_, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
  }
  DurableCommitScope(const DurableCommitScope &) = delete;
  DurableCommitScope &operator=(const DurableCommitScope &) = delete;

private:
  sqlite3 *database_{};
  bool durable_{};
};

/// Execute one statement that returns no row.
template <typename Source>
void Run(Source &&database, const std::string &sql) {
  Statement statement(database, sql);
  Require(!statement.Step(), "historian_storage_corrupt", "sqlite.statement",
          core::ProblemKind::mismatch);
}

template <typename Source>
std::int64_t ScalarInteger(Source &&database, const std::string &sql) {
  Statement statement(database, sql);
  Require(statement.Step(), "historian_storage_corrupt", "sqlite.scalar",
          core::ProblemKind::missing);
  const auto result = statement.Integer(0);
  Require(!statement.Step(), "historian_storage_corrupt", "sqlite.scalar",
          core::ProblemKind::cardinality);
  return result;
}

std::filesystem::path ValidatePath(std::filesystem::path path) {
  Require(!path.empty() && path.filename() != "." && path.filename() != "..",
          "historian_path_invalid", "history.path", core::ProblemKind::invalid_value);
  std::error_code error;
  path = std::filesystem::absolute(path, error).lexically_normal();
  Require(!error, "historian_path_invalid", "history.path",
          core::ProblemKind::unavailable);
  const auto parent_status =
      std::filesystem::symlink_status(path.parent_path(), error);
  Require(!error && std::filesystem::is_directory(parent_status) &&
              !std::filesystem::is_symlink(parent_status),
          "historian_path_invalid", "history.path.parent",
          core::ProblemKind::not_allowed);
  for (const auto &candidate :
       {path, std::filesystem::path(path.string() + "-wal"),
        std::filesystem::path(path.string() + "-shm")}) {
    const auto status = std::filesystem::symlink_status(candidate, error);
    if (error == std::errc::no_such_file_or_directory) {
      error.clear();
      continue;
    }
    Require(!error && !std::filesystem::is_symlink(status),
            "historian_path_invalid", "history.path.file",
            core::ProblemKind::not_allowed);
    if (std::filesystem::exists(status)) {
      Require(std::filesystem::is_regular_file(status),
              "historian_path_invalid", "history.path.file",
              core::ProblemKind::wrong_type);
    }
  }
  return path;
}

/// History files of an earlier format in ``directory``, listed once and never
/// opened: the unversioned ``history.sqlite3`` (format unknown) and every
/// ``history.v<M>.sqlite3`` with M below the current format, oldest first.
/// At most one entry per earlier format, so the list is bounded.
CanonicalValue::Array OlderHistoryFiles(const std::filesystem::path &directory) {
  constexpr std::string_view prefix = "history.v";
  constexpr std::string_view suffix = ".sqlite3";
  std::vector<std::pair<int, std::string>> found;  // format 0: unversioned
  std::error_code error;
  for (std::filesystem::directory_iterator entry(directory, error), end; !error && entry != end;
       entry.increment(error)) {
    const auto name = entry->path().filename().string();
    if (name == "history.sqlite3") {
      found.emplace_back(0, name);
      continue;
    }
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix)) continue;
    const auto digits = std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.size() > 9U || digits.front() == '0' ||
        !std::all_of(digits.begin(), digits.end(), [](const char c) { return c >= '0' && c <= '9'; }))
      continue;
    const int format = std::stoi(std::string(digits));
    if (format < kHistorianUserVersion) found.emplace_back(format, name);
  }
  Require(!error, "historian_path_invalid", "history.path.directory",
          core::ProblemKind::unavailable);
  std::sort(found.begin(), found.end());
  CanonicalValue::Array files;
  for (const auto &[format, name] : found) {
    files.push_back(CanonicalValue(CanonicalValue::Object{
        {"file_name", CanonicalValue(name)},
        {"format", format == 0 ? CanonicalValue(nullptr) : CanonicalValue(std::to_string(format))},
    }));
  }
  return files;
}

std::set<std::string> SchemaObjectNames(sqlite3 *database) {
  Statement statement(database,
                      "SELECT type || ':' || name FROM sqlite_schema "
                      "WHERE name NOT LIKE 'sqlite_%' ORDER BY type,name");
  std::set<std::string> result;
  while (statement.Step()) {
    result.insert(statement.Text(0));
  }
  return result;
}

void ValidateQuery(const HistorianQuery &query) {
  Require(query.limit <= kMaximumHistorianPageSize, "historian_query_invalid",
          "query.limit", core::ProblemKind::too_large);
  Require(query.components.size() <= 256U && query.event_types.size() <= 256U,
          "historian_query_invalid", "query.components", core::ProblemKind::too_large);
  Require((!query.start_ns && !query.end_ns) || query.clock_owner.has_value(),
          "historian_query_invalid", "query.clock_owner", core::ProblemKind::missing);
  Require((!query.start_utc_ns || *query.start_utc_ns >= 0) &&
              (!query.end_utc_ns || *query.end_utc_ns >= 0) &&
              (!query.start_utc_ns || !query.end_utc_ns || *query.start_utc_ns <= *query.end_utc_ns),
          "historian_query_invalid", "query.start_utc_ns",
          core::ProblemKind::out_of_range);
  for (const auto &severity : query.severities) {
    Require(std::set<std::string>{"DEBUG", "INFO", "WARN", "ERROR", "CRITICAL"}.contains(severity),
            "historian_query_invalid", "query.severities", core::ProblemKind::unsupported);
  }
  for (const auto &[kind, value] : query.correlations) {
    Require(kCorrelationKeys.contains(kind) && !value.empty() && value.size() <= 1024U &&
                content_identity::is_utf8_nfc(value),
            "historian_query_invalid", "query.correlations",
            core::ProblemKind::unsupported);
  }
  Require(!query.application_start_id ||
              core::ParseApplicationStartId(*query.application_start_id).has_value(),
          "historian_query_invalid", "query.application_start_id",
          core::ProblemKind::invalid_identifier);
  Require(!query.clock_owner || (!query.clock_owner->empty() && query.clock_owner->size() <= 1024U &&
              content_identity::is_utf8_nfc(*query.clock_owner)),
          "historian_query_invalid", "query.clock_owner",
          core::ProblemKind::invalid_value);
  Require(!query.retention_class ||
              std::set<std::string>{"change_log", "events", "signal_recordings"}.contains(*query.retention_class),
          "historian_query_invalid", "query.retention_class", core::ProblemKind::unsupported);
  Require(!query.alarm_phase || std::set<std::string>{"all", "activated", "returned", "acknowledged", "raw"}.contains(*query.alarm_phase),
          "historian_query_invalid", "query.alarm_phase", core::ProblemKind::unsupported);
  if (!query.search.empty()) {
    const auto characters = std::count_if(query.search.begin(), query.search.end(),
        [](unsigned char byte) { return (byte & 0xc0U) != 0x80U; });
    Require(query.search.size() <= 256U && characters >= 3 && content_identity::is_utf8_nfc(query.search),
            "historian_query_invalid", "query.search", core::ProblemKind::too_large);
  }
  if (query.start_ns.has_value()) {
    Require(*query.start_ns >= 0, "historian_query_invalid", "query.start_ns",
            core::ProblemKind::out_of_range);
  }
  if (query.end_ns.has_value()) {
    Require(*query.end_ns >= 0, "historian_query_invalid", "query.end_ns",
            core::ProblemKind::out_of_range);
  }
  if (query.start_ns.has_value() && query.end_ns.has_value()) {
    Require(*query.start_ns <= *query.end_ns, "historian_query_invalid",
            "query.start_ns", core::ProblemKind::out_of_range);
  }
  if (query.before_sequence.has_value()) {
    Require(*query.before_sequence != 0U &&
                *query.before_sequence <= kMaximumSafeInteger,
            "historian_query_invalid", "query.before_sequence",
            core::ProblemKind::out_of_range);
  }
  if (query.after_sequence) {
    Require(*query.after_sequence <= kMaximumSafeInteger,
            "historian_query_invalid", "query.after_sequence",
            core::ProblemKind::out_of_range);
    Require(!query.before_sequence, "historian_query_invalid",
            "query.after_sequence", core::ProblemKind::invalid_value);
  }
  for (const auto &value : query.components) {
    Require(!value.empty() && value.size() <= 1024U &&
                content_identity::is_utf8_nfc(value),
            "historian_query_invalid", "query.components",
            core::ProblemKind::invalid_value);
  }
  for (const auto &value : query.event_types) {
    Require(!value.empty() && value.size() <= 1024U &&
                content_identity::is_utf8_nfc(value),
            "historian_query_invalid", "query.event_types",
            core::ProblemKind::invalid_value);
  }
}

std::string Placeholders(const std::size_t count) {
  std::string result;
  for (std::size_t index = 0U; index < count; ++index) {
    if (index != 0U) {
      result += ',';
    }
    result += '?';
  }
  return result;
}

/// The change log first, then signal recordings (both by event type), then
/// important rows (unchanged since format 10), then a Program's node
/// attempts, else routine.
std::int64_t RetentionPartition(const HistorianEvent &event) {
  if (std::find(kChangeLogEventTypes.begin(), kChangeLogEventTypes.end(), event.event_type) !=
      kChangeLogEventTypes.end())
    return kChangeLogClass;
  if (std::find(kSignalRecordingEventTypes.begin(), kSignalRecordingEventTypes.end(), event.event_type) !=
      kSignalRecordingEventTypes.end())
    return kSignalRecordingClass;
  const auto severity = HistorianConditionSeverity(event);
  if (severity == "ERROR" || severity == "CRITICAL" ||
      event.event_type.find("stop") != std::string::npos ||
      event.event_type.find("acknowledged") != std::string::npos)
    return 1;
  // OD-455: a flight recorder is important evidence; the counts of instant
  // nodes are the node attempts' kind of rows.
  if (event.event_type == "program_flight_recorder") return 1;
  return event.event_type == "program_node_attempt_finished" ||
                 event.event_type == "program_node_counts" || event.event_type == "program_run_text_sizes"
             ? kNodeAttemptClass
             : 0;
}

/// The hash chain (OD-550 (6), OD-591 Q-14): every row stores the digest of
/// the row committed before it (`chain_previous`; the first row of a file
/// takes `kChainStart`) and its own, over that digest, its sequence, its
/// application start and its event digest. The chain follows commit
/// (sequence) order, never a wall clock. Independent pruning leaves holes the
/// pruning status accounts for; a hole breaks the link, not the row's own hash.
/// manyforge_headless_api/history_export.py computes the same formula.
const std::string kChainStart = "sha256:" + std::string(64U, '0');

std::string ChainDigest(const std::string &previous, const std::int64_t sequence,
                        const std::string &application_start_id, const std::string &event_digest) {
  return content_identity::sha256_digest("manyforge.history_chain.v1\n" + previous + "\n" +
                                         std::to_string(sequence) + "\n" + application_start_id + "\n" +
                                         event_digest);
}

std::string SummaryDigest(std::int64_t sequence, const std::string& event_digest,
                          const std::string& summary) {
  return content_identity::sha256_digest("manyforge.historian-summary.v1\n" +
                                         std::to_string(sequence) + "\n" + event_digest + "\n" +
                                         summary);
}

CanonicalValue StoredSummary(const HistorianEvent& event, const std::optional<std::string>& clock) {
  // Clock regression is a later derived index flag, not immutable event data.
  return HistorianSummaryEventValue(event, event.occurred_at_utc_ns, clock, false);
}

bool MatchesStoredSummary(const HistorianEvent& event, const std::string& stored) {
  auto summary = StoredSummary(event, RecordedClockOwner(event));
  if (content_identity::canonical_json(summary) == stored) return true;
  // Node attempts stored before the summary gained the node type and result
  // must still match the exact earlier projection and their original digest.
  if (!summary.find_object_member("subject")) return false;
  auto fields = std::move(summary).take_object();
  std::erase_if(fields, [](const auto& field) { return field.first == "subject" || field.first == "outcome"; });
  return content_identity::canonical_json(CanonicalValue(std::move(fields))) == stored;
}

CanonicalValue ReadStoredSummary(const Statement& row) {
  const auto sequence = row.Integer(0);
  Require(sequence > 0 && static_cast<std::uint64_t>(sequence) <= kMaximumSafeInteger,
          "historian_storage_corrupt", "historian_events.sequence",
          core::ProblemKind::out_of_range);
  const auto text = row.Text(1);
  Require(text.size() <= kMaximumSummaryBytes &&
              SummaryDigest(sequence, row.Text(3), text) == row.Text(2),
          "historian_storage_corrupt", "historian_events.summary_digest",
          core::ProblemKind::integrity_failed);
  CanonicalValue value;
  try {
    value = content_identity::parse_canonical_json(
        text, content_identity::CanonicalJsonParseLimits{kMaximumSummaryBytes, 4U, 64U});
  } catch (const std::exception& error) {
    StoreFail("historian_storage_corrupt", "historian_events.summary_json",
              core::ProblemKind::syntax);
  }
  Require(value.is_object() && value.find_object_member("wall_clock_regressed") != nullptr &&
              (row.Integer(4) == 0 || row.Integer(4) == 1),
          "historian_storage_corrupt", "historian_events.summary_json",
          core::ProblemKind::invalid_value);
  auto fields = value.as_object();
  for (auto& [name, field] : fields) {
    if (name == "wall_clock_regressed") field = CanonicalValue(row.Integer(4) != 0);
  }
  return CanonicalValue(
      CanonicalValue::Object{{"sequence", CanonicalValue(static_cast<double>(sequence))},
                             {"event", CanonicalValue(std::move(fields))},
                             {"application_start_id", CanonicalValue(row.Text(5))}});
}

HistorianStoredEvent ReadStoredEvent(const Statement &row) {
  const auto sequence = row.Integer(0);
  Require(sequence > 0 && static_cast<std::uint64_t>(sequence) <= kMaximumSafeInteger,
          "historian_storage_corrupt", "historian_events.sequence",
          core::ProblemKind::out_of_range);
  auto payload_json = row.Text(7);
  Require(content_identity::sha256_digest(payload_json) == row.Text(8),
          "historian_storage_corrupt", "historian_events.payload_digest",
          core::ProblemKind::integrity_failed);
  CanonicalValue payload;
  try {
    payload = content_identity::parse_canonical_json(payload_json,
        content_identity::CanonicalJsonParseLimits{kMaximumHistorianPayloadBytes, 65U, 250000U});
  } catch (const std::exception &error) {
    StoreFail("historian_storage_corrupt", "historian_events.payload_json",
              core::ProblemKind::syntax);
  }
  // The strict parse proved the stored text is the payload's canonical JSON.
  // The UTC column is the event's own time: the event id and the event
  // digest below bind it (null: the record has no valid UTC time).
  const auto utc = row.IsNull(6) ? std::nullopt : std::optional<std::int64_t>(row.Integer(6));
  auto event = MakeHistorianEvent(row.Text(2), row.Text(3), row.Text(4), row.Integer(5),
                                  utc, std::move(payload), std::move(payload_json));
  const auto event_json = HistorianPersistenceJson(event);
  Require(event.event_id == row.Text(1) &&
              content_identity::sha256_digest(event_json) == row.Text(9),
          "historian_storage_corrupt", "historian_events.event_id",
          core::ProblemKind::integrity_failed);
  const auto owner = RecordedClockOwner(event);
  const auto flag = row.Integer(11);
  Require(owner.has_value() != row.IsNull(10) && (!owner || *owner == row.Text(10)) &&
              (flag == 0 || flag == 1) && row.Text(12) == HistorianConditionSeverity(event) &&
              row.Integer(13) == RetentionPartition(event) &&
              row.Integer(14) == static_cast<std::int64_t>(event_json.size()),
          "historian_storage_corrupt", "historian_events",
          core::ProblemKind::integrity_failed);
  return {static_cast<std::uint64_t>(sequence), std::move(event), owner, flag == 1};
}

// Column indexes: 0-9 the event (6: occurred_at_utc_ns), 10-14 its derived
// index columns (14: record_bytes); callers append theirs from 15.
constexpr std::string_view kEventColumns =
    "sequence,event_id,component,event_type,severity,occurred_at_ns,occurred_at_utc_ns,"
    "payload_json,payload_digest,event_digest";
const std::string kIndexedEventColumns = std::string(kEventColumns) +
    ",clock_owner,wall_clock_regressed,condition_severity,retention_class,record_bytes";

struct PartitionUsage {
  std::int64_t count{}, bytes{}, unknown_time{}, regressed_time{};
};
// The retention classes govern unprotected rows; the bucket after them is
// the failure capture budget. A protected row is charged there exactly once,
// however many overlapping captures reference it.
constexpr std::size_t kCaptureBucket = kRetentionClasses.size();
using RetainedUsage = std::array<PartitionUsage, kRetentionClasses.size() + 1U>;

std::size_t UsageBucket(const std::int64_t retention_class, const std::int64_t capture_refs) {
  return capture_refs > 0 ? kCaptureBucket : static_cast<std::size_t>(retention_class);
}

void AccumulateUsage(RetainedUsage &usage, const HistorianStoredEvent &stored, std::int64_t bytes,
                     std::int64_t capture_refs) {
  auto &part = usage.at(UsageBucket(RetentionPartition(stored.event), capture_refs));
  ++part.count;
  part.bytes += bytes;
  part.unknown_time += !stored.event.occurred_at_utc_ns;
  part.regressed_time += stored.wall_clock_regressed;
}

/// A failure is an event whose own severity is ERROR or CRITICAL, or a
/// Program flight recorder (OD-455: saved at a run's failure, failure pause,
/// Stop, Halt or cell latch; WARN, since a Stop is no error). A client
/// incident's resolution record keeps its condition's severity for filtering
/// but is itself INFO: it neither opens nor joins a capture as a trigger.
bool IsFailureTrigger(const HistorianEvent &event) {
  return event.severity == "ERROR" || event.severity == "CRITICAL" ||
         event.event_type == "program_flight_recorder" || event.event_type == "signal_recording_saved";
}

} // namespace

class SqliteEventHistoryStore::Impl final {
public:
  Impl(const std::filesystem::path &directory, std::string application_start_id,
       HistorianCaptureLimits capture_limits,
       HistorianWriterClock writer_clock, HistorianCommitObserver commit_observer,
       const HistorianClassBudgets &class_budgets)
      : database_path_(ValidatePath(SqliteEventHistoryStore::DatabasePath(directory))),
        application_start_id_(std::move(application_start_id)),
        capture_limits_(capture_limits),
        class_budgets_(class_budgets),
        writer_clock_(writer_clock ? std::move(writer_clock) : HistorianWriterClock([] {
          return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count());
        })),
        writer_epoch_(NewWriterEpoch()) {
    commit_observer_ = std::move(commit_observer);
    Require(capture_limits_.preceding_rows <= 100000U &&
                capture_limits_.tail_rows <= 100000U &&
                capture_limits_.tail_duration.count() >= 0 &&
                capture_limits_.tail_duration <= std::chrono::hours(24) &&
                capture_limits_.preceding_bytes > 0 &&
                capture_limits_.capture_bytes > capture_limits_.preceding_bytes &&
                capture_limits_.capture_bytes >= kMinimumCaptureBytes &&
                capture_limits_.protected_bytes >= capture_limits_.capture_bytes &&
                capture_limits_.live_captures >= 1U && capture_limits_.live_captures <= 1024U &&
                capture_limits_.recorded_triggers >= 1U && capture_limits_.recorded_triggers <= 1024U,
            "historian_configuration_invalid",
            "historian.capture_limits", core::ProblemKind::out_of_range);
    // The record bytes the budgets and the capture budget let the store keep,
    // at the on-disk bytes per record byte, stay within the file's ceiling:
    // the class byte budgets prune long before the ceiling is a full disk.
    constexpr auto kRecordByteLimit = kHistorianDatabaseByteLimit / kHistorianDiskBytesPerRecordByte;
    std::int64_t record_bytes = capture_limits_.protected_bytes;
    bool budgets_valid = record_bytes <= kRecordByteLimit;
    for (const auto budget : class_budgets_.record_bytes) {
      budgets_valid = budgets_valid && budget > 0 && budget <= kRecordByteLimit - record_bytes;
      if (budgets_valid) record_bytes += budget;
    }
    Require(budgets_valid, "historian_configuration_invalid", "historian.class_budgets",
            core::ProblemKind::out_of_range);
    Require(sqlite3_libversion_number() >= 3037000,
            "historian_storage_unsupported", "sqlite.version",
            core::ProblemKind::version_unsupported);
    older_history_files_ = OlderHistoryFiles(database_path_.parent_path());
    const auto result =
        sqlite3_open_v2(database_path_.string().c_str(), &database_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                            SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                        nullptr);
    if (result != SQLITE_OK) {
      const auto detail = SqliteDetail(database_, result);
      if (database_ != nullptr) {
        sqlite3_close(database_);
        database_ = nullptr;
      }
      StoreFail(SqliteCapacityCode(result, "historian_storage_failure"),
                "sqlite.open",
                result == SQLITE_FULL ? core::ProblemKind::too_large
                                      : core::ProblemKind::unavailable,
                detail);
    }
    try {
      Require(sqlite3_db_readonly(database_, "main") == 0, "historian_storage_failure",
              "history.path", core::ProblemKind::not_allowed);
      Configure();
      InitializeOrValidate();
      // Start every session from an empty log (no reader exists yet).
      Require(CheckpointWal(SQLITE_CHECKPOINT_TRUNCATE), "historian_storage_busy",
              "sqlite.checkpoint", core::ProblemKind::unavailable);
      PublishUsage();
      reader_ = OpenReadConnection();
    } catch (...) {
      if (reader_ != nullptr) sqlite3_close(reader_);
      reader_ = nullptr;
      statements_.Clear();
      sqlite3_close(database_);
      database_ = nullptr;
      throw;
    }
  }

  ~Impl() {
    try {
      Close();
    } catch (...) {
    }
  }

  IEventHistoryStore::AppendStatus Append(const HistorianEvent &event) {
    const auto result = AppendBatch(std::span<const HistorianEvent>(&event, 1U));
    if (result.failure) std::rethrow_exception(result.failure);
    return result.statuses.front();
  }

  /// One transaction for the batch and one savepoint per event: a failing
  /// event rolls back alone, the events before it commit, and the caller
  /// retries from it. A failure of the transaction itself is thrown and
  /// commits nothing.
  IEventHistoryStore::AppendBatchResult AppendBatch(const std::span<const HistorianEvent> events) {
    IEventHistoryStore::AppendBatchResult result;
    if (events.empty()) return result;
    std::optional<std::uint64_t> committed;
    {
      std::lock_guard lock(mutex_);
      committed = AppendBatchLocked(events, result);
    }
    // OD-497 (19): after the commit, with no store lock held.
    if (committed && commit_observer_) commit_observer_(*committed);
    return result;
  }

  /// The newest sequence this batch stored, when it stored one.
  std::optional<std::uint64_t> AppendBatchLocked(const std::span<const HistorianEvent> events,
                                                 IEventHistoryStore::AppendBatchResult &result) {
    RequireOpen();
    RequireReclaimableWal();
    // The writer knows the batch before it begins: a change-log record makes
    // its commit synchronous (OD-553), on this thread only.
    const bool durable = std::any_of(events.begin(), events.end(), [](const HistorianEvent &event) {
      return RetentionPartition(event) == kChangeLogClass;
    });
    DurableCommitScope durable_commit(database_, durable);
    Transaction transaction(database_);
    RequireUnchanged();
    auto usage = usage_;
    auto epoch_first = epoch_first_sequence_;
    auto chain_head = chain_head_;
    std::int64_t batch_record_bytes = 0;
    // The newest sequence a committed event of this batch took.
    std::int64_t stored_sequence = 0;
    for (const auto &event : events) {
      // The rest of the batch is left for the writer's next transaction.
      if (batch_record_bytes >= kMaximumBatchRecordBytes) break;
      Run(statements_, "SAVEPOINT historian_event");
      auto event_usage = usage;
      auto event_epoch_first = epoch_first;
      auto event_chain = chain_head;
      std::int64_t record_bytes = 0;
      try {
        result.statuses.push_back(AppendInTransaction(event, event_usage, event_epoch_first, record_bytes, event_chain));
      } catch (...) {
        // SQLite may already have rolled back the whole transaction (a full
        // or failing disk): then nothing of the batch is committed.
        if (sqlite3_get_autocommit(database_) != 0) throw;
        Run(statements_, "ROLLBACK TO historian_event");
        Run(statements_, "RELEASE historian_event");
        result.failure = std::current_exception();
        break;
      }
      Run(statements_, "RELEASE historian_event");
      if (result.statuses.back() == IEventHistoryStore::AppendStatus::kStored)
        stored_sequence = appended_sequence_;
      batch_record_bytes += record_bytes;
      usage = event_usage;
      epoch_first = event_epoch_first;
      chain_head = event_chain;
    }
    transaction.Commit();
    last_commit_durable_.store(durable, std::memory_order_relaxed);
    usage_ = usage;
    chain_head_ = chain_head;
    PublishUsage();
    epoch_first_sequence_ = epoch_first;
    std::optional<std::uint64_t> committed;
    if (stored_sequence > 0) {
      committed = static_cast<std::uint64_t>(stored_sequence);
      last_committed_sequence_.store(*committed, std::memory_order_release);
    }
    if (wal_pages_ >= kWalCheckpointPages) CheckpointWal(SQLITE_CHECKPOINT_PASSIVE);
    return committed;
  }

  [[nodiscard]] std::uint64_t LastCommittedSequence() const noexcept {
    return last_committed_sequence_.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool LastCommitDurable() const noexcept {
    return last_commit_durable_.load(std::memory_order_relaxed);
  }

  /// The interface's reads on its one read connection, one at a time.
  template <class Read>
  auto WithReader(Read read) {
    std::lock_guard lock(reader_mutex_);
    return read(reader_);
  }

  void ObserveDeliveryLoss(const std::uint64_t cumulative_losses) {
    std::lock_guard lock(mutex_);
    delivery_loss_.store(std::max<std::int64_t>(
        delivery_loss_.load(std::memory_order_relaxed),
        static_cast<std::int64_t>(std::min<std::uint64_t>(cumulative_losses, kMaximumSafeInteger))),
        std::memory_order_relaxed);
  }

  /// The reads (OD-454): on `reader`, a read connection, never the writer's;
  /// the caller holds it for one thread (a Reader, or the interface's
  /// connection under its lock).
  CanonicalValue Captures(sqlite3 *reader, const std::optional<std::uint64_t> before_capture_id,
                          const std::size_t limit) {
    Require(limit >= 1U && limit <= 32U, "historian_query_invalid",
            "captures.limit", core::ProblemKind::out_of_range);
    Require(!before_capture_id || (*before_capture_id > 0U && *before_capture_id <= kMaximumSafeInteger),
            "historian_query_invalid", "captures.before_capture_id",
            core::ProblemKind::out_of_range);
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    Statement rows(reader, "SELECT capture_id FROM historian_captures WHERE capture_id<? "
                              "ORDER BY capture_id DESC LIMIT ?");
    rows.Bind(1, before_capture_id ? static_cast<std::int64_t>(*before_capture_id)
                                   : std::numeric_limits<std::int64_t>::max());
    rows.Bind(2, static_cast<std::int64_t>(limit + 1U));
    std::vector<std::int64_t> identities;
    while (rows.Step()) identities.push_back(rows.Integer(0));
    const bool truncated = identities.size() > limit;
    if (truncated) identities.resize(limit);
    CanonicalValue::Array captures;
    for (const auto identity : identities) {
      captures.push_back(CaptureEvidence(reader, identity));
    }
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue(std::string(kHistorianCapturePageSchemaVersion))},
        {"captures", CanonicalValue(std::move(captures))},
        {"truncated", CanonicalValue(truncated)},
        {"next_before_capture_id", truncated
            ? CanonicalValue(std::to_string(identities.back())) : CanonicalValue(nullptr)},
        {"retention", Retention(reader, *PublishedUsage())},
    });
  }

  HistorianPage Query(sqlite3 *reader, const HistorianQuery& query,
                      CanonicalValue::Array* summaries = nullptr, bool exporting = false) {
    ValidateQuery(query);
    const bool ascending = query.after_sequence.has_value();
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    const auto oldest = ScalarInteger(reader, "SELECT coalesce(min(sequence),0) FROM historian_events");
    const auto oldest_kept = oldest > 0
        ? std::optional{static_cast<std::uint64_t>(oldest)} : std::nullopt;
    const auto after = static_cast<std::int64_t>(query.after_sequence.value_or(0));
    const auto gap = after != 0 && after < oldest
        ? std::optional{HistorianPageGap::kHistoryCursorExpired} : std::nullopt;
    if (query.limit == 0U) {
      return {{}, false, std::nullopt, {}, {}, oldest_kept, std::nullopt, gap};
    }
    const std::string columns = summaries == nullptr ? kIndexedEventColumns + ",application_start_id,chain_previous,chain_digest"
                                                     : "sequence,summary_json,summary_digest,"
                                                       "event_digest,wall_clock_regressed,application_start_id";
    // OD-558 (2): a page examines the rows of one sequence window, at most
    // kMaximumScannedRowsPerPage in the requested direction. ?1 and ?2 bound every
    // filter, the key and search lookups included, to the window.
    std::string sql = "SELECT " + columns + " FROM historian_events WHERE sequence>=?1 AND sequence<?2";
    if (query.start_ns.has_value()) {
      sql += " AND occurred_at_ns>=?";
    }
    if (query.end_ns.has_value()) {
      sql += " AND occurred_at_ns<=?";
    }
    if (!query.components.empty()) {
      sql += " AND (component GLOB ?";
      for (std::size_t i = 1; i < query.components.size(); ++i) sql += " OR component GLOB ?";
      sql += ')';
    }
    if (!query.event_types.empty()) {
      sql +=
          " AND event_type IN (" + Placeholders(query.event_types.size()) + ")";
    }
    if (query.start_utc_ns) sql += " AND occurred_at_utc_ns>=?";
    if (query.end_utc_ns) sql += " AND occurred_at_utc_ns<=?";
    if (query.clock_owner) sql += " AND clock_owner=?";
    if (query.retention_class) {
      sql += *query.retention_class == "change_log" ? " AND retention_class=" + std::to_string(kChangeLogClass)
          : *query.retention_class == "signal_recordings" ? " AND retention_class=" + std::to_string(kSignalRecordingClass)
          : " AND retention_class<" + std::to_string(kChangeLogClass);
    }
    if (!query.severities.empty()) sql += " AND condition_severity IN (" + Placeholders(query.severities.size()) + ")";
    for (const auto &[kind, value] : query.correlations) {
      (void)value;
      sql += kind == "channel" ? " AND component=?"
          : " AND sequence IN (SELECT sequence FROM historian_event_keys WHERE kind=? AND value=? "
            "AND sequence>=?1 AND sequence<?2)";
    }
    // One start's rows: the named start, or, for a filter whose values
    // restart at every start, this store's own start. The same number of
    // another start in this file does not match.
    const bool start_scoped = query.application_start_id.has_value() ||
        std::any_of(query.correlations.begin(), query.correlations.end(),
                    [](const auto &correlation) { return kStartScopedKeys.contains(correlation.first); });
    if (start_scoped) sql += " AND application_start_id=?";
    if (query.alarm_phase) {
      sql += *query.alarm_phase == "raw" ? " AND component<>'manyforge.alarm'" : " AND component='manyforge.alarm'";
      if (*query.alarm_phase != "all" && *query.alarm_phase != "raw") {
        sql += *query.alarm_phase == "acknowledged"
            ? " AND event_type IN ('operator_alarm_acknowledged','operator_alarms_acknowledged')"
            : " AND event_type=?";
      }
    }
    if (!query.search.empty())
      sql += " AND sequence IN (SELECT rowid FROM historian_search WHERE historian_search MATCH ? "
             "AND rowid>=?1 AND rowid<?2)";
    if (query.capture_id) sql += " AND sequence BETWEEN ? AND ?";
    sql += ascending ? " ORDER BY sequence ASC LIMIT ?" : " ORDER BY sequence DESC LIMIT ?";

    std::optional<std::pair<std::int64_t, std::int64_t>> capture_range;
    CanonicalValue capture_evidence;
    if (query.capture_id) {
      Require(*query.capture_id > 0U && *query.capture_id <= kMaximumSafeInteger,
              "historian_query_invalid", "query.capture_id",
              core::ProblemKind::out_of_range);
      Statement range(reader, "SELECT first_sequence,last_sequence FROM historian_captures WHERE capture_id=?");
      range.Bind(1, static_cast<std::int64_t>(*query.capture_id));
      Require(range.Step(), "historian_capture_not_found",
              "historian_captures.capture_id", core::ProblemKind::missing);
      capture_range = std::pair{range.Integer(0), range.Integer(1)};
      capture_evidence = CaptureEvidence(reader, static_cast<std::int64_t>(*query.capture_id));
    }
    // Seek within the sequence window before applying filters, so sparse
    // results have the same bounded scan and their own continuation.
    auto window_end = query.before_sequence ? static_cast<std::int64_t>(*query.before_sequence)
                                            : std::numeric_limits<std::int64_t>::max();
    if (capture_range && capture_range->second < std::numeric_limits<std::int64_t>::max())
      window_end = std::min(window_end, capture_range->second + 1);
    // Convert the exclusive lower cursor to the inclusive SQL window bound.
    // The validated cursor is at most 2^53-1, so the increment fits int64.
    std::int64_t window_start = ascending ? after + 1 : 0;
    bool window_bounded = false;
    std::optional<std::uint64_t> scanned_cursor;
    if (ascending) {
      if (capture_range) window_start = std::max(window_start, capture_range->first);
      Statement seek(reader, "SELECT sequence FROM historian_events WHERE sequence>=? AND sequence<? "
                             "ORDER BY sequence ASC LIMIT 2 OFFSET ?");
      seek.Bind(1, window_start);
      seek.Bind(2, window_end);
      seek.Bind(3, static_cast<std::int64_t>(kMaximumScannedRowsPerPage - 1U));
      if (seek.Step()) {
        scanned_cursor = static_cast<std::uint64_t>(seek.Integer(0));
        window_bounded = seek.Step();
        if (window_bounded) window_end = seek.Integer(0);
      }
    } else {
      Statement seek(reader, "SELECT sequence FROM historian_events WHERE sequence<? "
                             "ORDER BY sequence DESC LIMIT 2 OFFSET ?");
      seek.Bind(1, window_end);
      seek.Bind(2, static_cast<std::int64_t>(kMaximumScannedRowsPerPage - 1U));
      if (seek.Step()) {
        window_start = seek.Integer(0);
        scanned_cursor = static_cast<std::uint64_t>(window_start);
        window_bounded = seek.Step();
      }
      // A capture's descending page ends at its oldest row.
      if (capture_range && window_start <= capture_range->first) window_bounded = false;
    }
    Statement statement(reader, sql);
    statement.Bind(1, window_start);
    statement.Bind(2, window_end);
    int parameter = 3;
    if (query.start_ns.has_value()) {
      statement.Bind(parameter++, *query.start_ns);
    }
    if (query.end_ns.has_value()) {
      statement.Bind(parameter++, *query.end_ns);
    }
    for (const auto &component : query.components) {
      std::string prefix;
      for (const auto character : component) {
        if (character == '*' || character == '?' || character == '[') prefix += '[' + std::string(1, character) + ']';
        else prefix += character;
      }
      statement.Bind(parameter++, prefix + '*');
    }
    for (const auto &event_type : query.event_types) {
      statement.Bind(parameter++, event_type);
    }
    if (query.start_utc_ns) statement.Bind(parameter++, *query.start_utc_ns);
    if (query.end_utc_ns) statement.Bind(parameter++, *query.end_utc_ns);
    if (query.clock_owner) statement.Bind(parameter++, *query.clock_owner);
    for (const auto &severity : query.severities) statement.Bind(parameter++, severity);
    for (const auto &[kind, value] : query.correlations) {
      if (kind != "channel") statement.Bind(parameter++, kind);
      statement.Bind(parameter++, value);
    }
    if (start_scoped) statement.Bind(parameter++, query.application_start_id.value_or(application_start_id_));
    if (query.alarm_phase && *query.alarm_phase != "all" && *query.alarm_phase != "raw" && *query.alarm_phase != "acknowledged") {
      statement.Bind(parameter++, "operator_alarm_" + *query.alarm_phase);
    }
    if (!query.search.empty()) {
      const auto quote = [](std::string_view text) {
        std::string phrase = "\"";
        for (const auto c : text) {
          phrase += c;
          if (c == '"') phrase += '"';
        }
        return phrase + '"';
      };
      // Scalar text is indexed decoded; the selected arrays (reasons,
      // resource ids) keep their JSON string escapes. Quoting prevents FTS
      // query syntax injection.
      auto phrase = quote(query.search);
      const auto encoded = content_identity::canonical_json(CanonicalValue(query.search));
      const auto escaped = encoded.substr(1, encoded.size() - 2);
      if (escaped != query.search) phrase += " OR " + quote(escaped);
      statement.Bind(parameter++, phrase);
    }
    if (capture_range) {
      statement.Bind(parameter++, capture_range->first);
      statement.Bind(parameter++, capture_range->second);
    }
    statement.Bind(parameter, static_cast<std::int64_t>(query.limit + 1U));

    std::vector<HistorianStoredEvent> events;
    if (summaries == nullptr)
      events.reserve(query.limit);
    else
      summaries->reserve(query.limit);
    std::size_t count = 0;
    std::optional<std::uint64_t> last;
    const auto retention = Retention(reader, *PublishedUsage());
    std::size_t export_bytes = content_identity::canonical_json(retention).size() + 512U;
    bool truncated = false;
    while (statement.Step()) {
      if (count == query.limit) {
        truncated = true;
        break;
      }
      if (exporting) {
        // Verified on startup/append; reject external changes before this scan.
        // The 8 KiB reserve covers the export wrapper, including a fully
        // escaped 1024-byte clock owner. Do not decode rows which cannot enter
        // the page.
        const auto record_bytes = statement.Integer(14);
        Require(record_bytes > 0, "historian_storage_corrupt",
                "historian_events.record_bytes", core::ProblemKind::invalid_value);
        const auto next_bytes = static_cast<std::size_t>(record_bytes) + 8192U;
        if (count != 0 && (count == 32U || export_bytes + next_bytes > 1024U * 1024U)) {
          truncated = true;
          break;
        }
        export_bytes += next_bytes;
      }
      if (summaries == nullptr) {
        events.push_back(ReadStoredEvent(statement));
        events.back().application_start_id = statement.Text(15);
        events.back().chain_previous = statement.Text(16);
        events.back().chain_digest = statement.Text(17);
      } else {
        summaries->push_back(ReadStoredSummary(statement));
      }
      ++count;
      last = static_cast<std::uint64_t>(statement.Integer(0));
    }
    std::optional<std::uint64_t> next = truncated ? last : std::nullopt;
    if (!truncated && window_bounded) {
      // The window ended before the rows did. Continue after the last row
      // examined even if no row in this window matched the filters.
      truncated = true;
      next = scanned_cursor;
    }
    return {std::move(events), truncated, ascending ? std::nullopt : next, retention,
            std::move(capture_evidence), oldest_kept, ascending ? next : std::nullopt, gap};
  }

  CanonicalValue QuerySummaries(sqlite3 *reader, const HistorianQuery& query) {
    CanonicalValue::Array summaries;
    const auto page = Query(reader, query, &summaries);
    return HistorianSummaryEnvelopeValue(std::move(summaries), page);
  }

  std::optional<HistorianStoredEvent> Read(sqlite3 *reader, const std::uint64_t sequence) {
    Require(sequence > 0U && sequence <= kMaximumSafeInteger,
            "historian_query_invalid", "query.sequence",
            core::ProblemKind::out_of_range);
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    Statement row(reader, "SELECT " + kIndexedEventColumns +
                              ",application_start_id FROM historian_events WHERE sequence=?");
    row.Bind(1, static_cast<std::int64_t>(sequence));
    if (!row.Step()) {
      return std::nullopt;
    }
    auto stored = ReadStoredEvent(row);
    stored.application_start_id = row.Text(15);
    return stored;
  }

  /// The record of one `event_id` (OD-547 (1): the History read by event id).
  std::optional<HistorianStoredEvent> ReadEvent(sqlite3 *reader, const std::string &event_id) {
    Require(!event_id.empty() && event_id.size() <= 1024U && content_identity::is_utf8_nfc(event_id),
            "historian_query_invalid", "query.event_id", core::ProblemKind::invalid_value);
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    Statement row(reader, "SELECT " + kIndexedEventColumns +
                              ",application_start_id FROM historian_events WHERE event_id=?");
    row.Bind(1, event_id);
    if (!row.Step()) {
      return std::nullopt;
    }
    auto stored = ReadStoredEvent(row);
    stored.application_start_id = row.Text(15);
    return stored;
  }

  /// The newest `event_type` record keyed `kind` = `value`: the key index
  /// newest first, the first of them of that type.
  std::optional<HistorianStoredEvent> ReadNewestKeyed(sqlite3 *reader, const std::string &kind,
                                                      const std::string &value, const std::string &event_type) {
    Require(kCorrelationKeys.contains(kind) && kind != "channel" && !kStartScopedKeys.contains(kind),
            "historian_query_invalid", "query.kind", core::ProblemKind::unsupported);
    for (const auto *text : {&value, &event_type}) {
      Require(!text->empty() && text->size() <= 1024U && content_identity::is_utf8_nfc(*text),
              "historian_query_invalid", text == &value ? "query.value" : "query.event_type",
              core::ProblemKind::invalid_value);
    }
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    Statement row(reader, "SELECT " + kIndexedEventColumns +
                              ",application_start_id FROM historian_events WHERE sequence=("
                              "SELECT k.sequence FROM historian_event_keys k JOIN historian_events e "
                              "ON e.sequence=k.sequence WHERE k.kind=? AND k.value=? AND e.event_type=? "
                              "ORDER BY k.sequence DESC LIMIT 1)");
    row.Bind(1, kind);
    row.Bind(2, value);
    row.Bind(3, event_type);
    if (!row.Step()) return std::nullopt;
    auto stored = ReadStoredEvent(row);
    stored.application_start_id = row.Text(15);
    return stored;
  }

  CanonicalValue Discover(sqlite3 *reader, const std::string &kind, const std::string &after,
                          std::size_t limit,
                          const std::optional<std::string> &application_start_id) {
    HistorianQuery start_query;
    start_query.application_start_id = application_start_id;
    ValidateQuery(start_query);
    Require((kind == "component" || kind == "event_type" || kind == "application_start_id" ||
             kCorrelationKeys.contains(kind)) &&
                after.size() <= 1024U && content_identity::is_utf8_nfc(after) && limit > 0 && limit <= 32,
            "historian_query_invalid", "discover", core::ProblemKind::invalid_value);
    // Channel is the historical UI name for the producing component, not
    // an unrelated string nested in a producer's payload.
    const std::string field = kind == "channel" ? "component" : kind;
    const bool column = field == "component" || field == "event_type";
    // Values that restart at every start are listed for one start (the
    // named one, else this store's own), in number order: their canonical
    // decimal text sorts by length, then by text. Other kinds span every
    // start in text order. The only SQL identifiers are owner-defined; the
    // kind of a start-scoped list is one of the closed names, inlined so the
    // run list's partial index applies. Caller values stay bound parameters.
    const bool start_scoped = kStartScopedKeys.contains(kind);
    // The starts that have rows, newest first (by their first retained row).
    // Each distinct start is found by one seek of the start index and its
    // first row by another, so the cost grows with the number of starts,
    // not of rows. The cursor is the last start listed.
    const bool starts = kind == "application_start_id";
    const std::string sql = starts
        ? "WITH RECURSIVE ids(id) AS (SELECT (SELECT min(application_start_id) FROM historian_events) "
          "UNION ALL SELECT (SELECT min(application_start_id) FROM historian_events WHERE application_start_id>ids.id) "
          "FROM ids WHERE ids.id IS NOT NULL), "
          "firsts(id,first) AS (SELECT id,(SELECT min(sequence) FROM historian_events WHERE application_start_id=ids.id) "
          "FROM ids WHERE id IS NOT NULL) "
          "SELECT id FROM firsts WHERE ?1='' OR first<(SELECT first FROM firsts WHERE id=?1) "
          "ORDER BY first DESC LIMIT ?2"
        : column
        ? "SELECT DISTINCT " + field + " FROM historian_events WHERE " + field + ">? AND length(CAST(" + field + " AS BLOB)) BETWEEN 1 AND 1024 ORDER BY " + field + " LIMIT ?"
        : start_scoped
        ? "SELECT DISTINCT value FROM historian_event_keys WHERE kind='" + kind + "' AND application_start_id=? "
          "AND (length(value),value)>(length(?2),?2) ORDER BY length(value),value LIMIT ?"
        : "SELECT DISTINCT value FROM historian_event_keys WHERE kind=? AND value>? ORDER BY value LIMIT ?";
    RequireReaderOpen(reader);
    ReadSnapshot snapshot(reader);
    Statement rows(reader, sql);
    int parameter = 1;
    if (start_scoped) rows.Bind(parameter++, application_start_id.value_or(application_start_id_));
    else if (!column && !starts) rows.Bind(parameter++, kind);
    rows.Bind(parameter++, after);
    rows.Bind(parameter, static_cast<std::int64_t>(limit + 1));
    CanonicalValue::Array values;
    while (rows.Step()) values.emplace_back(rows.Text(0));
    const bool truncated = values.size() > limit;
    if (truncated) values.resize(limit);
    const CanonicalValue next = truncated ? values.back() : CanonicalValue(nullptr);
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.historian_discovery.v1")},
        {"kind", CanonicalValue(kind)}, {"values", CanonicalValue(std::move(values))},
        {"truncated", CanonicalValue(truncated)}, {"next_after", next},
    });
  }

  void Close() {
    // A Reader's read after Close is refused as before (historian_closed).
    readers_closed_.store(true, std::memory_order_release);
    {
      // OD-454: the read connection first, under its own lock only.
      std::lock_guard reader_lock(reader_mutex_);
      if (reader_ != nullptr) {
        const auto result = sqlite3_close(reader_);
        if (result != SQLITE_OK) {
          StoreFail("historian_storage_failure", "sqlite.close",
                    core::ProblemKind::unavailable, SqliteDetail(reader_, result));
        }
        reader_ = nullptr;
      }
    }
    std::lock_guard lock(mutex_);
    if (closed_) {
      return;
    }
    statements_.Clear();
    const auto result = sqlite3_close(database_);
    if (result != SQLITE_OK) {
      StoreFail("historian_storage_failure", "sqlite.close",
                core::ProblemKind::unavailable, SqliteDetail(database_, result));
    }
    database_ = nullptr;
    closed_ = true;
  }

private:
  IEventHistoryStore::AppendStatus AppendInTransaction(const HistorianEvent &event, RetainedUsage &usage,
                                                       std::optional<std::int64_t> &epoch_first_sequence,
                                                       std::int64_t &encoded_bytes, std::string &chain_head) {
    // M13: the payload's bytes were encoded once when the event was made; the
    // stored text, both digests and the record size come from them.
    const auto event_json = HistorianPersistenceJson(event);
    encoded_bytes = static_cast<std::int64_t>(event_json.size());
    const auto &payload_json = event.payload_json;
    const auto payload_digest = content_identity::sha256_digest(payload_json);
    const auto event_digest = content_identity::sha256_digest(event_json);
    const auto clock = RecordedClockOwner(event);
    const auto summary_json = content_identity::canonical_json(StoredSummary(event, clock));
    // Check before allocating a sequence. Duplicate delivery must neither
    // prune nor consume a lifetime sequence allowance.
    Statement existing(statements_, "SELECT event_digest FROM historian_events WHERE event_id=?");
    existing.Bind(1, event.event_id);
    if (existing.Step()) {
      Require(existing.Text(0) == event_digest && !existing.Step(),
              "historian_event_identity_conflict", "historian_events.event_id",
              core::ProblemKind::duplicate);
      return IEventHistoryStore::AppendStatus::kDuplicate;
    }
    // An applied document already retained is not kept twice (G slice 2): its
    // header by digest, a segment by its `content_segment` key (one seek).
    if (event.event_type == "applied_content") {
      Statement kept(statements_,
                     "SELECT 1 FROM historian_event_keys k JOIN historian_events e ON e.sequence=k.sequence "
                     "WHERE k.kind='content_digest' AND k.value=json_extract(?1,'$.content_digest') "
                     "AND e.event_type='applied_content' LIMIT 1");
      kept.Bind(1, payload_json);
      if (kept.Step()) return IEventHistoryStore::AppendStatus::kDuplicate;
    } else if (event.event_type == "applied_content_segment") {
      Statement kept(statements_, "SELECT 1 FROM historian_event_keys WHERE kind='content_segment' AND value=" +
                                      ContentSegmentKey("?1") + " LIMIT 1");
      kept.Bind(1, payload_json);
      if (kept.Step()) return IEventHistoryStore::AppendStatus::kDuplicate;
    }
    // The writer is the one inserter, so the next sequence AUTOINCREMENT
    // would take is known before the insert, and the row is written once with
    // its chain link (a savepoint rollback restores the counter with it).
    Statement next_sequence(statements_,
                            "SELECT COALESCE((SELECT seq FROM sqlite_sequence WHERE name='historian_events'),0)+1");
    Require(next_sequence.Step(), "historian_storage_corrupt", "historian_events", core::ProblemKind::missing);
    const auto sequence = next_sequence.Integer(0);
    Require(sequence > 0 && static_cast<std::uint64_t>(sequence) <= kMaximumSafeInteger,
            "historian_sequence_rollover_required", "historian_events.sequence",
            core::ProblemKind::too_large);
    const auto row_start = RowStart(event, application_start_id_);
    const auto chain_digest = ChainDigest(chain_head, sequence, row_start, event_digest);
    const auto regressed = IndexClock(event, clock, usage);
    Require(summary_json.size() <= kMaximumSummaryBytes, "historian_value_invalid",
            "historian_events.summary_json", core::ProblemKind::too_large);
    const auto partition = RetentionPartition(event);
    const auto record_bytes = encoded_bytes;
    Statement insert(
        statements_, "INSERT INTO historian_events("
                     "sequence,event_id,component,event_type,severity,occurred_at_ns,"
                     "occurred_at_utc_ns,payload_json,payload_digest,event_digest,application_start_id,"
                     "chain_previous,chain_digest,clock_owner,wall_clock_regressed,condition_severity,"
                     "retention_class,record_bytes,summary_json,summary_digest) "
                     "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    insert.Bind(1, sequence);
    insert.Bind(2, event.event_id);
    insert.Bind(3, event.component);
    insert.Bind(4, event.event_type);
    insert.Bind(5, event.severity);
    insert.Bind(6, event.occurred_at_ns);
    if (event.occurred_at_utc_ns) insert.Bind(7, *event.occurred_at_utc_ns); else insert.BindNull(7);
    insert.Bind(8, payload_json);
    insert.Bind(9, payload_digest);
    insert.Bind(10, event_digest);
    insert.Bind(11, row_start);
    insert.Bind(12, chain_head);
    insert.Bind(13, chain_digest);
    if (clock) insert.Bind(14, *clock); else insert.BindNull(14);
    insert.Bind(15, static_cast<std::int64_t>(regressed));
    insert.Bind(16, HistorianConditionSeverity(event));
    insert.Bind(17, partition);
    insert.Bind(18, record_bytes);
    insert.Bind(19, summary_json);
    insert.Bind(20, SummaryDigest(sequence, event_digest, summary_json));
    Require(!insert.Step(), "historian_storage_corrupt", "historian_events",
            core::ProblemKind::mismatch);
    Require(sqlite3_last_insert_rowid(database_) == sequence, "historian_storage_corrupt",
            "historian_events.sequence", core::ProblemKind::mismatch);
    chain_head = chain_digest;
    appended_sequence_ = sequence;
    IndexEvent(sequence, event, row_start);
    auto &part = usage.at(static_cast<std::size_t>(partition));
    ++part.count;
    part.bytes += record_bytes;
    part.unknown_time += !event.occurred_at_utc_ns;
    part.regressed_time += regressed;
    const auto epoch_first = epoch_first_sequence.value_or(sequence);
    CaptureAppend(sequence, event, record_bytes, epoch_first, usage);
    EnforceCaptureBudget(usage);
    Prune(usage, event.event_type == "signal_recording_saved");
    epoch_first_sequence = epoch_first;
    return IEventHistoryStore::AppendStatus::kStored;
  }

  static int OnWalCommit(void *context, sqlite3 *, const char *, const int pages) {
    static_cast<Impl *>(context)->wal_pages_ = pages;
    return SQLITE_OK;
  }

  /// PASSIVE never waits for readers. RESTART waits (within the busy
  /// timeout) until the next commit can reuse the log from its start.
  bool CheckpointWal(const int mode) {
    int log_pages = 0;
    int checkpointed = 0;
    const auto result = sqlite3_wal_checkpoint_v2(database_, "main", mode, &log_pages, &checkpointed);
    // The passive checkpoint runs after commit, so it cannot report a
    // committed append as failed. Required checkpoints run before writes.
    if (result == SQLITE_FULL && mode != SQLITE_CHECKPOINT_PASSIVE) {
      StoreFail("historian_storage_full", "sqlite.checkpoint",
                core::ProblemKind::too_large, SqliteDetail(database_, result));
    }
    if (result != SQLITE_OK || log_pages != checkpointed) return false;
    if (mode != SQLITE_CHECKPOINT_PASSIVE) wal_pages_ = 0;
    return true;
  }

  void RequireReclaimableWal() {
    const auto page_size = ScalarInteger(statements_, "PRAGMA page_size");
    if (wal_pages_ * page_size <= kMaximumWalBacklogBytes) return;
    Require(CheckpointWal(SQLITE_CHECKPOINT_RESTART), "historian_storage_busy",
            "sqlite.checkpoint", core::ProblemKind::unavailable);
  }

  // The strict time comparisons exclude the new row. Both neighbors can
  // be read before insertion, under the same per-event savepoint.
  bool IndexClock(const HistorianEvent &event, const std::optional<std::string> &clock,
                  RetainedUsage &usage) {
    const auto &utc = event.occurred_at_utc_ns;
    bool regressed = false;
    if (clock && utc) {
      Statement previous(statements_, "SELECT occurred_at_ns,occurred_at_utc_ns FROM historian_events "
          "WHERE clock_owner=? AND occurred_at_utc_ns IS NOT NULL AND occurred_at_ns<? "
          "ORDER BY occurred_at_ns DESC,sequence DESC LIMIT 1");
      previous.Bind(1, *clock);
      previous.Bind(2, event.occurred_at_ns);
      if (previous.Step()) regressed = *utc < previous.Integer(1);
      // Late ingest can also prove a regression at an already retained
      // successor. This is a sticky derived uncertainty flag; original event
      // bytes/digests and source order never change.
      Statement next(statements_, "SELECT sequence,occurred_at_utc_ns,retention_class,wall_clock_regressed,"
          "capture_refs FROM historian_events "
          "WHERE clock_owner=? AND occurred_at_utc_ns IS NOT NULL AND occurred_at_ns>? ORDER BY occurred_at_ns,sequence LIMIT 1");
      next.Bind(1, *clock);
      next.Bind(2, event.occurred_at_ns);
      if (next.Step() && *utc > next.Integer(1) && next.Integer(3) == 0) {
        Statement mark(statements_, "UPDATE historian_events SET wall_clock_regressed=1 WHERE sequence=?");
        mark.Bind(1, next.Integer(0));
        Require(!mark.Step(), "historian_storage_corrupt",
                "historian_events.wall_clock_regressed", core::ProblemKind::mismatch);
        ++usage.at(UsageBucket(next.Integer(2), next.Integer(4))).regressed_time;
      }
    }
    return regressed;
  }

  void IndexEvent(std::int64_t sequence, const HistorianEvent &event, const std::string &row_start) {
    // OD-455: counts and flight recorders index only producer identities.
    // Select the walk from the same canonical payload used for the summary.
    const auto &payload_json = event.payload_json;
    const auto *schema = event.payload.is_object() ? event.payload.find_object_member("schema_version") : nullptr;
    const bool top_level = schema && std::holds_alternative<std::string>(schema->storage()) &&
        std::ranges::find(kProgramRecordTopLevelIdentitySchemaVersions, schema->as_string()) !=
            kProgramRecordTopLevelIdentitySchemaVersions.end();
    static const std::string insert_keys =
        "INSERT OR IGNORE INTO historian_event_keys(sequence,kind,value,application_start_id) "
        "SELECT ?1,key,CAST(value AS TEXT),?3 FROM ";
    static const auto root_keys = insert_keys + "json_each(?2) WHERE " + IndexedKeyCondition("");
    static const auto all_keys = insert_keys + "json_tree(?2) WHERE " + IndexedKeyCondition("");
    Statement keys(statements_, top_level ? root_keys : all_keys);
    keys.Bind(1, sequence);
    keys.Bind(2, payload_json);
    keys.Bind(3, row_start);
    Require(!keys.Step(), "historian_storage_corrupt", "historian_event_keys",
            core::ProblemKind::mismatch);
    if (event.event_type == "applied_content_segment") {
      Statement segment(statements_, "INSERT OR IGNORE INTO historian_event_keys(sequence,kind,value,application_start_id) "
                                     "SELECT ?1,'content_segment'," + ContentSegmentKey("?2") + ",?3 WHERE " +
                                         IsContentSegment("?2"));
      segment.Bind(1, sequence);
      segment.Bind(2, payload_json);
      segment.Bind(3, row_start);
      Require(!segment.Step(), "historian_storage_corrupt", "historian_event_keys",
              core::ProblemKind::mismatch);
    }
    Statement search(statements_, "INSERT INTO historian_search(rowid,component,event_type,details) "
        "SELECT sequence,component,event_type,details FROM historian_search_content WHERE sequence=?");
    search.Bind(1, sequence);
    Require(!search.Step(), "historian_storage_corrupt", "historian_search",
            core::ProblemKind::mismatch);
  }

  /// Delete the row `oldest` is on (its search entry, the row, and the
  /// partition's loss counters) and take it from `usage`.
  void PruneRow(const std::int64_t partition, RetainedUsage &usage, Statement &oldest) {
    auto &part = usage.at(static_cast<std::size_t>(partition));
    const auto stored = ReadStoredEvent(oldest);
    const auto sequence = oldest.Integer(0), bytes = oldest.Integer(14);
    Statement remove_index(statements_, "INSERT INTO historian_search(historian_search,rowid,component,event_type,details) "
        "SELECT 'delete',sequence,component,event_type,details FROM historian_search_content WHERE sequence=?");
    remove_index.Bind(1, sequence);
    Require(!remove_index.Step(), "historian_storage_corrupt", "historian_search",
            core::ProblemKind::mismatch);
    Statement remove(statements_, "DELETE FROM historian_events WHERE sequence=?");
    remove.Bind(1, sequence);
    Require(!remove.Step(), "historian_storage_corrupt", "historian_events",
            core::ProblemKind::mismatch);
    Statement loss(statements_, "UPDATE historian_retention SET "
        "pruned_count=min(pruned_count,9007199254740990)+1,pruned_bytes=min(pruned_bytes,9223372036854775807-?)+?,"
        "last_pruned_sequence=? WHERE partition=?");
    loss.Bind(1, bytes);
    loss.Bind(2, bytes);
    loss.Bind(3, sequence);
    loss.Bind(4, partition);
    Require(!loss.Step(), "historian_storage_corrupt", "historian_retention",
            core::ProblemKind::mismatch);
    --part.count;
    part.bytes -= bytes;
    part.unknown_time -= !stored.event.occurred_at_utc_ns;
    part.regressed_time -= stored.wall_clock_regressed;
  }

  /// Delete the first row `select_sql` finds (one `?`: the partition when it
  /// has one); false when it finds none. Rows protected by a live failure
  /// capture are charged to the capture budget and are never selected.
  bool PruneFirst(const std::int64_t partition, RetainedUsage &usage, const std::string &select_sql) {
    Statement oldest(statements_, select_sql);
    if (select_sql.find('?') != std::string::npos) oldest.Bind(1, partition);
    if (!oldest.Step()) return false;
    PruneRow(partition, usage, oldest);
    return true;
  }

  /// The change log keeps an applied document (`applied_content` and its
  /// segments) as long as a retained `apply_finished` or `application_started`
  /// record names its digest (one `content_digest` key in its `content` list);
  /// content no retained record names is the first to go (G slice 2).
  static std::string ContentRowSelect(const std::string &tail) {
    return "SELECT " + kIndexedEventColumns + " FROM historian_events WHERE sequence=(" + tail + ")";
  }
  static const std::string &OrphanContentSql() {
    static const std::string sql = ContentRowSelect(
        "SELECT e.sequence FROM historian_events e JOIN historian_event_keys c ON c.sequence=e.sequence "
        "AND c.kind='content_digest' WHERE e.retention_class=3 AND e.capture_refs=0 "
        "AND e.event_type IN ('applied_content','applied_content_segment') "
        "AND NOT EXISTS (SELECT 1 FROM historian_event_keys k JOIN historian_events r ON r.sequence=k.sequence "
        "WHERE k.kind='content_digest' AND k.value=c.value "
        "AND r.event_type IN ('apply_finished','application_started')) ORDER BY e.sequence LIMIT 1");
    return sql;
  }

  /// Delete one whole signal recording, oldest first: its header and every
  /// segment, by `signal_recording_id` (OD-550 (4)). Recordings never join a
  /// failure capture, so `capture_refs` plays no part; false when the class
  /// holds no recording.
  bool PruneOldestRecording(RetainedUsage &usage) {
    static const std::string kOldestRecording =
        "SELECT value FROM historian_event_keys WHERE kind='signal_recording_id' AND sequence="
        "(SELECT min(sequence) FROM historian_events WHERE retention_class=" +
        std::to_string(kSignalRecordingClass) + ")";
    static const std::string kRecordingRow =
        "SELECT " + kIndexedEventColumns + " FROM historian_events WHERE sequence=(SELECT min(sequence) "
        "FROM historian_event_keys WHERE kind='signal_recording_id' AND value=?)";
    Statement oldest(statements_, kOldestRecording);
    if (!oldest.Step()) return false;
    const auto id = oldest.Text(0);
    for (;;) {
      Statement row(statements_, kRecordingRow);
      row.Bind(1, id);
      if (!row.Step()) break;
      PruneRow(kSignalRecordingClass, usage, row);
    }
    return true;
  }

  /// `recording_added`: the write added a saved recording's header, so the
  /// incident count bound (Q-8) is checked too.
  void Prune(RetainedUsage &usage, const bool recording_added = false) {
    static const std::string kOldest = "SELECT " + kIndexedEventColumns + " FROM historian_events WHERE retention_class=?"
        " AND capture_refs=0 ORDER BY sequence LIMIT 1";
    static const std::string kOldestChange = "SELECT " + kIndexedEventColumns + " FROM historian_events WHERE retention_class=?"
        " AND capture_refs=0 AND event_type NOT IN ('applied_content','applied_content_segment') ORDER BY sequence LIMIT 1";
    for (std::int64_t partition = 0; partition < static_cast<std::int64_t>(kRetentionClasses.size()); ++partition) {
      auto &part = usage.at(static_cast<std::size_t>(partition));
      const auto byte_limit = class_budgets_.record_bytes.at(static_cast<std::size_t>(partition));
      for (;;) {
        if (part.bytes <= byte_limit) break;
        if (partition == kSignalRecordingClass) {
          Require(PruneOldestRecording(usage), "historian_storage_corrupt", "historian_retention",
                  core::ProblemKind::missing);
          continue;
        }
        if (partition != kChangeLogClass) {
          Require(PruneFirst(partition, usage, kOldest), "historian_storage_corrupt", "historian_retention",
                  core::ProblemKind::missing);
          continue;
        }
        // Content nothing names goes first; then the oldest change record
        // (which releases the content only it named); content is never
        // chosen by age. When every remaining change row is protected by a
        // live capture, the class stays over budget for this insert, as
        // the other classes' protected rows do.
        if (PruneFirst(partition, usage, OrphanContentSql())) continue;
        if (!PruneFirst(partition, usage, kOldestChange)) break;
        while (PruneFirst(partition, usage, OrphanContentSql())) {
        }
      }
    }
    if (!recording_added) return;
    for (;;) {
      Statement headers(statements_, "SELECT count(*) FROM historian_events WHERE retention_class=? "
          "AND event_type='signal_recording_saved'");
      headers.Bind(1, kSignalRecordingClass);
      Require(headers.Step(), "historian_storage_corrupt", "historian_events", core::ProblemKind::missing);
      if (headers.Integer(0) <= kMaximumHistorianSignalRecordings) break;
      Require(PruneOldestRecording(usage), "historian_storage_corrupt", "historian_retention",
              core::ProblemKind::missing);
    }
  }

  /// `database`: the writer's or the read connection; `usage`: the writer's
  /// retained usage (published to readers after each commit, OD-454).
  CanonicalValue Retention(sqlite3 *database, const RetainedUsage &usage_now) {
    Statement rows(database, "SELECT partition,pruned_count,pruned_bytes,last_pruned_sequence FROM historian_retention ORDER BY partition");
    CanonicalValue::Array partitions;
    while (rows.Step()) {
      Require(rows.Integer(0) == static_cast<std::int64_t>(partitions.size()) &&
                  rows.Integer(0) < static_cast<std::int64_t>(kRetentionClasses.size()) &&
                  rows.Integer(1) >= 0 && static_cast<std::uint64_t>(rows.Integer(1)) <= kMaximumSafeInteger &&
                  rows.Integer(2) >= 0 && (rows.IsNull(3) || (rows.Integer(3) > 0 &&
                  static_cast<std::uint64_t>(rows.Integer(3)) <= kMaximumSafeInteger)),
              "historian_storage_corrupt", "historian_retention",
          core::ProblemKind::invalid_value);
      const auto partition = static_cast<std::size_t>(rows.Integer(0));
      CanonicalValue::Object part{
          {"partition", CanonicalValue(std::string(kRetentionClasses.at(partition)))},
          {"record_byte_limit", CanonicalValue(std::to_string(class_budgets_.record_bytes.at(partition)))}};
      const auto &usage = usage_now.at(static_cast<std::size_t>(rows.Integer(0)));
      for (const auto &[name, value] : std::vector<std::pair<std::string_view, std::int64_t>>{
          {"retained_count",usage.count},{"retained_bytes",usage.bytes},
          {"unknown_time_count",usage.unknown_time},{"regressed_time_count",usage.regressed_time}}) {
        part.emplace_back(name, CanonicalValue(std::to_string(value)));
      }
      part.emplace_back("loss_counter_saturated", CanonicalValue(
          static_cast<std::uint64_t>(rows.Integer(1)) == kMaximumSafeInteger ||
          rows.Integer(2) == std::numeric_limits<std::int64_t>::max()));
      for (const auto &[column, name] : std::vector<std::pair<int, std::string_view>>{
          {1,"pruned_count"},{2,"pruned_bytes"},{3,"last_pruned_sequence"}}) {
        part.emplace_back(name, rows.IsNull(column) ? CanonicalValue(nullptr) : CanonicalValue(std::to_string(rows.Integer(column))));
      }
      for (bool latest : {false, true}) {
        Statement edge(database, "SELECT occurred_at_utc_ns FROM historian_events WHERE retention_class=? AND occurred_at_utc_ns IS NOT NULL "
            "ORDER BY occurred_at_utc_ns " + std::string(latest ? "DESC" : "ASC") + " LIMIT 1");
        edge.Bind(1, rows.Integer(0));
        part.emplace_back(latest ? "last_recorded_utc_ns" : "first_recorded_utc_ns",
                          edge.Step() ? CanonicalValue(std::to_string(edge.Integer(0))) : CanonicalValue(nullptr));
      }
      partitions.emplace_back(std::move(part));
    }
    Require(partitions.size() == kRetentionClasses.size(), "historian_storage_corrupt",
            "historian_retention", core::ProblemKind::incomplete);
    const auto prior_pruning_known = ScalarInteger(database, "SELECT prior_pruning_known FROM historian_metadata WHERE singleton=1");
    Require(prior_pruning_known == 0 || prior_pruning_known == 1,
            "historian_storage_corrupt", "historian_metadata",
            core::ProblemKind::invalid_value);
    const auto &protected_usage = usage_now.at(kCaptureBucket);
    Statement capture_totals(database, "SELECT (SELECT count(*) FROM historian_captures),"
        "(SELECT count(*) FROM historian_captures WHERE state='open'),"
        "retired_count,released_rows,released_bytes,last_retired_capture_id "
        "FROM historian_capture_retention WHERE singleton=1");
    Require(capture_totals.Step() && capture_totals.Integer(2) >= 0 && capture_totals.Integer(3) >= 0 &&
                capture_totals.Integer(4) >= 0,
            "historian_storage_corrupt", "historian_capture_retention",
            core::ProblemKind::invalid_value);
    CanonicalValue captures(CanonicalValue::Object{
        {"live_count", CanonicalValue(std::to_string(capture_totals.Integer(0)))},
        {"open_count", CanonicalValue(std::to_string(capture_totals.Integer(1)))},
        {"protected_count", CanonicalValue(std::to_string(protected_usage.count))},
        {"protected_bytes", CanonicalValue(std::to_string(protected_usage.bytes))},
        {"live_capture_limit", CanonicalValue(std::to_string(capture_limits_.live_captures))},
        {"protected_byte_limit", CanonicalValue(std::to_string(capture_limits_.protected_bytes))},
        {"retired_count", CanonicalValue(std::to_string(capture_totals.Integer(2)))},
        {"released_rows", CanonicalValue(std::to_string(capture_totals.Integer(3)))},
        {"released_bytes", CanonicalValue(std::to_string(capture_totals.Integer(4)))},
        {"last_retired_capture_id", capture_totals.IsNull(5)
            ? CanonicalValue(nullptr) : CanonicalValue(std::to_string(capture_totals.Integer(5)))},
    });
    return CanonicalValue(CanonicalValue::Object{
        {"schema_version", CanonicalValue("manyforge.historian_retention.v6")},
        {"partitions", CanonicalValue(std::move(partitions))},
        {"captures", std::move(captures)},
        {"database_page_byte_limit", CanonicalValue(std::to_string(kHistorianDatabaseByteLimit))},
        {"duration_guaranteed", CanonicalValue(false)},
        {"prior_pruning_known", CanonicalValue(prior_pruning_known == 1)},
        {"older_history_files", CanonicalValue(older_history_files_)},
    });
  }

  static std::string NewWriterEpoch() {
    std::random_device random;
    std::string text;
    for (int index = 0; index < 4; ++index) text += std::to_string(random()) + ':';
    return "writer:" + content_identity::sha256_digest(
        text + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  }

  /// Move rows of [first,last] whose protection changes between the class
  /// buckets and the capture bucket. ``from_refs`` is the reference count
  /// the moving rows have before the caller's reference update.
  void MoveRangeUsage(RetainedUsage &usage, std::int64_t first, std::int64_t last,
                      std::int64_t from_refs, bool into_capture) {
    Statement moving(statements_, "SELECT retention_class,count(*),coalesce(sum(record_bytes),0),"
        "coalesce(sum(occurred_at_utc_ns IS NULL),0),coalesce(sum(wall_clock_regressed),0) FROM historian_events "
        "WHERE sequence BETWEEN ? AND ? AND capture_refs=? AND retention_class<>4 GROUP BY retention_class");
    moving.Bind(1, first);
    moving.Bind(2, last);
    moving.Bind(3, from_refs);
    while (moving.Step()) {
      const auto partition = moving.Integer(0);
      Require(partition >= 0 && partition < static_cast<std::int64_t>(kRetentionClasses.size()),
              "historian_storage_corrupt", "historian_captures",
              core::ProblemKind::invalid_value);
      const PartitionUsage delta{moving.Integer(1), moving.Integer(2), moving.Integer(3),
                                 moving.Integer(4)};
      auto &from = usage.at(into_capture ? static_cast<std::size_t>(partition) : kCaptureBucket);
      auto &to = usage.at(into_capture ? kCaptureBucket : static_cast<std::size_t>(partition));
      from.count -= delta.count;
      from.bytes -= delta.bytes;
      from.unknown_time -= delta.unknown_time;
      from.regressed_time -= delta.regressed_time;
      to.count += delta.count;
      to.bytes += delta.bytes;
      to.unknown_time += delta.unknown_time;
      to.regressed_time += delta.regressed_time;
      Require(from.count >= 0 && from.bytes >= 0, "historian_storage_corrupt",
              "historian_captures", core::ProblemKind::out_of_range);
    }
  }

  void CloseCapture(std::int64_t capture_id, std::string_view state, std::string_view reason) {
    // Delivery loss observed before the closure is recorded may belong to the
    // capture's window (after its last row, before its deadline): count it,
    // conservatively, without claiming a position.
    Statement close(statements_, "UPDATE historian_captures SET state=?,close_reason=?,"
        "loss_at_last=max(loss_at_last,?) WHERE capture_id=? AND state='open'");
    close.Bind(1, state);
    close.Bind(2, reason);
    close.Bind(3, delivery_loss_.load(std::memory_order_relaxed));
    close.Bind(4, capture_id);
    Require(!close.Step() && sqlite3_changes64(database_) == 1, "historian_storage_corrupt",
            "historian_captures", core::ProblemKind::cardinality);
  }

  /// The writer's only capture step, inside the append transaction. Expired
  /// captures close first, so a late event can never enter their tail.
  void CaptureAppend(std::int64_t sequence, const HistorianEvent &event, std::int64_t record_bytes,
                     std::int64_t epoch_first_sequence, RetainedUsage &usage) {
    const auto now = writer_clock_();
    std::vector<std::int64_t> open;
    {
      Statement candidates(statements_, "SELECT capture_id,tail_deadline_ns,writer_epoch FROM historian_captures WHERE state='open' ORDER BY capture_id");
      std::vector<std::pair<std::int64_t, bool>> rows;
      while (candidates.Step()) {
        Require(candidates.Text(2) == writer_epoch_, "historian_storage_corrupt",
                "historian_captures.writer_epoch", core::ProblemKind::mismatch);
        rows.emplace_back(candidates.Integer(0), now >= candidates.Integer(1));
      }
      for (const auto &[identity, expired] : rows) {
        if (expired) CloseCapture(identity, "closed", "tail_duration");
        else open.push_back(identity);
      }
    }
    const bool trigger = IsFailureTrigger(event);
    // A signal recording is kept whole by its own class (OD-550 (4)): its
    // rows never join a capture. Its header opens one for the event rows
    // before and after it when none is open.
    if (RetentionPartition(event) == kSignalRecordingClass) {
      if (open.empty() && trigger) OpenCapture(sequence, event, record_bytes, now, epoch_first_sequence, usage);
      return;
    }
    {
      // A capture that this row would take past its byte limit closes first,
      // without the row; if the row is a failure it opens the next capture.
      std::vector<std::int64_t> fitting;
      for (const auto identity : open) {
        Statement size(statements_, "SELECT capture_bytes FROM historian_captures WHERE capture_id=?");
        size.Bind(1, identity);
        Require(size.Step(), "historian_storage_corrupt",
                "historian_captures.capture_id", core::ProblemKind::missing);
        if (size.Integer(0) + record_bytes > capture_limits_.capture_bytes) {
          CloseCapture(identity, "truncated", "capture_bytes");
        } else {
          fitting.push_back(identity);
        }
      }
      open = std::move(fitting);
    }
    if (open.empty()) {
      if (trigger) OpenCapture(sequence, event, record_bytes, now, epoch_first_sequence, usage);
      return;
    }
    // The new row enters every open capture's tail; it was charged to its
    // class by AppendInTransaction and now moves to the capture bucket once.
    MoveRangeUsage(usage, sequence, sequence, 0, true);
    Statement protect(statements_, "UPDATE historian_events SET capture_refs=? WHERE sequence=?");
    protect.Bind(1, static_cast<std::int64_t>(open.size()));
    protect.Bind(2, sequence);
    Require(!protect.Step(), "historian_storage_corrupt", "historian_events.capture_refs",
            core::ProblemKind::mismatch);
    for (const auto identity : open) {
      Statement extend(statements_, "UPDATE historian_captures SET last_sequence=?,tail_rows=tail_rows+1,"
          "capture_bytes=capture_bytes+?,loss_at_last=max(loss_at_last,?),trigger_count=trigger_count+? "
          "WHERE capture_id=? RETURNING tail_rows,capture_bytes");
      extend.Bind(1, sequence);
      extend.Bind(2, record_bytes);
      extend.Bind(3, delivery_loss_.load(std::memory_order_relaxed));
      extend.Bind(4, static_cast<std::int64_t>(trigger));
      extend.Bind(5, identity);
      Require(extend.Step(), "historian_storage_corrupt",
              "historian_captures.capture_id", core::ProblemKind::missing);
      const auto tail_rows = extend.Integer(0);
      const auto capture_bytes = extend.Integer(1);
      Require(!extend.Step(), "historian_storage_corrupt", "historian_captures",
              core::ProblemKind::cardinality);
      if (trigger) RecordTrigger(identity, sequence, event.event_id);
      // Joining triggers never extend these absolute limits.
      if (capture_bytes == capture_limits_.capture_bytes) {
        CloseCapture(identity, "truncated", "capture_bytes");
      } else if (tail_rows >= static_cast<std::int64_t>(capture_limits_.tail_rows)) {
        CloseCapture(identity, "closed", "tail_rows");
      }
    }
  }

  void RecordTrigger(std::int64_t capture_id, std::int64_t sequence, const std::string &event_id) {
    const auto recorded = [&] {
      Statement count(statements_, "SELECT count(*) FROM historian_capture_triggers WHERE capture_id=?");
      count.Bind(1, capture_id);
      Require(count.Step(), "historian_storage_corrupt", "historian_capture_triggers",
              core::ProblemKind::missing);
      return count.Integer(0);
    }();
    if (recorded < static_cast<std::int64_t>(capture_limits_.recorded_triggers)) {
      Statement insert(statements_, "INSERT INTO historian_capture_triggers(capture_id,sequence,event_id) VALUES(?,?,?)");
      insert.Bind(1, capture_id);
      insert.Bind(2, sequence);
      insert.Bind(3, event_id);
      Require(!insert.Step(), "historian_storage_corrupt", "historian_capture_triggers",
              core::ProblemKind::mismatch);
      return;
    }
    Statement overflow(statements_, "UPDATE historian_captures SET trigger_overflow=trigger_overflow+1 WHERE capture_id=?");
    overflow.Bind(1, capture_id);
    Require(!overflow.Step(), "historian_storage_corrupt",
            "historian_captures.trigger_overflow", core::ProblemKind::mismatch);
  }

  void OpenCapture(std::int64_t sequence, const HistorianEvent &event, std::int64_t record_bytes,
                   std::int64_t now, std::int64_t epoch_first_sequence, RetainedUsage &usage) {
    // Configuration guarantees a maximal record fits one capture.
    Require(record_bytes <= capture_limits_.capture_bytes, "historian_storage_corrupt",
            "historian_events.record_bytes", core::ProblemKind::too_large);
    // A signal recording's header triggers the capture but is not in it.
    const bool trigger_protected = RetentionPartition(event) != kSignalRecordingClass;
    const std::int64_t trigger_bytes = trigger_protected ? record_bytes : 0;
    // Preceding context across the event and change-log classes (never a
    // signal recording's rows), bounded by rows and bytes.
    std::int64_t first = sequence;
    std::int64_t bytes = trigger_bytes;
    std::int64_t preceding = 0;
    std::string_view limit = "history_start";
    {
      Statement previous(statements_, "SELECT sequence,record_bytes FROM historian_events WHERE sequence<? "
                                    "AND retention_class<>" + std::to_string(kSignalRecordingClass) +
                                    " ORDER BY sequence DESC LIMIT ?");
      previous.Bind(1, sequence);
      previous.Bind(2, static_cast<std::int64_t>(capture_limits_.preceding_rows + 1U));
      while (previous.Step()) {
        if (preceding == static_cast<std::int64_t>(capture_limits_.preceding_rows)) {
          limit = "rows";
          break;
        }
        const auto row_bytes = previous.Integer(1);
        if (bytes + row_bytes > capture_limits_.preceding_bytes + trigger_bytes ||
            bytes + row_bytes > capture_limits_.capture_bytes) {
          limit = "bytes";
          break;
        }
        first = previous.Integer(0);
        bytes += row_bytes;
        ++preceding;
      }
    }
    if (limit == "history_start") {
      // Only observed pruning in a class eligible for context can explain
      // why the preceding window ended at the first retained row.
      Statement pruned(statements_, "SELECT 1 FROM historian_retention WHERE partition<>? "
                                    "AND last_pruned_sequence IS NOT NULL LIMIT 1");
      pruned.Bind(1, kSignalRecordingClass);
      if (pruned.Step()) limit = "pruned";
    }
    MoveRangeUsage(usage, first, sequence, 0, true);
    Statement protect(statements_, "UPDATE historian_events SET capture_refs=capture_refs+1 WHERE sequence BETWEEN ? AND ? "
                                   "AND retention_class<>" + std::to_string(kSignalRecordingClass));
    protect.Bind(1, first);
    protect.Bind(2, sequence);
    Require(!protect.Step() && sqlite3_changes64(database_) == preceding + (trigger_protected ? 1 : 0),
            "historian_storage_corrupt", "historian_events.capture_refs",
            core::ProblemKind::mismatch);
    const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(
        capture_limits_.tail_duration).count();
    Statement insert(statements_, "INSERT INTO historian_captures(state,close_reason,first_sequence,trigger_sequence,"
        "last_sequence,trigger_event_id,opened_utc_ns,writer_epoch,tail_deadline_ns,preceding_rows,preceding_limit,"
        "tail_rows,capture_bytes,trigger_count,trigger_overflow,loss_at_open,loss_at_last,spans_restart) "
        "VALUES('open',NULL,?,?,?,?,?,?,?,?,?,0,?,1,0,?,?,?)");
    insert.Bind(1, first);
    insert.Bind(2, sequence);
    insert.Bind(3, sequence);
    insert.Bind(4, event.event_id);
    const auto &utc = event.occurred_at_utc_ns;
    if (utc) insert.Bind(5, *utc); else insert.BindNull(5);
    insert.Bind(6, writer_epoch_);
    insert.Bind(7, now > std::numeric_limits<std::int64_t>::max() - duration
                       ? std::numeric_limits<std::int64_t>::max() : now + duration);
    insert.Bind(8, preceding);
    insert.Bind(9, limit);
    insert.Bind(10, bytes);
    insert.Bind(11, delivery_loss_.load(std::memory_order_relaxed));
    insert.Bind(12, delivery_loss_.load(std::memory_order_relaxed));
    insert.Bind(13, static_cast<std::int64_t>(first < epoch_first_sequence));
    Require(!insert.Step(), "historian_storage_corrupt", "historian_captures",
            core::ProblemKind::mismatch);
    const auto capture_id = sqlite3_last_insert_rowid(database_);
    RecordTrigger(capture_id, sequence, event.event_id);
    if (capture_limits_.tail_rows == 0U || duration == 0) CloseCapture(capture_id, "closed",
        capture_limits_.tail_rows == 0U ? "tail_rows" : "tail_duration");
  }

  /// Keep the combined protection bounded: retire the oldest captures,
  /// release their references to ordinary pruning and record the loss.
  void EnforceCaptureBudget(RetainedUsage &usage) {
    for (;;) {
      const auto live = ScalarInteger(statements_, "SELECT count(*) FROM historian_captures");
      if (live <= static_cast<std::int64_t>(capture_limits_.live_captures) &&
          usage.at(kCaptureBucket).bytes <= capture_limits_.protected_bytes) return;
      Require(live > 1, "historian_storage_corrupt",
              "historian.capture_limits.protected_bytes", core::ProblemKind::too_large);
      Statement oldest(statements_, "SELECT capture_id,first_sequence,last_sequence FROM historian_captures "
                                  "ORDER BY capture_id LIMIT 1");
      Require(oldest.Step(), "historian_storage_corrupt", "historian_captures",
              core::ProblemKind::missing);
      const auto identity = oldest.Integer(0), first = oldest.Integer(1), last = oldest.Integer(2);
      Statement released(statements_, "SELECT count(*),coalesce(sum(record_bytes),0) FROM historian_events "
                                    "WHERE sequence BETWEEN ? AND ? AND capture_refs=1");
      released.Bind(1, first);
      released.Bind(2, last);
      Require(released.Step(), "historian_storage_corrupt", "historian_events.capture_refs",
              core::ProblemKind::missing);
      const auto released_rows = released.Integer(0);
      const auto released_bytes = released.Integer(1);
      MoveRangeUsage(usage, first, last, 1, false);
      Statement unprotect(statements_, "UPDATE historian_events SET capture_refs=capture_refs-1 "
                                     "WHERE sequence BETWEEN ? AND ? AND capture_refs>0");
      unprotect.Bind(1, first);
      unprotect.Bind(2, last);
      Require(!unprotect.Step(), "historian_storage_corrupt",
              "historian_events.capture_refs", core::ProblemKind::mismatch);
      Statement remove(statements_, "DELETE FROM historian_captures WHERE capture_id=?");
      remove.Bind(1, identity);
      Require(!remove.Step() && sqlite3_changes64(database_) == 1,
              "historian_storage_corrupt", "historian_captures",
              core::ProblemKind::cardinality);
      Statement loss(statements_, "UPDATE historian_capture_retention SET "
          "retired_count=min(retired_count,9007199254740990)+1,"
          "released_rows=min(released_rows,9007199254740991-?)+?,"
          "released_bytes=min(released_bytes,9223372036854775807-?)+?,last_retired_capture_id=? WHERE singleton=1");
      loss.Bind(1, released_rows);
      loss.Bind(2, released_rows);
      loss.Bind(3, released_bytes);
      loss.Bind(4, released_bytes);
      loss.Bind(5, identity);
      Require(!loss.Step(), "historian_storage_corrupt", "historian_capture_retention",
              core::ProblemKind::mismatch);
    }
  }

  /// Evidence statement for one retained capture: range, contents and the
  /// known limits of what it can prove. Read-only; a passed deadline is
  /// derived, never written by a query.
  CanonicalValue CaptureEvidence(sqlite3 *database, std::int64_t capture_id) {
    Statement row(database, "SELECT capture_id,state,close_reason,first_sequence,trigger_sequence,last_sequence,"
        "trigger_event_id,opened_utc_ns,writer_epoch,tail_deadline_ns,preceding_rows,preceding_limit,tail_rows,"
        "capture_bytes,trigger_count,trigger_overflow,loss_at_open,loss_at_last,spans_restart "
        "FROM historian_captures WHERE capture_id=?");
    row.Bind(1, capture_id);
    Require(row.Step(), "historian_capture_not_found", "historian_captures.capture_id",
            core::ProblemKind::missing);
    const auto first = row.Integer(3), trigger = row.Integer(4), last = row.Integer(5);
    auto state = row.Text(1);
    std::optional<std::string> reason = row.IsNull(2) ? std::nullopt : std::optional(row.Text(2));
    bool closure_recorded = state != "open";
    if (state == "open" && row.Text(8) == writer_epoch_ && writer_clock_() >= row.Integer(9)) {
      state = "closed";
      reason = "tail_duration";
    }
    Statement present(database, "SELECT count(*) FROM historian_events WHERE sequence BETWEEN ? AND ?");
    present.Bind(1, first);
    present.Bind(2, last);
    Require(present.Step(), "historian_storage_corrupt", "historian_captures",
            core::ProblemKind::missing);
    const auto retained = present.Integer(0);
    const auto missing = (last - first + 1) - retained;
    Require(missing >= 0, "historian_storage_corrupt", "historian_captures",
            core::ProblemKind::invalid_value);
    CanonicalValue trigger_summary(nullptr);
    {
      Statement summary(database, "SELECT summary_json FROM historian_events WHERE sequence=?");
      summary.Bind(1, trigger);
      if (summary.Step()) {
        try {
          const auto value = content_identity::parse_canonical_json(
              summary.Text(0), content_identity::CanonicalJsonParseLimits{kMaximumSummaryBytes, 4U, 64U});
          CanonicalValue::Object compact;
          // The trigger keeps the row's correlation facts; a 0.4.2 summary's
          // `message` is not carried (OD-520: CaptureTrigger has no message).
          for (const auto *name : {"event_type", "component", "condition_severity"}) {
            if (const auto *field = value.find_object_member(name); field != nullptr) {
              compact.emplace_back(name, *field);
            }
          }
          trigger_summary = CanonicalValue(std::move(compact));
        } catch (const std::exception &error) {
          StoreFail("historian_storage_corrupt", "historian_events.summary_json",
                    core::ProblemKind::syntax);
        }
      }
    }
    CanonicalValue::Array triggers;
    {
      Statement recorded(database, "SELECT sequence,event_id FROM historian_capture_triggers WHERE capture_id=? ORDER BY sequence");
      recorded.Bind(1, capture_id);
      while (recorded.Step()) {
        triggers.emplace_back(CanonicalValue::Object{
            {"sequence", CanonicalValue(static_cast<double>(recorded.Integer(0)))},
            {"event_id", CanonicalValue(recorded.Text(1))}});
      }
    }
    const auto loss_before = row.Integer(16);
    // Not yet closed by the writer: loss observed so far may belong to it.
    const auto loss_last = closure_recorded ? row.Integer(17) : std::max(row.Integer(17), delivery_loss_.load(std::memory_order_relaxed));
    const auto loss_during = loss_last - row.Integer(16);
    CanonicalValue::Array uncertainty;
    if (row.Text(11) == "pruned") uncertainty.emplace_back("context_pruned_before_capture");
    if (missing > 0) uncertainty.emplace_back("context_sequence_gap");
    if (loss_before > 0) uncertainty.emplace_back("writer_delivery_loss_before_capture");
    if (loss_during > 0) uncertainty.emplace_back("writer_delivery_loss_during_capture");
    if (row.Integer(18) != 0) uncertainty.emplace_back("context_spans_writer_restart");
    if (state == "closed_by_restart") uncertainty.emplace_back("tail_interrupted_by_restart");
    const bool complete = uncertainty.empty();
    return CanonicalValue(CanonicalValue::Object{
        {"capture_id", CanonicalValue(std::to_string(capture_id))},
        {"state", CanonicalValue(state)},
        {"close_reason", reason ? CanonicalValue(*reason) : CanonicalValue(nullptr)},
        {"closure_recorded", CanonicalValue(closure_recorded)},
        {"first_sequence", CanonicalValue(static_cast<double>(first))},
        {"trigger_sequence", CanonicalValue(static_cast<double>(trigger))},
        {"last_sequence", CanonicalValue(static_cast<double>(last))},
        {"trigger_event_id", CanonicalValue(row.Text(6))},
        {"trigger", std::move(trigger_summary)},
        {"opened_at_utc_ns", row.IsNull(7) ? CanonicalValue(nullptr) : CanonicalValue(std::to_string(row.Integer(7)))},
        {"preceding_rows", CanonicalValue(static_cast<double>(row.Integer(10)))},
        {"preceding_limit", CanonicalValue(row.Text(11))},
        {"tail_rows", CanonicalValue(static_cast<double>(row.Integer(12)))},
        {"capture_bytes", CanonicalValue(std::to_string(row.Integer(13)))},
        {"trigger_count", CanonicalValue(static_cast<double>(row.Integer(14)))},
        {"recorded_triggers", CanonicalValue(std::move(triggers))},
        {"unrecorded_trigger_count", CanonicalValue(static_cast<double>(row.Integer(15)))},
        {"retained_rows", CanonicalValue(static_cast<double>(retained))},
        {"missing_sequences", CanonicalValue(static_cast<double>(missing))},
        {"writer_delivery_loss_before", CanonicalValue(static_cast<double>(loss_before))},
        {"writer_delivery_loss_during", CanonicalValue(static_cast<double>(loss_during))},
        {"coverage", CanonicalValue(complete ? "complete" : "uncertain")},
        {"uncertainty", CanonicalValue(std::move(uncertainty))},
        {"contents", CanonicalValue("retained_event_context")},
    });
  }

public:
  /// OD-454: a read connection, opened once the writer created, validated
  /// and reclaimed the store. Read-only: it never takes the write lock, and a
  /// query never waits for the writer's commit or checkpoint (WAL readers see
  /// the last committed snapshot). One thread uses it at a time (M14: each
  /// History server worker its own, OpenReader).
  [[nodiscard]] sqlite3 *OpenReadConnection() {
    sqlite3 *reader = nullptr;
    const auto result = sqlite3_open_v2(database_path_.string().c_str(), &reader,
                                        SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_NOFOLLOW,
                                        nullptr);
    if (result != SQLITE_OK) {
      const auto detail = SqliteDetail(reader, result);
      if (reader != nullptr) sqlite3_close(reader);
      StoreFail(SqliteCapacityCode(result, "historian_storage_failure"),
                "sqlite.open",
                result == SQLITE_FULL ? core::ProblemKind::too_large
                                      : core::ProblemKind::unavailable,
                detail);
    }
    try {
      Check(reader, sqlite3_busy_timeout(reader, kBusyTimeoutMilliseconds),
            "sqlite.busy_timeout");
      Exec(reader, "PRAGMA query_only=ON");
      Exec(reader, "PRAGMA trusted_schema=OFF");
      sqlite3_limit(reader, SQLITE_LIMIT_LENGTH, static_cast<int>(512U * 1024U));
    } catch (...) {
      sqlite3_close(reader);
      throw;
    }
    return reader;
  }

private:
  /// OD-454: the writer's retained usage of its last commit, for readers,
  /// without a shared lock (an atomic hand-over of an immutable copy).
  void PublishUsage() { published_usage_.store(std::make_shared<const RetainedUsage>(usage_)); }
  [[nodiscard]] std::shared_ptr<const RetainedUsage> PublishedUsage() const { return published_usage_.load(); }

  void RequireReaderOpen(sqlite3 *reader) const {
    Require(reader != nullptr && !readers_closed_.load(std::memory_order_acquire),
            "historian_closed", "historian", core::ProblemKind::unavailable);
  }

  void RequireOpen() const {
    Require(!closed_ && database_ != nullptr, "historian_closed", "historian",
            core::ProblemKind::unavailable);
  }

  void RequireUnchanged() {
    // Called under BEGIN IMMEDIATE, not before acquiring the SQLite snapshot:
    // another connection cannot change an index between this check and use.
    Require(ScalarInteger(statements_, "PRAGMA data_version") == database_version_,
            "historian_storage_changed", "historian", core::ProblemKind::stale);
  }

  void Configure() {
    Check(database_, sqlite3_busy_timeout(database_, kBusyTimeoutMilliseconds),
          "sqlite.busy_timeout");
    // Write-ahead log: a commit appends the changed pages to the log without
    // waiting for the disk (synchronous=NORMAL; a batch holding a change-log
    // record syncs at its commit, OD-553); checkpoints sync them into
    // the database. Committed events survive a process crash; power loss can
    // lose recent commits but never corrupts the store. The log is
    // bounded: a reader that prevents reclamation beyond
    // kMaximumWalBacklogBytes makes the next write fail through the existing
    // busy/full storage health instead of growing the log.
    Statement journal_mode(database_, "PRAGMA journal_mode=WAL");
    Require(journal_mode.Step() && journal_mode.Text(0) == "wal" && !journal_mode.Step(),
            "historian_storage_failure", "sqlite.journal_mode",
            core::ProblemKind::unavailable);
    Exec(database_, "PRAGMA synchronous=NORMAL");
    Exec(database_, "PRAGMA journal_size_limit=" + std::to_string(kWalRetainedBytes));
    // OD-484: closing leaves the log in place instead of checkpointing it, so
    // shutdown never waits for the disk; the next open reads it back. The
    // durability guarantee above is unchanged.
    Check(database_,
          sqlite3_db_config(database_, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr),
          "sqlite.db_config");
    // Replaces automatic checkpointing: the writer checkpoints after its own
    // commits and learns the log size without another query.
    sqlite3_wal_hook(database_, &Impl::OnWalCommit, this);
    Exec(database_, "PRAGMA foreign_keys=ON");
    Exec(database_, "PRAGMA trusted_schema=OFF");
    Exec(database_, "PRAGMA recursive_triggers=OFF");
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    Require(page_size > 0, "historian_storage_corrupt", "sqlite.page_size",
            core::ProblemKind::out_of_range);
    const auto maximum_pages =
        std::max<std::int64_t>(1, kHistorianDatabaseByteLimit / page_size);
    Require(ScalarInteger(database_, "PRAGMA max_page_count=" +
                                         std::to_string(maximum_pages)) ==
                maximum_pages,
            "historian_storage_failure", "sqlite.max_page_count",
            core::ProblemKind::unavailable);
    sqlite3_limit(database_, SQLITE_LIMIT_LENGTH,
                  static_cast<int>(512U * 1024U));
  }

  /// ``capture_refs`` is a derived index, not independent evidence: every
  /// row in a capture range is protected and every protected row's count
  /// equals the number of retained captures covering it.
  void ValidateCaptureProtection() {
    Statement shape(database_, "SELECT 1 FROM historian_captures WHERE "
        "(state='open')<>(close_reason IS NULL) OR (state='closed_by_restart')<>(close_reason IS 'restart') "
        "OR (state='truncated')<>(close_reason IS 'capture_bytes') LIMIT 1");
    Require(!shape.Step(), "historian_storage_corrupt", "historian_captures.state",
            core::ProblemKind::invalid_value);
    // Signal recording rows are never protected; a recording's header that
    // opened a capture may be pruned with its recording, so a missing trigger
    // row is legitimate only once that class pruned.
    Statement unprotected(database_, "SELECT 1 FROM historian_captures c WHERE EXISTS("
        "SELECT 1 FROM historian_events e WHERE e.sequence BETWEEN c.first_sequence AND c.last_sequence "
        "AND e.capture_refs=0 AND e.retention_class<>4) OR (NOT EXISTS(SELECT 1 FROM historian_events e "
        "WHERE e.sequence=c.trigger_sequence) AND (SELECT pruned_count FROM historian_retention WHERE partition=4)=0) LIMIT 1");
    Require(!unprotected.Step(), "historian_storage_corrupt",
            "historian_events.capture_refs", core::ProblemKind::missing);
    Statement miscounted(database_, "SELECT 1 FROM historian_events e WHERE e.capture_refs>0 AND e.capture_refs<>("
        "SELECT count(*) FROM historian_captures c WHERE e.sequence BETWEEN c.first_sequence AND c.last_sequence) LIMIT 1");
    Require(!miscounted.Step(), "historian_storage_corrupt",
            "historian_events.capture_refs", core::ProblemKind::mismatch);
    Statement triggers(database_, "SELECT 1 FROM historian_capture_triggers t JOIN historian_captures c USING(capture_id) "
        "WHERE t.sequence NOT BETWEEN c.trigger_sequence AND c.last_sequence LIMIT 1");
    Require(!triggers.Step(), "historian_storage_corrupt",
            "historian_capture_triggers.sequence", core::ProblemKind::out_of_range);
  }

  /// A History file only ever holds its own format (``kHistorianUserVersion``,
  /// which is also in its name): an empty file gets the current schema in one
  /// step, and any other format is refused. No file is upgraded in place.
  void InitializeOrValidate() {
    std::lock_guard lock(mutex_);
    Transaction transaction(database_);
    if (SchemaObjectNames(database_).empty()) {
      Require(ScalarInteger(database_, "PRAGMA application_id") == 0 &&
                  ScalarInteger(database_, "PRAGMA user_version") == 0,
              "historian_storage_foreign", "historian",
              core::ProblemKind::version_unsupported);
      Exec(database_, std::string(kSchema));
      Exec(database_, std::string(kQueryIndexSchema));
      Exec(database_, kSearchSchema);
      Exec(database_, std::string(kSummarySchema));
      Exec(database_, std::string(kCaptureSchema));
      Exec(database_,
           "PRAGMA application_id=" + std::to_string(kHistorianApplicationId));
      Exec(database_,
           "PRAGMA user_version=" + std::to_string(kHistorianUserVersion));
      Statement metadata(database_,
                         "INSERT INTO historian_metadata("
                         "singleton,schema_id,schema_version,prior_pruning_known) "
                         "VALUES(1,'manyforge.event_historian',?,1)");
      metadata.Bind(1, static_cast<std::int64_t>(kHistorianUserVersion));
      Require(!metadata.Step(), "historian_storage_corrupt", "historian_metadata",
              core::ProblemKind::mismatch);
    }
    const std::set<std::string> expected{
        "index:historian_events_component_idx", "index:historian_events_time_idx",
        "index:historian_events_type_idx", "index:historian_events_start_idx", "table:historian_events",
        "table:historian_metadata", "index:historian_event_keys_run_idx",
        "index:historian_events_utc_idx", "index:historian_events_clock_idx", "index:historian_events_severity_idx",
        "index:historian_event_keys_lookup_idx", "index:historian_events_retention_idx", "index:historian_events_coverage_idx",
        "table:historian_retention", "table:historian_event_keys", "table:historian_search", "view:historian_search_content",
        "table:historian_search_data", "table:historian_search_idx", "table:historian_search_docsize", "table:historian_search_config",
        "index:historian_events_prune_idx", "table:historian_captures",
        "table:historian_capture_triggers", "table:historian_capture_retention"};
    Require(SchemaObjectNames(database_) == expected,
            "historian_storage_foreign", "historian",
            core::ProblemKind::version_unsupported);
    Require(ScalarInteger(database_, "PRAGMA application_id") == kHistorianApplicationId &&
                ScalarInteger(database_, "PRAGMA user_version") == kHistorianUserVersion,
            "historian_storage_foreign", "historian",
            core::ProblemKind::version_unsupported);
    Statement metadata(database_,
                       "SELECT schema_id,schema_version "
                       "FROM historian_metadata WHERE singleton=1");
    Require(metadata.Step() && metadata.Text(0) == "manyforge.event_historian" &&
                metadata.Integer(1) == kHistorianUserVersion &&
                !metadata.Step(),
            "historian_storage_foreign", "historian_metadata",
            core::ProblemKind::mismatch);
    // A capture still open was interrupted by this writer's restart; its tail
    // cannot be completed on another process clock.
    Exec(database_, "UPDATE historian_captures SET state='closed_by_restart',close_reason='restart' WHERE state='open'");
    ValidateCaptureProtection();
    // There is no persisted usage counter that can authorize deleting rows.
    // Rebuild the tiny writer cache from intact rows once, then change a local
    // copy with each transaction and expose it only after commit.
    usage_ = {};
    Statement retained(database_, "SELECT " + kIndexedEventColumns +
                                      ",summary_json,summary_digest,capture_refs FROM "
                                      "historian_events ORDER BY sequence");
    while (retained.Step()) {
      const auto stored = ReadStoredEvent(retained);
      // OD-497 (19): the watermark starts at the newest retained record.
      last_committed_sequence_.store(stored.sequence, std::memory_order_relaxed);
      AccumulateUsage(usage_, stored, retained.Integer(14), retained.Integer(17));
      const auto summary = retained.Text(15);
      Require(MatchesStoredSummary(stored.event, summary) &&
                  SummaryDigest(retained.Integer(0), retained.Text(9), summary) == retained.Text(16),
              "historian_storage_corrupt", "historian_events.summary_json",
              core::ProblemKind::integrity_failed);
    }
    // The chain continues from the newest retained row (a file whose rows are
    // all pruned starts a new link from the start digest).
    Statement head(database_, "SELECT chain_digest FROM historian_events ORDER BY sequence DESC LIMIT 1");
    chain_head_ = head.Step() ? head.Text(0) : kChainStart;
    Require(content_identity::is_sha256_digest(chain_head_), "historian_storage_corrupt",
            "historian_events.chain_digest", core::ProblemKind::integrity_failed);
    // Derived indexes are not independent evidence. Validate them against
    // intact originals once before any query can use their result.
    // The segment key is derived from its payload, not found in it.
    const std::string expected_keys =
        "SELECT * FROM (SELECT DISTINCT e.sequence,j.key,CAST(j.value AS TEXT),e.application_start_id FROM historian_events "
        "e,json_tree(e.payload_json) j "
        "WHERE " + IndexedKeyCondition("j.") +
        "AND (COALESCE(json_extract(e.payload_json,'$.schema_version'),'')"
        " NOT IN (" + kProgramRecordTopLevelIdentitySchemaList + ") OR j.path='$') "
        "UNION SELECT sequence,'content_segment'," + ContentSegmentKey("payload_json") + ",application_start_id "
        "FROM historian_events WHERE event_type='applied_content_segment' AND " + IsContentSegment("payload_json") + ")";
    for (const bool missing : {false, true}) {
      const std::string actual = "SELECT sequence,kind,value,application_start_id FROM historian_event_keys";
      Statement difference(database_, (missing ? expected_keys + " EXCEPT " + actual
                                               : actual + " EXCEPT " + expected_keys) +
                                          " LIMIT 1");
      Require(!difference.Step(), "historian_storage_corrupt",
              "historian_event_keys", core::ProblemKind::integrity_failed);
    }
    try {
      Exec(database_, "INSERT INTO historian_search(historian_search,rank) VALUES('integrity-check',1)");
    } catch (const EventHistorianError &error) {
      if (error.code() == "historian_storage_full") throw;
      StoreFail("historian_storage_corrupt", "historian_search",
                core::ProblemKind::integrity_failed);
    }
    static_cast<void>(Retention(database_, usage_));
    database_version_ = ScalarInteger(database_, "PRAGMA data_version");
    transaction.Commit();
  }

  std::filesystem::path database_path_;
  CanonicalValue::Array older_history_files_;
  /// The application start whose Headless writes through this store; every
  /// row it appends records it.
  std::string application_start_id_;
  HistorianCaptureLimits capture_limits_;
  HistorianClassBudgets class_budgets_;
  HistorianWriterClock writer_clock_;
  std::string writer_epoch_;
  std::mutex mutex_;
  sqlite3 *database_{};
  StatementCache statements_{database_};
  std::int64_t wal_pages_{};
  bool closed_{};
  RetainedUsage usage_{};
  std::int64_t database_version_{};
  /// Read by queries (capture evidence) without the writer's lock (OD-454).
  std::atomic<std::int64_t> delivery_loss_{};
  std::optional<std::int64_t> epoch_first_sequence_{};
  /// The sequence the last AppendInTransaction stored (under `mutex_`).
  std::int64_t appended_sequence_{};
  /// The chain digest of the newest committed row (under `mutex_`).
  std::string chain_head_;
  /// OD-454: the interface's read connection (IRetainedHistoryStore reads:
  /// tests, the Python fixture service) and its lock; the History server's
  /// workers read on their own connections (Reader, M14). The writer never
  /// takes this lock and readers never take `mutex_`.
  std::mutex reader_mutex_;
  sqlite3 *reader_{};
  std::atomic<bool> readers_closed_{false};
  /// OD-497 (19): the newest committed sequence; set after each commit.
  std::atomic<std::uint64_t> last_committed_sequence_{0U};
  /// OD-553: the newest commit held a change-log record and ran with
  /// synchronous=FULL (reported for tests).
  std::atomic<bool> last_commit_durable_{false};
  HistorianCommitObserver commit_observer_;
  std::atomic<std::shared_ptr<const RetainedUsage>> published_usage_{std::make_shared<const RetainedUsage>()};
};

std::filesystem::path SqliteEventHistoryStore::DatabasePath(const std::filesystem::path &directory) {
  return directory / ("history.v" + std::to_string(kHistorianUserVersion) + ".sqlite3");
}

std::uint64_t SqliteEventHistoryStore::FormatVersion() noexcept {
  return static_cast<std::uint64_t>(kHistorianUserVersion);
}

std::vector<std::pair<std::string, std::uint64_t>> SqliteEventHistoryStore::RetentionBudgets() {
  std::vector<std::pair<std::string, std::uint64_t>> budgets;
  const HistorianClassBudgets defaults;
  for (std::size_t partition = 0; partition < kRetentionClasses.size(); ++partition)
    budgets.emplace_back(std::string(kRetentionClasses.at(partition)),
                         static_cast<std::uint64_t>(defaults.record_bytes.at(partition)));
  return budgets;
}

SqliteEventHistoryStore::SqliteEventHistoryStore(
    const std::filesystem::path &directory, std::string application_start_id,
    HistorianCaptureLimits capture_limits,
    HistorianWriterClock writer_clock, HistorianCommitObserver commit_observer,
    const HistorianClassBudgets class_budgets)
    : impl_(std::make_unique<Impl>(directory, std::move(application_start_id),
                                   capture_limits, std::move(writer_clock),
                                   std::move(commit_observer), class_budgets)) {}

void SqliteEventHistoryStore::ObserveDeliveryLoss(const std::uint64_t cumulative_losses) {
  impl_->ObserveDeliveryLoss(cumulative_losses);
}

std::uint64_t SqliteEventHistoryStore::LastCommittedSequence() const noexcept {
  return impl_->LastCommittedSequence();
}

bool SqliteEventHistoryStore::LastCommitDurable() const noexcept {
  return impl_->LastCommitDurable();
}

SqliteEventHistoryStore::~SqliteEventHistoryStore() = default;

IEventHistoryStore::AppendStatus
SqliteEventHistoryStore::Append(const HistorianEvent &event) {
  return impl_->Append(event);
}

IEventHistoryStore::AppendBatchResult
SqliteEventHistoryStore::AppendBatch(const std::span<const HistorianEvent> events) {
  return impl_->AppendBatch(events);
}

// The interface's reads: its one read connection, one caller at a time.

CanonicalValue SqliteEventHistoryStore::Captures(
    const std::optional<std::uint64_t> before_capture_id, const std::size_t limit) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->Captures(reader, before_capture_id, limit); });
}

HistorianPage SqliteEventHistoryStore::Query(const HistorianQuery &query) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->Query(reader, query); });
}

CanonicalValue SqliteEventHistoryStore::QuerySummaries(const HistorianQuery& query) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->QuerySummaries(reader, query); });
}

HistorianPage SqliteEventHistoryStore::QueryExport(const HistorianQuery& query) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->Query(reader, query, nullptr, true); });
}

CanonicalValue SqliteEventHistoryStore::Discover(const std::string &kind, const std::string &after, std::size_t limit,
                                                 const std::optional<std::string> &application_start_id) {
  return impl_->WithReader(
      [&](sqlite3 *reader) { return impl_->Discover(reader, kind, after, limit, application_start_id); });
}

std::optional<HistorianStoredEvent>
SqliteEventHistoryStore::Read(const std::uint64_t sequence) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->Read(reader, sequence); });
}

std::optional<HistorianStoredEvent>
SqliteEventHistoryStore::ReadEvent(const std::string &event_id) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->ReadEvent(reader, event_id); });
}

std::optional<HistorianStoredEvent> SqliteEventHistoryStore::ReadNewestKeyed(
    const std::string &kind, const std::string &value, const std::string &event_type) {
  return impl_->WithReader([&](sqlite3 *reader) { return impl_->ReadNewestKeyed(reader, kind, value, event_type); });
}

void SqliteEventHistoryStore::Close() { impl_->Close(); }

// --- Reader (M14) ------------------------------------------------------------------

struct SqliteEventHistoryStore::Reader::Connection final {
  sqlite3 *database{};
  ~Connection() {
    if (database != nullptr) sqlite3_close(database);
  }
};

std::unique_ptr<SqliteEventHistoryStore::Reader> SqliteEventHistoryStore::OpenReader() {
  auto connection = std::make_unique<Reader::Connection>();
  connection->database = impl_->OpenReadConnection();
  return std::unique_ptr<Reader>(new Reader(*this, std::move(connection)));
}

SqliteEventHistoryStore::Reader::Reader(SqliteEventHistoryStore &store,
                                        std::unique_ptr<Connection> connection)
    : store_(store), connection_(std::move(connection)) {}

SqliteEventHistoryStore::Reader::~Reader() = default;

HistorianPage SqliteEventHistoryStore::Reader::Query(const HistorianQuery &query) {
  return store_.impl_->Query(connection_->database, query);
}

CanonicalValue SqliteEventHistoryStore::Reader::QuerySummaries(const HistorianQuery &query) {
  return store_.impl_->QuerySummaries(connection_->database, query);
}

HistorianPage SqliteEventHistoryStore::Reader::QueryExport(const HistorianQuery &query) {
  return store_.impl_->Query(connection_->database, query, nullptr, true);
}

CanonicalValue SqliteEventHistoryStore::Reader::Captures(
    const std::optional<std::uint64_t> before_capture_id, const std::size_t limit) {
  return store_.impl_->Captures(connection_->database, before_capture_id, limit);
}

CanonicalValue SqliteEventHistoryStore::Reader::Discover(
    const std::string &kind, const std::string &after, const std::size_t limit,
    const std::optional<std::string> &application_start_id) {
  return store_.impl_->Discover(connection_->database, kind, after, limit, application_start_id);
}

std::optional<HistorianStoredEvent>
SqliteEventHistoryStore::Reader::Read(const std::uint64_t sequence) {
  return store_.impl_->Read(connection_->database, sequence);
}

std::optional<HistorianStoredEvent>
SqliteEventHistoryStore::Reader::ReadEvent(const std::string &event_id) {
  return store_.impl_->ReadEvent(connection_->database, event_id);
}

std::optional<HistorianStoredEvent> SqliteEventHistoryStore::Reader::ReadNewestKeyed(
    const std::string &kind, const std::string &value, const std::string &event_type) {
  return store_.impl_->ReadNewestKeyed(connection_->database, kind, value, event_type);
}

} // namespace manyforge::headless
