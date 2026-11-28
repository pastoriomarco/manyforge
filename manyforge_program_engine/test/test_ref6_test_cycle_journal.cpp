// S2.8 pass 6: remaining reference tests of
// manyforge_program_runner/tests/test_cycle_journal.py ported on CycleJournal,
// SqliteJournalFile, and CycleOwner.
//
// Omitted due to genuine engine divergences (reported separately):
// - test_finished_history_byte_budget_prunes_oldest_and_keeps_current_and_inflight
//   (kMaximumFinishedHistoryBytes is hardcoded to 256 MiB, PRAGMA
//   journal_size_limit on SqliteJournalFile's private handle is unobservable,
//   and CycleJournal::SetRun exempts `id != run` rather than `cycle_.program_run_id`).
// - test_oversize_current_is_retained_and_logged_once (CycleJournal::SetRun
//   breaks silently when no older terminal run exists without logging once).
// - test_oversize_terminal_is_pruned_only_after_successful_reset
//   (CycleJournal::SetCycle does not prune finished history when
//   program_run_id clears on reset, and SetRun checks `id != run` instead of
//   `cycle_.program_run_id`).

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/cycle_journal.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <sqlite3.h>
#include <unistd.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

class Directory {
 public:
  explicit Directory(const std::string &name)
      : path(std::filesystem::temp_directory_path() /
             ("engine-journal-ref6-" + name + "-" + std::to_string(::getpid()))) {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~Directory() { std::filesystem::remove_all(path); }
  std::filesystem::path path;
};

class SqliteReader {
 public:
  explicit SqliteReader(const std::filesystem::path &path) {
    EXPECT_EQ(sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  }
  ~SqliteReader() {
    if (db_ != nullptr)
      sqlite3_close(db_);
  }
  SqliteReader(const SqliteReader &) = delete;
  SqliteReader &operator=(const SqliteReader &) = delete;

  [[nodiscard]] sqlite3 *handle() const noexcept { return db_; }

  [[nodiscard]] std::int64_t ScalarInt(const char *sql) const {
    sqlite3_stmt *statement = nullptr;
    std::int64_t value = -1;
    if (sqlite3_prepare_v2(db_, sql, -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW)
      value = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    return value;
  }

 private:
  sqlite3 *db_{nullptr};
};

/// Records only run-history metadata and SHA-256 payload digests so large
/// byte-budget tests do not retain multiple 150 MiB strings in RAM.
class HistoryMetadataFile final : public JournalFile {
 public:
  struct Entry {
    std::uint64_t run_revision{};
    bool terminal{false};
    std::size_t bytes{};
    std::string digest;
  };

  bool Apply(const JournalCommit &commit) override {
    {
      const std::lock_guard lock(mutex_);
      for (const auto &edit : commit.edits) {
        if (const auto *put = std::get_if<HistoryPut>(&edit)) {
          entries_[put->program_run_id] = Entry{
              put->run_revision,
              put->terminal,
              put->snapshot_json.size(),
              content_identity::sha256_digest(put->snapshot_json),
          };
        } else if (const auto *gone = std::get_if<HistoryDelete>(&edit)) {
          entries_.erase(gone->program_run_id);
          ++deletes_[gone->program_run_id];
        }
      }
      ++applied_;
    }
    changed_.notify_all();
    return true;
  }

  bool MarkRecordsLost() override { return true; }

  void WaitApplied(const std::size_t target) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this, target] { return applied_ >= target; });
  }

  [[nodiscard]] bool Has(const RunId id) const {
    const std::lock_guard lock(mutex_);
    return entries_.contains(id);
  }

  [[nodiscard]] std::map<RunId, Entry> SnapshotEntries() const {
    const std::lock_guard lock(mutex_);
    return entries_;
  }

  [[nodiscard]] std::map<RunId, std::size_t> SnapshotDeletes() const {
    const std::lock_guard lock(mutex_);
    return deletes_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t applied_{0U};
  std::map<RunId, Entry> entries_;
  std::map<RunId, std::size_t> deletes_;
};

class SqliteCatchUpProxy final : public JournalFile {
 public:
  explicit SqliteCatchUpProxy(SqliteJournalFile &inner) : inner_(inner) {}

