#include "manyforge_program_engine/cycle_journal.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

// Schema v13: cycle_journal.py v12 (`_REQUIRED_TABLE_SQL`) without R2's
// RP-22b columns; request keys as their text.
constexpr std::string_view kSchemaSql = R"sql(
CREATE TABLE program_cycle_metadata (
  singleton INTEGER PRIMARY KEY CHECK(singleton=1),
  schema_version INTEGER NOT NULL CHECK(schema_version=13),
  records_lost INTEGER NOT NULL DEFAULT 0 CHECK(records_lost IN (0,1))
);
CREATE TABLE program_cycle (
  singleton INTEGER PRIMARY KEY CHECK(singleton=1),
  cycle_generation INTEGER NOT NULL CHECK(cycle_generation>0),
  state TEXT NOT NULL,
  program_run_id INTEGER CHECK(program_run_id IS NULL OR program_run_id>0),
  claim_json TEXT,
  capture_identities_json TEXT,
  terminal_reference TEXT,
  start_settlement_json TEXT,
  execution_control_revision INTEGER NOT NULL CHECK(execution_control_revision>0),
  causal_request_key TEXT,
  current_command_kind TEXT,
  failure_json TEXT,
  reset_phase TEXT
);
CREATE TABLE program_cycle_inflight_commands (
  request_key TEXT NOT NULL PRIMARY KEY,
  request_kind TEXT NOT NULL,
  intent_json TEXT NOT NULL,
  cycle_generation INTEGER NOT NULL
);
CREATE TABLE program_run_history (
  program_run_id INTEGER PRIMARY KEY CHECK(program_run_id>0),
  run_revision INTEGER NOT NULL CHECK(run_revision>0),
  snapshot_json TEXT NOT NULL,
  terminal INTEGER NOT NULL CHECK(terminal IN (0,1))
);
CREATE TABLE program_persistent_value_requests (
  request_key TEXT NOT NULL PRIMARY KEY,
  action TEXT NOT NULL CHECK(action IN ('set','reset','clear')),
  outcome TEXT NOT NULL CHECK(outcome IN ('applied')),
  position INTEGER NOT NULL UNIQUE CHECK(position>0)
);
)sql";

constexpr const char *kUpdateCycle =
    "UPDATE program_cycle SET cycle_generation=?1,state=?2,program_run_id=?3,claim_json=?4,"
    "capture_identities_json=?5,terminal_reference=?6,start_settlement_json=?7,"
    "execution_control_revision=?8,causal_request_key=?9,current_command_kind=?10,"
    "failure_json=?11,reset_phase=?12 WHERE singleton=1";

