#pragma once

// The 0.4.2 (v25) Apply-journal record digests, read only by the one-time
// v25 -> v27 migration (OD-518 U, R9-A).

#include <sqlite3.h>

#include <string>
#include <string_view>
#include <unordered_set>

namespace manyforge::component_manager::detail {

/// Re-checks every record digest of a v25 store under the 0.4.2 rules: each
/// is recomputed from its own stored row (0.4.2's field order, git tag v0.4.2,
/// manager_apply_journal.cpp Encode*) and must equal the stored one, as 0.4.2
/// required on every open. A row that does not verify throws
/// ManagerApplyJournalIntegrityError with path
/// `migration.v25.<table>.<digest column>`. Returns the verified digests.
[[nodiscard]] std::unordered_set<std::string>
VerifyV25RecordDigests(sqlite3 *database, std::string_view cell_id);

}  // namespace manyforge::component_manager::detail