  bool Apply(const JournalCommit &commit) override {
    const bool ok = inner_.Apply(commit);
    {
      const std::lock_guard lock(mutex_);
      ++applied_;
    }
    changed_.notify_all();
    return ok;
  }

  bool MarkRecordsLost() override { return inner_.MarkRecordsLost(); }

  void CatchUp(const std::size_t posted) {
    if (posted % (kMaximumQueuedJournalCommits / 2U) != 0U)
      return;
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this, posted] { return applied_ >= posted; });
  }

 private:
  SqliteJournalFile &inner_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t applied_{0U};
};

class OneKeyApplied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const Object &applied) override {
    seen.push_back(applied);
    ProgramValuesInput input;
    KeyDeclaration key;
    key.key = "count";
    key.type = "int64";
    key.persistence = KeyPersistence::kPersistent;
    key.initial = IntegerValue(0);
    input.keys = {key};
    auto compiled = ProgramValues::Compile(std::move(input));
    AppliedValues values;
    values.activation.record_digest = "sha256:applied";
    values.activation.project_path = "/projects/cell";
    values.activation.program = std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
    values.activation.apply_id = 1U;
    values.scenario_id = "s";
    values.program_revision = "p1";
    return values;
  }
  std::vector<Object> seen;
};

[[nodiscard]] std::string MakeSnapshotJson(const RunId run, const std::uint64_t revision,
                                           const std::string &state, const std::size_t payload_bytes,
                                           const char fill) {
  std::string out = R"({"capture":{"program_run_id":)" + std::to_string(run) + R"(},"payload":")";
  out.append(payload_bytes, fill);
  out += R"(","run_revision":)" + std::to_string(revision) + R"(,"state":")" + state + R"("})";
  return out;
}

// KEEP-AS-REFERENCE test_history_budget_applies_when_inflight_snapshot_becomes_terminal:
// a non-terminal (in-flight) snapshot does not count toward the finished-history
// byte budget until it becomes terminal, at which point the oldest finished
// run is pruned while the newly finished run is retained at its latest revision.
TEST(CycleJournalRef6, HistoryBudgetAppliesWhenInflightSnapshotBecomesTerminal) {
  constexpr std::size_t kPayloadBytes = (kMaximumFinishedHistoryBytes / 2U) + (22U * 1024U * 1024U);
  static_assert(kPayloadBytes < kMaximumFinishedHistoryBytes);
  static_assert(kPayloadBytes * 2U > kMaximumFinishedHistoryBytes);

  RecordingLog log;
  HistoryMetadataFile file;
  CycleJournal journal(file, log);

  journal.SetRun(10004U, 1U, MakeSnapshotJson(10004U, 1U, "succeeded", kPayloadBytes, 'x'), true);
  file.WaitApplied(1U);

  journal.SetRun(10005U, 1U, MakeSnapshotJson(10005U, 1U, "running", kPayloadBytes, 'y'), false);
  file.WaitApplied(2U);
  EXPECT_EQ(journal.retained_runs(), 2U);
  EXPECT_TRUE(file.SnapshotDeletes().empty());

  std::string finished = MakeSnapshotJson(10005U, 2U, "succeeded", kPayloadBytes, 'y');
  const std::size_t expected_bytes = finished.size();
  const std::string expected_digest = content_identity::sha256_digest(finished);
  journal.SetRun(10005U, 2U, std::move(finished), true);
  journal.Close();

  EXPECT_EQ(journal.retained_runs(), 1U);
  EXPECT_EQ(journal.dropped(), 0U);
  EXPECT_TRUE(log.lines.empty());

  const auto entries = file.SnapshotEntries();
  const auto deletes = file.SnapshotDeletes();
  EXPECT_EQ(entries.count(10004U), 0U);
  ASSERT_EQ(deletes.count(10004U), 1U);
  EXPECT_EQ(deletes.at(10004U), 1U);
  ASSERT_EQ(entries.count(10005U), 1U);
  EXPECT_EQ(entries.at(10005U).run_revision, 2U);
  EXPECT_TRUE(entries.at(10005U).terminal);
  EXPECT_EQ(entries.at(10005U).bytes, expected_bytes);
  EXPECT_EQ(entries.at(10005U).digest, expected_digest);
}

