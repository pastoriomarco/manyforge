// The 0.4.2 (v25) record digests the one-time v25 migration re-checks
// (OD-518 U, R9-A), against a store written by 0.4.2 itself.

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "manager_apply_journal_v25_internal.hpp"
#include "manyforge_component_manager/manager_apply_journal.hpp"

namespace manyforge::component_manager {
namespace {

std::string V25StoreSql() {
  std::ifstream file(MANYFORGE_MANAGER_APPLY_JOURNAL_V25_STORE,
                     std::ios::binary);
  return {std::istreambuf_iterator<char>(file),
          std::istreambuf_iterator<char>()};
}

/// An in-memory database built from `sql`.
class Database final {
public:
  explicit Database(const std::string &sql) {
    EXPECT_EQ(sqlite3_open(":memory:", &database_), SQLITE_OK);
    char *error = nullptr;
    EXPECT_EQ(sqlite3_exec(database_, sql.c_str(), nullptr, nullptr, &error),
              SQLITE_OK)
        << (error == nullptr ? "" : error);
    sqlite3_free(error);
  }
  ~Database() { sqlite3_close(database_); }
  Database(const Database &) = delete;
  Database &operator=(const Database &) = delete;
  [[nodiscard]] sqlite3 *get() const noexcept { return database_; }

private:
  sqlite3 *database_{};
};

std::string ReplacedOnce(std::string sql, const std::string_view from,
                         const std::string_view to) {
  const auto at = sql.find(from);
  EXPECT_NE(at, std::string::npos);
  EXPECT_EQ(sql.find(from, at + 1U), std::string::npos);
  sql.replace(at, from.size(), to);
  return sql;
}

std::string RefusedPath(const std::string &sql,
                        const std::string_view cell_id = "cell-1") {
  const Database database(sql);
  try {
    static_cast<void>(detail::VerifyV25RecordDigests(database.get(), cell_id));
  } catch (const ManagerApplyJournalIntegrityError &error) {
    return error.problem().path;
  }
  return "verified";
}

TEST(ManagerApplyJournalV25Digests, EveryDigestOfA042StoreVerifies) {
  const Database database(V25StoreSql());
  const auto verified =
      detail::VerifyV25RecordDigests(database.get(), "cell-1");
  // Four intents, two affected scopes, fence attempts and acceptances, one
  // each of the runtime, selected-bundle and release records, three outcomes.
  EXPECT_EQ(verified.size(), 19U);
}

TEST(ManagerApplyJournalV25Digests, AChangedFieldOfAnyRecordKindIsRefused) {
  const auto sql = V25StoreSql();
  EXPECT_EQ(RefusedPath(ReplacedOnce(sql, "stale_generation: moved'",
                                     "stale_generation: moveD'")),
            "migration.v25.manager_apply_terminal_outcomes."
            "terminal_outcome_digest");
  EXPECT_EQ(RefusedPath(ReplacedOnce(
                sql, "'apply configuration transition','sha256:5269ca1f",
                "'apply configuration transitioN','sha256:5269ca1f")),
            "migration.v25.manager_apply_fence_attempts.fence_attempt_digest");
  // The cell is part of the intent digest without being a column.
  EXPECT_EQ(RefusedPath(sql, "cell-2"),
            "migration.v25.manager_apply_intents.intent_digest");
}

} // namespace
} // namespace manyforge::component_manager