[[nodiscard]] bool Exec(sqlite3 *database, const char *sql) {
  return sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

/// One prepared statement, stepped once.
class Statement {
 public:
  Statement(sqlite3 *database, const char *sql) {
    ok_ = sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) == SQLITE_OK;
  }
  ~Statement() { sqlite3_finalize(statement_); }
  Statement(const Statement &) = delete;
  Statement &operator=(const Statement &) = delete;

  void Text(const int index, const std::string &value) {
    ok_ = ok_ && sqlite3_bind_text(statement_, index, value.data(), static_cast<int>(value.size()),
                                   SQLITE_TRANSIENT) == SQLITE_OK;
  }
  void Text(const int index, const std::optional<std::string> &value) {
    if (value.has_value())
      Text(index, *value);
    else
      Null(index);
  }
  void Integer(const int index, const std::uint64_t value) {
    ok_ = ok_ && sqlite3_bind_int64(statement_, index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
  }
  void Null(const int index) { ok_ = ok_ && sqlite3_bind_null(statement_, index) == SQLITE_OK; }
  [[nodiscard]] bool Run() { return ok_ && sqlite3_step(statement_) == SQLITE_DONE; }

 private:
  sqlite3_stmt *statement_{nullptr};
  bool ok_{false};
};

[[nodiscard]] bool UpdateCycle(sqlite3 *database, const CycleRow &row) {
  Statement statement(database, kUpdateCycle);
  statement.Integer(1, row.cycle_generation);
  statement.Text(2, row.state);
  if (row.program_run_id.has_value())
    statement.Integer(3, *row.program_run_id);
  else
    statement.Null(3);
  statement.Text(4, row.claim_json);
  statement.Text(5, row.capture_identities_json);
  statement.Text(6, row.terminal_reference);
  statement.Text(7, row.start_settlement_json);
  statement.Integer(8, row.execution_control_revision);
  statement.Text(9, row.causal_request_key);
  statement.Text(10, row.current_command_kind);
  statement.Text(11, row.failure_json);
  statement.Text(12, row.reset_phase);
  return statement.Run();
}

[[nodiscard]] bool ApplyEdit(sqlite3 *database, const JournalEdit &edit) {
  if (const auto *put = std::get_if<InflightPut>(&edit)) {
    Statement statement(database, "INSERT OR REPLACE INTO program_cycle_inflight_commands VALUES(?1,?2,?3,?4)");
    statement.Text(1, put->request_key);
    statement.Text(2, put->request_kind);
    statement.Text(3, put->intent_json);
    statement.Integer(4, put->cycle_generation);
    return statement.Run();
  }
  if (const auto *gone = std::get_if<InflightDelete>(&edit)) {
    Statement statement(database, "DELETE FROM program_cycle_inflight_commands WHERE request_key=?1");
    statement.Text(1, gone->request_key);
    return statement.Run();
  }
  if (const auto *put = std::get_if<HistoryPut>(&edit)) {
    Statement statement(database,
                        "INSERT INTO program_run_history VALUES(?1,?2,?3,?4) "
                        "ON CONFLICT(program_run_id) DO UPDATE SET run_revision=excluded.run_revision,"
                        "snapshot_json=excluded.snapshot_json,terminal=excluded.terminal");
    statement.Integer(1, put->program_run_id);
    statement.Integer(2, put->run_revision);
    statement.Text(3, put->snapshot_json);
    statement.Integer(4, put->terminal ? 1U : 0U);
    return statement.Run();
  }
  if (const auto *gone = std::get_if<HistoryDelete>(&edit)) {
    Statement statement(database, "DELETE FROM program_run_history WHERE program_run_id=?1");
    statement.Integer(1, gone->program_run_id);
    return statement.Run();
  }
  if (const auto *put = std::get_if<PersistentInsert>(&edit)) {
    Statement statement(database,
                        "INSERT OR REPLACE INTO program_persistent_value_requests VALUES(?1,?2,'applied',?3)");
    statement.Text(1, put->request_key);
    statement.Text(2, put->action);
    statement.Integer(3, put->position);
    return statement.Run();
  }
  const auto &trim = std::get<PersistentTrim>(edit);
  Statement statement(database, "DELETE FROM program_persistent_value_requests WHERE position<=?1");
  statement.Integer(1, trim.through_position);
  return statement.Run();
}

}  // namespace

std::string_view CycleJournalSchemaSql() noexcept { return kSchemaSql; }

// ---------------------------------------------------------------------------
// The SQLite file.
// ---------------------------------------------------------------------------

struct SqliteJournalFile::Database {
  sqlite3 *handle{nullptr};
  ~Database() {
    if (handle != nullptr)
      sqlite3_close(handle);  // the last connection checkpoints the WAL
  }
};

SqliteJournalFile::SqliteJournalFile(std::unique_ptr<Database> database)
    : database_(std::move(database)) {}

SqliteJournalFile::~SqliteJournalFile() = default;