// KEEP-AS-REFERENCE test_absent_database_creates_only_current_schema_under_existing_parent:
// creating an absent journal under an existing nested parent creates the
// schema v13 database with exactly the five expected tables and no others.
TEST(CycleJournalRef6, AbsentDatabaseCreatesOnlyCurrentSchemaUnderExistingParent) {
  Directory directory("nested-schema");
  const auto path = directory.path / "new" / "nested" / "cycle.sqlite3";
  std::filesystem::create_directories(path.parent_path());

  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto file = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    RecordingLog log;
    CycleJournal journal(*file, log);
    journal.Close();
    EXPECT_TRUE(log.lines.empty());
  }

  ASSERT_TRUE(std::filesystem::is_regular_file(path));
  SqliteReader reader(path);
  ASSERT_NE(reader.handle(), nullptr);

  EXPECT_EQ(reader.ScalarInt("SELECT schema_version FROM program_cycle_metadata WHERE singleton=1"),
            kCycleJournalSchemaVersion);

  std::set<std::string> tables;
  sqlite3_stmt *statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(reader.handle(), "SELECT name FROM sqlite_schema WHERE type='table'", -1, &statement,
                               nullptr),
            SQLITE_OK);
  while (sqlite3_step(statement) == SQLITE_ROW) {
    const unsigned char *text = sqlite3_column_text(statement, 0);
    if (text != nullptr)
      tables.emplace(reinterpret_cast<const char *>(text));
  }
  sqlite3_finalize(statement);

  EXPECT_EQ(tables, (std::set<std::string>{
                        "program_cycle_metadata",
                        "program_cycle",
                        "program_cycle_inflight_commands",
                        "program_run_history",
                        "program_persistent_value_requests",
                    }));
}

