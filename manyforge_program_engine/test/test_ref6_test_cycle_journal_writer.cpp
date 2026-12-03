// S2.8 pass 6: remaining reference tests of
// manyforge_program_runner/tests/test_cycle_journal_writer.py ported on
// CycleJournal and SqliteJournalFile. No sleep: stalled writes block on a
// condition-variable latch.
//
// Omitted due to genuine engine divergences (reported separately):
// - test_a_replaced_parent_directory_is_logged_and_counted_by_the_writer
//   (SqliteJournalFile lacks per-commit `_validate_storage` parent dev/ino
//   tracking; SQLite continues writing to the renamed directory's open inode
//   without failing or logging).
// - test_an_unexpected_rollback_sidecar_is_logged_and_counted_by_the_writer
//   (SqliteJournalFile checks `-journal` only at Create(), not per Apply(), and
//   SQLite in WAL mode ignores a stray `-journal` file).

#include "engine_test_support.hpp"

#include "manyforge_program_engine/cycle_journal.hpp"

#include <sqlite3.h>
#include <unistd.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

class Directory {
 public:
  explicit Directory(const std::string &name)
      : path(std::filesystem::temp_directory_path() /
             ("engine-journal-writer-ref6-" + name + "-" + std::to_string(::getpid()))) {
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

  [[nodiscard]] std::optional<std::string> ScalarText(const char *sql) const {
    sqlite3_stmt *statement = nullptr;
    std::optional<std::string> value;
    if (sqlite3_prepare_v2(db_, sql, -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_type(statement, 0) != SQLITE_NULL) {
      const unsigned char *text = sqlite3_column_text(statement, 0);
      if (text != nullptr)
        value = reinterpret_cast<const char *>(text);
    }
    sqlite3_finalize(statement);
    return value;
  }

 private:
  sqlite3 *db_{nullptr};
};

/// Delegates to `SqliteJournalFile`, holding its first `Apply` on a latch.
class StalledSqliteProxy final : public JournalFile {
 public:
  explicit StalledSqliteProxy(SqliteJournalFile &inner) : inner_(inner) {}

  bool Apply(const JournalCommit &commit) override {
    {
      std::unique_lock lock(mutex_);
      if (!entered_) {
        entered_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return released_; });
      }
    }
    const bool ok = inner_.Apply(commit);
    {
      const std::lock_guard lock(mutex_);
      ++applied_;
    }
    changed_.notify_all();
    return ok;
  }

  bool MarkRecordsLost() override { return inner_.MarkRecordsLost(); }

  void WaitEntered() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return entered_; });
  }

  void Release() {
    {
      const std::lock_guard lock(mutex_);
      released_ = true;
    }
    changed_.notify_all();
  }

  void WaitApplied(const std::size_t target) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this, target] { return applied_ >= target; });
  }

  [[nodiscard]] std::size_t applied() const {
    const std::lock_guard lock(mutex_);
    return applied_;
  }

 private:
  SqliteJournalFile &inner_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_{false};
  bool released_{false};
  std::size_t applied_{0U};
};

constexpr std::string_view kStoppedSnapshot =
    R"({"capture":{"program_run_id":7},"run_revision":2,"state":"stopped"})";