std::variant<std::unique_ptr<SqliteJournalFile>, TypedError> SqliteJournalFile::Create(
    const std::filesystem::path &path, const CycleRow &first) {
  const auto refused = [&](std::string message) {
    TypedError error;
    error.code = std::string(codes::kProgramCycleJournalUnavailable);
    error.message = std::move(message);
    error.details = {{"path", CanonicalValue(path.string())}};
    return error;
  };
  std::error_code exists;
  if (std::filesystem::exists(path, exists) || exists)
    return refused("the Program-cycle journal already exists; every start creates a new file");
  // An orphan SQLite sidecar beside an absent database is refused, and
  // nothing is created (cycle_journal.py; S2.8).
  for (const char *suffix : {"-wal", "-shm", "-journal"}) {
    std::filesystem::path sidecar = path;
    sidecar += suffix;
    std::error_code orphan;
    if (std::filesystem::exists(sidecar, orphan) || orphan)
      return refused(std::string("the Program-cycle journal has an orphan sidecar (") + suffix + ")");
  }
  auto database = std::make_unique<Database>();
  if (sqlite3_open_v2(path.c_str(), &database->handle,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                      nullptr) != SQLITE_OK)
    return refused("the Program-cycle journal cannot be created");
  sqlite3 *handle = database->handle;
  const std::string schema(kSchemaSql);
  const bool ok = Exec(handle, "PRAGMA foreign_keys=ON") && Exec(handle, "PRAGMA journal_mode=WAL") &&
                  Exec(handle, ("PRAGMA journal_size_limit=" + std::to_string(kMaximumFinishedHistoryBytes)).c_str()) &&
                  Exec(handle, "PRAGMA synchronous=NORMAL") && Exec(handle, schema.c_str()) &&
                  Exec(handle, "BEGIN IMMEDIATE") &&
                  Exec(handle, ("INSERT INTO program_cycle_metadata VALUES(1," +
                                std::to_string(kCycleJournalSchemaVersion) + ",0)")
                                   .c_str()) &&
                  Exec(handle, "INSERT INTO program_cycle(singleton,cycle_generation,state,"
                               "execution_control_revision) VALUES(1,1,'idle_after_reset',1)") &&
                  UpdateCycle(handle, first) && Exec(handle, "COMMIT");
  if (!ok)
    return refused(std::string("the Program-cycle journal cannot be formatted: ") + sqlite3_errmsg(handle));
  return std::unique_ptr<SqliteJournalFile>(new SqliteJournalFile(std::move(database)));
}

bool SqliteJournalFile::Apply(const JournalCommit &commit) {
  sqlite3 *handle = database_->handle;
  if (!Exec(handle, "BEGIN IMMEDIATE"))
    return false;
  bool ok = !commit.cycle.has_value() || UpdateCycle(handle, *commit.cycle);
  for (const auto &edit : commit.edits)
    ok = ok && ApplyEdit(handle, edit);
  if (ok && Exec(handle, "COMMIT"))
    return true;
  static_cast<void>(Exec(handle, "ROLLBACK"));
  return false;
}

bool SqliteJournalFile::MarkRecordsLost() {
  return Exec(database_->handle, "UPDATE program_cycle_metadata SET records_lost=1 WHERE singleton=1");
}

// ---------------------------------------------------------------------------
// The journal.
// ---------------------------------------------------------------------------

CycleJournal::CycleJournal(JournalFile &file, LogSink &log)
    : file_(file), log_(log), writer_([this](const std::stop_token stop) { Writer(stop); }) {}

CycleJournal::~CycleJournal() { Close(); }

void CycleJournal::Close() {
  if (!writer_.joinable())
    return;
  writer_.request_stop();
  wake_.notify_all();
  writer_.join();
}

std::uint64_t CycleJournal::dropped() const {
  const std::lock_guard lock(mutex_);
  return dropped_;
}

void CycleJournal::PruneFinishedHistory(JournalCommit &commit) {
  // Bounds (cycle_journal.py:1125-1137, 1672): oldest finished runs go first;
  // the cycle's current run (`cycle_.program_run_id`) is retained until Reset.
  while (runs_.size() > kMaximumRetainedRuns || finished_bytes_ > kMaximumFinishedHistoryBytes) {
    const auto oldest = std::find_if(run_order_.begin(), run_order_.end(), [&](const RunId id) {
      return runs_.at(id).terminal && (!cycle_.program_run_id.has_value() || id != *cycle_.program_run_id);
    });
    if (oldest == run_order_.end()) {
      if (finished_bytes_ > kMaximumFinishedHistoryBytes && cycle_.program_run_id.has_value() &&
          oversize_logged_ != cycle_.program_run_id) {
        oversize_logged_ = cycle_.program_run_id;
        log_.Line(core::LogSeverity::kWarning, "cycle_journal_oversize_current",
                  "current run " + std::to_string(*cycle_.program_run_id) +
                      " exceeds finished history byte budget; retaining until reset");
      }
      break;
    }
    finished_bytes_ -= runs_.at(*oldest).bytes;
    commit.edits.emplace_back(HistoryDelete{*oldest});
    runs_.erase(*oldest);
    run_order_.erase(oldest);
  }
  if (!cycle_.program_run_id.has_value() || finished_bytes_ <= kMaximumFinishedHistoryBytes)
    oversize_logged_.reset();
}

