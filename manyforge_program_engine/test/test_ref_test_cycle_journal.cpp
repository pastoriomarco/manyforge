// S2.8: reference tests of manyforge_program_runner/tests/test_cycle_journal.py
// ported on the engine's journal (S2.4: SqliteJournalFile, CycleJournal).
// Expected results kept. Real files in a per-process temporary directory.

#include "engine_test_support.hpp"

#include "manyforge_program_engine/cycle_journal.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <sqlite3.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

class Directory {
 public:
  explicit Directory(const std::string &name)
      : path(std::filesystem::temp_directory_path() /
             ("engine-journal-ref-" + name + "-" + std::to_string(::getpid()))) {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~Directory() { std::filesystem::remove_all(path); }
  std::filesystem::path path;
};

void WriteText(const std::filesystem::path &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary);
  out << text;
}

[[nodiscard]] std::string ReadText(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] bool RefusedUnavailable(
    const std::variant<std::unique_ptr<SqliteJournalFile>, TypedError> &created) {
  const auto *error = std::get_if<TypedError>(&created);
  return error != nullptr && error->code == codes::kProgramCycleJournalUnavailable;
}

// KEEP-AS-REFERENCE test_an_existing_file_at_the_path_is_refused_without_mutation.
TEST(CycleJournalReference, AnExistingFileAtThePathIsRefusedWithoutMutation) {
  Directory directory("existing");
  const auto path = directory.path / "program-cycle.sqlite3";
  WriteText(path, "not a journal");
  EXPECT_TRUE(RefusedUnavailable(SqliteJournalFile::Create(path, CycleRow{})));
  EXPECT_EQ(ReadText(path), "not a journal");
}

// KEEP-AS-REFERENCE test_absent_database_never_repairs_a_missing_parent.
TEST(CycleJournalReference, AnAbsentDatabaseNeverRepairsAMissingParent) {
  Directory directory("parent");
  const auto parent = directory.path / "missing";
  EXPECT_TRUE(RefusedUnavailable(SqliteJournalFile::Create(parent / "program-cycle.sqlite3", CycleRow{})));
  EXPECT_FALSE(std::filesystem::exists(parent));
}

// KEEP-AS-REFERENCE test_absent_database_rejects_orphan_sidecar_without_mutation:
// a write-ahead log left without its database is refused and left as it is.
TEST(CycleJournalReference, AnAbsentDatabaseRejectsAnOrphanSidecarWithoutMutation) {
  Directory directory("sidecar");
  const auto path = directory.path / "program-cycle.sqlite3";
  const auto sidecar = directory.path / "program-cycle.sqlite3-wal";
  WriteText(sidecar, "orphan");
  EXPECT_TRUE(RefusedUnavailable(SqliteJournalFile::Create(path, CycleRow{})));
  EXPECT_EQ(ReadText(sidecar), "orphan");
  EXPECT_FALSE(std::filesystem::exists(path));
}

class MemoryFile final : public JournalFile {
 public:
  bool Apply(const JournalCommit &commit) override {
    const std::lock_guard lock(mutex);
    commits.push_back(commit);
    return true;
  }
  bool MarkRecordsLost() override { return true; }
  std::mutex mutex;
  std::vector<JournalCommit> commits;
};

// KEEP-AS-REFERENCE test_the_journal_keys_by_request_key: an in-flight
// command is written and removed by its request key.
TEST(CycleJournalReference, TheJournalKeysByRequestKey) {
  RecordingLog log;
  MemoryFile file;
  CycleJournal journal(file, log);
  journal.AddInflight(InflightPut{"key-1", "start_run", "{}", 1U});
  journal.AddInflight(InflightPut{"key-2", "reset", "{}", 1U});
  journal.RemoveInflight("key-1");
  journal.Close();
  ASSERT_EQ(file.commits.size(), 3U);
  EXPECT_EQ(std::get<InflightPut>(file.commits[0].edits.at(0)).request_key, "key-1");
  EXPECT_EQ(std::get<InflightPut>(file.commits[1].edits.at(0)).request_key, "key-2");
  EXPECT_EQ(std::get<InflightDelete>(file.commits[2].edits.at(0)).request_key, "key-1");
}

}  // namespace
}  // namespace manyforge::program_engine::test

// --- Fifth pass (S2.8). ---

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_a_closed_journal_file_holds_its_records_unchanged:
// after Close the file holds the cycle row (terminal, its reference) and
// the run's snapshot exactly as written.
TEST(CycleJournalReference, AClosedJournalFileHoldsItsRecordsUnchanged) {
  Directory directory("closed");
  const auto path = directory.path / "cycle.sqlite3";
  const std::string snapshot = R"({"capture":{"program_run_id":1},"run_revision":1,"state":"stopped"})";
  const std::string reference = "sha256:" + std::string(64U, 'b');
  {
    auto created = SqliteJournalFile::Create(path, CycleRow{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<SqliteJournalFile>>(created));
    auto file = std::get<std::unique_ptr<SqliteJournalFile>>(std::move(created));
    RecordingLog log;
    CycleJournal journal(*file, log);
    CycleRow row;
    row.state = "terminal_awaiting_reset";
    row.program_run_id = 1U;
    row.terminal_reference = reference;
    journal.SetCycle(row);
    journal.SetRun(1U, 1U, snapshot, true);
    journal.Close();
  }
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  const auto column = [&](const char *sql, const int at) {
    sqlite3_stmt *statement = nullptr;
    std::string value;
    if (sqlite3_prepare_v2(database, sql, -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_text(statement, at) != nullptr)
      value = reinterpret_cast<const char *>(sqlite3_column_text(statement, at));
    sqlite3_finalize(statement);
    return value;
  };
  EXPECT_EQ(column("SELECT state, terminal_reference FROM program_cycle", 0), "terminal_awaiting_reset");
  EXPECT_EQ(column("SELECT state, terminal_reference FROM program_cycle", 1), reference);
  const char *history = "SELECT program_run_id, run_revision, snapshot_json, terminal FROM program_run_history";
  EXPECT_EQ(column(history, 0), "1");
  EXPECT_EQ(column(history, 1), "1");
  EXPECT_EQ(column(history, 2), snapshot);
  EXPECT_EQ(column(history, 3), "1");
  sqlite3_close(database);
}

}  // namespace
}  // namespace manyforge::program_engine::test