// KEEP-AS-REFERENCE test_completed_persistent_value_requests_are_bounded_and_reach_the_file:
// completed persistent-value requests persist with action/outcome/position,
// trim the oldest by insertion position at kMaximumCompletedPersistentRequests
// using an indexed DELETE, leave inflight commands empty, and trigger replay
// refusal on CycleOwner while untrimmed and accept distinct caller keys.
TEST(CycleJournalRef6, CompletedPersistentValueRequestsAreBoundedAndReachTheFile) {
  Directory directory("persistent-bound");
  const auto path = directory.path / "cycle.sqlite3";

  RecordingLog log;
  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto file = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    SqliteCatchUpProxy proxy(*file);
    CycleJournal journal(proxy, log);

    std::size_t posted = 0U;
    journal.AddPersistentRequest("composer.epoch.1/edit.1", "set");
    proxy.CatchUp(++posted);
    journal.AddPersistentRequest("composer.epoch.1/edit.2", "reset");
    proxy.CatchUp(++posted);
    journal.AddPersistentRequest("composer.epoch.1/edit.3", "clear");
    proxy.CatchUp(++posted);

    EXPECT_TRUE(journal.HasPersistentRequest("composer.epoch.1/edit.3"));
    EXPECT_FALSE(journal.HasPersistentRequest("composer.epoch.2/edit.1"));

    // An inflight request that is removed never enters the completed persistent table.
    journal.AddInflight(
        InflightPut{"composer.epoch.2/edit.1", "persistent_value_set", R"({"request_id":"edit.1"})", 1U});
    proxy.CatchUp(++posted);
    journal.RemoveInflight("composer.epoch.2/edit.1");
    proxy.CatchUp(++posted);
    journal.AddInflight(InflightPut{"composer.epoch.1/start.1", "start", R"({"request_id":"start.1"})", 1U});
    proxy.CatchUp(++posted);
    journal.RemoveInflight("composer.epoch.1/start.1");
    proxy.CatchUp(++posted);
    EXPECT_FALSE(journal.HasPersistentRequest("composer.epoch.1/start.1"));

    for (std::size_t i = 4U; i <= kMaximumCompletedPersistentRequests + 1U; ++i) {
      journal.AddPersistentRequest("composer.epoch.1/edit." + std::to_string(i), "set");
      proxy.CatchUp(++posted);
    }

    EXPECT_EQ(journal.persistent_requests(), kMaximumCompletedPersistentRequests);
    EXPECT_FALSE(journal.HasPersistentRequest("composer.epoch.1/edit.1"));
    const std::string last_key =
        "composer.epoch.1/edit." + std::to_string(kMaximumCompletedPersistentRequests + 1U);
    for (const char *const key : {"composer.epoch.1/edit.2", "composer.epoch.1/edit.3", last_key.c_str()})
      EXPECT_TRUE(journal.HasPersistentRequest(key));

    journal.Close();
    EXPECT_EQ(journal.dropped(), 0U);
    EXPECT_TRUE(log.lines.empty());
  }

  SqliteReader reader(path);
  ASSERT_NE(reader.handle(), nullptr);

  struct PersistentRow {
    std::string request_key;
    std::string action;
    std::string outcome;
    std::uint64_t position{};
  };
  std::vector<PersistentRow> rows;
  sqlite3_stmt *statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(
                reader.handle(),
                "SELECT request_key,action,outcome,position FROM program_persistent_value_requests ORDER BY position",
                -1, &statement, nullptr),
            SQLITE_OK);
  while (sqlite3_step(statement) == SQLITE_ROW) {
    const unsigned char *k = sqlite3_column_text(statement, 0);
    const unsigned char *a = sqlite3_column_text(statement, 1);
    const unsigned char *o = sqlite3_column_text(statement, 2);
    rows.push_back(PersistentRow{
        k != nullptr ? reinterpret_cast<const char *>(k) : "",
        a != nullptr ? reinterpret_cast<const char *>(a) : "",
        o != nullptr ? reinterpret_cast<const char *>(o) : "",
        static_cast<std::uint64_t>(sqlite3_column_int64(statement, 3)),
    });
  }
  sqlite3_finalize(statement);

  ASSERT_EQ(rows.size(), kMaximumCompletedPersistentRequests);
  EXPECT_EQ(rows[0].request_key, "composer.epoch.1/edit.2");
  EXPECT_EQ(rows[0].action, "reset");
  EXPECT_EQ(rows[0].outcome, "applied");
  EXPECT_EQ(rows[0].position, 2U);

  EXPECT_EQ(rows[1].request_key, "composer.epoch.1/edit.3");
  EXPECT_EQ(rows[1].action, "clear");
  EXPECT_EQ(rows[1].outcome, "applied");
  EXPECT_EQ(rows[1].position, 3U);

  EXPECT_EQ(rows[2].request_key, "composer.epoch.1/edit.4");
  EXPECT_EQ(rows[2].action, "set");
  EXPECT_EQ(rows[2].outcome, "applied");
  EXPECT_EQ(rows[2].position, 4U);

  const std::string expected_last_key =
      "composer.epoch.1/edit." + std::to_string(kMaximumCompletedPersistentRequests + 1U);
  EXPECT_EQ(rows.back().request_key, expected_last_key);
  EXPECT_EQ(rows.back().action, "set");
  EXPECT_EQ(rows.back().outcome, "applied");
  EXPECT_EQ(rows.back().position, static_cast<std::uint64_t>(kMaximumCompletedPersistentRequests) + 1U);

  for (std::size_t index = 0U; index < rows.size(); ++index)
    EXPECT_EQ(rows[index].position, static_cast<std::uint64_t>(index) + 2U);

  // The trim is an indexed delete, never a table scan.
  sqlite3_stmt *plan_statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(reader.handle(),
                               "EXPLAIN QUERY PLAN DELETE FROM program_persistent_value_requests WHERE position<=?1",
                               -1, &plan_statement, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_int64(plan_statement, 1, 1), SQLITE_OK);
  std::string plan;
  const int detail_col = sqlite3_column_count(plan_statement) - 1;
  while (sqlite3_step(plan_statement) == SQLITE_ROW) {
    const unsigned char *detail = sqlite3_column_text(plan_statement, detail_col);
    if (detail != nullptr) {
      if (!plan.empty())
        plan += ' ';
      plan += reinterpret_cast<const char *>(detail);
    }
  }
  sqlite3_finalize(plan_statement);
  EXPECT_NE(plan.find("USING"), std::string::npos) << plan;
  EXPECT_NE(plan.find("INDEX"), std::string::npos) << plan;

  EXPECT_EQ(reader.ScalarInt("SELECT COUNT(*) FROM program_cycle_inflight_commands"), 0);

  // Replay refusal and distinct caller-epoch acceptance on CycleOwner.
  Directory reg_dir("persistent-reg");
  CycleRig rig;
  auto opened = PersistentRegister::Open(reg_dir.path, "0123456789abcdef", rig.engine.log);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
  auto stored = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  OneKeyApplied applied;
  rig.owner.SetStoredValues(stored.get(), &applied);

  rig.journal.AddPersistentRequest("composer.epoch.1/edit.3", "clear");
  rig.Post(1U, "clear_persistent_values",
           {{"request_key", Text("composer.epoch.1/edit.3")},
            {"source_label", Text("operator_ui")},
            {"project_path", Text("/projects/cell")}},
           "composer.epoch.1/edit.3");
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused[0].first, 1U);
  EXPECT_EQ(rig.replies.refused[0].second.code, codes::kPersistentKeyRequestReplayed);
  EXPECT_TRUE(rig.manager.sent.empty());

  const Object other_epoch{
      {"request_key", Text("composer.epoch.2/edit.1")},
      {"source_label", Text("operator_ui")},
      {"project_path", Text("/projects/cell")},
      {"key", Text("count")},
      {"expected_program_revision", Text("p1")},
      {"value", IntegerValue(4)},
  };
  rig.Post(2U, "set_persistent_value", other_epoch, "composer.epoch.2/edit.1");
  ASSERT_EQ(rig.replies.accepted.size(), 1U);
  EXPECT_EQ(rig.replies.accepted[0].first, 2U);
  ASSERT_FALSE(rig.manager.sent.empty());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  rig.AnswerAppliedArtifacts();
  EXPECT_EQ(applied.seen.size(), 1U);
  EXPECT_EQ(Member(rig.replies.accepted.back().second, "kind"), Text("persistent_value_set"));
  EXPECT_EQ(stored->Values("/projects/cell").at("count").value, IntegerValue(4));
  EXPECT_TRUE(rig.journal.HasPersistentRequest("composer.epoch.2/edit.1"));
  rig.journal.Close();
  bool found_set_action = false;
  for (const auto &commit : rig.file.commits)
    for (const auto &edit : commit.edits)
      if (const auto *ins = std::get_if<PersistentInsert>(&edit);
          ins != nullptr && ins->request_key == "composer.epoch.2/edit.1") {
        EXPECT_EQ(ins->action, "set");
        found_set_action = true;
      }
  EXPECT_TRUE(found_set_action);
  rig.owner.SetStoredValues(nullptr, nullptr);
}