void CycleJournal::SetCycle(CycleRow cycle) {
  if (cycle == cycle_)
    return;
  cycle_ = std::move(cycle);
  JournalCommit commit;
  commit.cycle = cycle_;
  PruneFinishedHistory(commit);
  Post(std::move(commit));
}

void CycleJournal::AddInflight(InflightPut row) {
  JournalCommit commit;
  commit.edits.emplace_back(std::move(row));
  Post(std::move(commit));
}

void CycleJournal::RemoveInflight(const std::string &request_key) {
  JournalCommit commit;
  commit.edits.emplace_back(InflightDelete{request_key});
  Post(std::move(commit));
}

void CycleJournal::SetRun(const RunId run, const std::uint64_t run_revision, std::string snapshot_json,
                          const bool terminal) {
  JournalCommit commit;
  auto [row, inserted] = runs_.try_emplace(run);
  if (inserted)
    run_order_.push_back(run);
  if (row->second.terminal)
    finished_bytes_ -= row->second.bytes;
  row->second.terminal = terminal;
  row->second.bytes = snapshot_json.size();
  if (terminal)
    finished_bytes_ += row->second.bytes;
  commit.edits.emplace_back(HistoryPut{run, std::max<std::uint64_t>(run_revision, 1U), std::move(snapshot_json),
                                       terminal});
  PruneFinishedHistory(commit);
  Post(std::move(commit));
}

void CycleJournal::AddPersistentRequest(std::string request_key, std::string action) {
  JournalCommit commit;
  const std::uint64_t position = next_position_++;
  persistent_[request_key] = position;
  persistent_order_.emplace_back(position, request_key);
  commit.edits.emplace_back(PersistentInsert{std::move(request_key), std::move(action), position});
  if (persistent_order_.size() > kMaximumCompletedPersistentRequests) {
    const auto [through, key] = persistent_order_.front();
    persistent_order_.pop_front();
    persistent_.erase(key);
    commit.edits.emplace_back(PersistentTrim{through});
  }
  Post(std::move(commit));
}

bool CycleJournal::HasPersistentRequest(const std::string &request_key) const {
  return persistent_.contains(request_key);
}

void CycleJournal::Post(JournalCommit commit) {
  commit.sequence = ++sequence_;
  {
    const std::lock_guard lock(mutex_);
    if (queue_.size() >= kMaximumQueuedJournalCommits) {
      ++dropped_;
      drops_unreported_ = true;
      return;
    }
    queue_.push_back(std::move(commit));
  }
  wake_.notify_one();
}

void CycleJournal::Writer(const std::stop_token stop) {
  bool in_episode = false;
  bool marked = false;
  const auto lost = [&](const std::string &cause) {
    if (in_episode)
      return;
    in_episode = true;
    log_.Line(core::LogSeverity::kError, codes::kProgramCycleJournalUnavailable,
              "Program-cycle journal records are not being written (" + cause +
                  "); counting them until the queue is written empty again");
    if (!marked)
      marked = file_.MarkRecordsLost();
  };
  for (;;) {
    std::deque<JournalCommit> batch;
    bool dropped = false;
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, stop, [this] { return !queue_.empty() || drops_unreported_; });
      batch.swap(queue_);
      dropped = std::exchange(drops_unreported_, false);
    }
    if (dropped)
      lost("queue full");
    if (batch.empty() && stop.stop_requested()) {
      if (in_episode && !marked)
        static_cast<void>(file_.MarkRecordsLost());
      return;
    }
    bool all_written = true;
    for (const auto &commit : batch)
      if (!file_.Apply(commit)) {
        all_written = false;
        lost("failed write of record " + std::to_string(commit.sequence));
      }
    if (all_written && !dropped)
      in_episode = false;
  }
}

}  // namespace manyforge::program_engine
