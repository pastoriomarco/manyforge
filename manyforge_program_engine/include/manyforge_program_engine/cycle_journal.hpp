#pragma once

// The cycle journal (runner-function account R16, RP-22a; OD-419: its own
// disk writer, not the records writer). A port of the runner's
// manyforge_program_runner/cycle_journal.py and cycle_journal_writer.py:
//
// - Memory first: the state lives here, on the event loop. Each change is
//   posted as one commit of explicit row edits (the full cycle row and the
//   ordered edits of the other tables) to a bounded hand-off; the writer
//   thread applies each commit as one SQLite transaction. Nothing on the
//   loop copies the tables: a commit carries only its own rows.
// - One file per application start, never resumed (R2). The development
//   workbench's offline classifier reads it (manyforge_operator/
//   run_session.py `_effect_observations`).
// - Schema v13 (was v12): the tables of v12 without what R2 dropped (RP-22b:
//   the acquire checkpoints `acquisition_pending_json`, the Reset's
//   `release_intent_json` and `reset_effect_claim_json`, the reconciliation
//   latch `reconciliation_required`). The request keys are kept as the
//   operator command's key text (`request_key TEXT`).
// - Bounds (NM-4, today's values): 4096 retained runs and 256 MiB of finished
//   run snapshots (the oldest finished go first), 16,384 completed
//   persistent-value requests (the oldest positions are trimmed), 4096
//   commits waiting for the writer.
// - Loss (OD-215, as the runner's writer): a commit to a full hand-off is
//   dropped and counted; a failed transaction is counted. The writer logs one
//   line per loss episode and sets the file's `records_lost` mark once. No
//   retry, no other storage-failure machinery.
//
// Rules: one mutex, held for one append or one swap of the commit list; the
// SQLite work runs on the writer thread with no lock held; the loop never
// waits for the disk (OD-118).

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/types.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::int64_t kCycleJournalSchemaVersion = 13;
inline constexpr std::size_t kMaximumRetainedRuns = 4096U;
inline constexpr std::size_t kMaximumCompletedPersistentRequests = 16'384U;
inline constexpr std::size_t kMaximumFinishedHistoryBytes = 256U * 1024U * 1024U;
inline constexpr std::size_t kMaximumQueuedJournalCommits = 4096U;

/// The one cycle row (`program_cycle`, v13 columns).
struct CycleRow {
  std::uint64_t cycle_generation{1U};
  std::string state{"idle_after_reset"};
  std::optional<RunId> program_run_id;
  std::optional<std::string> claim_json;
  std::optional<std::string> capture_identities_json;
  std::optional<std::string> terminal_reference;
  std::optional<std::string> start_settlement_json;
  std::uint64_t execution_control_revision{1U};
  std::optional<std::string> causal_request_key;
  std::optional<std::string> current_command_kind;
  std::optional<std::string> failure_json;
  std::optional<std::string> reset_phase;
  friend bool operator==(const CycleRow &, const CycleRow &) = default;
};

/// One row edit of a commit (the runner's `_OPERATIONS`).
struct InflightPut {
  std::string request_key;
  std::string request_kind;
  std::string intent_json;
  std::uint64_t cycle_generation{};
};
struct InflightDelete {
  std::string request_key;
};
struct HistoryPut {
  RunId program_run_id{};
  std::uint64_t run_revision{};
  std::string snapshot_json;
  bool terminal{false};
};
struct HistoryDelete {
  RunId program_run_id{};
};
struct PersistentInsert {
  std::string request_key;
  std::string action;
  std::uint64_t position{};
};
struct PersistentTrim {
  /// Every row at or below this position goes.
  std::uint64_t through_position{};
};
using JournalEdit = std::variant<InflightPut, InflightDelete, HistoryPut, HistoryDelete,
                                 PersistentInsert, PersistentTrim>;

/// One state change: the full cycle row when it changed, and its edits.
struct JournalCommit {
  std::uint64_t sequence{};
  std::optional<CycleRow> cycle;
  std::vector<JournalEdit> edits;
};