// KEEP-AS-REFERENCE test_finished_history_byte_budget_prunes_oldest_and_keeps_current_and_inflight:
// finished history prunes the oldest finished run while keeping the cycle's
// current run (cycle_.program_run_id) and any non-terminal inflight run.
TEST(CycleJournalRef6, FinishedHistoryByteBudgetPrunesOldestAndKeepsCurrentAndInflight) {
  RecordingLog log;
  HistoryMetadataFile file;
  CycleJournal journal(file, log);
  const std::size_t half_plus = (kMaximumFinishedHistoryBytes / 2U) + (16U * 1024U * 1024U);

  CycleRow cycle;
  cycle.cycle_generation = 1U;
  cycle.state = "running";
  cycle.program_run_id = 1002U;
  journal.SetCycle(cycle);
  file.WaitApplied(1U);

  // Oldest finished run 1001, current finished run 1002, and non-terminal inflight 1003.
  journal.SetRun(1001U, 1U, std::string(half_plus, 'a'), true);
  file.WaitApplied(2U);
  journal.SetRun(1003U, 1U, std::string(half_plus, 'i'), false);
  file.WaitApplied(3U);
  journal.SetRun(1002U, 1U, std::string(half_plus, 'c'), true);
  file.WaitApplied(4U);

  EXPECT_EQ(journal.retained_runs(), 2U);  // 1002 (current) + 1003 (inflight); 1001 pruned
  EXPECT_FALSE(file.Has(1001U));
  EXPECT_TRUE(file.Has(1002U));
  EXPECT_TRUE(file.Has(1003U));
  journal.Close();
}