std::size_t ScriptedCycle(CycleJournal &journal) {
  std::size_t commits = 0U;

  journal.AddInflight(InflightPut{"caller/start", "start", R"({"program":1})", 1U});
  ++commits;

  CycleRow row;
  row.cycle_generation = 1U;
  row.state = "starting";
  row.program_run_id = 7U;
  row.causal_request_key = "caller/start";
  row.current_command_kind = "program_run";
  row.execution_control_revision = 2U;
  journal.SetCycle(row);
  ++commits;

  row.claim_json = R"({"claim_generation":3})";
  row.execution_control_revision = 3U;
  journal.SetCycle(row);
  ++commits;

  journal.SetRun(7U, 1U, R"({"capture":{"program_run_id":7},"run_revision":1,"state":"running"})", false);
  ++commits;

  row.state = "running";
  row.capture_identities_json = R"({"c":1})";
  row.execution_control_revision = 4U;
  journal.SetCycle(row);
  ++commits;

  journal.RemoveInflight("caller/start");
  ++commits;

  journal.SetRun(7U, 2U, std::string(kStoppedSnapshot), true);
  ++commits;

  row.state = "terminal_awaiting_reset";
  row.terminal_reference = "sha256:" + std::string(64U, 'a');
  row.execution_control_revision = 5U;
  journal.SetCycle(row);
  ++commits;

  journal.AddInflight(InflightPut{"caller/reset", "reset", R"({"reload_initial_scene":false})", 1U});
  ++commits;

  row.state = "resetting";
  row.reset_phase = "stopping";
  row.causal_request_key = "caller/reset";
  row.current_command_kind = "program_reset";
  row.execution_control_revision = 6U;
  journal.SetCycle(row);
  ++commits;

  CycleRow idle;
  idle.cycle_generation = 2U;
  idle.state = "idle_after_reset";
  idle.causal_request_key = "caller/reset";
  idle.execution_control_revision = 7U;
  journal.SetCycle(idle);
  ++commits;

  journal.RemoveInflight("caller/reset");
  ++commits;

  journal.AddPersistentRequest("caller/value", "set");
  ++commits;

  return commits;
}

void VerifyScriptedCycleOnDisk(const std::filesystem::path &path) {
  SqliteReader reader(path);
  ASSERT_NE(reader.handle(), nullptr);

  EXPECT_EQ(reader.ScalarInt("SELECT schema_version FROM program_cycle_metadata WHERE singleton=1"),
            kCycleJournalSchemaVersion);
  EXPECT_EQ(reader.ScalarInt("SELECT records_lost FROM program_cycle_metadata WHERE singleton=1"), 0);

  EXPECT_EQ(reader.ScalarInt("SELECT cycle_generation FROM program_cycle WHERE singleton=1"), 2);
  EXPECT_EQ(reader.ScalarText("SELECT state FROM program_cycle WHERE singleton=1"), "idle_after_reset");
  EXPECT_FALSE(reader.ScalarText("SELECT program_run_id FROM program_cycle WHERE singleton=1").has_value());
  EXPECT_FALSE(reader.ScalarText("SELECT claim_json FROM program_cycle WHERE singleton=1").has_value());
  EXPECT_FALSE(reader.ScalarText("SELECT terminal_reference FROM program_cycle WHERE singleton=1").has_value());
  EXPECT_EQ(reader.ScalarInt("SELECT execution_control_revision FROM program_cycle WHERE singleton=1"), 7);
  EXPECT_EQ(reader.ScalarText("SELECT causal_request_key FROM program_cycle WHERE singleton=1"), "caller/reset");
  EXPECT_FALSE(reader.ScalarText("SELECT current_command_kind FROM program_cycle WHERE singleton=1").has_value());
  EXPECT_FALSE(reader.ScalarText("SELECT reset_phase FROM program_cycle WHERE singleton=1").has_value());

  EXPECT_EQ(reader.ScalarInt("SELECT COUNT(*) FROM program_cycle_inflight_commands"), 0);

  EXPECT_EQ(reader.ScalarInt("SELECT COUNT(*) FROM program_run_history"), 1);
  EXPECT_EQ(reader.ScalarInt("SELECT program_run_id FROM program_run_history"), 7);
  EXPECT_EQ(reader.ScalarInt("SELECT run_revision FROM program_run_history"), 2);
  EXPECT_EQ(reader.ScalarText("SELECT snapshot_json FROM program_run_history"), std::string(kStoppedSnapshot));
  EXPECT_EQ(reader.ScalarInt("SELECT terminal FROM program_run_history"), 1);

  EXPECT_EQ(reader.ScalarInt("SELECT COUNT(*) FROM program_persistent_value_requests"), 1);
  EXPECT_EQ(reader.ScalarText("SELECT request_key FROM program_persistent_value_requests"), "caller/value");
  EXPECT_EQ(reader.ScalarText("SELECT action FROM program_persistent_value_requests"), "set");
  EXPECT_EQ(reader.ScalarText("SELECT outcome FROM program_persistent_value_requests"), "applied");
  EXPECT_EQ(reader.ScalarInt("SELECT position FROM program_persistent_value_requests"), 1);
}