/// Where commits are applied (the SQLite file in production; a fake in
/// tests). Called on the writer thread only; it may block on the disk.
class JournalFile {
 public:
  virtual ~JournalFile() = default;
  /// One transaction; false when it was not written.
  [[nodiscard]] virtual bool Apply(const JournalCommit &commit) = 0;
  /// The file's `records_lost` mark; false when it was not written.
  [[nodiscard]] virtual bool MarkRecordsLost() = 0;
};

/// The production file, schema v13, opened before the loop starts (S2.5's
/// `main`, the R26 option `--cycle-journal-path`): created new with its
/// schema, its metadata row and its first cycle row. A file that already
/// exists is refused (one file per start; the runner refused it by name).
class SqliteJournalFile final : public JournalFile {
 public:
  [[nodiscard]] static std::variant<std::unique_ptr<SqliteJournalFile>, TypedError> Create(
      const std::filesystem::path &path, const CycleRow &first);
  ~SqliteJournalFile() override;
  SqliteJournalFile(const SqliteJournalFile &) = delete;
  SqliteJournalFile &operator=(const SqliteJournalFile &) = delete;

  [[nodiscard]] bool Apply(const JournalCommit &commit) override;
  [[nodiscard]] bool MarkRecordsLost() override;

 private:
  struct Database;
  explicit SqliteJournalFile(std::unique_ptr<Database> database);
  std::unique_ptr<Database> database_;
};

/// The v13 schema (also for the classifier's tests).
[[nodiscard]] std::string_view CycleJournalSchemaSql() noexcept;

class CycleJournal {
 public:
  CycleJournal(JournalFile &file, LogSink &log);
  ~CycleJournal();
  CycleJournal(const CycleJournal &) = delete;
  CycleJournal &operator=(const CycleJournal &) = delete;

  // --- The loop's side: memory first, never a wait. ---

  /// The cycle row; posts a commit only when it changed.
  void SetCycle(CycleRow cycle);
  void AddInflight(InflightPut row);
  void RemoveInflight(const std::string &request_key);
  /// A run's latest snapshot (encoded by the caller, `snapshot_json`).
  void SetRun(RunId run, std::uint64_t run_revision, std::string snapshot_json, bool terminal);
  void AddPersistentRequest(std::string request_key, std::string action);
  [[nodiscard]] bool HasPersistentRequest(const std::string &request_key) const;

  [[nodiscard]] const CycleRow &cycle() const noexcept { return cycle_; }
  [[nodiscard]] std::size_t retained_runs() const noexcept { return runs_.size(); }
  [[nodiscard]] std::size_t persistent_requests() const noexcept { return persistent_.size(); }
  /// Commits dropped at a full hand-off (writer losses are logged).
  [[nodiscard]] std::uint64_t dropped() const;

  /// Drains, closes the writer thread (process end).
  void Close();

 private:
  void Post(JournalCommit commit);
  void PruneFinishedHistory(JournalCommit &commit);
  void Writer(std::stop_token stop);

  JournalFile &file_;
  LogSink &log_;
  // Loop only.
  CycleRow cycle_;
  std::uint64_t sequence_{0U};
  struct RunRow {
    std::size_t bytes{0U};
    bool terminal{false};
  };
  std::map<RunId, RunRow> runs_;
  std::deque<RunId> run_order_;
  std::size_t finished_bytes_{0U};
  std::optional<RunId> oversize_logged_;
  std::map<std::string, std::uint64_t, std::less<>> persistent_;
  std::deque<std::pair<std::uint64_t, std::string>> persistent_order_;
  std::uint64_t next_position_{1U};
  // The hand-off.
  mutable std::mutex mutex_;
  std::condition_variable_any wake_;
  std::deque<JournalCommit> queue_;
  std::uint64_t dropped_{0U};
  bool drops_unreported_{false};
  std::jthread writer_;
};

}  // namespace manyforge::program_engine