// KEEP-AS-REFERENCE test_oversize_current_is_retained_and_logged_once:
// an oversize terminal snapshot for the cycle's current run is retained and
// logged once (not repeated on re-retain).
TEST(CycleJournalRef6, OversizeCurrentIsRetainedAndLoggedOnce) {
  RecordingLog log;
  HistoryMetadataFile file;
  CycleJournal journal(file, log);
  const std::size_t oversize = kMaximumFinishedHistoryBytes + 1024U;

  CycleRow cycle;
  cycle.cycle_generation = 1U;
  cycle.state = "terminal_awaiting_reset";
  cycle.program_run_id = 2001U;
  journal.SetCycle(cycle);
  file.WaitApplied(1U);

  journal.SetRun(2001U, 1U, std::string(oversize, 'x'), true);
  file.WaitApplied(2U);
  journal.SetRun(2001U, 2U, std::string(oversize, 'y'), true);
  file.WaitApplied(3U);

  EXPECT_EQ(journal.retained_runs(), 1U);
  EXPECT_TRUE(file.Has(2001U));
  std::size_t warnings = 0U;
  for (const auto &[code, text] : log.lines)
    if (code == "cycle_journal_oversize_current")
      ++warnings;
  EXPECT_EQ(warnings, 1U);
  journal.Close();
}

// KEEP-AS-REFERENCE test_oversize_terminal_is_pruned_only_after_successful_reset:
// an oversize terminal current run stays retained while awaiting reset and is
// pruned once SetCycle clears program_run_id after Reset completes.
TEST(CycleJournalRef6, OversizeTerminalIsPrunedOnlyAfterSuccessfulReset) {
  RecordingLog log;
  HistoryMetadataFile file;
  CycleJournal journal(file, log);
  const std::size_t oversize = kMaximumFinishedHistoryBytes + 1024U;

  CycleRow cycle;
  cycle.cycle_generation = 1U;
  cycle.state = "terminal_awaiting_reset";
  cycle.program_run_id = 3001U;
  journal.SetCycle(cycle);
  file.WaitApplied(1U);

  journal.SetRun(3001U, 1U, std::string(oversize, 'z'), true);
  file.WaitApplied(2U);
  EXPECT_EQ(journal.retained_runs(), 1U);
  EXPECT_TRUE(file.Has(3001U));

  // Failed reset still keeps program_run_id -> oversize terminal stays retained.
  cycle.state = "resetting";
  journal.SetCycle(cycle);
  file.WaitApplied(3U);
  EXPECT_EQ(journal.retained_runs(), 1U);
  EXPECT_TRUE(file.Has(3001U));

  // Successful reset clears program_run_id -> oversize terminal is pruned.
  cycle.cycle_generation = 2U;
  cycle.state = "idle_after_reset";
  cycle.program_run_id.reset();
  journal.SetCycle(cycle);
  file.WaitApplied(4U);
  EXPECT_EQ(journal.retained_runs(), 0U);
  EXPECT_FALSE(file.Has(3001U));
  journal.Close();
}

}  // namespace
}  // namespace manyforge::program_engine::test