// KEEP-AS-REFERENCE test_a_slow_writer_never_delays_journal_commands_or_reads:
// while the writer is stalled on its first SQLite commit, all cycle updates
// and reads complete immediately from memory while the file remains behind, and
// releasing the writer drains all commits into SQLite with zero drops or losses.
TEST(CycleJournalWriterRef6, ASlowWriterNeverDelaysJournalCommandsOrReads) {
  Directory directory("slow-writer");
  const auto path = directory.path / "cycle.sqlite3";

  RecordingLog log;
  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto sqlite = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    StalledSqliteProxy proxy(*sqlite);
    CycleJournal journal(proxy, log);

    std::size_t expected_commits = 0U;
    std::thread producer([&] { expected_commits = ScriptedCycle(journal); });
    producer.join();

    proxy.WaitEntered();
    EXPECT_EQ(proxy.applied(), 0U);
    EXPECT_EQ(journal.cycle().state, "idle_after_reset");
    EXPECT_EQ(journal.cycle().cycle_generation, 2U);
    EXPECT_EQ(journal.cycle().execution_control_revision, 7U);
    EXPECT_EQ(journal.retained_runs(), 1U);
    EXPECT_EQ(journal.persistent_requests(), 1U);
    EXPECT_TRUE(journal.HasPersistentRequest("caller/value"));

    proxy.Release();
    proxy.WaitApplied(expected_commits);
    journal.Close();
    EXPECT_EQ(journal.dropped(), 0U);
    EXPECT_TRUE(log.lines.empty());
  }

  VerifyScriptedCycleOnDisk(path);
}

// KEEP-AS-REFERENCE test_close_drains_the_writer_and_leaves_one_file:
// Close drains all queued commits, is idempotent on a second Close(), and once
// SqliteJournalFile closes the WAL is checkpointed leaving only the single
// database file (no -wal/-shm sidecars) with every table matching memory.
TEST(CycleJournalWriterRef6, CloseDrainsTheWriterAndLeavesOneFile) {
  Directory directory("close-drains");
  const auto path = directory.path / "cycle.sqlite3";

  CycleRow expected_cycle;
  RecordingLog log;
  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto sqlite = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    CycleJournal journal(*sqlite, log);

    ScriptedCycle(journal);
    expected_cycle = journal.cycle();
    EXPECT_EQ(expected_cycle.state, "idle_after_reset");
    EXPECT_EQ(expected_cycle.cycle_generation, 2U);
    EXPECT_EQ(journal.retained_runs(), 1U);
    EXPECT_EQ(journal.persistent_requests(), 1U);

    journal.Close();
    journal.Close();
    EXPECT_EQ(journal.dropped(), 0U);
    EXPECT_TRUE(log.lines.empty());
  }

  EXPECT_TRUE(std::filesystem::is_regular_file(path));
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-wal"));
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-shm"));
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-journal"));

  std::size_t file_count = 0U;
  for (const auto &entry : std::filesystem::directory_iterator(directory.path)) {
    EXPECT_EQ(entry.path().filename(), path.filename());
    ++file_count;
  }
  EXPECT_EQ(file_count, 1U);

  VerifyScriptedCycleOnDisk(path);
}

}  // namespace
}  // namespace manyforge::program_engine::test
