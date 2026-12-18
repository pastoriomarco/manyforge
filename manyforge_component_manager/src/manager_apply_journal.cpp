#include "manyforge_component_manager/manager_apply_journal.hpp"

#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_deployment/apply_fence_qualification.hpp>

#include <sqlite3.h>

#include <manyforge_persistence/sqlite_read_only_preflight.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <manyforge_core/admission_timing_diagnostic.hpp>
#include <manyforge_core/runtime_contract_manifest_codec.hpp>

#include "embedded_manager_apply_journal_schema.hpp"
#include "manager_apply_journal_v25_internal.hpp"
#include "kernel_apply_fence_rpc_internal.hpp"
#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>
#include "sqlite_store_startup_internal.hpp"

#if SQLITE_VERSION_NUMBER < 3037000
#error "manager Apply journal requires SQLite 3.37.0 or newer"
#endif

#ifndef SQLITE_OPEN_NOFOLLOW
#error "manager Apply journal requires SQLITE_OPEN_NOFOLLOW"
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_set>
#include <chrono>
#include <limits>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

namespace manyforge::component_manager {
namespace {

static_assert(
    kMaximumManagerApplyFenceComponents ==
    deployment::kMaximumQualifiedApplyFenceControllableComponentsPerTransition);
static_assert(
    kMaximumManagerApplyFenceDomains ==
    deployment::kMaximumQualifiedApplyFenceControlDomainsPerTransition);
static_assert(
    kMaximumManagerApplyFenceBindings ==
    deployment::kMaximumQualifiedApplyFenceControlBindingsPerTransition);
static_assert(kMaximumManagerApplyFenceResources ==
              deployment::kMaximumQualifiedApplyFenceResourcesPerTransition);

using core::ActiveBundlePublicationGeneration;
using core::ActiveBundlePublicationReceiptDTO;
using core::ActiveBundlePublicationRequestDTO;
using core::ActiveControlConfigurationGeneration;
using core::ActiveControlConfigurationId;
using core::ApplyConfigurationFenceIntentDTO;
using core::ApplyFenceBusyDispositionDTO;
using core::ApplyGeneration;
using core::ApplyId;
using core::CellId;
using core::ConfigurationFenceAcceptedDTO;
using core::ConfigurationFenceBindingScopeDTO;
using core::ConfigurationFenceDomainScopeDTO;
using core::ConfigurationFenceGeneration;
using core::ConfigurationFenceId;
using core::ConfigurationFenceReconciliationEvidenceDTO;
using core::ConfigurationFenceReleasedDTO;
using core::ConfigurationFenceReleaseDTO;
using core::ConfigurationFenceScopeDTO;
using core::ContentDigest;
using core::ControlBindingId;
using core::ControlBindingRevision;
using core::ControlDomainId;
using core::ControlDomainRevision;
using core::ControllableComponentId;
using core::DomainActiveControlConfigurationDTO;
using core::GraphRevision;
using core::NamedApplyPublicationTransactionDTO;
using core::ProductContractId;
using core::ProductContractRevision;
using core::ProductId;
using core::ProjectionRevisionDTO;
using core::ProjectionStageGeneration;
using core::PublicRequestContextDTO;
using core::RequestKey;
using core::RequestReplayStatusDTO;
using core::ResourceId;
using core::RetainedBundleId;
using core::RuntimeEpoch;
using core::RuntimeProfileId;
using core::RuntimeProfileRevision;
using core::RuntimeRoleId;
using core::RuntimeUnitId;
using core::SceneId;
using core::SceneRevision;

constexpr std::string_view kDigestDomain =
    "manyforge.component-manager-apply-intent.v3";
constexpr std::string_view kAffectedScopeDigestDomain =
    "manyforge.component-manager-apply-affected-scope.v2";
constexpr std::string_view kFenceAttemptDigestDomain =
    "manyforge.component-manager-apply-fence-attempt.v3";
constexpr std::string_view kFenceAcceptanceDigestDomain =
    "manyforge.component-manager-apply-fence-acceptance.v2";
constexpr std::string_view kRuntimeConvergenceIntentDigestDomain =
    "manyforge.component-manager-runtime-convergence-intent.v2";
constexpr std::string_view kRuntimeStagedReadyDigestDomain =
    "manyforge.component-manager-runtime-staged-ready.v3";
constexpr std::string_view kPrivateMaterializationDigestDomain =
    "manyforge.component-manager-private-selected-bundle.v2";
constexpr std::string_view kPublicationReceiptDigestDomain =
    "manyforge.component-manager-apply-publication-receipt.v1";
constexpr std::string_view kFenceReleaseIntentDigestDomain =
    "manyforge.component-manager-fence-release-intent.v2";
constexpr std::string_view kFenceReleasedDigestDomain =
    "manyforge.component-manager-fence-released.v1";
constexpr std::string_view kTerminalOutcomeDigestDomain =
    "manyforge.component-manager-terminal-outcome.v5";
constexpr std::string_view kDigestApiVersion =
    "manyforge.component-manager-apply-journal.v2";
constexpr int kBusyTimeoutMilliseconds = 10000;
constexpr std::int64_t kWalCheckpointTargetBytes = 16LL * 1024LL * 1024LL;
/// The 0.4.2 store version the first open migrates to the current one
/// (OD-518 U): one version bump per store, migrated once.
constexpr std::int64_t kMigratedManagerApplyJournalSchemaVersion = 25;
constexpr std::int64_t kExpectedSchemaObjectCardinality = 27;

[[noreturn]] void ThrowSqlite(sqlite3 *database, const int result,
                              const std::string_view operation) {
  const std::string detail =
      database == nullptr ? sqlite3_errstr(result) : sqlite3_errmsg(database);
  if (result == SQLITE_FULL || result == SQLITE_TOOBIG) {
    throw ManagerApplyJournalLimitError(
        std::string(operation), core::ProblemKind::too_large, std::nullopt,
        detail);
  }
  if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
    throw ManagerApplyJournalBusyError(
        std::string(operation), core::ProblemKind::not_allowed, std::nullopt,
        detail);
  }
  if (result == SQLITE_CONSTRAINT) {
    throw ManagerApplyJournalConflictError(
        std::string(operation), core::ProblemKind::mismatch, std::nullopt,
        detail);
  }
  throw ManagerApplyJournalError(
      std::string(operation), core::ProblemKind::integrity_failed,
      std::nullopt, detail);
}

void Check(sqlite3 *database, const int result,
           const std::string_view operation) {
  if (result != SQLITE_OK && result != SQLITE_DONE && result != SQLITE_ROW) {
    ThrowSqlite(database, result, operation);
  }
}

using JournalTimingClock = std::chrono::steady_clock;

std::int64_t JournalElapsedNs(JournalTimingClock::time_point start) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             JournalTimingClock::now() - start).count();
}

const char *JournalStatementStage(std::string_view sql) noexcept {
  if (sql.find("PRAGMA integrity_check") != std::string_view::npos)
    return "manager_apply_sql_integrity_check";
  if (sql.find("PRAGMA foreign_key_check") != std::string_view::npos)
    return "manager_apply_sql_foreign_key_check";
  if (sql.find("SELECT COUNT(*)") != std::string_view::npos)
    return "manager_apply_sql_count";
  if (sql.find("manager_apply_intents") != std::string_view::npos)
    return "manager_apply_sql_intents";
  if (sql.find("manager_apply_affected_scopes") != std::string_view::npos)
    return "manager_apply_sql_scopes";
  if (sql.find("manager_apply_fence_attempts") != std::string_view::npos)
    return "manager_apply_sql_attempts";
  if (sql.find("manager_apply_terminal_outcomes") != std::string_view::npos)
    return "manager_apply_sql_outcomes";
  return "manager_apply_sql_other";
}

void CaptureJournalTiming(const char *stage, JournalTimingClock::time_point start,
                          std::int64_t rows = -1, std::int64_t changes = -1) noexcept {
  core::detail::CaptureAdmissionJournalTiming(stage, JournalElapsedNs(start), rows, changes);
}

class JournalTimingSpan final {
public:
  explicit JournalTimingSpan(const char *stage) noexcept
      : active_(core::detail::CurrentAdmissionTiming() != nullptr), stage_(stage),
        started_(active_ ? JournalTimingClock::now() : JournalTimingClock::time_point{}) {}
  ~JournalTimingSpan() {
    if (active_) core::detail::CaptureAdmissionJournalTiming(
        stage_, JournalElapsedNs(started_), rows_, -1, nullptr,
        core::detail::AdmissionJournalRowsKind::kTableCardinality);
  }
  void Rows(std::int64_t rows) noexcept { rows_ = rows; }
  void Count(const char *stage, std::int64_t count) const noexcept {
    if (active_) core::detail::CaptureAdmissionJournalTiming(
        stage, JournalElapsedNs(started_), count, -1, nullptr,
        core::detail::AdmissionJournalRowsKind::kTableCardinality);
  }
private:
  bool active_;
  const char *stage_;
  JournalTimingClock::time_point started_;
  std::int64_t rows_{-1};
};

void Exec(sqlite3 *database, const std::string_view sql) {
  const bool timing = core::detail::CurrentAdmissionTiming() != nullptr;
  const auto started = timing ? JournalTimingClock::now() : JournalTimingClock::time_point{};
  char *error = nullptr;
  const auto result = sqlite3_exec(database, std::string(sql).c_str(), nullptr,
                                   nullptr, &error);
  if (timing) {
    const char *stage = sql == "COMMIT" ? "manager_apply_sql_commit"
                        : sql == "BEGIN" || sql == "BEGIN IMMEDIATE" ? "manager_apply_sql_begin"
                        : "manager_apply_sql_exec";
    CaptureJournalTiming(stage, started);
  }
  if (result != SQLITE_OK) {
    const std::string detail =
        error == nullptr ? sqlite3_errmsg(database) : error;
    sqlite3_free(error);
    if (result == SQLITE_FULL || result == SQLITE_TOOBIG) {
      throw ManagerApplyJournalLimitError("sqlite.exec",
                                          core::ProblemKind::too_large,
                                          std::nullopt, detail);
    }
    if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
      throw ManagerApplyJournalBusyError("sqlite.exec",
                                         core::ProblemKind::not_allowed,
                                         std::nullopt, detail);
    }
    if (result == SQLITE_CONSTRAINT) {
      throw ManagerApplyJournalConflictError("sqlite.exec",
                                             core::ProblemKind::mismatch,
                                             std::nullopt, detail);
    }
    throw ManagerApplyJournalError("sqlite.exec",
                                   core::ProblemKind::integrity_failed,
                                   std::nullopt, detail);
  }
}

class Statement final {
public:
  Statement(sqlite3 *database, const std::string_view sql)
      : database_(database), timing_(core::detail::CurrentAdmissionTiming() != nullptr),
        stage_(timing_ ? JournalStatementStage(sql) : nullptr) {
    const auto started = timing_ ? JournalTimingClock::now() : JournalTimingClock::time_point{};
    const auto result = sqlite3_prepare_v2(database_, std::string(sql).c_str(), -1,
                                          &statement_, nullptr);
    if (timing_) CaptureJournalTiming("manager_apply_sql_prepare", started);
    Check(database_, result, "sqlite.prepare");
  }

  ~Statement() {
    if (statement_ != nullptr) {
      if (timing_) core::detail::CaptureAdmissionJournalTiming(
          stage_, step_ns_, rows_returned_, changes_);
      sqlite3_finalize(statement_);
    }
  }

  Statement(const Statement &) = delete;
  Statement &operator=(const Statement &) = delete;

  void Bind(const int index, const std::string_view value) {
    Check(database_,
          sqlite3_bind_text(statement_, index, value.data(),
                            static_cast<int>(value.size()), SQLITE_TRANSIENT),
          "sqlite.bind");
  }

  void Bind(const int index, const std::int64_t value) {
    Check(database_, sqlite3_bind_int64(statement_, index, value),
          "sqlite.bind");
  }

  void BindBlob(const int index, const std::string_view value) {
    Check(database_,
          sqlite3_bind_blob(statement_, index, value.data(),
                            static_cast<int>(value.size()), SQLITE_TRANSIENT),
          "sqlite.bind");
  }

  void BindNull(const int index) {
    Check(database_, sqlite3_bind_null(statement_, index), "sqlite.bind");
  }

  [[nodiscard]] bool Step() {
    const auto started = timing_ ? JournalTimingClock::now() : JournalTimingClock::time_point{};
    const auto result = sqlite3_step(statement_);
    if (timing_) {
      step_ns_ += JournalElapsedNs(started);
      if (result == SQLITE_ROW) ++rows_returned_;
      if (result == SQLITE_DONE && !sqlite3_stmt_readonly(statement_))
        changes_ = sqlite3_changes(database_);
    }
    if (result == SQLITE_ROW) {
      return true;
    }
    if (result == SQLITE_DONE) {
      return false;
    }
    ThrowSqlite(database_, result, "sqlite.step");
  }

  [[nodiscard]] std::string Text(const int column) const {
    if (sqlite3_column_type(statement_, column) != SQLITE_TEXT) {
      throw ManagerApplyJournalIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    const auto *text = sqlite3_column_text(statement_, column);
    if (text == nullptr) {
      throw ManagerApplyJournalIntegrityError("sqlite.column", core::ProblemKind::missing);
    }
    return {
        reinterpret_cast<const char *>(text),
        static_cast<std::size_t>(sqlite3_column_bytes(statement_, column)),
    };
  }

  [[nodiscard]] std::optional<std::string>
  OptionalText(const int column) const {
    if (sqlite3_column_type(statement_, column) == SQLITE_NULL) {
      return std::nullopt;
    }
    return Text(column);
  }

  [[nodiscard]] std::int64_t Integer(const int column) const {
    if (sqlite3_column_type(statement_, column) != SQLITE_INTEGER) {
      throw ManagerApplyJournalIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    return sqlite3_column_int64(statement_, column);
  }

  [[nodiscard]] bool IsNull(const int column) const noexcept {
    return sqlite3_column_type(statement_, column) == SQLITE_NULL;
  }

  [[nodiscard]] std::string Blob(const int column) const {
    if (sqlite3_column_type(statement_, column) != SQLITE_BLOB) {
      throw ManagerApplyJournalIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    const auto *bytes = sqlite3_column_blob(statement_, column);
    const auto size = sqlite3_column_bytes(statement_, column);
    if (bytes == nullptr || size <= 0) {
      throw ManagerApplyJournalIntegrityError("sqlite.column", core::ProblemKind::empty);
    }
    return {static_cast<const char *>(bytes), static_cast<std::size_t>(size)};
  }

  [[nodiscard]] std::optional<std::string>
  OptionalBlob(const int column) const {
    if (sqlite3_column_type(statement_, column) == SQLITE_NULL) {
      return std::nullopt;
    }
    return Blob(column);
  }

  [[nodiscard]] int Columns() const noexcept {
    return sqlite3_column_count(statement_);
  }

  [[nodiscard]] int Type(const int column) const noexcept {
    return sqlite3_column_type(statement_, column);
  }

private:
  sqlite3 *database_;
  sqlite3_stmt *statement_{};
  bool timing_{};
  const char *stage_{};
  std::int64_t step_ns_{};
  std::int64_t rows_returned_{};
  std::int64_t changes_{-1};
};

class Transaction final {
public:
  Transaction(sqlite3 *database, const std::string_view begin)
      : database_(database), timing_(core::detail::CurrentAdmissionTiming() != nullptr),
        started_(timing_ ? JournalTimingClock::now() : JournalTimingClock::time_point{}) {
    Exec(database_, begin);
  }

  ~Transaction() {
    if (!finished_) {
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    if (timing_) CaptureJournalTiming(
        finished_ ? "manager_apply_transaction_commit" : "manager_apply_transaction_rollback",
        started_, -1, -1);
  }

  Transaction(const Transaction &) = delete;
  Transaction &operator=(const Transaction &) = delete;

  void Commit() {
    Exec(database_, "COMMIT");
    finished_ = true;
  }

private:
  sqlite3 *database_;
  bool timing_{};
  JournalTimingClock::time_point started_;
  bool finished_{};
};

std::int64_t ScalarInteger(sqlite3 *database, const std::string_view sql) {
  Statement statement(database, sql);
  if (!statement.Step()) {
    throw ManagerApplyJournalIntegrityError("sqlite", core::ProblemKind::missing);
  }
  const auto result = statement.Integer(0);
  if (statement.Step()) {
    throw ManagerApplyJournalIntegrityError("sqlite", core::ProblemKind::cardinality);
  }
  return result;
}

std::string NormalizedSql(const std::string_view value) {
  std::istringstream input{std::string(value)};
  std::string word;
  std::string result;
  while (input >> word) {
    if (!result.empty()) {
      result.push_back(' ');
    }
    result += word;
  }
  return result;
}

using SchemaObjects =
    std::map<std::pair<std::string, std::string>, std::string>;

SchemaObjects ReadSchemaObjects(sqlite3 *database) {
  Statement statement(
      database, "SELECT type,name,sql FROM sqlite_master "
                "WHERE name NOT LIKE 'sqlite_%' ORDER BY type,name LIMIT ?");
  statement.Bind(1, kExpectedSchemaObjectCardinality + 1);
  SchemaObjects objects;
  std::int64_t count = 0;
  while (statement.Step()) {
    ++count;
    if (count > kExpectedSchemaObjectCardinality) {
      throw ManagerApplyJournalIntegrityError("sqlite.schema", core::ProblemKind::cardinality);
    }
    objects.emplace(std::make_pair(statement.Text(0), statement.Text(1)),
                    NormalizedSql(statement.Text(2)));
  }
  return objects;
}

/// The schema objects `schema` creates in an empty database.
SchemaObjects SchemaObjectsOf(const std::string_view schema) {
  sqlite3 *database = nullptr;
  const auto result =
      sqlite3_open_v2(":memory:", &database,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (result != SQLITE_OK) {
    const std::string detail = database == nullptr ? sqlite3_errstr(result)
                                                   : sqlite3_errmsg(database);
    if (database != nullptr) {
      sqlite3_close(database);
    }
    throw ManagerApplyJournalError(
        "database_path", core::ProblemKind::integrity_failed, std::nullopt,
        detail);
  }
  try {
    Exec(database, schema);
    auto objects = ReadSchemaObjects(database);
    if (objects.size() !=
        static_cast<std::size_t>(kExpectedSchemaObjectCardinality)) {
      throw ManagerApplyJournalError("sqlite.schema", core::ProblemKind::cardinality);
    }
    sqlite3_close(database);
    return objects;
  } catch (...) {
    sqlite3_close(database);
    throw;
  }
}

const SchemaObjects &ExpectedSchemaObjects() {
  static const SchemaObjects expected =
      SchemaObjectsOf(detail::kEmbeddedManagerApplyJournalSchema);
  return expected;
}

/// The 0.4.2 store's schema objects (v25).
const SchemaObjects &ExpectedV25SchemaObjects() {
  static const SchemaObjects expected =
      SchemaObjectsOf(detail::kEmbeddedManagerApplyJournalV25Schema);
  return expected;
}

void ValidateBoundedIdentity(const ApplyId value, const std::string_view label) {
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  if (!value.nonzero() || value.value() > kMaximumSafeInteger)
    throw core::ProblemError(std::string(label), core::ProblemKind::out_of_range);
}

void ValidateBoundedIdentity(const std::string_view value,
                             const std::string_view label) {
  if (value.empty() ||
      value.size() > kMaximumManagerApplyJournalIdentifierBytes ||
      std::any_of(value.begin(), value.end(), [](const char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x21U || byte > 0x7EU;
      })) {
    throw core::ProblemError(std::string(label), core::ProblemKind::invalid_identifier);
  }
}

void ValidateBoundedText(const std::string_view value,
                         const std::size_t maximum_bytes,
                         const std::string_view label) {
  if (value.empty() || value.size() > maximum_bytes ||
      std::any_of(value.begin(), value.end(), [](const char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20U || byte == 0x7FU;
      })) {
    throw core::ProblemError(std::string(label), core::ProblemKind::invalid_value);
  }
}

void ValidateDigest(const std::string_view value,
                    const std::string_view label) {
  if (!core::IsExactLowercaseSha256Digest(value)) {
    throw core::ProblemError(std::string(label), core::ProblemKind::invalid_value);
  }
}

std::int64_t CheckedSigned(const std::uint64_t value,
                           const std::string_view label) {
  if (value == 0U || value > static_cast<std::uint64_t>(
                                 std::numeric_limits<std::int64_t>::max())) {
    throw core::ProblemError(std::string(label), core::ProblemKind::out_of_range);
  }
  return static_cast<std::int64_t>(value);
}

using content_identity::CanonicalValue;
using content_identity::nonnegative_int64_value;

[[nodiscard]] CanonicalValue Text(const std::string_view value) {
  return CanonicalValue(std::string(value));
}

// A request key (contract 1.4) in a digest record: 32 lowercase hex.
[[nodiscard]] CanonicalValue Text(const core::RequestKey &key) {
  const auto text = core::FormatRequestKey(key);
  return CanonicalValue(std::string(text.data(), text.size()));
}

// A record's free text (the parent authoring claim) in a digest record: the
// sha256 of its exact bytes, so the text is recorded as it is today (no NFC
// or UTF-8 precondition on a stored claim) and the digest still binds it.
[[nodiscard]] CanonicalValue FreeText(const std::string_view value) {
  return CanonicalValue(content_identity::sha256_digest(value));
}

[[nodiscard]] CanonicalValue Number(const std::int64_t value) {
  return nonnegative_int64_value(value);
}

// The Apply number (contract 1.16.1) in a digest record.
[[nodiscard]] CanonicalValue Number(const ApplyId apply_id) {
  return nonnegative_int64_value(static_cast<std::int64_t>(apply_id.value()));
}

// The shared content-identity digest of one journal record.
[[nodiscard]] std::string RecordDigest(const std::string_view domain,
                                       CanonicalValue::Object members) {
  return content_identity::framed_sha256(domain, kDigestApiVersion,
                                         CanonicalValue(std::move(members)));
}

[[nodiscard]] std::string_view KeyBytes(const core::RequestKey &key) {
  return {reinterpret_cast<const char *>(key.bytes.data()), key.bytes.size()};
}

[[nodiscard]] core::RequestKey KeyFromBytes(const std::string &bytes) {
  if (bytes.size() != 16U)
    throw ManagerApplyJournalIntegrityError(
        "request_key", core::ProblemKind::invalid_value);
  core::RequestKey key;
  std::copy(bytes.begin(), bytes.end(), key.bytes.begin());
  return key;
}

struct EncodedIntent final {
  std::int64_t apply_generation;
  std::int64_t predecessor_scene_revision_id;
  std::optional<std::int64_t> expected_admission_generation;
  std::optional<std::string> parent_authoring_claim;
  std::string intent_digest;
};

std::string EncodeParentAuthoringClaim(
    const core::CellAdmissionClaimDTO &claim) {
  return detail::EncodeKernelCellAdmissionRpcResponse(
      "cell_admission_acquire", claim);
}

core::CellAdmissionClaimDTO DecodeParentAuthoringClaim(
    const std::string_view bytes) {
  // A store written by 0.4.2 holds the claim as an MFCA3 packet. A claim
  // answer's bytes are the same in MFCA4 (only the error branch changed,
  // OD-516 (3.2)), so the stored claim is read under the current version.
  constexpr std::string_view k042Magic = "MFCA3";
  std::string current;
  std::string_view stored = bytes;
  if (bytes.substr(0U, k042Magic.size()) == k042Magic) {
    current = std::string(bytes);
    current[k042Magic.size() - 1U] = '4';
    stored = current;
  }
  const auto packet = detail::DecodeKernelCellAdmissionRpcResponse(stored);
  const auto *claim =
      std::get_if<core::CellAdmissionClaimDTO>(&packet.response);
  if (packet.command != "cell_admission_acquire" || claim == nullptr ||
      !core::ValidateCellAdmissionClaimIntent(claim->intent).ok()) {
    throw ManagerApplyJournalIntegrityError("manager_apply_intents.parent_authoring_claim", core::ProblemKind::integrity_failed);
  }
  return *claim;
}

EncodedIntent EncodeIntent(const ManagerApplyIntentDTO &intent) {
  if (!intent.valid()) {
    throw core::ProblemError("apply_intent", core::ProblemKind::invalid_value);
  }
  ValidateBoundedText(intent.request_context.source_label,
                      kMaximumManagerApplySourceLabelBytes, "source_label");
  ValidateBoundedIdentity(intent.apply_id, "apply_id");
  ValidateBoundedIdentity(intent.cell_id.value(), "cell_id");
  ValidateBoundedIdentity(
      intent.expected_active_projection_revision.retained_bundle_id.value(),
      "predecessor_retained_bundle_id");
  ValidateBoundedIdentity(
      intent.expected_active_projection_revision.graph_revision.value(),
      "predecessor_graph_revision");
  ValidateBoundedIdentity(intent.expected_active_projection_revision
                              .scene_revision.scene_id.value(),
                          "predecessor_scene_id");
  ValidateDigest(intent.expected_active_projection_revision.scene_revision
                     .content_hash.value(),
                 "predecessor_scene_content_hash");
  ValidateBoundedIdentity(intent.candidate_retained_bundle_id.value(),
                          "candidate_retained_bundle_id");
  ValidateBoundedIdentity(intent.candidate_graph_revision.value(),
                          "candidate_graph_revision");
  if (!intent.prepared_activation.valid()) {
    throw core::ProblemError("apply_intent.prepared_activation", core::ProblemKind::missing);
  }
  ValidateDigest(intent.prepared_activation.captured_input_digest.value(),
                 "captured_input_digest");
  ValidateDigest(intent.prepared_activation.deployment_revision.value(),
                 "deployment_revision");
  if (intent.prepared_activation.program_binding_id.has_value()) {
    ValidateDigest(intent.prepared_activation.program_binding_id->value(),
                   "program_binding_id");
  }
  ValidateDigest(intent.prepared_activation.prepared_activation_id.value(),
                 "prepared_activation_id");
  ValidateBoundedText(intent.prepared_activation.canonical_receipt_json,
                      kMaximumManagerApplyPreparedReceiptBytes,
                      "prepared_activation_receipt_json");

  const auto generation =
      CheckedSigned(intent.apply_generation.value(), "apply_generation");
  const auto scene_revision = CheckedSigned(
      intent.expected_active_projection_revision.scene_revision.revision_id,
      "predecessor_scene_revision_id");
  const auto expected_admission_generation =
      intent.expected_admission_generation.has_value()
          ? std::optional<std::int64_t>(CheckedSigned(
                intent.expected_admission_generation->value(),
                "expected_admission_generation"))
          : std::nullopt;
  const auto parent_authoring_claim =
      intent.parent_authoring_claim.has_value()
          ? std::optional<std::string>(
                EncodeParentAuthoringClaim(*intent.parent_authoring_claim))
          : std::nullopt;

  const auto &predecessor = intent.expected_active_projection_revision;
  const auto &prepared = intent.prepared_activation;
  auto digest = RecordDigest(
      kDigestDomain,
      {
          {"request_key", Text(intent.request_context.request_key)},
          {"source_label", Text(intent.request_context.source_label)},
          {"scene_initialization",
           Text(ToString(intent.scene_initialization))},
          {"apply_kind",
           Text(intent.apply_kind.has_value() ? ToString(*intent.apply_kind)
                                              : "")},
          {"apply_id", Number(intent.apply_id)},
          {"apply_generation", Number(generation)},
          {"cell_id", Text(intent.cell_id.value())},
          {"predecessor_retained_bundle_id",
           Text(predecessor.retained_bundle_id.value())},
          {"predecessor_graph_revision",
           Text(predecessor.graph_revision.value())},
          {"predecessor_scene_id",
           Text(predecessor.scene_revision.scene_id.value())},
          {"predecessor_scene_revision_id", Number(scene_revision)},
          {"predecessor_scene_content_hash",
           Text(predecessor.scene_revision.content_hash.value())},
          {"candidate_retained_bundle_id",
           Text(intent.candidate_retained_bundle_id.value())},
          {"candidate_graph_revision",
           Text(intent.candidate_graph_revision.value())},
          {"captured_input_digest",
           Text(prepared.captured_input_digest.value())},
          {"deployment_revision", Text(prepared.deployment_revision.value())},
          // Null only for a non-executable Program; a bound id is a digest.
          {"program_binding_id",
           prepared.program_binding_id.has_value()
               ? Text(prepared.program_binding_id->value())
               : CanonicalValue(nullptr)},
          {"prepared_activation_id",
           Text(prepared.prepared_activation_id.value())},
          {"prepared_activation_receipt_json",
           Text(prepared.canonical_receipt_json)},
          {"admission_context_kind",
           Text(expected_admission_generation.has_value()
                    ? "direct"
                    : "parent_authoring_claim")},
          {"expected_admission_generation",
           expected_admission_generation.has_value()
               ? Number(*expected_admission_generation)
               : CanonicalValue(nullptr)},
          // The claim is the binary cell-admission packet: the record
          // binds the sha256 of its exact bytes.
          {"parent_authoring_claim",
           parent_authoring_claim.has_value()
               ? FreeText(*parent_authoring_claim)
               : CanonicalValue(nullptr)},
      });
  return {generation, scene_revision, expected_admission_generation,
          parent_authoring_claim, std::move(digest)};
}

std::int64_t CheckedNonnegativeSigned(const std::uint64_t value,
                                      const std::string_view label) {
  if (value >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    throw core::ProblemError(std::string(label), core::ProblemKind::out_of_range);
  }
  return static_cast<std::int64_t>(value);
}

std::string EncodeTokens(const std::vector<std::string> &tokens) {
  std::string result = std::to_string(tokens.size()) + ";";
  for (const auto &token : tokens) {
    result += std::to_string(token.size());
    result.push_back(':');
    result += token;
  }
  return result;
}

std::uint64_t ParseCanonicalUnsigned(const std::string_view value,
                                     const std::string_view label) {
  if (value.empty() || (value.size() > 1U && value.front() == '0')) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::not_canonical);
  }
  std::uint64_t result = 0U;
  for (const char character : value) {
    if (character < '0' || character > '9' ||
        result > (std::numeric_limits<std::uint64_t>::max() -
                  static_cast<std::uint64_t>(character - '0')) /
                     10U) {
      throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::invalid_value);
    }
    result = result * 10U + static_cast<std::uint64_t>(character - '0');
  }
  return result;
}

std::vector<std::string> DecodeTokens(const std::string_view encoding,
                                      const std::size_t maximum_tokens,
                                      const std::string_view label) {
  const auto separator = encoding.find(';');
  if (separator == std::string_view::npos) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::syntax);
  }
  const auto count_value =
      ParseCanonicalUnsigned(encoding.substr(0, separator), label);
  if (count_value > maximum_tokens) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::cardinality);
  }
  std::vector<std::string> result;
  result.reserve(static_cast<std::size_t>(count_value));
  std::size_t cursor = separator + 1U;
  for (std::uint64_t index = 0U; index < count_value; ++index) {
    const auto colon = encoding.find(':', cursor);
    if (colon == std::string_view::npos) {
      throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::syntax);
    }
    const auto size_value =
        ParseCanonicalUnsigned(encoding.substr(cursor, colon - cursor), label);
    if (size_value > encoding.size() - colon - 1U) {
      throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::too_large);
    }
    const auto size = static_cast<std::size_t>(size_value);
    result.emplace_back(encoding.substr(colon + 1U, size));
    cursor = colon + 1U + size;
  }
  if (cursor != encoding.size() || EncodeTokens(result) != encoding) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::not_canonical);
  }
  return result;
}

std::string
EncodeComponents(const std::vector<ControllableComponentId> &components) {
  std::vector<std::string> tokens;
  tokens.reserve(components.size());
  for (const auto &component : components) {
    ValidateBoundedIdentity(component.value(), "controllable_component_id");
    tokens.push_back(component.value());
  }
  return EncodeTokens(tokens);
}

template <typename Revision>
void AppendOptionalRevision(std::vector<std::string> &tokens,
                            const std::optional<Revision> &revision,
                            const std::string_view label) {
  tokens.emplace_back(revision.has_value() ? "1" : "0");
  if (revision.has_value()) {
    ValidateBoundedIdentity(revision->value(), label);
    tokens.push_back(revision->value());
  } else {
    tokens.emplace_back();
  }
}

std::string EncodeDomains(const ConfigurationFenceScopeDTO &scope) {
  if (std::any_of(
          scope.domains.begin(), scope.domains.end(), [](const auto &domain) {
            return std::holds_alternative<
                core::ProviderConfigurationFenceDomainDTO>(domain.payload);
          }))
    return "MF-PROVIDER-FENCE-DOMAINS-V1:" +
           detail::EncodeConfigurationFenceScopeRecord(scope);
  const auto &domains = scope.domains;
  std::vector<std::string> tokens;
  tokens.reserve(domains.size() * 5U);
  for (const auto &domain : domains) {
    ValidateBoundedIdentity(domain.control_domain_id.value(),
                            "control_domain_id");
    tokens.push_back(domain.control_domain_id.value());
    AppendOptionalRevision(tokens, domain.predecessor_control_domain_revision,
                           "predecessor_control_domain_revision");
    AppendOptionalRevision(tokens, domain.candidate_control_domain_revision,
                           "candidate_control_domain_revision");
  }
  return EncodeTokens(tokens);
}

std::string
EncodeBindings(const std::vector<ConfigurationFenceBindingScopeDTO> &bindings) {
  std::vector<std::string> tokens;
  tokens.reserve(bindings.size() * 5U);
  for (const auto &binding : bindings) {
    ValidateBoundedIdentity(binding.control_binding_id.value(),
                            "control_binding_id");
    tokens.push_back(binding.control_binding_id.value());
    AppendOptionalRevision(tokens, binding.predecessor_control_binding_revision,
                           "predecessor_control_binding_revision");
    AppendOptionalRevision(tokens, binding.candidate_control_binding_revision,
                           "candidate_control_binding_revision");
  }
  return EncodeTokens(tokens);
}

std::string EncodeResources(const std::vector<ResourceId> &resources) {
  std::vector<std::string> tokens;
  tokens.reserve(resources.size());
  for (const auto &resource : resources) {
    ValidateBoundedIdentity(resource.value(), "resource_id");
    tokens.push_back(resource.value());
  }
  return EncodeTokens(tokens);
}

std::string EncodeActiveConfigurations(
    const std::vector<DomainActiveControlConfigurationDTO> &configurations) {
  std::vector<std::string> tokens;
  tokens.reserve(configurations.size() * 3U);
  for (const auto &configuration : configurations) {
    ValidateBoundedIdentity(configuration.control_domain_id.value(),
                            "active_configuration_domain_id");
    ValidateBoundedIdentity(
        configuration.active_control_configuration_id.value(),
        "active_control_configuration_id");
    tokens.push_back(configuration.control_domain_id.value());
    tokens.push_back(configuration.active_control_configuration_id.value());
    tokens.push_back(std::to_string(CheckedSigned(
        configuration.active_control_configuration_generation.value(),
        "active_control_configuration_generation")));
  }
  return EncodeTokens(tokens);
}

template <typename Revision>
[[nodiscard]] std::optional<Revision> DecodeOptionalRevision(
    const std::vector<std::string> &tokens, const std::size_t presence_index,
    const std::size_t revision_index, const std::string_view label) {
  if (tokens[presence_index] == "0") {
    if (!tokens[revision_index].empty()) {
      throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::mismatch);
    }
    return std::nullopt;
  }
  if (tokens[presence_index] != "1" || tokens[revision_index].empty()) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::mismatch);
  }
  return Revision(tokens[revision_index]);
}

ConfigurationFenceScopeDTO DecodeScope(const std::string &components_encoding,
                                       const std::string &domains_encoding,
                                       const std::string &bindings_encoding,
                                       const std::string &resources_encoding) {
  constexpr std::string_view provider_prefix = "MF-PROVIDER-FENCE-DOMAINS-V1:";
  if (domains_encoding.starts_with(provider_prefix)) {
    auto scope = detail::DecodeConfigurationFenceScopeRecord(
        std::string_view(domains_encoding).substr(provider_prefix.size()));
    if (scope.controllable_component_ids.size() >
            kMaximumManagerApplyFenceComponents ||
        scope.domains.size() > kMaximumManagerApplyFenceDomains ||
        scope.bindings.size() > kMaximumManagerApplyFenceBindings ||
        scope.resources.size() > kMaximumManagerApplyFenceResources ||
        EncodeDomains(scope) != domains_encoding ||
        EncodeComponents(scope.controllable_component_ids) !=
            components_encoding ||
        EncodeBindings(scope.bindings) != bindings_encoding ||
        EncodeResources(scope.resources) != resources_encoding)
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.scope", core::ProblemKind::mismatch);
    return scope;
  }
  const auto component_tokens = DecodeTokens(
      components_encoding, kMaximumManagerApplyFenceComponents, "components");
  const auto domain_tokens = DecodeTokens(
      domains_encoding, kMaximumManagerApplyFenceDomains * 5U, "domains");
  const auto binding_tokens = DecodeTokens(
      bindings_encoding, kMaximumManagerApplyFenceBindings * 5U, "bindings");
  const auto resource_tokens = DecodeTokens(
      resources_encoding, kMaximumManagerApplyFenceResources, "resources");
  if (domain_tokens.size() % 5U != 0U || binding_tokens.size() % 5U != 0U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.scope", core::ProblemKind::cardinality);
  }
  std::vector<ControllableComponentId> decoded_components;
  std::vector<ConfigurationFenceDomainScopeDTO> decoded_domains;
  std::vector<ConfigurationFenceBindingScopeDTO> decoded_bindings;
  std::vector<ResourceId> decoded_resources;
  for (const auto &component : component_tokens) {
    decoded_components.emplace_back(component);
  }
  for (std::size_t index = 0U; index < domain_tokens.size(); index += 5U) {
    decoded_domains.push_back({
        ControlDomainId(domain_tokens[index]),
        DecodeOptionalRevision<ControlDomainRevision>(
            domain_tokens, index + 1U, index + 2U,
            "predecessor control-domain"),
        DecodeOptionalRevision<ControlDomainRevision>(
            domain_tokens, index + 3U, index + 4U, "candidate control-domain"),
    });
  }
  for (std::size_t index = 0U; index < binding_tokens.size(); index += 5U) {
    decoded_bindings.push_back({
        ControlBindingId(binding_tokens[index]),
        DecodeOptionalRevision<ControlBindingRevision>(
            binding_tokens, index + 1U, index + 2U,
            "predecessor control-binding"),
        DecodeOptionalRevision<ControlBindingRevision>(
            binding_tokens, index + 3U, index + 4U,
            "candidate control-binding"),
    });
  }
  for (const auto &resource : resource_tokens) {
    decoded_resources.emplace_back(resource);
  }
  ConfigurationFenceScopeDTO scope{
      std::move(decoded_components),
      std::move(decoded_domains),
      std::move(decoded_bindings),
      std::move(decoded_resources),
  };
  if (!scope.valid()) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.scope", core::ProblemKind::invalid_value);
  }
  return scope;
}

ApplyFenceBusyDispositionDTO DecodeBusyDisposition(const std::string &value) {
  if (value != "reject_if_affected_busy") {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.busy_disposition", core::ProblemKind::invalid_value);
  }
  return ApplyFenceBusyDispositionDTO::kRejectIfAffectedBusy;
}

std::vector<DomainActiveControlConfigurationDTO>
DecodeActiveConfigurations(const std::string &encoding) {
  const auto tokens = DecodeTokens(
      encoding, kMaximumManagerApplyFenceDomains * 3U, "active configurations");
  if (tokens.size() % 3U != 0U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.active_configurations", core::ProblemKind::cardinality);
  }
  std::vector<DomainActiveControlConfigurationDTO> result;
  for (std::size_t index = 0U; index < tokens.size(); index += 3U) {
    const auto generation =
        ParseCanonicalUnsigned(tokens[index + 2U], "active generation");
    if (generation == 0U ||
        generation > static_cast<std::uint64_t>(
                         std::numeric_limits<std::int64_t>::max())) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.active_configurations", core::ProblemKind::invalid_value);
    }
    result.push_back({
        ControlDomainId(tokens[index]),
        ActiveControlConfigurationId(tokens[index + 1U]),
        ActiveControlConfigurationGeneration(generation),
    });
  }
  return result;
}

std::uint64_t ParseCanonicalSqliteUnsigned(const std::string_view value,
                                           const std::string_view label,
                                           const bool require_nonzero) {
  const auto result = ParseCanonicalUnsigned(value, label);
  if ((require_nonzero && result == 0U) ||
      result > static_cast<std::uint64_t>(
                   std::numeric_limits<std::int64_t>::max())) {
    throw ManagerApplyJournalIntegrityError(std::string(label), core::ProblemKind::out_of_range);
  }
  return result;
}

RequestReplayStatusDTO
DecodeAcceptedReplayStatus(const std::string_view value) {
  if (value == "accepted_new") {
    return RequestReplayStatusDTO::kAcceptedNew;
  }
  if (value == "replayed_exact") {
    return RequestReplayStatusDTO::kReplayedExact;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances.status", core::ProblemKind::invalid_value);
}

std::string EncodeFenceReconciliationEvidence(
    const ConfigurationFenceReconciliationEvidenceDTO &evidence) {
  if (!evidence.valid()) {
    throw core::ProblemError("configuration_fence_reconciliation", core::ProblemKind::invalid_value);
  }
  if (evidence.reconciled_scope.controllable_component_ids.size() >
          kMaximumManagerApplyFenceComponents ||
      evidence.reconciled_scope.domains.size() >
          kMaximumManagerApplyFenceDomains ||
      evidence.reconciled_scope.bindings.size() >
          kMaximumManagerApplyFenceBindings ||
      evidence.reconciled_scope.resources.size() >
          kMaximumManagerApplyFenceResources) {
    throw ManagerApplyJournalLimitError("configuration_fence_reconciliation", core::ProblemKind::too_large);
  }
  ValidateBoundedIdentity(evidence.execution_host_epoch.runtime_unit_id.value(),
                          "Kernel runtime_unit_id");
  ValidateBoundedIdentity(evidence.execution_host_epoch.runtime_epoch.value(),
                          "Kernel runtime_epoch");
  ValidateDigest(
      evidence.execution_host_epoch.durable_stop_fence_ledger_digest.value(),
      "durable_stop_fence_ledger_digest");
  ValidateBoundedIdentity(evidence.owner_transaction.apply_id,
                          "apply_id");
  ValidateBoundedIdentity(evidence.configuration_fence_id.value(),
                          "configuration_fence_id");
  ValidateBoundedIdentity(evidence.active_graph_revision.value(),
                          "active_graph_revision");
  ValidateBoundedIdentity(
      evidence.active_projection_revision.retained_bundle_id.value(),
      "active_retained_bundle_id");
  ValidateBoundedIdentity(
      evidence.active_projection_revision.graph_revision.value(),
      "active_projection_graph_revision");
  ValidateBoundedIdentity(
      evidence.active_projection_revision.scene_revision.scene_id.value(),
      "active_scene_id");
  ValidateDigest(
      evidence.active_projection_revision.scene_revision.content_hash.value(),
      "active_scene_content_hash");
  ValidateDigest(evidence.active_public_pointer_digest.value(),
                 "active_public_pointer_digest");
  ValidateDigest(evidence.evidence_digest.value(), "evidence_digest");

  const auto host_publication_generation = CheckedSigned(
      evidence.execution_host_epoch.publication_generation.value(),
      "Kernel publication_generation");
  const auto apply_generation = CheckedSigned(
      evidence.owner_transaction.apply_generation.value(), "apply_generation");
  const auto fence_generation =
      CheckedSigned(evidence.configuration_fence_generation.value(),
                    "configuration_fence_generation");
  const auto operation_generation = CheckedNonnegativeSigned(
      evidence.operation_resource_generation, "operation_resource_generation");
  const auto scene_revision = CheckedSigned(
      evidence.active_projection_revision.scene_revision.revision_id,
      "active_scene_revision_id");
  const auto active_publication_generation =
      CheckedSigned(evidence.active_publication_generation.value(),
                    "active_publication_generation");
  const auto queued_count =
      CheckedNonnegativeSigned(evidence.affected_queued_operation_count,
                               "affected_queued_operation_count");
  const auto active_count =
      CheckedNonnegativeSigned(evidence.affected_active_operation_count,
                               "affected_active_operation_count");

  return EncodeTokens({
      evidence.execution_host_epoch.runtime_unit_id.value(),
      evidence.execution_host_epoch.runtime_epoch.value(),
      evidence.execution_host_epoch.durable_stop_fence_ledger_digest.value(),
      std::to_string(host_publication_generation),
      std::to_string(evidence.owner_transaction.apply_id.value()),
      std::to_string(apply_generation),
      evidence.configuration_fence_id.value(),
      std::to_string(fence_generation),
      EncodeComponents(evidence.reconciled_scope.controllable_component_ids),
      EncodeDomains(evidence.reconciled_scope),
      EncodeBindings(evidence.reconciled_scope.bindings),
      EncodeResources(evidence.reconciled_scope.resources),
      std::to_string(operation_generation),
      evidence.active_graph_revision.value(),
      evidence.active_projection_revision.retained_bundle_id.value(),
      evidence.active_projection_revision.graph_revision.value(),
      evidence.active_projection_revision.scene_revision.scene_id.value(),
      std::to_string(scene_revision),
      evidence.active_projection_revision.scene_revision.content_hash.value(),
      std::to_string(active_publication_generation),
      evidence.active_public_pointer_digest.value(),
      EncodeActiveConfigurations(evidence.active_control_configurations),
      std::to_string(queued_count),
      std::to_string(active_count),
      evidence.evidence_digest.value(),
  });
}

ConfigurationFenceReconciliationEvidenceDTO
DecodeFenceReconciliationEvidence(const std::string &encoding) {
  const auto tokens = DecodeTokens(encoding, 25U, "fence reconciliation");
  if (tokens.size() != 25U) {
    throw ManagerApplyJournalIntegrityError("configuration_fence_reconciliation", core::ProblemKind::cardinality);
  }
  ConfigurationFenceReconciliationEvidenceDTO evidence{
      core::ExecutionHostEpochDTO{
          RuntimeUnitId(tokens[0]),
          RuntimeEpoch(tokens[1]),
          ContentDigest(tokens[2]),
          ActiveBundlePublicationGeneration(ParseCanonicalSqliteUnsigned(
              tokens[3], "Kernel publication generation", true)),
      },
      core::ApplyFenceOwnerDTO{
          ApplyId(ParseCanonicalSqliteUnsigned(tokens[4], "Apply number", true)),
          ApplyGeneration(ParseCanonicalSqliteUnsigned(
              tokens[5], "release Apply generation", true)),
      },
      ConfigurationFenceId(tokens[6]),
      ConfigurationFenceGeneration(ParseCanonicalSqliteUnsigned(
          tokens[7], "release fence generation", true)),
      DecodeScope(tokens[8], tokens[9], tokens[10], tokens[11]),
      ParseCanonicalSqliteUnsigned(tokens[12], "operation generation", false),
      GraphRevision(tokens[13]),
      ProjectionRevisionDTO{
          RetainedBundleId(tokens[14]),
          GraphRevision(tokens[15]),
          SceneRevision{
              SceneId(tokens[16]),
              ParseCanonicalSqliteUnsigned(tokens[17], "active scene revision",
                                           true),
              ContentDigest(tokens[18]),
          },
      },
      ActiveBundlePublicationGeneration(ParseCanonicalSqliteUnsigned(
          tokens[19], "active publication generation", true)),
      ContentDigest(tokens[20]),
      DecodeActiveConfigurations(tokens[21]),
      ParseCanonicalSqliteUnsigned(tokens[22], "affected queued count", false),
      ParseCanonicalSqliteUnsigned(tokens[23], "affected active count", false),
      ContentDigest(tokens[24]),
  };
  if (!evidence.valid() ||
      EncodeFenceReconciliationEvidence(evidence) != encoding) {
    throw ManagerApplyJournalIntegrityError("configuration_fence_reconciliation", core::ProblemKind::not_canonical);
  }
  return evidence;
}

std::string
EncodeFenceReleaseRequest(const ConfigurationFenceReleaseDTO &request) {
  if (!request.valid()) {
    throw core::ProblemError("configuration_fence_release_request", core::ProblemKind::invalid_value);
  }
  return EncodeTokens(
      {EncodeFenceReconciliationEvidence(request.reconciliation_evidence)});
}

ConfigurationFenceReleaseDTO
DecodeFenceReleaseRequest(const std::string &encoding) {
  const auto tokens = DecodeTokens(encoding, 1U, "fence release request");
  if (tokens.size() != 1U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::cardinality);
  }
  ConfigurationFenceReleaseDTO request{
      DecodeFenceReconciliationEvidence(tokens[0])};
  if (!request.valid() || EncodeFenceReleaseRequest(request) != encoding) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::not_canonical);
  }
  return request;
}

std::string EncodeFenceReleased(const ConfigurationFenceReleasedDTO &released) {
  if (!released.valid()) {
    throw core::ProblemError("configuration_fence_release_receipt", core::ProblemKind::invalid_value);
  }
  ValidateDigest(released.release_receipt_digest.value(),
                 "release_receipt_digest");
  const auto host_publication_generation = CheckedSigned(
      released.execution_host_epoch.publication_generation.value(),
      "released Kernel publication_generation");
  return EncodeTokens({
      EncodeFenceReleaseRequest(released.request),
      released.execution_host_epoch.runtime_unit_id.value(),
      released.execution_host_epoch.runtime_epoch.value(),
      released.execution_host_epoch.durable_stop_fence_ledger_digest.value(),
      std::to_string(host_publication_generation),
      std::to_string(released.released_at_ns),
      std::string(core::to_string(released.replay_status)),
      released.release_receipt_digest.value(),
  });
}

ConfigurationFenceReleasedDTO DecodeFenceReleased(const std::string &encoding) {
  const auto tokens = DecodeTokens(encoding, 8U, "fence released receipt");
  if (tokens.size() != 8U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records", core::ProblemKind::cardinality);
  }
  ConfigurationFenceReleasedDTO released{
      DecodeFenceReleaseRequest(tokens[0]),
      core::ExecutionHostEpochDTO{
          RuntimeUnitId(tokens[1]),
          RuntimeEpoch(tokens[2]),
          ContentDigest(tokens[3]),
          ActiveBundlePublicationGeneration(ParseCanonicalSqliteUnsigned(
              tokens[4], "released Kernel publication generation", true)),
      },
      static_cast<std::int64_t>(
          ParseCanonicalSqliteUnsigned(tokens[5], "released_at_ns", false)),
      DecodeAcceptedReplayStatus(tokens[6]),
      ContentDigest(tokens[7]),
  };
  if (!released.valid() || EncodeFenceReleased(released) != encoding) {
    throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records", core::ProblemKind::not_canonical);
  }
  return released;
}

struct EncodedFenceReleaseIntent final {
  std::int64_t apply_generation;
  std::string release_request;
  std::string digest;
};

EncodedFenceReleaseIntent
EncodeFenceReleaseIntent(const ManagerApplyFenceReleaseIntentDTO &intent) {
  if (!intent.valid()) {
    throw core::ProblemError("fence_release_intent", core::ProblemKind::invalid_value);
  }
  ValidateDigest(intent.scene_completion_digest.value(),
                 "scene_completion_digest");
  ValidateDigest(intent.fence_acceptance_digest.value(),
                 "fence_acceptance_digest");
  const auto &owner =
      intent.release_request.reconciliation_evidence.owner_transaction;
  EncodedFenceReleaseIntent encoded{
      CheckedSigned(owner.apply_generation.value(), "apply_generation"),
      EncodeFenceReleaseRequest(intent.release_request),
      {},
  };
  encoded.digest = RecordDigest(
      kFenceReleaseIntentDigestDomain,
      {
          {"scene_completion_digest",
           Text(intent.scene_completion_digest.value())},
          {"fence_acceptance_digest",
           Text(intent.fence_acceptance_digest.value())},
          {"apply_id", Number(owner.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"release_request_encoding", Text(encoded.release_request)},
      });
  return encoded;
}

struct EncodedFenceReleasedRecord final {
  std::int64_t apply_generation;
  std::string released_fence;
  std::string digest;
};

EncodedFenceReleasedRecord
EncodeFenceReleasedRecord(const ManagerApplyFenceReleasedDTO &record_value) {
  if (!record_value.valid()) {
    throw core::ProblemError("fence_released_record", core::ProblemKind::invalid_value);
  }
  ValidateDigest(record_value.fence_release_intent_digest.value(),
                 "fence_release_intent_digest");
  const auto &owner = record_value.released_fence.request
                          .reconciliation_evidence.owner_transaction;
  EncodedFenceReleasedRecord encoded{
      CheckedSigned(owner.apply_generation.value(), "apply_generation"),
      EncodeFenceReleased(record_value.released_fence),
      {},
  };
  encoded.digest = RecordDigest(
      kFenceReleasedDigestDomain,
      {
          {"fence_release_intent_digest",
           Text(record_value.fence_release_intent_digest.value())},
          {"apply_id", Number(owner.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"released_fence_encoding", Text(encoded.released_fence)},
      });
  return encoded;
}

struct EncodedTerminalOutcome final {
  std::int64_t apply_generation;
  std::optional<std::int64_t> candidate_scene_revision_id;
  std::string state;
  /// The failure's one typed error, canonical, with the bytes of its outside
  /// texts left out (OD-518 U, R9-6): each text keeps its `cut` mark and
  /// History id here and its exact bytes in its own column (absent: NULL).
  std::string failure_error;
  std::optional<std::string> failure_external_text;
  std::optional<std::string> failure_cause_external_text;
  std::string digest;
};

/// `text` without its bytes (they are stored beside the canonical error, raw),
/// and the bytes; none when the error has no outside text.
[[nodiscard]] std::optional<std::string>
TakeExternalTextBytes(std::unique_ptr<core::ExternalText> &text) {
  if (text == nullptr) {
    return std::nullopt;
  }
  return std::exchange(text->text, std::string{});
}

EncodedTerminalOutcome EncodeTerminalOutcome(
    const ManagerApplyTerminalOutcomeDTO &outcome) {
  if (!outcome.valid()) {
    throw core::ProblemError("terminal_outcome", core::ProblemKind::invalid_value);
  }
  ValidateBoundedIdentity(outcome.apply_id, "apply_id");
  EncodedTerminalOutcome encoded{
      CheckedSigned(outcome.apply_generation.value(), "apply_generation"),
      std::nullopt,
      ToString(outcome.state),
      {},
      std::nullopt,
      std::nullopt,
      {},
  };
  CanonicalValue::Object record{
      {"apply_id", Number(outcome.apply_id)},
      {"apply_generation", Number(encoded.apply_generation)},
      {"outcome_state", Text(encoded.state)},
  };
  if (outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded) {
    ValidateDigest(outcome.fence_released_digest->value(),
                   "fence_released_digest");
    ValidateDigest(outcome.scene_completion_digest->value(),
                   "scene_completion_digest");
    ValidateDigest(outcome.publication_receipt_digest->value(),
                   "publication_receipt_digest");
    const auto &candidate = *outcome.candidate_projection_revision;
    encoded.candidate_scene_revision_id = CheckedSigned(
        candidate.scene_revision.revision_id, "candidate_scene_revision_id");
    record.insert(
        record.end(),
        {
            {"fence_released_digest",
             Text(outcome.fence_released_digest->value())},
            {"scene_completion_digest",
             Text(outcome.scene_completion_digest->value())},
            {"publication_receipt_digest",
             Text(outcome.publication_receipt_digest->value())},
            {"candidate_retained_bundle_id",
             Text(candidate.retained_bundle_id.value())},
            {"candidate_graph_revision",
             Text(candidate.graph_revision.value())},
            {"candidate_scene_id",
             Text(candidate.scene_revision.scene_id.value())},
            {"candidate_scene_revision_id",
             Number(*encoded.candidate_scene_revision_id)},
            {"candidate_scene_content_hash",
             Text(candidate.scene_revision.content_hash.value())},
        });
  } else {
    const auto &failure = *outcome.failure;
    ValidateDigest(failure.intent_digest.value(), "intent_digest");
    auto canonical_error = failure.error;
    encoded.failure_external_text =
        TakeExternalTextBytes(canonical_error.external_text);
    if (canonical_error.cause != nullptr) {
      encoded.failure_cause_external_text =
          TakeExternalTextBytes(canonical_error.cause->external_text);
    }
    encoded.failure_error = content_identity::canonical_json(
        core::ErrorCanonicalValue(canonical_error));
    record.insert(
        record.end(),
        {
            {"intent_digest", Text(failure.intent_digest.value())},
            {"failure_phase", Text(ToString(failure.phase))},
            {"failure_error", core::ErrorCanonicalValue(canonical_error)},
            {"effect_disposition",
             Text(ToString(failure.effect_disposition))},
            {"effect_boundary", Text(ToString(failure.effect_boundary))},
        });
    // The outside texts' exact bytes, bound by their sha256 (they need not be
    // NFC or valid UTF-8); a text that is absent has no member.
    if (encoded.failure_external_text.has_value()) {
      record.emplace_back("failure_external_text",
                          FreeText(*encoded.failure_external_text));
    }
    if (encoded.failure_cause_external_text.has_value()) {
      record.emplace_back("failure_cause_external_text",
                          FreeText(*encoded.failure_cause_external_text));
    }
  }
  encoded.digest =
      RecordDigest(kTerminalOutcomeDigestDomain, std::move(record));
  return encoded;
}

[[nodiscard]] ManagerApplyTerminalOutcomeState ParseTerminalOutcomeState(
    const std::string_view value) {
  if (value == "succeeded") {
    return ManagerApplyTerminalOutcomeState::kSucceeded;
  }
  if (value == "failed") {
    return ManagerApplyTerminalOutcomeState::kFailed;
  }
  if (value == "unknown_effect") {
    return ManagerApplyTerminalOutcomeState::kUnknownEffect;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.state", core::ProblemKind::invalid_value);
}

[[nodiscard]] ManagerApplyPhase ParseManagerApplyPhase(
    const std::string_view value) {
  constexpr std::array<ManagerApplyPhase, 7U> kPhases{
      ManagerApplyPhase::kAccepted,
      ManagerApplyPhase::kFenceAcquired,
      ManagerApplyPhase::kFenceAccepted,
      ManagerApplyPhase::kRuntimeConverged,
      ManagerApplyPhase::kComposed,
      ManagerApplyPhase::kPublished,
      ManagerApplyPhase::kSettled,
  };
  for (const auto phase : kPhases) {
    if (value == ToString(phase)) {
      return phase;
    }
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.failure.phase", core::ProblemKind::invalid_value);
}

[[nodiscard]] ManagerApplyEffectDisposition ParseEffectDisposition(
    const std::string_view value) {
  if (value == "known") {
    return ManagerApplyEffectDisposition::kKnown;
  }
  if (value == "unknown") {
    return ManagerApplyEffectDisposition::kUnknown;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.failure.effect_disposition", core::ProblemKind::invalid_value);
}

[[nodiscard]] ManagerApplyEffectBoundary ParseEffectBoundary(
    const std::string_view value) {
  if (value == "before_effect") {
    return ManagerApplyEffectBoundary::kBeforeEffect;
  }
  if (value == "unknown") {
    return ManagerApplyEffectBoundary::kUnknown;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.failure.effect_boundary", core::ProblemKind::invalid_value);
}

bool SameFenceIntent(const ApplyConfigurationFenceIntentDTO &lhs,
                     const ApplyConfigurationFenceIntentDTO &rhs) {
  return lhs.owner_request_context == rhs.owner_request_context &&
         lhs.owner_transaction == rhs.owner_transaction &&
         lhs.scope == rhs.scope &&
         lhs.busy_disposition == rhs.busy_disposition &&
         lhs.expected_retained_bundle_id == rhs.expected_retained_bundle_id &&
         lhs.expected_graph_revision == rhs.expected_graph_revision &&
         lhs.expected_operation_resource_generation ==
             rhs.expected_operation_resource_generation &&
         lhs.expected_fence_generation == rhs.expected_fence_generation &&
         lhs.expected_active_control_configurations ==
             rhs.expected_active_control_configurations &&
         lhs.reason == rhs.reason;
}

struct EncodedAffectedScope final {
  std::int64_t apply_generation;
  std::string components;
  std::string domains;
  std::string bindings;
  std::string resources;
  std::string busy_disposition;
  std::string component_delta;
  std::string digest;
};

EncodedAffectedScope
EncodeAffectedScope(const ContentDigest &intent_digest,
                    const ManagerApplyAffectedScopeDTO &affected_scope) {
  if (affected_scope.scope.controllable_component_ids.size() >
          kMaximumManagerApplyFenceComponents ||
      affected_scope.scope.domains.size() > kMaximumManagerApplyFenceDomains ||
      affected_scope.scope.bindings.size() >
          kMaximumManagerApplyFenceBindings ||
      affected_scope.scope.resources.size() >
          kMaximumManagerApplyFenceResources) {
    throw ManagerApplyJournalLimitError("affected_scope", core::ProblemKind::too_large);
  }
  if (!affected_scope.valid()) {
    throw core::ProblemError("affected_scope", core::ProblemKind::invalid_value);
  }
  ValidateDigest(intent_digest.value(), "intent_digest");
  ValidateBoundedIdentity(affected_scope.apply_id, "apply_id");
  EncodedAffectedScope encoded{
      CheckedSigned(affected_scope.apply_generation.value(),
                    "apply_generation"),
      EncodeComponents(affected_scope.scope.controllable_component_ids),
      EncodeDomains(affected_scope.scope),
      EncodeBindings(affected_scope.scope.bindings),
      EncodeResources(affected_scope.scope.resources),
      std::string(core::to_string(affected_scope.busy_disposition)),
      manyforge::deployment::EncodeApplyComponentDelta(
          affected_scope.component_delta),
      {},
  };
  encoded.digest = RecordDigest(
      kAffectedScopeDigestDomain,
      {
          {"intent_digest", Text(intent_digest.value())},
          {"apply_id", Number(affected_scope.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"components_encoding", Text(encoded.components)},
          {"domains_encoding", Text(encoded.domains)},
          {"bindings_encoding", Text(encoded.bindings)},
          {"resources_encoding", Text(encoded.resources)},
          {"busy_disposition", Text(encoded.busy_disposition)},
          {"component_delta_encoding", Text(encoded.component_delta)},
      });
  return encoded;
}

bool SameAcceptedFence(const ConfigurationFenceAcceptedDTO &lhs,
                       const ConfigurationFenceAcceptedDTO &rhs) {
  return lhs.configuration_fence_id == rhs.configuration_fence_id &&
         lhs.configuration_fence_generation ==
             rhs.configuration_fence_generation &&
         lhs.captured_scope == rhs.captured_scope &&
         lhs.accepted_at_ns == rhs.accepted_at_ns &&
         lhs.replay_status == rhs.replay_status;
}

struct EncodedFenceAttempt final {
  std::int64_t apply_generation;
  std::int64_t operation_generation;
  std::int64_t fence_generation;
  std::string components;
  std::string domains;
  std::string bindings;
  std::string resources;
  std::string active_configurations;
  std::string digest;
};

EncodedFenceAttempt
EncodeFenceAttempt(const ContentDigest &intent_digest,
                   const ContentDigest &affected_scope_digest,
                   const ApplyConfigurationFenceIntentDTO &intent) {
  if (intent.scope.controllable_component_ids.size() >
          kMaximumManagerApplyFenceComponents ||
      intent.scope.domains.size() > kMaximumManagerApplyFenceDomains ||
      intent.scope.bindings.size() > kMaximumManagerApplyFenceBindings ||
      intent.scope.resources.size() > kMaximumManagerApplyFenceResources) {
    throw ManagerApplyJournalLimitError("configuration_fence_intent.scope", core::ProblemKind::too_large);
  }
  if (!intent.valid()) {
    throw core::ProblemError("configuration_fence_intent", core::ProblemKind::invalid_value);
  }
  ValidateDigest(intent_digest.value(), "intent_digest");
  ValidateDigest(affected_scope_digest.value(), "affected_scope_digest");
  ValidateBoundedText(intent.owner_request_context.source_label,
                      kMaximumManagerApplySourceLabelBytes, "source_label");
  ValidateBoundedIdentity(intent.owner_transaction.apply_id,
                          "apply_id");
  ValidateBoundedIdentity(intent.expected_retained_bundle_id.value(),
                          "expected_retained_bundle_id");
  ValidateBoundedIdentity(intent.expected_graph_revision.value(),
                          "expected_graph_revision");
  ValidateBoundedText(intent.reason, kMaximumManagerApplyFenceReasonBytes,
                      "fence reason");
  EncodedFenceAttempt encoded{
      CheckedSigned(intent.owner_transaction.apply_generation.value(),
                    "apply_generation"),
      CheckedNonnegativeSigned(intent.expected_operation_resource_generation,
                               "expected_operation_resource_generation"),
      CheckedNonnegativeSigned(intent.expected_fence_generation.value(),
                               "expected_fence_generation"),
      EncodeComponents(intent.scope.controllable_component_ids),
      EncodeDomains(intent.scope),
      EncodeBindings(intent.scope.bindings),
      EncodeResources(intent.scope.resources),
      EncodeActiveConfigurations(intent.expected_active_control_configurations),
      {},
  };
  encoded.digest = RecordDigest(
      kFenceAttemptDigestDomain,
      {
          {"intent_digest", Text(intent_digest.value())},
          {"affected_scope_digest", Text(affected_scope_digest.value())},
          {"apply_id", Number(intent.owner_transaction.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"request_key", Text(intent.owner_request_context.request_key)},
          {"source_label", Text(intent.owner_request_context.source_label)},
          {"components_encoding", Text(encoded.components)},
          {"domains_encoding", Text(encoded.domains)},
          {"bindings_encoding", Text(encoded.bindings)},
          {"resources_encoding", Text(encoded.resources)},
          {"busy_disposition", Text(core::to_string(intent.busy_disposition))},
          {"expected_retained_bundle_id",
           Text(intent.expected_retained_bundle_id.value())},
          {"expected_graph_revision",
           Text(intent.expected_graph_revision.value())},
          {"expected_operation_resource_generation",
           Number(encoded.operation_generation)},
          {"expected_fence_generation", Number(encoded.fence_generation)},
          {"active_configurations_encoding",
           Text(encoded.active_configurations)},
          {"reason", Text(intent.reason)},
      });
  return encoded;
}

struct EncodedFenceAcceptance final {
  std::int64_t apply_generation;
  std::int64_t fence_generation;
  std::string components;
  std::string domains;
  std::string bindings;
  std::string resources;
  std::string replay_status;
  std::string digest;
};

EncodedFenceAcceptance
EncodeFenceAcceptance(const ApplyId &apply_id,
                      const ApplyGeneration apply_generation,
                      const ContentDigest &fence_attempt_digest,
                      const ConfigurationFenceAcceptedDTO &accepted) {
  if (accepted.captured_scope.controllable_component_ids.size() >
          kMaximumManagerApplyFenceComponents ||
      accepted.captured_scope.domains.size() >
          kMaximumManagerApplyFenceDomains ||
      accepted.captured_scope.bindings.size() >
          kMaximumManagerApplyFenceBindings ||
      accepted.captured_scope.resources.size() >
          kMaximumManagerApplyFenceResources) {
    throw ManagerApplyJournalLimitError("configuration_fence_acceptance.scope", core::ProblemKind::too_large);
  }
  if (!accepted.valid()) {
    throw core::ProblemError("configuration_fence_acceptance", core::ProblemKind::invalid_value);
  }
  ValidateBoundedIdentity(apply_id, "apply_id");
  ValidateDigest(fence_attempt_digest.value(), "fence_attempt_digest");
  ValidateBoundedIdentity(accepted.configuration_fence_id.value(),
                          "configuration_fence_id");
  EncodedFenceAcceptance encoded{
      CheckedSigned(apply_generation.value(), "apply_generation"),
      CheckedSigned(accepted.configuration_fence_generation.value(),
                    "configuration_fence_generation"),
      EncodeComponents(accepted.captured_scope.controllable_component_ids),
      EncodeDomains(accepted.captured_scope),
      EncodeBindings(accepted.captured_scope.bindings),
      EncodeResources(accepted.captured_scope.resources),
      std::string(core::to_string(accepted.replay_status)),
      {},
  };
  encoded.digest = RecordDigest(
      kFenceAcceptanceDigestDomain,
      {
          {"fence_attempt_digest", Text(fence_attempt_digest.value())},
          {"apply_id", Number(apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"configuration_fence_id",
           Text(accepted.configuration_fence_id.value())},
          {"configuration_fence_generation", Number(encoded.fence_generation)},
          {"captured_components_encoding", Text(encoded.components)},
          {"captured_domains_encoding", Text(encoded.domains)},
          {"captured_bindings_encoding", Text(encoded.bindings)},
          {"captured_resources_encoding", Text(encoded.resources)},
          {"accepted_at_ns", Number(accepted.accepted_at_ns)},
          {"replay_status", Text(encoded.replay_status)},
      });
  return encoded;
}

std::string
EncodeRuntimeUnitIds(const std::vector<RuntimeUnitId> &runtime_unit_ids) {
  std::vector<std::string> tokens;
  tokens.reserve(runtime_unit_ids.size());
  for (const auto &runtime_unit_id : runtime_unit_ids) {
    ValidateBoundedIdentity(runtime_unit_id.value(), "runtime_unit_id");
    tokens.push_back(runtime_unit_id.value());
  }
  return EncodeTokens(tokens);
}

std::string
EncodeRuntimeRoleIds(const std::vector<RuntimeRoleId> &runtime_role_ids) {
  std::vector<std::string> tokens;
  tokens.reserve(runtime_role_ids.size());
  for (const auto &runtime_role_id : runtime_role_ids) {
    ValidateBoundedIdentity(runtime_role_id.value(), "runtime_role_id");
    tokens.push_back(runtime_role_id.value());
  }
  return EncodeTokens(tokens);
}

std::string EncodeRuntimePlanRows(
    const std::vector<RuntimeUnitConvergencePlanRowDTO> &runtime_units) {
  std::vector<std::string> tokens;
  tokens.reserve(runtime_units.size() * 27U);
  for (const auto &row : runtime_units) {
    if (!row.valid()) {
      throw core::ProblemError("runtime_convergence_plan", core::ProblemKind::invalid_value);
    }
    tokens.push_back(row.runtime_unit_id.value());
    tokens.push_back(row.runtime_profile_id.value());
    tokens.push_back(row.runtime_profile_revision.value());
    tokens.emplace_back(core::to_string(row.lifecycle_control));
    tokens.emplace_back(ToString(row.candidate_disposition));
    tokens.push_back(row.product_id.value());
    tokens.push_back(row.product_contract_id.value());
    tokens.push_back(row.product_contract_revision.value());
    tokens.push_back(row.product_identity.value());
    tokens.push_back(row.configuration_identity.value());
    tokens.push_back(EncodeRuntimeUnitIds(row.dependency_runtime_unit_ids));
    tokens.push_back(EncodeRuntimeRoleIds(row.required_runtime_role_ids));
    tokens.push_back(row.status_endpoint_role_id.value());
    tokens.push_back(row.status_endpoint_contract_id);
    tokens.push_back(row.status_endpoint_contract_revision);
    tokens.push_back(row.status_transport);
    tokens.push_back(row.process_adapter_contract_id);
    tokens.push_back(row.process_adapter_contract_revision);
    tokens.push_back(row.retrieval_contract_id);
    tokens.push_back(row.retrieval_contract_revision);
    tokens.emplace_back(row.launchable_content_digest.has_value() ? "1" : "0");
    tokens.push_back(row.launchable_content_digest.has_value()
                         ? row.launchable_content_digest->value()
                         : std::string{});
    tokens.push_back(std::to_string(row.launchable_byte_size));
    tokens.push_back(row.operating_system);
    tokens.push_back(row.shell_contract);
    ValidateDigest(row.runtime_contract_offer_digest.value(),
                   "runtime contract offer digest");
    const auto requirement =
        core::EncodeRuntimeContractRequirement(
            row.runtime_contract_requirement);
    if (!requirement.ok()) {
      throw core::ProblemError("runtime_convergence_requirement", core::ProblemKind::invalid_value);
    }
    tokens.push_back(row.runtime_contract_offer_digest.value());
    tokens.push_back(requirement.value());
  }
  return EncodeTokens(tokens);
}

core::RuntimeLifecycleControl
DecodeRuntimeLifecycleControl(const std::string_view value) {
  if (value == "manager_managed") {
    return core::RuntimeLifecycleControl::kManagerManaged;
  }
  if (value == "externally_managed") {
    return core::RuntimeLifecycleControl::kExternallyManaged;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents.lifecycle_control", core::ProblemKind::invalid_value);
}

RuntimeUnitCandidateDisposition
DecodeRuntimeCandidateDisposition(const std::string_view value) {
  if (value == "added") {
    return RuntimeUnitCandidateDisposition::kAdded;
  }
  if (value == "retained_exact") {
    return RuntimeUnitCandidateDisposition::kRetainedExact;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents.candidate_disposition", core::ProblemKind::invalid_value);
}

std::vector<RuntimeUnitConvergencePlanRowDTO>
DecodeRuntimePlanRows(const std::string &encoding) {
  constexpr std::size_t kFieldsPerRow = 27U;
  const auto tokens =
      DecodeTokens(encoding, kMaximumRuntimeUnits * kFieldsPerRow,
                   "runtime convergence plan");
  if (tokens.size() % kFieldsPerRow != 0U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::cardinality);
  }
  std::vector<RuntimeUnitConvergencePlanRowDTO> result;
  result.reserve(tokens.size() / kFieldsPerRow);
  for (std::size_t index = 0U; index < tokens.size(); index += kFieldsPerRow) {
    const auto dependency_tokens =
        DecodeTokens(tokens[index + 10U], kMaximumDependencies,
                     "runtime convergence dependencies");
    const auto role_tokens = DecodeTokens(
        tokens[index + 11U], kMaximumRuntimeRoles, "runtime convergence roles");
    std::vector<RuntimeUnitId> dependencies;
    std::vector<RuntimeRoleId> roles;
    for (const auto &dependency : dependency_tokens) {
      dependencies.emplace_back(dependency);
    }
    for (const auto &role : role_tokens) {
      roles.emplace_back(role);
    }
    std::optional<ContentDigest> launchable_digest;
    if (tokens[index + 20U] == "1") {
      if (tokens[index + 21U].empty()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents.launchable_digest", core::ProblemKind::missing);
      }
      launchable_digest.emplace(tokens[index + 21U]);
    } else if (tokens[index + 20U] != "0" || !tokens[index + 21U].empty()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents.launchable_digest", core::ProblemKind::mismatch);
    }
    RuntimeUnitConvergencePlanRowDTO row{
        RuntimeUnitId(tokens[index]),
        RuntimeProfileId(tokens[index + 1U]),
        RuntimeProfileRevision(tokens[index + 2U]),
        DecodeRuntimeLifecycleControl(tokens[index + 3U]),
        DecodeRuntimeCandidateDisposition(tokens[index + 4U]),
        ProductId(tokens[index + 5U]),
        ProductContractId(tokens[index + 6U]),
        ProductContractRevision(tokens[index + 7U]),
        ContentDigest(tokens[index + 8U]),
        ContentDigest(tokens[index + 9U]),
        std::move(dependencies),
        std::move(roles),
        core::EndpointRoleId(tokens[index + 12U]),
        tokens[index + 13U],
        tokens[index + 14U],
        tokens[index + 15U],
        tokens[index + 16U],
        tokens[index + 17U],
        tokens[index + 18U],
        tokens[index + 19U],
        std::move(launchable_digest),
        ParseCanonicalUnsigned(tokens[index + 22U],
                               "runtime launchable byte size"),
        tokens[index + 23U],
        tokens[index + 24U],
        [&]() {
          const auto requirement = core::DecodeRuntimeContractRequirement(
              tokens[index + 26U]);
          if (!requirement.ok()) {
            throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents.contract_requirements", core::ProblemKind::invalid_value);
          }
          return requirement.value();
        }(),
        core::RuntimeContractOfferDigest(tokens[index + 25U]),
    };
    if (!row.valid()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::invalid_value);
    }
    result.push_back(std::move(row));
  }
  return result;
}

std::string EncodeDependencyEpochs(
    const std::vector<RuntimeUnitDependencyEpochDTO> &dependencies) {
  std::vector<std::string> tokens;
  tokens.reserve(dependencies.size() * 2U);
  for (const auto &dependency : dependencies) {
    if (!dependency.valid()) {
      throw core::ProblemError("runtime_dependency_epoch", core::ProblemKind::invalid_value);
    }
    tokens.push_back(dependency.runtime_unit_id.value());
    tokens.push_back(dependency.runtime_epoch.value());
  }
  return EncodeTokens(tokens);
}

std::string EncodeRuntimeStagedReadyRows(
    const std::vector<RuntimeUnitStagedReadyEvidenceDTO> &runtime_units) {
  std::vector<std::string> tokens;
  tokens.reserve(runtime_units.size() * 19U);
  for (const auto &row : runtime_units) {
    if (!row.valid()) {
      throw core::ProblemError("runtime_staged_ready_row", core::ProblemKind::invalid_value);
    }
    tokens.push_back(row.runtime_unit_id.value());
    tokens.emplace_back(core::to_string(row.lifecycle_control));
    tokens.emplace_back(ToString(row.candidate_disposition));
    tokens.push_back(row.runtime_epoch.value());
    tokens.push_back(row.process_observer_instance_id);
    tokens.push_back(std::to_string(row.process_observation_sequence));
    tokens.push_back(std::to_string(row.source_report_sequence));
    tokens.push_back(std::to_string(row.critical_progress_sequence));
    tokens.push_back(row.observed_product_identity.value());
    tokens.push_back(row.observed_configuration_identity.value());
    tokens.emplace_back(ToString(row.source_phase));
    tokens.emplace_back(ToString(row.source_health));
    tokens.push_back(EncodeRuntimeRoleIds(row.ready_runtime_role_ids));
    tokens.emplace_back(ToString(row.command_surface_state));
    tokens.push_back(EncodeDependencyEpochs(row.dependency_runtime_epochs));
    tokens.push_back(std::to_string(row.presence_age_ns));
    tokens.push_back(std::to_string(row.report_age_ns));
    tokens.push_back(std::to_string(row.progress_age_ns));
    tokens.push_back(row.observed_runtime_contract_offer_digest.value());
  }
  return EncodeTokens(tokens);
}

RuntimeSourcePhase DecodeRuntimeSourcePhase(const std::string_view value) {
  if (value == "serving") {
    return RuntimeSourcePhase::kServing;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.source_phase", core::ProblemKind::invalid_value);
}

RuntimeSourceHealth DecodeRuntimeSourceHealth(const std::string_view value) {
  if (value == "healthy") {
    return RuntimeSourceHealth::kHealthy;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.source_health", core::ProblemKind::invalid_value);
}

ManagedCommandSurfaceState
DecodeRuntimeCommandSurface(const std::string_view value) {
  if (value == "closed_no_active_effect") {
    return ManagedCommandSurfaceState::kClosedNoActiveEffect;
  }
  throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.command_surface", core::ProblemKind::invalid_value);
}

std::vector<RuntimeUnitStagedReadyEvidenceDTO>
DecodeRuntimeStagedReadyRows(const std::string &encoding) {
  constexpr std::size_t kFieldsPerRow = 19U;
  const auto tokens =
      DecodeTokens(encoding, kMaximumRuntimeUnits * kFieldsPerRow,
                   "runtime staged-ready evidence");
  if (tokens.size() % kFieldsPerRow != 0U) {
    throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::cardinality);
  }
  std::vector<RuntimeUnitStagedReadyEvidenceDTO> result;
  result.reserve(tokens.size() / kFieldsPerRow);
  for (std::size_t index = 0U; index < tokens.size(); index += kFieldsPerRow) {
    const auto role_tokens =
        DecodeTokens(tokens[index + 12U], kMaximumRuntimeRoles,
                     "runtime staged-ready roles");
    const auto dependency_tokens =
        DecodeTokens(tokens[index + 14U], kMaximumDependencies * 2U,
                     "runtime staged-ready dependency epochs");
    if (dependency_tokens.size() % 2U != 0U) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.dependencies", core::ProblemKind::cardinality);
    }
    std::vector<RuntimeRoleId> roles;
    std::vector<RuntimeUnitDependencyEpochDTO> dependencies;
    for (const auto &role : role_tokens) {
      roles.emplace_back(role);
    }
    for (std::size_t dependency = 0U; dependency < dependency_tokens.size();
         dependency += 2U) {
      dependencies.push_back(
          {RuntimeUnitId(dependency_tokens[dependency]),
           RuntimeEpoch(dependency_tokens[dependency + 1U])});
    }
    RuntimeUnitStagedReadyEvidenceDTO row{
        RuntimeUnitId(tokens[index]),
        DecodeRuntimeLifecycleControl(tokens[index + 1U]),
        DecodeRuntimeCandidateDisposition(tokens[index + 2U]),
        RuntimeEpoch(tokens[index + 3U]),
        tokens[index + 4U],
        ParseCanonicalUnsigned(tokens[index + 5U],
                               "process observation sequence"),
        ParseCanonicalUnsigned(tokens[index + 6U], "source report sequence"),
        ParseCanonicalUnsigned(tokens[index + 7U],
                               "critical progress sequence"),
        ContentDigest(tokens[index + 8U]),
        ContentDigest(tokens[index + 9U]),
        DecodeRuntimeSourcePhase(tokens[index + 10U]),
        DecodeRuntimeSourceHealth(tokens[index + 11U]),
        std::move(roles),
        DecodeRuntimeCommandSurface(tokens[index + 13U]),
        std::move(dependencies),
        ParseCanonicalUnsigned(tokens[index + 15U], "presence age"),
        ParseCanonicalUnsigned(tokens[index + 16U], "report age"),
        ParseCanonicalUnsigned(tokens[index + 17U], "progress age"),
        core::RuntimeContractOfferDigest(tokens[index + 18U]),
    };
    if (!row.valid()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::invalid_value);
    }
    result.push_back(std::move(row));
  }
  return result;
}

struct EncodedRuntimeConvergenceIntent final {
  std::int64_t apply_generation;
  std::int64_t predecessor_publication_generation;
  std::string runtime_units;
  std::string digest;
};

EncodedRuntimeConvergenceIntent EncodeRuntimeConvergenceIntent(
    const ContentDigest &intent_digest,
    const ManagerApplyRuntimeConvergenceIntentDTO &intent) {
  if (!intent.valid()) {
    throw core::ProblemError("runtime_convergence_intent", core::ProblemKind::invalid_value);
  }
  ValidateDigest(intent_digest.value(), "intent_digest");
  EncodedRuntimeConvergenceIntent encoded{
      CheckedSigned(intent.apply_generation.value(), "apply_generation"),
      CheckedSigned(intent.predecessor_publication_generation.value(),
                    "predecessor_publication_generation"),
      EncodeRuntimePlanRows(intent.runtime_units),
      {},
  };
  encoded.digest = RecordDigest(
      kRuntimeConvergenceIntentDigestDomain,
      {
          {"intent_digest", Text(intent_digest.value())},
          {"apply_id", Number(intent.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"candidate_retained_bundle_id",
           Text(intent.candidate_retained_bundle_id.value())},
          {"candidate_graph_revision",
           Text(intent.candidate_graph_revision.value())},
          {"fence_acceptance_digest",
           Text(intent.fence_acceptance_digest.value())},
          {"predecessor_publication_generation",
           Number(encoded.predecessor_publication_generation)},
          {"predecessor_public_pointer_digest",
           Text(intent.predecessor_public_pointer_digest.value())},
          {"runtime_units_encoding", Text(encoded.runtime_units)},
      });
  return encoded;
}

struct EncodedRuntimeStagedReady final {
  std::int64_t apply_generation;
  std::int64_t staged_ready_generation;
  std::int64_t predecessor_publication_generation;
  std::int64_t evaluated_at_ns;
  std::string runtime_evidence;
  std::string digest;
};

EncodedRuntimeStagedReady EncodeRuntimeStagedReady(
    const ManagerApplyRuntimeStagedReadyDTO &staged_ready) {
  if (!staged_ready.valid()) {
    throw core::ProblemError("runtime_staged_ready_set", core::ProblemKind::invalid_value);
  }
  EncodedRuntimeStagedReady encoded{
      CheckedSigned(staged_ready.apply_generation.value(), "apply_generation"),
      CheckedSigned(staged_ready.staged_ready_generation,
                    "staged_ready_generation"),
      CheckedSigned(staged_ready.predecessor_publication_generation.value(),
                    "predecessor_publication_generation"),
      CheckedSigned(staged_ready.evaluated_at_ns, "evaluated_at_ns"),
      EncodeRuntimeStagedReadyRows(staged_ready.runtime_units),
      {},
  };
  encoded.digest = RecordDigest(
      kRuntimeStagedReadyDigestDomain,
      {
          {"runtime_convergence_intent_digest",
           Text(staged_ready.runtime_convergence_intent_digest.value())},
          {"apply_id", Number(staged_ready.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"staged_ready_generation", Number(encoded.staged_ready_generation)},
          {"predecessor_publication_generation",
           Number(encoded.predecessor_publication_generation)},
          {"predecessor_public_pointer_digest",
           Text(staged_ready.predecessor_public_pointer_digest.value())},
          {"evaluated_at_ns", Number(encoded.evaluated_at_ns)},
          {"runtime_evidence_encoding", Text(encoded.runtime_evidence)},
      });
  return encoded;
}

struct EncodedPrivateMaterialization final {
  std::int64_t apply_generation;
  std::int64_t candidate_scene_revision_id;
  std::int64_t retained_bundle_canonical_byte_size;
  std::string digest;
};

EncodedPrivateMaterialization EncodePrivateMaterialization(
    const ManagerApplyPrivateMaterializationDTO &materialization) {
  if (!materialization.valid()) {
    throw core::ProblemError("private_materialization", core::ProblemKind::invalid_value);
  }
  EncodedPrivateMaterialization encoded{
      CheckedSigned(materialization.apply_generation.value(),
                    "apply_generation"),
      CheckedSigned(materialization.candidate_projection_revision.scene_revision
                        .revision_id,
                    "candidate_scene_revision_id"),
      CheckedSigned(materialization.retained_bundle_canonical_byte_size,
                    "retained_bundle_canonical_byte_size"),
      {},
  };
  const auto &candidate = materialization.candidate_projection_revision;
  encoded.digest = RecordDigest(
      kPrivateMaterializationDigestDomain,
      {
          {"authoritative_scene_snapshot_digest",
           Text(materialization.authoritative_scene_snapshot_digest.value())},
          {"apply_id", Number(materialization.apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"candidate_retained_bundle_id",
           Text(candidate.retained_bundle_id.value())},
          {"candidate_graph_revision", Text(candidate.graph_revision.value())},
          {"candidate_scene_id",
           Text(candidate.scene_revision.scene_id.value())},
          {"candidate_scene_revision_id",
           Number(encoded.candidate_scene_revision_id)},
          {"candidate_scene_content_hash",
           Text(candidate.scene_revision.content_hash.value())},
          {"retained_bundle_canonical_content_digest",
           Text(materialization.retained_bundle_canonical_content_digest
                    .value())},
          {"retained_bundle_canonical_byte_size",
           Number(encoded.retained_bundle_canonical_byte_size)},
      });
  return encoded;
}

struct EncodedPublicationReceipt final {
  std::int64_t apply_generation;
  std::int64_t candidate_scene_revision_id;
  std::int64_t expected_previous_publication_generation;
  std::int64_t publication_generation;
  std::string digest;
};

EncodedPublicationReceipt
EncodePublicationReceipt(const ManagerApplyPublicationReceiptDTO &publication) {
  if (!publication.valid()) {
    throw core::ProblemError("apply_publication_receipt", core::ProblemKind::invalid_value);
  }
  const auto &receipt = publication.publication_receipt;
  const auto *transaction = std::get_if<NamedApplyPublicationTransactionDTO>(
      &receipt.request.transaction_ref);
  if (transaction == nullptr ||
      !receipt.request.expected_previous_publication_generation.has_value()) {
    throw core::ProblemError("apply_publication.transaction", core::ProblemKind::invalid_value);
  }
  EncodedPublicationReceipt encoded{
      CheckedSigned(transaction->apply_generation.value(), "apply_generation"),
      CheckedSigned(receipt.request.candidate_projection_revision.scene_revision
                        .revision_id,
                    "candidate_scene_revision_id"),
      CheckedSigned(
          receipt.request.expected_previous_publication_generation->value(),
          "expected_previous_publication_generation"),
      CheckedSigned(receipt.publication_generation.value(),
                    "publication_generation"),
      {},
  };
  const auto &candidate = receipt.request.candidate_projection_revision;
  encoded.digest = RecordDigest(
      kPublicationReceiptDigestDomain,
      {
          {"private_materialization_content_digest",
           Text(publication.private_materialization_content_digest.value())},
          {"apply_id", Number(transaction->apply_id)},
          {"apply_generation", Number(encoded.apply_generation)},
          {"candidate_retained_bundle_id",
           Text(candidate.retained_bundle_id.value())},
          {"candidate_graph_revision", Text(candidate.graph_revision.value())},
          {"candidate_scene_id",
           Text(candidate.scene_revision.scene_id.value())},
          {"candidate_scene_revision_id",
           Number(encoded.candidate_scene_revision_id)},
          {"candidate_scene_content_hash",
           Text(candidate.scene_revision.content_hash.value())},
          {"expected_previous_publication_generation",
           Number(encoded.expected_previous_publication_generation)},
          {"publication_generation", Number(encoded.publication_generation)},
          {"durable_public_pointer_content_digest",
           Text(receipt.durable_public_pointer_content_digest.value())},
      });
  return encoded;
}

std::filesystem::path ValidateDatabasePath(std::filesystem::path path) {
  if (path.empty()) {
    throw core::ProblemError("database_path", core::ProblemKind::empty);
  }
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  if (!error && status.type() != std::filesystem::file_type::not_found) {
    if (std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
      throw core::ProblemError("database_path", core::ProblemKind::wrong_type);
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error ||
        size > static_cast<std::uintmax_t>(
                   kMaximumManagerApplyJournalDatabasePageImageBytes)) {
      throw ManagerApplyJournalLimitError("database_path", core::ProblemKind::too_large);
    }
  } else if (error && error != std::make_error_code(
                                   std::errc::no_such_file_or_directory)) {
    throw core::ProblemError("database_path", core::ProblemKind::integrity_failed);
  }

  error.clear();
  const auto parent =
      path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."};
  if (!std::filesystem::exists(parent, error) ||
      !std::filesystem::is_directory(parent, error)) {
    throw core::ProblemError("database_path", core::ProblemKind::missing);
  }
  return path;
}

void ValidateApplyJournalMetadata(sqlite3 *database, const CellId &cell_id) {
  Statement row(database, "SELECT * FROM apply_journal_metadata");
  if (!row.Step()) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata", core::ProblemKind::missing);
  }
  if (row.Integer(0) != 1 || row.Text(1) != kManagerApplyJournalSchemaId ||
      row.Integer(2) != kManagerApplyJournalSchemaVersion ||
      row.Text(3) != content_identity::sha256_digest(
                         detail::kEmbeddedManagerApplyJournalSchema)) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata", core::ProblemKind::mismatch);
  }
  if (row.Text(4) != cell_id.value()) {
    throw ManagerApplyJournalConflictError("cell_id", core::ProblemKind::mismatch);
  }
  if (row.Integer(5) !=
          static_cast<std::int64_t>(kMaximumManagerApplyIntents) ||
      row.Integer(6) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts) ||
      row.Integer(7) !=
          static_cast<std::int64_t>(kMaximumManagerApplyAffectedScopes) ||
      row.Integer(8) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceComponents) ||
      row.Integer(9) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceDomains) ||
      row.Integer(10) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceBindings) ||
      row.Integer(11) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceResources) ||
      row.Integer(12) !=
          static_cast<std::int64_t>(kMaximumManagerApplyIntents) ||
      row.Integer(13) !=
          static_cast<std::int64_t>(kMaximumRuntimeStagedReadySets) ||
      row.Integer(14) != static_cast<std::int64_t>(
                             kMaximumManagerApplyPrivateMaterializations) ||
      row.Integer(15) !=
          static_cast<std::int64_t>(kMaximumManagerApplyPublicationReceipts) ||
      row.Integer(16) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceReleaseIntents) ||
      row.Integer(17) !=
          static_cast<std::int64_t>(kMaximumManagerApplyFenceReleasedRecords) ||
      row.Integer(18) !=
          static_cast<std::int64_t>(kMaximumManagerApplyTerminalOutcomes) ||
      row.Integer(19) != kMaximumManagerApplyJournalDatabasePageImageBytes) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata.limits", core::ProblemKind::mismatch);
  }
  if (row.Step()) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata", core::ProblemKind::cardinality);
  }
}

/// The v25 store this journal migrates on first open (OD-518 U): exactly
/// 0.4.2's schema objects (normalized SQL), and metadata that names schema 25
/// and this cell. The caller has checked the SQLite identity.
void ValidateV25StoreForMigration(sqlite3 *database, const CellId &cell_id) {
  if (ReadSchemaObjects(database) != ExpectedV25SchemaObjects()) {
    throw ManagerApplyJournalIntegrityError("sqlite.schema",
                                            core::ProblemKind::mismatch);
  }
  Statement row(database,
                "SELECT singleton,schema_id,schema_version,cell_id "
                "FROM apply_journal_metadata");
  if (!row.Step()) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata",
                                            core::ProblemKind::missing);
  }
  if (row.Integer(0) != 1 ||
      row.Text(1) != "manyforge.internal.component-manager.apply-journal.v25" ||
      row.Integer(2) != 25) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata",
                                            core::ProblemKind::mismatch);
  }
  if (row.Text(3) != cell_id.value()) {
    throw ManagerApplyJournalConflictError("cell_id",
                                           core::ProblemKind::mismatch);
  }
  if (row.Step()) {
    throw ManagerApplyJournalIntegrityError("apply_journal_metadata",
                                            core::ProblemKind::cardinality);
  }
}

/// Checks the SQLite identity, then the schema version and objects. With
/// `allow_v25`, a 0.4.2 store (v25) passes too, after its own schema check;
/// returns whether it is one.
bool ValidateApplyJournalIdentityAndSchema(
    sqlite3 *database, const CellId &cell_id,
    const bool allow_v25 = false) {
  const auto existing = ReadSchemaObjects(database);
  const auto application_id = ScalarInteger(database, "PRAGMA application_id");
  const auto user_version = ScalarInteger(database, "PRAGMA user_version");
  if (existing.empty()) {
    if (application_id != 0 || user_version != 0) {
      throw ManagerApplyJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    return false;
  }
  if (application_id != kManagerApplyJournalSqliteApplicationId) {
    throw ManagerApplyJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
  }
  if (allow_v25 && user_version == kMigratedManagerApplyJournalSchemaVersion) {
    ValidateV25StoreForMigration(database, cell_id);
    return true;
  }
  if (user_version != kManagerApplyJournalSchemaVersion) {
    auto problem = core::ProblemError::Problem(
        "sqlite.user_version", core::ProblemKind::version_unsupported);
    link::ExpectedLimitT limit;
    limit.limit = static_cast<std::uint64_t>(kManagerApplyJournalSchemaVersion);
    problem.expected.Set(std::move(limit));
    link::ActualNumberT actual;
    actual.value = static_cast<double>(user_version);
    problem.actual.Set(std::move(actual));
    throw ManagerApplyJournalIntegrityError(std::move(problem));
  }
  if (existing != ExpectedSchemaObjects()) {
    throw ManagerApplyJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
  }
  ValidateApplyJournalMetadata(database, cell_id);
  return false;
}

void PreflightApplyJournal(const std::filesystem::path &database_path,
                           const CellId &cell_id) {
  try {
    static_cast<void>(persistence::PreflightExistingSqliteReadOnly(
        database_path,
        {
            static_cast<std::uintmax_t>(
                kMaximumManagerApplyJournalDatabasePageImageBytes),
            static_cast<std::uintmax_t>(
                kMaximumManagerApplyJournalDatabasePageImageBytes),
        },
        [&cell_id](sqlite3 *database) {
          static_cast<void>(
              ValidateApplyJournalIdentityAndSchema(database, cell_id, true));
        }));
  } catch (const persistence::SqliteReadOnlyPreflightError &error) {
    throw ManagerApplyJournalIntegrityError(
        "sqlite.preflight", core::ProblemKind::integrity_failed, std::nullopt,
        error.what());
  }
}

// SQLITE_LIMIT_LENGTH as Configure sets it.
constexpr std::size_t kSqliteLengthLimitBytes = 1024U * 1024U;
constexpr std::int64_t kMaximumStoredAdmissionGeneration = 9007199254740991LL;
constexpr std::size_t kMaximumComponentDeltaCharacters = 262144U;


// One value bound to a posted statement.
struct SqlValue final {
  enum class Kind { kNull, kInteger, kText, kBlob };
  Kind kind;
  std::int64_t integer;
  std::string bytes;
};

SqlValue SqlNull() { return {SqlValue::Kind::kNull, 0, {}}; }

SqlValue SqlInteger(const std::int64_t value) {
  return {SqlValue::Kind::kInteger, value, {}};
}

SqlValue SqlInteger(const ApplyId &apply_id) {
  return SqlInteger(static_cast<std::int64_t>(apply_id.value()));
}

SqlValue SqlText(const std::string_view value) {
  return {SqlValue::Kind::kText, 0, std::string(value)};
}

SqlValue SqlBlob(const std::string_view value) {
  return {SqlValue::Kind::kBlob, 0, std::string(value)};
}

// One statement of a posted record, its values in parameter order.
struct SqlWrite final {
  std::string sql;
  std::vector<SqlValue> values;
  std::optional<int> expected_changes;
};

// Binding a text or blob longer than SQLITE_LIMIT_LENGTH fails as it did.
void ThrowIfValueTooBig(const std::vector<SqlValue> &values) {
  for (const auto &value : values) {
    if (value.bytes.size() > kSqliteLengthLimitBytes) {
      throw ManagerApplyJournalLimitError("sqlite", core::ProblemKind::too_large);
    }
  }
}

std::uint64_t SqliteVarintLength(std::uint64_t value) {
  std::uint64_t length = 1U;
  while (value > 0x7FU && length < 9U) {
    value >>= 7U;
    ++length;
  }
  return length;
}

// A row record longer than SQLITE_LIMIT_LENGTH fails as it did; the size
// follows SQLite's record format: a header of serial types, then the values.
// Returns that size.
std::uint64_t ThrowIfRecordTooBig(const std::vector<SqlValue> &columns) {
  std::uint64_t header = 0U;
  std::uint64_t body = 0U;
  for (const auto &column : columns) {
    std::uint64_t type = 0U;
    std::uint64_t size = 0U;
    if (column.kind == SqlValue::Kind::kInteger) {
      const auto value = column.integer;
      const auto magnitude =
          static_cast<std::uint64_t>(value < 0 ? ~value : value);
      if (value == 0 || value == 1) {
        type = 8U + static_cast<std::uint64_t>(value);
      } else if (magnitude <= 0x7FU) {
        type = 1U;
        size = 1U;
      } else if (magnitude <= 0x7FFFU) {
        type = 2U;
        size = 2U;
      } else if (magnitude <= 0x7FFFFFU) {
        type = 3U;
        size = 3U;
      } else if (magnitude <= 0x7FFFFFFFU) {
        type = 4U;
        size = 4U;
      } else if (magnitude <= 0x7FFFFFFFFFFFU) {
        type = 5U;
        size = 6U;
      } else {
        type = 6U;
        size = 8U;
      }
    } else if (column.kind != SqlValue::Kind::kNull) {
      size = column.bytes.size();
      type = 2U * size + (column.kind == SqlValue::Kind::kText ? 13U : 12U);
    }
    header += SqliteVarintLength(type);
    body += size;
  }
  if (header <= 126U) {
    header += 1U;
  } else {
    const auto length = SqliteVarintLength(header);
    header += length;
    if (length < SqliteVarintLength(header)) {
      ++header;
    }
  }
  if (header + body > kSqliteLengthLimitBytes) {
    throw ManagerApplyJournalLimitError("sqlite", core::ProblemKind::too_large);
  }
  return header + body;
}

// The tables of one Apply's records, children first (every foreign key points
// at a table later in the list), each with its number of UNIQUE constraints.
struct ApplyTable final {
  std::string_view name;
  std::uint64_t unique_indexes;
};
constexpr std::array<ApplyTable, 12> kApplyTables{{
    {"manager_apply_failed_release", 0U},
    {"manager_apply_terminal_outcomes", 1U},
    {"manager_apply_fence_released_records", 1U},
    {"manager_apply_fence_release_intents", 1U},
    {"manager_apply_publication_receipts", 2U},
    {"manager_apply_private_materializations", 1U},
    {"manager_apply_runtime_staged_ready_sets", 1U},
    {"manager_apply_runtime_convergence_intents", 1U},
    {"manager_apply_fence_acceptances", 2U},
    {"manager_apply_fence_attempts", 1U},
    {"manager_apply_affected_scopes", 1U},
    {"manager_apply_intents", 3U},
}};

consteval std::uint64_t UniqueIndexes(const std::string_view table) {
  for (const auto &entry : kApplyTables) {
    if (entry.name == table) {
      return entry.unique_indexes;
    }
  }
  throw "not an Apply-journal table";
}

// Every UNIQUE index entry is at most this long: two or three integers with
// one 16-byte request key, one 71-byte digest or one identifier of at most
// 256 bytes.
constexpr std::uint64_t kMaximumIndexEntryBytes = 300U;

// The file bytes one row of `record` bytes and its `unique_indexes` index
// entries can take on pages of `page_size` bytes (SQLite file format, index
// b-tree pages, which hold WITHOUT ROWID rows): an over-count.
//  - A cell of P bytes stays in its page when P <= X = (U-12)*64/255-23
//    (U = page size); otherwise M = (U-12)*32/255-23 to X bytes stay and the
//    rest goes to at most ceil((P-M)/(U-4)) overflow pages. Counting M bytes
//    and ceil((P-M)/(U-4)) whole pages counts one page more whenever more
//    than M bytes stay, which covers those up to X-M bytes three times.
//  - A cell takes at most 13 bytes more in its page: its 2-byte pointer, a
//    size of at most 3 bytes (1 MiB records), and 4-byte page numbers of a
//    child (interior page) and of the first overflow page.
//  - The in-page bytes count three times: SQLite rebalances a page that is
//    less than one third full.
std::uint64_t RowFileBytes(const std::uint64_t record,
                           const std::uint64_t unique_indexes,
                           const std::uint64_t page_size) {
  constexpr std::uint64_t kCellOverhead = 13U;
  constexpr std::uint64_t kPageFill = 3U;
  const auto in_page = (page_size - 12U) * 64U / 255U - 23U;
  const auto minimum_in_page = (page_size - 12U) * 32U / 255U - 23U;
  const auto per_overflow_page = page_size - 4U;
  const auto row =
      record <= in_page
          ? kPageFill * (record + kCellOverhead)
          : kPageFill * (minimum_in_page + kCellOverhead) +
                page_size * ((record - minimum_in_page + per_overflow_page - 1U) /
                             per_overflow_page);
  return row +
         unique_indexes * kPageFill * (kMaximumIndexEntryBytes + kCellOverhead);
}

// SQLite's length() of a TEXT value: UTF-8 characters before the first NUL.
std::size_t SqliteTextLength(const std::string_view text) {
  std::size_t length = 0U;
  std::size_t index = 0U;
  while (index < text.size() && text[index] != '\0') {
    ++length;
    if (static_cast<unsigned char>(text[index++]) >= 0xC0U) {
      while (index < text.size() &&
             (static_cast<unsigned char>(text[index]) & 0xC0U) == 0x80U) {
        ++index;
      }
    }
  }
  return length;
}

/// The v28 intent columns, in the schema's order and with its exact text
/// (003_manager_apply_journal.sql): the v25 migration adds them by ALTER.
constexpr std::array<std::string_view, 5> kV28IntentColumns{
    "apply_kind TEXT CHECK (apply_kind IN ('load', 'new', 'apply', 'revert'))",
    "request_transport TEXT CHECK (request_transport IN ('ros', 'http', "
    "'internal', 'ws', 'mcp'))",
    "request_assurance TEXT CHECK ((request_assurance IS NULL) = "
    "(request_transport IS NULL) AND (request_assurance IS NULL OR "
    "request_assurance IN ('unverified', 'externally_authenticated')))",
    "request_principal_id TEXT CHECK ((request_principal_id IS NOT NULL) = "
    "(request_assurance IS NOT NULL AND request_assurance <> 'unverified') "
    "AND (request_principal_id IS NULL OR length(request_principal_id) > 0))",
    "request_client_address BLOB CHECK (request_client_address IS NULL OR "
    "(request_transport IS NOT NULL AND length(request_client_address) IN "
    "(4, 16)))",
};

constexpr std::array<std::pair<core::RequestTransportDTO, std::string_view>, 5>
    kTransportTexts{{{core::RequestTransportDTO::kRos, "ros"},
                     {core::RequestTransportDTO::kHttp, "http"},
                     {core::RequestTransportDTO::kInternal, "internal"},
                     {core::RequestTransportDTO::kWs, "ws"},
                     {core::RequestTransportDTO::kMcp, "mcp"}}};

[[nodiscard]] std::string_view
TransportText(const core::RequestTransportDTO transport) noexcept {
  for (const auto &[value, text] : kTransportTexts) {
    if (value == transport) return text;
  }
  return "invalid";
}

[[nodiscard]] std::optional<core::RequestTransportDTO>
ParseTransportText(const std::string_view text) noexcept {
  for (const auto &[value, name] : kTransportTexts) {
    if (name == text) return value;
  }
  return std::nullopt;
}

[[nodiscard]] std::string_view
AssuranceText(const core::RequestAssuranceDTO assurance) noexcept {
  return assurance == core::RequestAssuranceDTO::kExternallyAuthenticated
             ? "externally_authenticated"
             : "unverified";
}

[[nodiscard]] std::optional<core::RequestAssuranceDTO>
ParseAssuranceText(const std::string_view text) noexcept {
  if (text == "unverified") return core::RequestAssuranceDTO::kUnverified;
  if (text == "externally_authenticated")
    return core::RequestAssuranceDTO::kExternallyAuthenticated;
  return std::nullopt;
}

/// The address bytes the journal keeps: 4 for IPv4, 16 for IPv6.
[[nodiscard]] std::string
ClientAddressBytes(const core::ClientAddressDTO &address) {
  return {reinterpret_cast<const char *>(address.bytes.data()),
          address.family == 4U ? 4U : 16U};
}

[[nodiscard]] core::ClientAddressDTO
ClientAddressOfBytes(const std::string_view bytes) {
  if (bytes.size() != 4U && bytes.size() != 16U) {
    throw ManagerApplyJournalIntegrityError(
        "manager_apply_intents.request_client_address",
        core::ProblemKind::invalid_value);
  }
  core::ClientAddressDTO address;
  address.family = bytes.size() == 4U ? 4U : 6U;
  std::memcpy(address.bytes.data(), bytes.data(), bytes.size());
  return address;
}

/// An attribution the journal stores: a known transport and assurance, a
/// principal exactly when the caller is authenticated, and an address that is
/// unknown, IPv4 or IPv6.
[[nodiscard]] bool
RequestAttributionStorable(const core::RequestAttributionDTO &attribution) noexcept {
  return attribution.locally_valid() &&
         attribution.principal_id.has_value() ==
             (attribution.assurance ==
              core::RequestAssuranceDTO::kExternallyAuthenticated) &&
         (attribution.client_address.family == 0U ||
          attribution.client_address.known());
}

} // namespace

ContentDigest
ComputeManagerApplyIntentDigest(const ManagerApplyIntentDTO &intent) {
  return ContentDigest(EncodeIntent(intent).intent_digest);
}

ContentDigest ComputeManagerApplyPrivateMaterializationDigest(
    const ManagerApplyPrivateMaterializationDTO &materialization) {
  return ContentDigest(EncodePrivateMaterialization(materialization).digest);
}

bool ManagerApplyPreparedActivationDTO::valid() const noexcept {
  return core::IsExactLowercaseSha256Digest(captured_input_digest.value()) &&
         core::IsExactLowercaseSha256Digest(deployment_revision.value()) &&
         (!program_binding_id.has_value() ||
          core::IsExactLowercaseSha256Digest(program_binding_id->value())) &&
         core::IsExactLowercaseSha256Digest(prepared_activation_id.value()) &&
         !canonical_receipt_json.empty() &&
         canonical_receipt_json.size() <=
             kMaximumManagerApplyPreparedReceiptBytes;
}

const char *ToString(const ManagerApplyPhase phase) noexcept {
  switch (phase) {
  case ManagerApplyPhase::kAccepted:
    return "accepted";
  case ManagerApplyPhase::kFenceAcquired:
    return "fence_acquired";
  case ManagerApplyPhase::kFenceAccepted:
    return "fence_accepted";
  case ManagerApplyPhase::kRuntimeConverged:
    return "runtime_converged";
  case ManagerApplyPhase::kComposed:
    return "composed";
  case ManagerApplyPhase::kPublished:
    return "published";
  case ManagerApplyPhase::kSettled:
    return "settled";
  }
  return "unknown";
}

// An ended failure: New releases whatever the Kernel still holds for it.
static bool IsFailedTerminal(const PersistedManagerApplyStatus &status) noexcept {
  if (!status.terminal_outcome) return false;
  const auto &terminal = status.terminal_outcome->terminal_outcome;
  return terminal.state != ManagerApplyTerminalOutcomeState::kSucceeded && terminal.failure;
}

// Durable evidence remains valid if the set of failures offered to operators
// is narrowed in a later version. Scope policy belongs at the attempt boundary.
// A failed Apply that still holds its accepted fence and published nothing:
// releasable before effect by acknowledgement.
static bool HasFailedApplyReleaseEvidence(const PersistedManagerApplyStatus &status) noexcept {
  if (!status.terminal_outcome || !status.affected_scope || !status.fence_attempt ||
      !status.fence_acceptance || status.publication_receipt ||
      status.fence_release_intent || status.fence_released ||
      !status.affected_scope->affected_scope.component_delta.valid())
    return false;
  return IsFailedTerminal(status);
}

// Runtime staging is no effect: a host that refused the staged candidate
// installed and published nothing (its failure is known before-effect).
bool FailedApplyAcknowledgementEligible(const PersistedManagerApplyStatus &status) noexcept {
  // All proven-before-effect component/Scene changes are acknowledgeable.
  if (!HasFailedApplyReleaseEvidence(status) || status.private_materialization) return false;
  const auto &terminal = status.terminal_outcome->terminal_outcome;
  return terminal.state == ManagerApplyTerminalOutcomeState::kFailed &&
         terminal.failure->effect_disposition == ManagerApplyEffectDisposition::kKnown &&
         terminal.failure->effect_boundary == ManagerApplyEffectBoundary::kBeforeEffect;
}

bool FailedApplyNewReleaseEligible(const PersistedManagerApplyStatus &status) noexcept {
  return IsFailedTerminal(status);
}

ManagerApplyProgressDTO DeriveManagerApplyProgress(
    const PersistedManagerApplyStatus &status) {
  if (status.terminal_outcome.has_value()) {
    const auto &terminal = *status.terminal_outcome;
    return {terminal.terminal_outcome.failure.has_value()
                ? terminal.terminal_outcome.failure->phase
                : ManagerApplyPhase::kSettled,
            status.terminal_outcome->terminal_outcome_digest};
  }
  if (status.fence_released.has_value()) {
    return {ManagerApplyPhase::kSettled,
            status.fence_released->fence_released_digest};
  }
  if (status.publication_receipt.has_value()) {
    return {ManagerApplyPhase::kPublished,
            status.publication_receipt->publication_receipt_digest};
  }
  if (status.private_materialization.has_value()) {
    return {ManagerApplyPhase::kComposed,
            status.private_materialization
                ->private_materialization_content_digest};
  }
  if (status.latest_runtime_staged_ready.has_value()) {
    return {ManagerApplyPhase::kRuntimeConverged,
            status.latest_runtime_staged_ready->staged_ready_digest};
  }
  if (status.fence_acceptance.has_value()) {
    return {ManagerApplyPhase::kFenceAccepted,
            status.fence_acceptance->acceptance_digest};
  }
  if (status.affected_scope.has_value()) {
    return {ManagerApplyPhase::kFenceAcquired,
            status.affected_scope->affected_scope_digest};
  }
  return {ManagerApplyPhase::kAccepted, status.intent.intent_digest};
}

const char *ToString(const ManagerSceneInitialization value) noexcept {
  switch (value) {
  case ManagerSceneInitialization::kPreserve:
    return "preserve";
  case ManagerSceneInitialization::kInitialize:
    return "initialize";
  }
  return "invalid";
}

const char *ToString(const ManagerApplyKind value) noexcept {
  switch (value) {
  case ManagerApplyKind::kLoad:
    return "load";
  case ManagerApplyKind::kNew:
    return "new";
  case ManagerApplyKind::kApply:
    return "apply";
  case ManagerApplyKind::kRevert:
    return "revert";
  }
  return "invalid";
}

std::optional<ManagerApplyKind>
ParseManagerApplyKind(const std::string_view text) noexcept {
  for (const auto kind : {ManagerApplyKind::kLoad, ManagerApplyKind::kNew,
                          ManagerApplyKind::kApply, ManagerApplyKind::kRevert}) {
    if (text == ToString(kind)) return kind;
  }
  return std::nullopt;
}

bool ManagerApplyIntentDTO::valid() const noexcept {
  const bool direct = expected_admission_generation.has_value() &&
                      expected_admission_generation->nonzero() &&
                      !parent_authoring_claim.has_value();
  const bool parent = !expected_admission_generation.has_value() &&
                      parent_authoring_claim.has_value() &&
                      core::ValidateCellAdmissionClaimIntent(
                          parent_authoring_claim->intent)
                          .ok() &&
                      parent_authoring_claim->intent.claim_kind ==
                          core::CellAdmissionClaimKindDTO::kAuthoringMutation &&
                      parent_authoring_claim->intent.owner_role ==
                          core::ApplicationRole::kAuthoringOwner;
  return (scene_initialization == ManagerSceneInitialization::kPreserve ||
          scene_initialization == ManagerSceneInitialization::kInitialize) &&
         (direct || parent) && !request_context.source_label.empty() &&
         apply_id.nonzero() && apply_generation.nonzero() && !cell_id.empty() &&
         expected_active_projection_revision.valid() &&
         !candidate_retained_bundle_id.empty() &&
         !candidate_graph_revision.empty() && prepared_activation.valid() &&
         (!request_attribution.has_value() ||
          RequestAttributionStorable(*request_attribution));
}

/// The stored v25 cause-details stream: length-prefixed `name=value` lines in
/// stored order. Read only by the one-time v25 migration; a malformed stream
/// refuses the migration.
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
DecodeV25CauseDetails(const std::string_view encoded) {
  std::vector<std::pair<std::string, std::string>> details;
  std::size_t offset = 0U;
  const auto invalid = [] {
    return ManagerApplyJournalIntegrityError(
        "manager_apply_terminal_outcomes.failure.cause_details",
        core::ProblemKind::invalid_value);
  };
  const auto parse_length = [&](const char separator) {
    const auto end = encoded.find(separator, offset);
    if (end == std::string_view::npos || end == offset || end - offset > 6U) {
      throw invalid();
    }
    std::size_t value = 0U;
    for (std::size_t index = offset; index < end; ++index) {
      const auto digit = encoded[index];
      if (digit < '0' || digit > '9') {
        throw invalid();
      }
      value = value * 10U + static_cast<std::size_t>(digit - '0');
    }
    offset = end + 1U;
    return value;
  };
  while (offset < encoded.size()) {
    const auto name_length = parse_length(':');
    if (offset + name_length >= encoded.size() ||
        encoded[offset + name_length] != '=') {
      throw invalid();
    }
    std::string name(encoded.substr(offset, name_length));
    offset += name_length + 1U;
    const auto value_length = parse_length(':');
    if (offset + value_length >= encoded.size() ||
        encoded[offset + value_length] != '\n') {
      throw invalid();
    }
    std::string value(encoded.substr(offset, value_length));
    offset += value_length + 1U;
    details.emplace_back(std::move(name), std::move(value));
  }
  return details;
}

class SqliteManagerApplyJournal::Impl final {
public:
  /// Set once before the journal is used; copied into each first terminal's
  /// commit callback.
  ManagerApplyTerminalObserver terminal_observer_;
  ManagerApplyChangeObserver change_observer_;

  // (Apply number, Apply generation): the file's key order.
  using ApplyKey = std::pair<std::uint64_t, std::int64_t>;

  // Every record of one Apply generation, as the file holds it.
  struct ApplyRecords final {
    PersistedManagerApplyStatus status;
    std::map<std::int64_t, PersistedManagerApplyRuntimeStagedReady>
        staged_ready;
    std::optional<PersistedFailedApplyRelease> failed_release;
    std::optional<std::string> release_request_encoding;
    std::optional<std::string> released_fence_encoding;
    std::int64_t accepted_sequence;
    // The file bytes its rows take, by RowFileBytes.
    std::uint64_t file_bytes;
  };

  Impl(std::filesystem::path database_path, CellId cell_id,
       persistence::SqliteRecordWriter *record_writer)
      : database_path_(ValidateDatabasePath(std::move(database_path))),
        cell_id_(std::move(cell_id)), writer_(record_writer) {
    ValidateBoundedIdentity(cell_id_.value(), "cell_id");
    if (sqlite3_libversion_number() < 3037000) {
      throw ManagerApplyJournalError("sqlite.version", core::ProblemKind::unsupported);
    }
    auto startup_lock =
        sqlite_startup_internal::TryAcquireManagerSqliteStoreStartupLock(
            std::chrono::milliseconds(kBusyTimeoutMilliseconds));
    if (!startup_lock.owns_lock()) {
      throw ManagerApplyJournalBusyError("startup_lock", core::ProblemKind::not_allowed);
    }
    PreflightApplyJournal(database_path_, cell_id_);
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                      SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW;
    const auto result = sqlite3_open_v2(database_path_.string().c_str(),
                                        &database_, flags, nullptr);
    if (result != SQLITE_OK) {
      const std::string error = database_ == nullptr
                                    ? sqlite3_errstr(result)
                                    : sqlite3_errmsg(database_);
      if (database_ != nullptr) {
        sqlite3_close(database_);
        database_ = nullptr;
      }
      throw ManagerApplyJournalError(
          "database_path", core::ProblemKind::integrity_failed, std::nullopt,
          error);
    }
    try {
      Check(database_,
            sqlite3_busy_timeout(database_, kBusyTimeoutMilliseconds),
            "sqlite.busy_timeout");
      Configure();
      // Read schema and SQLite identity from one serialized WAL snapshot.  A
      // non-transactional first-open check can otherwise interleave those
      // reads with a peer's schema commit and misclassify that legitimate
      // initializer as a foreign database. A 0.4.2 store (v25) is migrated
      // in the same exclusive transaction (OD-518 U). SQLite ignores a
      // foreign_keys change inside a transaction, so a store that looks like
      // v25 before it has enforcement off for this transaction only.
      const bool looks_v25 =
          ScalarInteger(database_, "PRAGMA user_version") ==
          kMigratedManagerApplyJournalSchemaVersion;
      if (looks_v25) {
        SetForeignKeysLocked(false);
      }
      try {
        Transaction validation(database_, "BEGIN EXCLUSIVE");
        if (ValidateApplyJournalIdentityAndSchema(database_, cell_id_,
                                                  looks_v25)) {
          MigrateV25StoreLocked();
        }
        validation.Commit();
      } catch (...) {
        if (looks_v25) {
          SetForeignKeysLocked(true);
        }
        throw;
      }
      if (looks_v25) {
        SetForeignKeysLocked(true);
      }
      InitializeOrValidateSchema();
      Transaction transaction(database_, "BEGIN");
      {
        const auto verified_reads = UseVerifiedReadsLocked();
        static_cast<void>(VerifyIntegrityLocked());
        LoadLocked();
      }
      change_gated_reads_.reset();
      transaction.Commit();
    } catch (...) {
      sqlite3_close(database_);
      database_ = nullptr;
      throw;
    }
    if (writer_ == nullptr) {
      owned_writer_ = std::make_unique<persistence::SqliteRecordWriter>();
      writer_ = owned_writer_.get();
    }
    // From here on only the writer thread uses the connection.
    slot_ = writer_->RegisterConnection(
        database_,
        "manager-apply-journal",
        "UPDATE apply_journal_metadata SET records_lost = 1 WHERE singleton = 1");
  }

  ~Impl() {
    try {
      Close();
    } catch (...) {
    }
  }

  void RequireOpen() const {
    if (closed_ || database_ == nullptr) {
      throw ManagerApplyJournalClosedError("journal", core::ProblemKind::not_allowed);
    }
  }

  void Close() {
    // An owned writer writes every queued record before the connection closes.
    if (owned_writer_ != nullptr) {
      owned_writer_->DrainAndStop();
    }
    auto startup_lock =
        sqlite_startup_internal::AcquireManagerSqliteStoreStartupLockForClose();
    std::lock_guard lock(mutex_);
    if (closed_) {
      return;
    }
    sqlite3_wal_checkpoint_v2(database_, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                              nullptr, nullptr);
    const auto result = sqlite3_close(database_);
    if (result != SQLITE_OK) {
      ThrowSqlite(database_, result, "sqlite.close");
    }
    database_ = nullptr;
    closed_ = true;
  }

  void Configure() {
    Exec(database_, "PRAGMA foreign_keys = ON");
    if (ScalarInteger(database_, "PRAGMA foreign_keys") != 1) {
      throw ManagerApplyJournalIntegrityError("sqlite.foreign_keys", core::ProblemKind::not_allowed);
    }
    Check(database_, sqlite3_busy_timeout(database_, kBusyTimeoutMilliseconds),
          "sqlite.busy_timeout");
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kBusyTimeoutMilliseconds);
    while (true) {
      try {
        Statement journal_mode(database_, "PRAGMA journal_mode = WAL");
        if (!journal_mode.Step() || journal_mode.Text(0) != "wal") {
          throw ManagerApplyJournalIntegrityError("sqlite.journal_mode", core::ProblemKind::not_allowed);
        }
        break;
      } catch (const ManagerApplyJournalBusyError &) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    Exec(database_, "PRAGMA synchronous = NORMAL");
    if (ScalarInteger(database_, "PRAGMA synchronous") != 1) {
      throw ManagerApplyJournalIntegrityError("sqlite.synchronous", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA trusted_schema = OFF");
    if (ScalarInteger(database_, "PRAGMA trusted_schema") != 0) {
      throw ManagerApplyJournalIntegrityError("sqlite.trusted_schema", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA recursive_triggers = OFF");
    if (ScalarInteger(database_, "PRAGMA recursive_triggers") != 0) {
      throw ManagerApplyJournalIntegrityError("sqlite.recursive_triggers", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA wal_autocheckpoint = 1000");
    if (ScalarInteger(database_, "PRAGMA wal_autocheckpoint") != 1000) {
      throw ManagerApplyJournalIntegrityError("sqlite.wal_autocheckpoint", core::ProblemKind::not_allowed);
    }
    const auto journal_size_limit =
        ScalarInteger(database_, "PRAGMA journal_size_limit = " +
                                     std::to_string(kWalCheckpointTargetBytes));
    if (journal_size_limit != kWalCheckpointTargetBytes) {
      throw ManagerApplyJournalIntegrityError("sqlite.journal_size_limit", core::ProblemKind::not_allowed);
    }
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    if (page_size <= 0) {
      throw ManagerApplyJournalIntegrityError("sqlite.page_size", core::ProblemKind::invalid_value);
    }
    const auto maximum_pages = std::max<std::int64_t>(
        1, kMaximumManagerApplyJournalDatabasePageImageBytes / page_size);
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    if (page_count < 0 || page_count > maximum_pages) {
      throw ManagerApplyJournalLimitError("sqlite.page_image", core::ProblemKind::too_large);
    }
    const auto effective_maximum_pages = ScalarInteger(
        database_, "PRAGMA max_page_count = " + std::to_string(maximum_pages));
    if (effective_maximum_pages != maximum_pages) {
      throw ManagerApplyJournalLimitError("sqlite.max_page_count", core::ProblemKind::too_large);
    }
    sqlite3_limit(database_, SQLITE_LIMIT_LENGTH, 1024 * 1024);
    page_size_ = static_cast<std::uint64_t>(page_size);
    file_byte_budget_ =
        static_cast<std::uint64_t>(maximum_pages * page_size -
                                   kManagerApplyJournalReservedFileBytes);
  }

  /// Foreign-key enforcement on or off (only outside a transaction: SQLite
  /// ignores the change inside one).
  void SetForeignKeysLocked(const bool on) {
    Exec(database_, on ? "PRAGMA foreign_keys = ON" : "PRAGMA foreign_keys = OFF");
    if (ScalarInteger(database_, "PRAGMA foreign_keys") != (on ? 1 : 0)) {
      throw ManagerApplyJournalIntegrityError("sqlite.foreign_keys",
                                              core::ProblemKind::not_allowed);
    }
  }

  /// A stored record digest holds: it is the one its row's encoding yields
  /// today or, while a v25 store is migrated, one that was recomputed from
  /// its own row under the 0.4.2 rules and found equal.
  [[nodiscard]] bool StoredDigestHolds(const std::string &recomputed,
                                       const std::string &stored) const {
    return recomputed == stored || v25_verified_digests_.contains(stored);
  }

  void RequireStoredDigest(const std::string &recomputed,
                           const std::string &stored,
                           const std::string_view path) const {
    if (!StoredDigestHolds(recomputed, stored)) {
      throw ManagerApplyJournalIntegrityError(std::string(path),
                                              core::ProblemKind::mismatch);
    }
  }

  /// The v25 -> v27 migration (OD-518 U, R9-A), inside the open's exclusive
  /// transaction, after the SQLite identity and the v25 schema were checked,
  /// with foreign-key enforcement off. First the store is verified as 0.4.2
  /// verified it on every open: its references, and every record digest
  /// recomputed from its row under the 0.4.2 rules; a store that does not
  /// verify is refused and left as it is. Then each retained failure becomes
  /// one typed error: the v25 cause keeps its code and its producer, and its
  /// message and stored cause details become its marked outside text; it is
  /// the failure itself when its code is the phase failure code, else the
  /// typed cause of a component_manager error with that code (R2-9A-5). Every
  /// record digest is recomputed under the current rules, and the metadata
  /// names v27. Every other stored version is refused before this runs.
  void MigrateV25StoreLocked() {
    {
      Statement foreign_keys(database_, "PRAGMA foreign_key_check");
      if (foreign_keys.Step()) {
        throw ManagerApplyJournalIntegrityError(
            "migration.v25.foreign_keys", core::ProblemKind::integrity_failed);
      }
    }
    v25_verified_digests_ =
        detail::VerifyV25RecordDigests(database_, cell_id_.value());
    struct ClearVerified final {
      std::unordered_set<std::string> &digests;
      ~ClearVerified() { digests.clear(); }
    } clear_verified{v25_verified_digests_};

    // The v25 terminal rows, converted before the table is rebuilt.
    std::map<ApplyKey, ManagerApplyTerminalOutcomeDTO> terminal_outcomes;
    {
      Statement rows(
          database_,
          "SELECT apply_id,apply_generation,fence_released_digest,"
          "scene_completion_digest,publication_receipt_digest,"
          "candidate_retained_bundle_id,candidate_graph_revision,"
          "candidate_scene_id,candidate_scene_revision_id,"
          "candidate_scene_content_hash,intent_digest,failure_phase,"
          "failure_code,failure_message,effect_disposition,cause_code,"
          "cause_details,producer,effect_boundary,outcome_state "
          "FROM manager_apply_terminal_outcomes");
      while (rows.Step()) {
        const auto apply_id =
            ApplyId(static_cast<std::uint64_t>(rows.Integer(0)));
        const auto apply_generation = rows.Integer(1);
        const auto state = ParseTerminalOutcomeState(rows.Text(19));
        ManagerApplyTerminalOutcomeDTO outcome{
            apply_id,
            ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
            std::nullopt,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            state,
            std::nullopt,
        };
        if (state == ManagerApplyTerminalOutcomeState::kSucceeded) {
          outcome.candidate_projection_revision = ProjectionRevisionDTO{
              RetainedBundleId(rows.Text(5)),
              GraphRevision(rows.Text(6)),
              SceneRevision{
                  SceneId(rows.Text(7)),
                  static_cast<std::uint64_t>(rows.Integer(8)),
                  ContentDigest(rows.Text(9)),
              },
          };
          outcome.fence_released_digest = ContentDigest(rows.Text(2));
          outcome.scene_completion_digest = ContentDigest(rows.Text(3));
          outcome.publication_receipt_digest = ContentDigest(rows.Text(4));
        } else {
          // A producer belongs to the error it is on: the v25 producer is
          // the cause's. When the cause's code is the phase failure code the
          // cause is the failure itself and is used as it is; otherwise the
          // failure is Manager's, with the v25 failure as its typed cause.
          const auto failure_code = rows.Text(12);
          const auto failure_message = rows.Text(13);
          auto cause = core::MakeError(rows.Text(15));
          cause.producer = rows.Text(17);
          std::string cause_text = failure_message;
          for (const auto &[key, value] :
               DecodeV25CauseDetails(rows.Text(16))) {
            if (!cause_text.empty()) {
              cause_text.push_back('\n');
            }
            cause_text += key;
            cause_text.push_back('=');
            cause_text += value;
          }
          if (!cause_text.empty()) {
            core::SetExternalText(cause, cause_text);
          }
          auto error = std::move(cause);
          if (error.code != failure_code) {
            auto outer = core::MakeError(failure_code);
            outer.producer = "component_manager";
            core::SetCause(outer, std::move(error));
            error = std::move(outer);
          }
          outcome.failure = ManagerApplyFailureEvidenceDTO{
              ContentDigest(rows.Text(10)),
              ParseManagerApplyPhase(rows.Text(11)),
              std::move(error),
              ParseEffectDisposition(rows.Text(14)),
              ParseEffectBoundary(rows.Text(18)),
          };
        }
        terminal_outcomes.emplace(
            ApplyKey{apply_id.value(), apply_generation}, std::move(outcome));
      }
    }

    // The v25 metadata row: the limits and records_lost are kept.
    std::array<std::int64_t, 16> metadata{};
    {
      Statement row(database_, "SELECT * FROM apply_journal_metadata");
      if (!row.Step()) {
        throw ManagerApplyJournalIntegrityError("apply_journal_metadata",
                                                core::ProblemKind::missing);
      }
      for (std::size_t index = 0U; index < metadata.size(); ++index) {
        metadata[index] = row.Integer(static_cast<int>(index + 5U));
      }
      if (row.Step()) {
        throw ManagerApplyJournalIntegrityError("apply_journal_metadata",
                                                core::ProblemKind::cardinality);
      }
    }

    const auto drop_update_triggers = [this] {
      constexpr std::array<std::string_view, 11> kDrops{
          "DROP TRIGGER IF EXISTS manager_apply_intents_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_affected_scopes_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_fence_attempts_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_fence_acceptances_no_update",
          "DROP TRIGGER IF EXISTS "
          "manager_apply_runtime_convergence_intents_no_update",
          "DROP TRIGGER IF EXISTS "
          "manager_apply_runtime_staged_ready_sets_no_update",
          "DROP TRIGGER IF EXISTS "
          "manager_apply_private_materializations_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_publication_receipts_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_fence_release_intents_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_fence_released_records_no_update",
          "DROP TRIGGER IF EXISTS manager_apply_failed_release_one_completion",
      };
      for (const auto sql : kDrops) {
        Exec(database_, sql);
      }
    };

    Exec(database_, "DROP TABLE manager_apply_terminal_outcomes");
    Exec(database_, "DROP TABLE apply_journal_metadata");
    drop_update_triggers();
    Exec(database_, detail::kEmbeddedManagerApplyJournalSchema);
    // The schema restored the immutability triggers; this rewrite is the
    // one authorised update of these records.
    drop_update_triggers();
    {
      Statement row(
          database_,
          "INSERT INTO apply_journal_metadata ("
          "singleton,schema_id,schema_version,schema_artifact_digest,cell_id,"
          "maximum_apply_intents,maximum_fence_attempts,"
          "maximum_affected_scopes,maximum_fence_components,"
          "maximum_fence_domains,maximum_fence_bindings,"
          "maximum_fence_resources,maximum_runtime_convergence_intents,"
          "maximum_runtime_staged_ready_sets,"
          "maximum_private_materializations,"
          "maximum_publication_receipts,"
          "maximum_fence_release_intents,maximum_fence_released_records,"
          "maximum_terminal_outcomes,"
          "maximum_main_database_page_image_bytes,records_lost"
          ") VALUES (1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
      int parameter = 1;
      row.Bind(parameter++, kManagerApplyJournalSchemaId);
      row.Bind(parameter++,
               static_cast<std::int64_t>(
                   kManagerApplyJournalSchemaVersion));
      row.Bind(parameter++,
               content_identity::sha256_digest(
                   detail::kEmbeddedManagerApplyJournalSchema));
      row.Bind(parameter++, cell_id_.value());
      for (const auto value : metadata) {
        row.Bind(parameter++, value);
      }
      static_cast<void>(row.Step());
    }
    // The v25 intents carry no apply kind and no request attribution: the
    // columns are added in the schema's order, NULL for each. ALTER appends
    // each definition after the last column, so the table's text equals the
    // schema's and the schema check still matches.
    for (const auto column : kV28IntentColumns) {
      Exec(database_,
           std::string("ALTER TABLE manager_apply_intents ADD COLUMN ") +
               std::string(column));
    }
    MigrateV25RecordsLocked(terminal_outcomes);
    Exec(database_, detail::kEmbeddedManagerApplyJournalSchema);
    {
      Statement foreign_keys(database_, "PRAGMA foreign_key_check");
      if (foreign_keys.Step()) {
        throw ManagerApplyJournalIntegrityError(
            "sqlite.foreign_keys", core::ProblemKind::integrity_failed);
      }
    }
  }

  /// Recompute every record digest of the v25 store under the current
  /// domains, rewriting each record's stored parent references with it.
  void MigrateV25RecordsLocked(
      std::map<ApplyKey, ManagerApplyTerminalOutcomeDTO> &terminal_outcomes) {
    std::vector<ApplyKey> applies;
    {
      Statement rows(database_,
                     "SELECT apply_id,apply_generation "
                     "FROM manager_apply_intents "
                     "ORDER BY apply_id,apply_generation");
      while (rows.Step()) {
        applies.emplace_back(static_cast<std::uint64_t>(rows.Integer(0)),
                             rows.Integer(1));
      }
    }
    const auto update_digest = [this](const std::string_view sql,
                                      const std::string_view digest,
                                      const ApplyId apply_id,
                                      const std::int64_t generation) {
      Statement update(database_, sql);
      update.Bind(1, digest);
      update.Bind(2, apply_id.value());
      update.Bind(3, generation);
      static_cast<void>(update.Step());
    };
    for (const auto &key : applies) {
      const ApplyId apply_id(key.first);
      const std::int64_t generation = key.second;
      const auto intent = IntentUncachedLocked(apply_id, generation);
      if (!intent.has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents",
                                                core::ProblemKind::missing);
      }
      const auto new_intent = EncodeIntent(intent->intent).intent_digest;

      const auto scope = AffectedScopeUncachedLocked(apply_id, generation);
      std::string new_scope;
      if (scope.has_value()) {
        new_scope =
            EncodeAffectedScope(ContentDigest(new_intent),
                                scope->affected_scope)
                .digest;
      }
      const auto attempt = FenceAttemptUncachedLocked(apply_id, generation);
      std::string new_attempt;
      if (attempt.has_value()) {
        new_attempt =
            EncodeFenceAttempt(ContentDigest(new_intent),
                               ContentDigest(new_scope),
                               attempt->fence_intent)
                .digest;
      }
      const auto acceptance = FenceAcceptanceUncachedLocked(apply_id, generation);
      std::string new_acceptance;
      if (acceptance.has_value()) {
        new_acceptance =
            EncodeFenceAcceptance(
                apply_id, ApplyGeneration(static_cast<std::uint64_t>(generation)),
                ContentDigest(new_attempt), acceptance->accepted_fence)
                .digest;
      }
      const auto convergence =
          RuntimeConvergenceIntentUncachedLocked(apply_id, generation);
      std::string new_convergence;
      if (convergence.has_value()) {
        auto dto = convergence->runtime_convergence_intent;
        dto.fence_acceptance_digest = ContentDigest(new_acceptance);
        new_convergence =
            EncodeRuntimeConvergenceIntent(ContentDigest(new_intent), dto)
                .digest;
      }
      std::vector<std::pair<std::int64_t, std::string>> staged_ready;
      {
        Statement rows(database_,
                       "SELECT staged_ready_generation "
                       "FROM manager_apply_runtime_staged_ready_sets "
                       "WHERE apply_id=? AND apply_generation=? "
                       "ORDER BY staged_ready_generation");
        rows.Bind(1, apply_id.value());
        rows.Bind(2, generation);
        while (rows.Step()) {
          staged_ready.emplace_back(rows.Integer(0), std::string{});
        }
      }
      for (auto &entry : staged_ready) {
        const auto staged =
            RuntimeStagedReadyUncachedLocked(apply_id, generation, entry.first);
        if (!staged.has_value()) {
          throw ManagerApplyJournalIntegrityError(
              "manager_apply_runtime_staged_ready_sets",
              core::ProblemKind::missing);
        }
        auto dto = staged->staged_ready;
        dto.runtime_convergence_intent_digest = ContentDigest(new_convergence);
        entry.second = EncodeRuntimeStagedReady(dto).digest;
      }
      const auto materialization =
          PrivateMaterializationUncachedLocked(apply_id, generation);
      std::string new_materialization;
      if (materialization.has_value()) {
        new_materialization =
            EncodePrivateMaterialization(materialization->private_materialization)
                .digest;
      }
      const auto publication =
          PublicationReceiptUncachedLocked(apply_id, generation);
      std::string new_publication;
      if (publication.has_value()) {
        auto dto = publication->publication;
        dto.private_materialization_content_digest =
            ContentDigest(new_materialization);
        dto.publication_receipt.request.private_materialization_content_digest =
            ContentDigest(new_materialization);
        new_publication = EncodePublicationReceipt(dto).digest;
      }
      const auto release_intent =
          FenceReleaseIntentUncachedLocked(apply_id, generation);
      std::string new_release_intent;
      if (release_intent.has_value()) {
        auto dto = release_intent->fence_release_intent;
        dto.scene_completion_digest = ContentDigest(new_publication);
        dto.fence_acceptance_digest = ContentDigest(new_acceptance);
        new_release_intent = EncodeFenceReleaseIntent(dto).digest;
      }
      const auto released = FenceReleasedUncachedLocked(apply_id, generation);
      std::string new_released;
      if (released.has_value()) {
        auto dto = released->fence_released;
        dto.fence_release_intent_digest = ContentDigest(new_release_intent);
        new_released = EncodeFenceReleasedRecord(dto).digest;
      }

      update_digest(
          "UPDATE manager_apply_intents SET intent_digest=? "
          "WHERE apply_id=? AND apply_generation=?",
          new_intent, apply_id, generation);
      if (scope.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_affected_scopes "
            "SET intent_digest=?,affected_scope_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_intent);
        update.Bind(2, new_scope);
        update.Bind(3, apply_id.value());
        update.Bind(4, generation);
        static_cast<void>(update.Step());
      }
      if (attempt.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_fence_attempts "
            "SET intent_digest=?,affected_scope_digest=?,"
            "fence_attempt_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_intent);
        update.Bind(2, new_scope);
        update.Bind(3, new_attempt);
        update.Bind(4, apply_id.value());
        update.Bind(5, generation);
        static_cast<void>(update.Step());
      }
      if (acceptance.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_fence_acceptances "
            "SET fence_attempt_digest=?,acceptance_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_attempt);
        update.Bind(2, new_acceptance);
        update.Bind(3, apply_id.value());
        update.Bind(4, generation);
        static_cast<void>(update.Step());
      }
      if (convergence.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_runtime_convergence_intents "
            "SET intent_digest=?,fence_acceptance_digest=?,"
            "runtime_convergence_intent_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_intent);
        update.Bind(2, new_acceptance);
        update.Bind(3, new_convergence);
        update.Bind(4, apply_id.value());
        update.Bind(5, generation);
        static_cast<void>(update.Step());
      }
      for (const auto &entry : staged_ready) {
        Statement update(
            database_,
            "UPDATE manager_apply_runtime_staged_ready_sets "
            "SET runtime_convergence_intent_digest=?,staged_ready_digest=? "
            "WHERE apply_id=? AND apply_generation=? "
            "AND staged_ready_generation=?");
        update.Bind(1, new_convergence);
        update.Bind(2, entry.second);
        update.Bind(3, apply_id.value());
        update.Bind(4, generation);
        update.Bind(5, entry.first);
        static_cast<void>(update.Step());
      }
      if (materialization.has_value()) {
        update_digest(
            "UPDATE manager_apply_private_materializations "
            "SET private_materialization_content_digest=? "
            "WHERE apply_id=? AND apply_generation=?",
            new_materialization, apply_id, generation);
      }
      if (publication.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_publication_receipts "
            "SET private_materialization_content_digest=?,"
            "publication_receipt_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_materialization);
        update.Bind(2, new_publication);
        update.Bind(3, apply_id.value());
        update.Bind(4, generation);
        static_cast<void>(update.Step());
      }
      if (release_intent.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_fence_release_intents "
            "SET scene_completion_digest=?,fence_acceptance_digest=?,"
            "fence_release_intent_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_publication);
        update.Bind(2, new_acceptance);
        update.Bind(3, new_release_intent);
        update.Bind(4, apply_id.value());
        update.Bind(5, generation);
        static_cast<void>(update.Step());
      }
      if (released.has_value()) {
        Statement update(
            database_,
            "UPDATE manager_apply_fence_released_records "
            "SET fence_release_intent_digest=?,fence_released_digest=? "
            "WHERE apply_id=? AND apply_generation=?");
        update.Bind(1, new_release_intent);
        update.Bind(2, new_released);
        update.Bind(3, apply_id.value());
        update.Bind(4, generation);
        static_cast<void>(update.Step());
      }

      const auto terminal = terminal_outcomes.find(key);
      if (terminal == terminal_outcomes.end()) {
        continue;
      }
      auto outcome = terminal->second;
      if (outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded) {
        outcome.fence_released_digest = ContentDigest(new_released);
        outcome.scene_completion_digest = ContentDigest(new_publication);
        outcome.publication_receipt_digest = ContentDigest(new_publication);
      } else {
        outcome.failure->intent_digest = ContentDigest(new_intent);
      }
      const auto encoded = EncodeTerminalOutcome(outcome);
      Statement insert(
          database_,
          "INSERT INTO manager_apply_terminal_outcomes ("
          "apply_id,apply_generation,fence_released_digest,"
          "scene_completion_digest,publication_receipt_digest,"
          "candidate_retained_bundle_id,candidate_graph_revision,"
          "candidate_scene_id,candidate_scene_revision_id,"
          "candidate_scene_content_hash,intent_digest,failure_phase,"
          "failure_error,effect_disposition,outcome_state,"
          "terminal_outcome_digest,effect_boundary,failure_external_text,"
          "failure_cause_external_text) "
          "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
      insert.Bind(1, apply_id.value());
      insert.Bind(2, generation);
      if (outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded) {
        const auto &candidate = *outcome.candidate_projection_revision;
        insert.Bind(3, outcome.fence_released_digest->value());
        insert.Bind(4, outcome.scene_completion_digest->value());
        insert.Bind(5, outcome.publication_receipt_digest->value());
        insert.Bind(6, candidate.retained_bundle_id.value());
        insert.Bind(7, candidate.graph_revision.value());
        insert.Bind(8, candidate.scene_revision.scene_id.value());
        insert.Bind(9, *encoded.candidate_scene_revision_id);
        insert.Bind(10, candidate.scene_revision.content_hash.value());
        insert.BindNull(17);
        insert.BindNull(18);
        insert.BindNull(19);
      } else {
        insert.Bind(11, outcome.failure->intent_digest.value());
        insert.Bind(12, ToString(outcome.failure->phase));
        insert.Bind(13, encoded.failure_error);
        insert.Bind(14, ToString(outcome.failure->effect_disposition));
        insert.Bind(17, ToString(outcome.failure->effect_boundary));
        if (encoded.failure_external_text.has_value()) {
          insert.Bind(18, *encoded.failure_external_text);
        } else {
          insert.BindNull(18);
        }
        if (encoded.failure_cause_external_text.has_value()) {
          insert.Bind(19, *encoded.failure_cause_external_text);
        } else {
          insert.BindNull(19);
        }
      }
      insert.Bind(15, encoded.state);
      insert.Bind(16, encoded.digest);
      static_cast<void>(insert.Step());
      Statement update(
          database_,
          "UPDATE manager_apply_failed_release SET terminal_outcome_digest=? "
          "WHERE apply_id=? AND apply_generation=?");
      update.Bind(1, encoded.digest);
      update.Bind(2, apply_id.value());
      update.Bind(3, generation);
      static_cast<void>(update.Step());
      if (acceptance.has_value()) {
        Statement acceptance_update(
            database_,
            "UPDATE manager_apply_failed_release "
            "SET fence_acceptance_digest=? "
            "WHERE apply_id=? AND apply_generation=? "
            "AND fence_acceptance_digest IS NOT NULL");
        acceptance_update.Bind(1, new_acceptance);
        acceptance_update.Bind(2, apply_id.value());
        acceptance_update.Bind(3, generation);
        static_cast<void>(acceptance_update.Step());
      }
    }
  }

  void InitializeOrValidateSchema() {
    std::lock_guard lock(mutex_);
    Transaction transaction(database_, "BEGIN EXCLUSIVE");
    const auto existing = ReadSchemaObjects(database_);
    if (existing.empty()) {
      if (ScalarInteger(database_, "PRAGMA application_id") != 0 ||
          ScalarInteger(database_, "PRAGMA user_version") != 0) {
        throw ManagerApplyJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
      }
      Exec(database_, detail::kEmbeddedManagerApplyJournalSchema);
      Statement metadata(
          database_,
          "INSERT INTO apply_journal_metadata ("
          "singleton,schema_id,schema_version,schema_artifact_digest,cell_id,"
          "maximum_apply_intents,maximum_fence_attempts,"
          "maximum_affected_scopes,maximum_fence_components,"
          "maximum_fence_domains,maximum_fence_bindings,"
          "maximum_fence_resources,maximum_runtime_convergence_intents,"
          "maximum_runtime_staged_ready_sets,"
          "maximum_private_materializations,"
          "maximum_publication_receipts,"
          "maximum_fence_release_intents,maximum_fence_released_records,"
          "maximum_terminal_outcomes,"
          "maximum_main_database_page_image_bytes"
          ") VALUES (1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
      metadata.Bind(1, kManagerApplyJournalSchemaId);
      metadata.Bind(2, kManagerApplyJournalSchemaVersion);
      metadata.Bind(3, content_identity::sha256_digest(
                           detail::kEmbeddedManagerApplyJournalSchema));
      metadata.Bind(4, cell_id_.value());
      metadata.Bind(5, static_cast<std::int64_t>(kMaximumManagerApplyIntents));
      metadata.Bind(
          6, static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts));
      metadata.Bind(
          7, static_cast<std::int64_t>(kMaximumManagerApplyAffectedScopes));
      metadata.Bind(
          8, static_cast<std::int64_t>(kMaximumManagerApplyFenceComponents));
      metadata.Bind(
          9, static_cast<std::int64_t>(kMaximumManagerApplyFenceDomains));
      metadata.Bind(
          10, static_cast<std::int64_t>(kMaximumManagerApplyFenceBindings));
      metadata.Bind(
          11, static_cast<std::int64_t>(kMaximumManagerApplyFenceResources));
      metadata.Bind(12, static_cast<std::int64_t>(kMaximumManagerApplyIntents));
      metadata.Bind(13,
                    static_cast<std::int64_t>(kMaximumRuntimeStagedReadySets));
      metadata.Bind(14, static_cast<std::int64_t>(
                            kMaximumManagerApplyPrivateMaterializations));
      metadata.Bind(15, static_cast<std::int64_t>(
                            kMaximumManagerApplyPublicationReceipts));
      metadata.Bind(16, static_cast<std::int64_t>(
                            kMaximumManagerApplyFenceReleaseIntents));
      metadata.Bind(17, static_cast<std::int64_t>(
                            kMaximumManagerApplyFenceReleasedRecords));
      metadata.Bind(
          18, static_cast<std::int64_t>(kMaximumManagerApplyTerminalOutcomes));
      metadata.Bind(19, kMaximumManagerApplyJournalDatabasePageImageBytes);
      static_cast<void>(metadata.Step());
    } else if (!existing.contains({"table", "apply_journal_metadata"})) {
      throw ManagerApplyJournalIntegrityError("apply_journal_metadata", core::ProblemKind::missing);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ManagerApplyJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    transaction.Commit();
  }

  void ValidateMetadataLocked() const {
    if (ScalarInteger(database_, "PRAGMA application_id") !=
        kManagerApplyJournalSqliteApplicationId) {
      throw ManagerApplyJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    if (const auto user_version = ScalarInteger(database_, "PRAGMA user_version");
        user_version != kManagerApplyJournalSchemaVersion) {
      auto problem = core::ProblemError::Problem(
          "sqlite.user_version", core::ProblemKind::version_unsupported);
      link::ExpectedLimitT limit;
      limit.limit = static_cast<std::uint64_t>(kManagerApplyJournalSchemaVersion);
      problem.expected.Set(std::move(limit));
      link::ActualNumberT actual;
      actual.value = static_cast<double>(user_version);
      problem.actual.Set(std::move(actual));
      throw ManagerApplyJournalIntegrityError(std::move(problem));
    }
    ValidateApplyJournalMetadata(database_, cell_id_);
  }

  // The records of one Apply generation, or null when none are held.
  ApplyRecords *HeldLocked(const ApplyId &apply_id,
                           const std::int64_t apply_generation) {
    const auto found = applies_.find({apply_id.value(), apply_generation});
    return found == applies_.end() ? nullptr : &found->second;
  }

  const ApplyRecords *HeldLocked(const ApplyId &apply_id,
                                 const std::int64_t apply_generation) const {
    const auto found = applies_.find({apply_id.value(), apply_generation});
    return found == applies_.end() ? nullptr : &found->second;
  }

  template <typename Predicate>
  std::size_t CountLocked(Predicate predicate) const {
    return static_cast<std::size_t>(
        std::count_if(applies_.begin(), applies_.end(),
                      [&](const auto &entry) { return predicate(entry.second); }));
  }

  // Removes every generation of one Apply and its request keys.
  void EraseApplyLocked(const std::uint64_t apply_id) {
    for (auto found = applies_.lower_bound(
             {apply_id, std::numeric_limits<std::int64_t>::min()});
         found != applies_.end() && found->first.first == apply_id;) {
      requests_.erase(found->second.status.intent.intent.request_context.request_key);
      file_bytes_ -= found->second.file_bytes;
      found = applies_.erase(found);
    }
  }

  // The file bytes a row of `record` bytes takes in this journal's tables.
  [[nodiscard]] std::uint64_t
  RowFileBytesLocked(const std::uint64_t record,
                     const std::uint64_t unique_indexes) const {
    return RowFileBytes(record, unique_indexes, page_size_);
  }

  // Makes room in the file's byte limit for `bytes` more before memory
  // accepts them (od212): deletes, one after the other, the Apply the
  // eviction rule chooses, until they fit or no Apply qualifies. Never the
  // Apply `writing`, which the caller is writing to. Returns the deletions,
  // which the caller posts ahead of its own write in one record.
  [[nodiscard]] std::vector<SqlWrite>
  MakeRoomLocked(const std::uint64_t bytes,
                 const std::optional<std::uint64_t> writing) {
    std::vector<SqlWrite> writes;
    while (file_bytes_ + bytes > file_byte_budget_) {
      const auto victim = EvictionVictimLocked(writing);
      if (!victim.has_value()) {
        break;
      }
      auto deletes = EvictionWrites(*victim);
      writes.insert(writes.end(), std::make_move_iterator(deletes.begin()),
                    std::make_move_iterator(deletes.end()));
      EraseApplyLocked(*victim);
    }
    return writes;
  }

  // Memory accepts a row of one held Apply: its file bytes change from
  // `before` to `after`; the write goes to the file after `writes`.
  // `on_committed` (optional) runs on the writer thread once the unit
  // committed.
  void AcceptRowLocked(ApplyRecords &held, const std::uint64_t before,
                       const std::uint64_t after, std::vector<SqlWrite> writes,
                       SqlWrite write,
                       std::function<void()> on_committed = {}) {
    held.file_bytes = held.file_bytes - before + after;
    file_bytes_ = file_bytes_ - before + after;
    writes.push_back(std::move(write));
    PostLocked(writes, std::move(on_committed));
  }

  // Posts one write unit while mutex_ is held, so the file order equals the
  // memory order. The writer counts a record it drops or cannot write.
  // Every change of the held records is posted here: it numbers the
  // inventory (ReadRevisedStatusInventory).
  void PostLocked(const std::vector<SqlWrite> &writes,
                  std::function<void()> on_committed = {}) {
    ++status_revision_;
    // Audit R2: the inventory changed (memory only, never waits).
    if (change_observer_) change_observer_();
    persistence::SqliteRecord record;
    for (const auto &write : writes) {
      record.Statement(write.sql);
      for (std::size_t index = 0U; index < write.values.size(); ++index) {
        const auto parameter = static_cast<int>(index + 1U);
        const auto &value = write.values[index];
        switch (value.kind) {
        case SqlValue::Kind::kNull:
          record.BindNull(parameter);
          break;
        case SqlValue::Kind::kInteger:
          record.Bind(parameter, value.integer);
          break;
        case SqlValue::Kind::kText:
          record.Bind(parameter, std::string_view(value.bytes));
          break;
        case SqlValue::Kind::kBlob:
          record.BindBlob(parameter, value.bytes);
          break;
        }
      }
      if (write.expected_changes.has_value()) {
        record.ExpectChanges(*write.expected_changes);
      }
    }
    if (on_committed) {
      record.OnCommitted(std::move(on_committed));
    }
    static_cast<void>(writer_->Post(slot_, std::move(record)));
  }

  void PostLocked(SqlWrite write) {
    std::vector<SqlWrite> writes;
    writes.push_back(std::move(write));
    PostLocked(writes);
  }

  std::optional<std::int64_t>
  GenerationHighWaterLocked(const ApplyId &apply_id) const {
    auto found = applies_.upper_bound(
        {apply_id.value(), std::numeric_limits<std::int64_t>::max()});
    if (found == applies_.begin() || (--found)->first.first != apply_id.value()) {
      return std::nullopt;
    }
    return found->first.second;
  }

  // Bound the journal by eviction instead of refusal. Choose, for the caller's
  // insert, the oldest Apply (all generations of one Apply ID, records of
  // every kind) that no owner can still read:
  //  - it is terminal and holds no fence: none was accepted, its release is
  //    recorded, or its failed-Apply release was acknowledged;
  //  - its Kernel admission claim is provably settled, because the Kernel
  //    settlement and owner-reconciliation readers look the held claim's
  //    Apply up here: an acknowledged failed release; a success followed by a
  //    later directly admitted Apply (the Kernel admits none while a
  //    successful Apply's claim is held); a known failure that never accepted
  //    a fence (its claim was refused or released with the terminal record);
  //    or any other failure followed by such a settled success (its fresh
  //    settlement settles every older held claim). A Composer-parented Apply
  //    is reconciled from its terminal state, so it is settled when it
  //    succeeded or failed known at acceptance, or was acknowledged;
  //  - it is not the newest, newest terminal, newest successful or newest
  //    published Apply (current-product, settlement-retry and replay
  //    readers), and if newer than the newest success it accepted no fence
  //    (a failed candidate the host may still run is looked up by Apply).
  // Returns none when every retained Apply is still needed. Never returns
  // `writing`, the Apply a byte-limit deletion makes room for (MakeRoomLocked).
  std::optional<std::uint64_t> EvictionVictimLocked(
      const std::optional<std::uint64_t> writing = std::nullopt) const {
    struct Row final {
      std::int64_t apply_id{};
      std::int64_t sequence{};
      bool terminal{}, succeeded{}, known_accepted{}, known_unfenced{};
      bool authoring{}, admitted{}, fence_held{}, acknowledged{};
      std::optional<std::int64_t> publication;
    };
    // Every Apply generation in accepted order, as the file's
    // ORDER BY accepted_sequence returned them.
    std::vector<const ApplyRecords *> accepted;
    accepted.reserve(applies_.size());
    for (const auto &entry : applies_) {
      accepted.push_back(&entry.second);
    }
    std::sort(accepted.begin(), accepted.end(), [](const auto *lhs, const auto *rhs) {
      return lhs->accepted_sequence < rhs->accepted_sequence;
    });
    std::vector<Row> rows;
    rows.reserve(kMaximumManagerApplyIntents);
    for (const auto *held : accepted) {
      const auto &status = held->status;
      const auto &terminal = status.terminal_outcome;
      const auto *failure = terminal && terminal->terminal_outcome.failure
                                ? &*terminal->terminal_outcome.failure
                                : nullptr;
      Row row;
      row.apply_id = static_cast<std::int64_t>(status.intent.intent.apply_id.value());
      row.sequence = held->accepted_sequence;
      row.terminal = terminal.has_value();
      row.succeeded = row.terminal && terminal->terminal_outcome.state ==
                                          ManagerApplyTerminalOutcomeState::kSucceeded;
      const bool known = failure != nullptr &&
                         failure->effect_disposition == ManagerApplyEffectDisposition::kKnown;
      row.known_accepted = known && failure->phase == ManagerApplyPhase::kAccepted;
      row.authoring = status.intent.intent.parent_authoring_claim.has_value();
      row.admitted = status.affected_scope.has_value() && !row.authoring;
      const bool fenced = status.fence_acceptance.has_value();
      row.acknowledged = held->failed_release && held->failed_release->acknowledged;
      row.fence_held = fenced && !status.fence_released && !row.acknowledged;
      row.known_unfenced = known && !fenced;
      if (status.publication_receipt)
        row.publication = static_cast<std::int64_t>(
            status.publication_receipt->publication.publication_receipt
                .publication_generation.value());
      rows.push_back(std::move(row));
    }
    if (rows.empty())
      return std::nullopt;

    std::int64_t newest_terminal = 0, newest_success = 0, latest_admitted = 0;
    std::int64_t newest_publication_sequence = 0, newest_publication = 0;
    for (const auto &row : rows) {
      if (row.terminal) newest_terminal = row.sequence;
      if (row.succeeded) newest_success = row.sequence;
      if (row.admitted) latest_admitted = row.sequence;
      if (row.publication && *row.publication > newest_publication) {
        newest_publication = *row.publication;
        newest_publication_sequence = row.sequence;
      }
    }
    // Rows are ordered by sequence: the nearest later success of each row.
    std::vector<std::int64_t> next_success(rows.size(), 0);
    for (std::size_t index = rows.size(); index-- > 1U;)
      next_success[index - 1U] =
          rows[index].succeeded ? rows[index].sequence : next_success[index];

    const auto evictable = [&](const Row &row, const std::int64_t later_success) {
      if (!row.terminal || row.fence_held ||
          row.sequence == rows.back().sequence ||
          row.sequence == newest_terminal || row.sequence == newest_success ||
          row.sequence == newest_publication_sequence)
        return false;
      if (row.sequence > newest_success && !row.known_unfenced)
        return false;
      if (row.acknowledged)
        return true;
      if (row.authoring)
        return row.succeeded || row.known_accepted;
      if (row.succeeded)
        return latest_admitted > row.sequence;
      if (row.known_unfenced)
        return true;
      return later_success != 0 && latest_admitted > later_success;
    };
    std::map<std::int64_t, bool> candidates;
    std::vector<std::int64_t> order;
    for (std::size_t index = 0U; index < rows.size(); ++index) {
      const auto [entry, inserted] =
          candidates.emplace(rows[index].apply_id, true);
      if (inserted)
        order.push_back(rows[index].apply_id);
      entry->second = entry->second &&
                      rows[index].apply_id != static_cast<std::int64_t>(
                                                  writing.value_or(0U)) &&
                      evictable(rows[index], next_success[index]);
    }
    const auto victim = std::find_if(order.begin(), order.end(),
                                     [&](const auto &id) { return candidates[id]; });
    if (victim == order.end())
      return std::nullopt;
    return static_cast<std::uint64_t>(*victim);
  }

  // The eviction's deletes, children first: every foreign key points at a
  // table deleted later.
  static std::vector<SqlWrite> EvictionWrites(const std::uint64_t victim) {
    std::vector<SqlWrite> writes;
    for (const auto &table : kApplyTables) {
      writes.push_back({"DELETE FROM " + std::string(table.name) + " WHERE apply_id=?",
                        {SqlInteger(static_cast<std::int64_t>(victim))},
                        std::nullopt});
    }
    return writes;
  }

  ManagerApplyIntentWriteResult
  EnsureIntentValueLocked(const ManagerApplyIntentDTO &intent) {
    const auto encoded = EncodeIntent(intent);
    if (intent.cell_id != cell_id_) {
      throw ManagerApplyJournalConflictError("cell_id", core::ProblemKind::mismatch);
    }

    if (const auto *existing =
            HeldLocked(intent.apply_id, encoded.apply_generation);
        existing != nullptr) {
      if (existing->status.intent.intent != intent ||
          existing->status.intent.intent_digest.value() !=
              encoded.intent_digest) {
        throw ManagerApplyJournalConflictError("apply_id", core::ProblemKind::mismatch);
      }
      return {existing->status.intent, false};
    }
    if (const auto existing_request =
            RequestLocked(intent.request_context.request_key);
        existing_request.has_value()) {
      throw ManagerApplyJournalConflictError("request_key", core::ProblemKind::duplicate);
    }

    const auto high_water = GenerationHighWaterLocked(intent.apply_id);
    if (high_water.has_value() &&
        *high_water == std::numeric_limits<std::int64_t>::max()) {
      throw ManagerApplyJournalLimitError("apply_generation", core::ProblemKind::too_large);
    }
    const auto expected_generation =
        high_water.has_value() ? *high_water + 1 : 1;
    if (encoded.apply_generation != expected_generation) {
      throw ManagerApplyJournalConflictError("apply_generation", core::ProblemKind::mismatch);
    }
    std::optional<std::uint64_t> victim;
    if (applies_.size() >= kMaximumManagerApplyIntents) {
      victim = EvictionVictimLocked();
      if (!victim.has_value()) {
        throw ManagerApplyJournalLimitError("accept_intent", core::ProblemKind::too_large);
      }
    }
    // The newest Apply is never evicted, so this stays strictly increasing
    // and equals the file's MAX(accepted_sequence)+1.
    const auto accepted_sequence = newest_accepted_sequence_ + 1;

    const auto &predecessor = intent.expected_active_projection_revision;
    const auto &prepared = intent.prepared_activation;
    const auto *attribution = intent.request_attribution.has_value()
                                  ? &*intent.request_attribution
                                  : nullptr;
    SqlWrite insert{
        "INSERT INTO manager_apply_intents ("
        "apply_id,apply_generation,request_key,"
        "source_label,predecessor_retained_bundle_id,"
        "predecessor_graph_revision,predecessor_scene_id,"
        "predecessor_scene_revision_id,predecessor_scene_content_hash,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "captured_input_digest,deployment_revision,"
        "program_binding_id,prepared_activation_id,"
        "prepared_activation_receipt_json,"
        "expected_admission_generation,parent_authoring_claim,"
        "intent_digest,scene_initialization,accepted_sequence,apply_kind,"
        "request_transport,request_assurance,request_principal_id,"
        "request_client_address"
        ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {
            SqlInteger(intent.apply_id),
            SqlInteger(encoded.apply_generation),
            SqlBlob(KeyBytes(intent.request_context.request_key)),
            SqlText(intent.request_context.source_label),
            SqlText(predecessor.retained_bundle_id.value()),
            SqlText(predecessor.graph_revision.value()),
            SqlText(predecessor.scene_revision.scene_id.value()),
            SqlInteger(encoded.predecessor_scene_revision_id),
            SqlText(predecessor.scene_revision.content_hash.value()),
            SqlText(intent.candidate_retained_bundle_id.value()),
            SqlText(intent.candidate_graph_revision.value()),
            SqlText(prepared.captured_input_digest.value()),
            SqlText(prepared.deployment_revision.value()),
            prepared.program_binding_id.has_value()
                ? SqlText(prepared.program_binding_id->value())
                : SqlNull(),
            SqlText(prepared.prepared_activation_id.value()),
            SqlText(prepared.canonical_receipt_json),
            encoded.expected_admission_generation.has_value()
                ? SqlInteger(*encoded.expected_admission_generation)
                : SqlNull(),
            encoded.parent_authoring_claim.has_value()
                ? SqlBlob(*encoded.parent_authoring_claim)
                : SqlNull(),
            SqlText(encoded.intent_digest),
            SqlText(ToString(intent.scene_initialization)),
            SqlInteger(accepted_sequence),
            intent.apply_kind.has_value()
                ? SqlText(ToString(*intent.apply_kind))
                : SqlNull(),
            attribution != nullptr ? SqlText(TransportText(attribution->transport))
                                   : SqlNull(),
            attribution != nullptr ? SqlText(AssuranceText(attribution->assurance))
                                   : SqlNull(),
            attribution != nullptr && attribution->principal_id.has_value()
                ? SqlText(*attribution->principal_id)
                : SqlNull(),
            attribution != nullptr && attribution->client_address.known()
                ? SqlBlob(ClientAddressBytes(attribution->client_address))
                : SqlNull(),
        },
        std::nullopt};
    ThrowIfValueTooBig(insert.values);
    if (encoded.expected_admission_generation.has_value() &&
        *encoded.expected_admission_generation >
            kMaximumStoredAdmissionGeneration) {
      throw ManagerApplyJournalConflictError("admission_generation", core::ProblemKind::mismatch);
    }
    const auto file_bytes = RowFileBytesLocked(
        ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_intents"));

    std::vector<SqlWrite> writes;
    if (victim.has_value()) {
      writes = EvictionWrites(*victim);
      EraseApplyLocked(*victim);
    }
    auto room = MakeRoomLocked(file_bytes, std::nullopt);
    writes.insert(writes.end(), std::make_move_iterator(room.begin()),
                  std::make_move_iterator(room.end()));
    if (file_bytes_ + file_bytes > file_byte_budget_) {
      // Every retained Apply is still needed, as at the count limit. The
      // deletions made so far stand.
      if (!writes.empty()) {
        PostLocked(writes);
      }
      throw ManagerApplyJournalLimitError("accept_intent", core::ProblemKind::too_large);
    }
    writes.push_back(std::move(insert));
    PersistedManagerApplyIntent record{intent,
                                       ContentDigest(encoded.intent_digest)};
    const ApplyKey key{intent.apply_id.value(), encoded.apply_generation};
    applies_.emplace(
        key, ApplyRecords{
                 PersistedManagerApplyStatus{
                     record, std::nullopt, std::nullopt, std::nullopt,
                     std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                     std::nullopt, std::nullopt, std::nullopt},
                 {},
                 std::nullopt,
                 std::nullopt,
                 std::nullopt,
                 accepted_sequence,
                 file_bytes});
    file_bytes_ += file_bytes;
    requests_.emplace(intent.request_context.request_key, key);
    newest_accepted_sequence_ = accepted_sequence;
    PostLocked(writes);
    return {record, true};
  }

  using VerifiedReadKey = std::tuple<ApplyId, std::int64_t, std::int64_t>;
  template <typename Record>
  using VerifiedRecordMap = std::map<VerifiedReadKey, std::optional<Record>>;
  using VerifiedReads = std::tuple<
      VerifiedRecordMap<PersistedManagerApplyIntent>,
      VerifiedRecordMap<PersistedManagerApplyAffectedScope>,
      VerifiedRecordMap<PersistedManagerApplyFenceAttempt>,
      VerifiedRecordMap<PersistedManagerApplyFenceAcceptance>,
      VerifiedRecordMap<PersistedManagerApplyRuntimeConvergenceIntent>,
      VerifiedRecordMap<PersistedManagerApplyRuntimeStagedReady>,
      VerifiedRecordMap<PersistedManagerApplyPrivateMaterialization>,
      VerifiedRecordMap<PersistedManagerApplyPublicationReceipt>,
      VerifiedRecordMap<PersistedManagerApplyFenceReleaseIntent>,
      VerifiedRecordMap<PersistedManagerApplyFenceReleased>,
      VerifiedRecordMap<PersistedManagerApplyTerminalOutcome>>;

  /// Installs the verified-record cache for the verification and load at
  /// open, called first in that transaction; a failed read discards it.
  class VerifiedReadScope final {
  public:
    explicit VerifiedReadScope(const Impl &impl) noexcept
        : impl_(impl), exceptions_(std::uncaught_exceptions()) {}
    ~VerifiedReadScope() {
      impl_.verified_reads_ = nullptr;
      if (std::uncaught_exceptions() != exceptions_) {
        impl_.change_gated_reads_.reset();
      }
    }
    VerifiedReadScope(const VerifiedReadScope &) = delete;
    VerifiedReadScope &operator=(const VerifiedReadScope &) = delete;

  private:
    const Impl &impl_;
    int exceptions_;
  };

  [[nodiscard]] VerifiedReadScope UseVerifiedReadsLocked() const {
    const auto data_version = ScalarInteger(database_, "PRAGMA data_version");
    const auto own_total_changes = sqlite3_total_changes64(database_);
    if (!change_gated_reads_.has_value() ||
        change_gated_reads_->data_version != data_version ||
        change_gated_reads_->own_total_changes != own_total_changes) {
      change_gated_reads_.emplace(
          ChangeGatedReads{data_version, own_total_changes, {}});
    }
    verified_reads_ = &change_gated_reads_->reads;
    return VerifiedReadScope(*this);
  }

  // The verification and load at open reuse records already verified; any
  // other call decodes afresh.
  template <typename Record, typename Reader>
  std::optional<Record> ReadVerifiedRecord(const VerifiedReadKey &key,
                                           Reader &&read) const {
    if (verified_reads_ == nullptr) {
      VerifiedReads reads;
      struct Reset final {
        VerifiedReads *&slot;
        ~Reset() { slot = nullptr; }
      } reset{verified_reads_};
      verified_reads_ = &reads;
      return ReadVerifiedRecord<Record>(key, std::forward<Reader>(read));
    }
    auto &records = std::get<VerifiedRecordMap<Record>>(*verified_reads_);
    if (const auto found = records.find(key); found != records.end()) {
      return found->second;
    }
    auto result = read();
    ++record_verifications_;
    records.emplace(key, result);
    return result;
  }

  std::optional<PersistedManagerApplyIntent>
  IntentLocked(const ApplyId &apply_id,
               const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyIntent>(
        {apply_id, apply_generation, 0}, [&] {
          return IntentUncachedLocked(apply_id, apply_generation);
        });
  }

  /// Compose one complete status view for exactly one Apply generation. Used by
  /// both the single-identity read and the bounded inventory read so the two
  /// surfaces cannot derive different membership.
  std::optional<PersistedManagerApplyStatus>
  StatusLocked(const ApplyId &apply_id,
               const std::int64_t apply_generation) const {
    auto intent = IntentLocked(apply_id, apply_generation);
    if (!intent.has_value()) {
      return std::nullopt;
    }
    return PersistedManagerApplyStatus{
        std::move(*intent),
        AffectedScopeLocked(apply_id, apply_generation),
        FenceAttemptLocked(apply_id, apply_generation),
        FenceAcceptanceLocked(apply_id, apply_generation),
        RuntimeConvergenceIntentLocked(apply_id, apply_generation),
        LatestRuntimeStagedReadyLocked(apply_id, apply_generation),
        PrivateMaterializationLocked(apply_id, apply_generation),
        PublicationReceiptLocked(apply_id, apply_generation),
        FenceReleaseIntentLocked(apply_id, apply_generation),
        FenceReleasedLocked(apply_id, apply_generation),
        TerminalOutcomeLocked(apply_id, apply_generation),
    };
  }

  std::optional<PersistedManagerApplyIntent>
  IntentUncachedLocked(const ApplyId &apply_id,
                       const std::int64_t apply_generation) const {
    Statement row(
        database_,
        "SELECT apply_id,apply_generation,request_key,"
        "source_label,predecessor_retained_bundle_id,"
        "predecessor_graph_revision,predecessor_scene_id,"
        "predecessor_scene_revision_id,predecessor_scene_content_hash,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "captured_input_digest,deployment_revision,"
        "program_binding_id,prepared_activation_id,"
        "prepared_activation_receipt_json,"
        "expected_admission_generation,parent_authoring_claim,"
        "intent_digest,scene_initialization,apply_kind,"
        "request_transport,request_assurance,request_principal_id,"
        "request_client_address "
        "FROM manager_apply_intents "
        "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto stored_apply_id = row.Integer(0);
    const auto stored_generation = row.Integer(1);
    const auto request_key = KeyFromBytes(row.Blob(2));
    const auto source_label = row.Text(3);
    const auto predecessor_retained_bundle_id = row.Text(4);
    const auto predecessor_graph_revision = row.Text(5);
    const auto predecessor_scene_id = row.Text(6);
    const auto predecessor_scene_revision_id = row.Integer(7);
    const auto predecessor_scene_content_hash = row.Text(8);
    const auto candidate_retained_bundle_id = row.Text(9);
    const auto candidate_graph_revision = row.Text(10);
    const auto captured_input_digest = row.Text(11);
    const auto deployment_revision = row.Text(12);
    const auto program_binding_id = row.OptionalText(13);
    const auto prepared_activation_id = row.Text(14);
    const auto prepared_activation_receipt_json = row.Text(15);
    std::optional<core::AdmissionGeneration> expected_admission_generation;
    if (!row.IsNull(16)) {
      const auto stored_admission_generation = row.Integer(16);
      if (stored_admission_generation <= 0) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents.admission_generation", core::ProblemKind::invalid_value);
      }
      expected_admission_generation.emplace(
          static_cast<std::uint64_t>(stored_admission_generation));
    }
    const auto parent_authoring_claim = row.OptionalBlob(17);
    const auto stored_digest = row.Text(18);
    const auto scene_initialization = row.Text(19);
    if (scene_initialization != "preserve" &&
        scene_initialization != "initialize") {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents.scene_initialization", core::ProblemKind::invalid_value);
    }
    std::optional<ManagerApplyKind> apply_kind;
    if (!row.IsNull(20)) {
      apply_kind = ParseManagerApplyKind(row.Text(20));
      if (!apply_kind.has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents.apply_kind", core::ProblemKind::invalid_value);
      }
    }
    // The schema's checks hold the shape (transport and assurance both or
    // neither, the principal iff authenticated, a 4- or 16-byte address).
    std::optional<core::RequestAttributionDTO> request_attribution;
    if (!row.IsNull(21)) {
      const auto transport = ParseTransportText(row.Text(21));
      const auto assurance = ParseAssuranceText(row.Text(22));
      if (!transport.has_value() || !assurance.has_value()) {
        throw ManagerApplyJournalIntegrityError(
            "manager_apply_intents.request_attribution",
            core::ProblemKind::invalid_value);
      }
      request_attribution.emplace();
      request_attribution->transport = *transport;
      request_attribution->assurance = *assurance;
      request_attribution->principal_id = row.OptionalText(23);
      if (const auto address = row.OptionalBlob(24); address.has_value()) {
        request_attribution->client_address = ClientAddressOfBytes(*address);
      }
      if (!RequestAttributionStorable(*request_attribution)) {
        throw ManagerApplyJournalIntegrityError(
            "manager_apply_intents.request_attribution",
            core::ProblemKind::invalid_value);
      }
    }
    if (row.Step()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents.apply_id", core::ProblemKind::duplicate);
    }
    if (stored_generation <= 0 || predecessor_scene_revision_id <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents.apply_generation", core::ProblemKind::invalid_value);
    }

    ManagerApplyIntentDTO intent{
        PublicRequestContextDTO{request_key, source_label},
        ApplyId(static_cast<std::uint64_t>(stored_apply_id)),
        ApplyGeneration(static_cast<std::uint64_t>(stored_generation)),
        cell_id_,
        ProjectionRevisionDTO{
            RetainedBundleId(predecessor_retained_bundle_id),
            GraphRevision(predecessor_graph_revision),
            SceneRevision{
                SceneId(predecessor_scene_id),
                static_cast<std::uint64_t>(predecessor_scene_revision_id),
                ContentDigest(predecessor_scene_content_hash),
            },
        },
        RetainedBundleId(candidate_retained_bundle_id),
        GraphRevision(candidate_graph_revision),
        ManagerApplyPreparedActivationDTO{
            ContentDigest(captured_input_digest),
            core::DeploymentRevision(deployment_revision),
            program_binding_id.has_value()
                ? std::optional(core::ProgramBindingId(*program_binding_id))
                : std::nullopt,
            ContentDigest(prepared_activation_id),
            prepared_activation_receipt_json,
        },
        expected_admission_generation,
        parent_authoring_claim.has_value()
            ? std::optional<core::CellAdmissionClaimDTO>(
                  DecodeParentAuthoringClaim(*parent_authoring_claim))
            : std::nullopt,
        scene_initialization == "initialize"
            ? ManagerSceneInitialization::kInitialize
            : ManagerSceneInitialization::kPreserve,
        apply_kind,
        std::move(request_attribution),
    };
    EncodedIntent encoded;
    try {
      encoded = EncodeIntent(intent);
    } catch (const core::ProblemError &error) {
      throw ManagerApplyJournalIntegrityError(
          core::ProblemError(error.problem())
              .Within("manager_apply_intents.request")
              .problem());
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents", core::ProblemKind::integrity_failed);
    }
    if (!StoredDigestHolds(encoded.intent_digest, stored_digest)) {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents.intent_digest", core::ProblemKind::mismatch);
    }
    return PersistedManagerApplyIntent{std::move(intent),
                                       ContentDigest(stored_digest)};
  }

  std::optional<PersistedManagerApplyIntent>
  RequestLocked(const RequestKey &request_key) const {
    const auto found = requests_.find(request_key);
    if (found == requests_.end()) {
      return std::nullopt;
    }
    return applies_.at(found->second).status.intent;
  }

  std::optional<PersistedManagerApplyAffectedScope>
  AffectedScopeLocked(const ApplyId &apply_id,
                      const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyAffectedScope>(
        {apply_id, apply_generation, 0}, [&] {
          return AffectedScopeUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyAffectedScope>
  AffectedScopeUncachedLocked(const ApplyId &apply_id,
                              const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT intent_digest,components_encoding,domains_encoding,"
                  "bindings_encoding,resources_encoding,busy_disposition,"
                  "affected_scope_digest,component_delta_encoding "
                  "FROM manager_apply_affected_scopes "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto intent_digest = row.Text(0);
    const auto components = row.Text(1);
    const auto domains = row.Text(2);
    const auto bindings = row.Text(3);
    const auto resources = row.Text(4);
    const auto busy_disposition = row.Text(5);
    const auto stored_digest = row.Text(6);
    const auto component_delta = row.Text(7);
    if (row.Step()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_affected_scopes.apply_id", core::ProblemKind::duplicate);
    }
    try {
      ManagerApplyAffectedScopeDTO affected_scope{
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          DecodeScope(components, domains, bindings, resources),
          DecodeBusyDisposition(busy_disposition),
          manyforge::deployment::DecodeApplyComponentDelta(component_delta),
      };
      const ContentDigest parent_digest(intent_digest);
      const auto encoded = EncodeAffectedScope(parent_digest, affected_scope);
      if (!StoredDigestHolds(encoded.digest, stored_digest)) {
        throw ManagerApplyJournalIntegrityError("manager_apply_affected_scopes.digest", core::ProblemKind::mismatch);
      }
      const auto parent = IntentLocked(apply_id, apply_generation);
      if (!parent.has_value() || parent->intent_digest != parent_digest) {
        throw ManagerApplyJournalIntegrityError("manager_apply_affected_scopes.intent_digest", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyAffectedScope{
          std::move(affected_scope),
          parent_digest,
          ContentDigest(stored_digest),
      };
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const core::ProblemError &error) {
      throw ManagerApplyJournalIntegrityError(
          core::ProblemError(error.problem())
              .Within("manager_apply_affected_scopes.request")
              .problem());
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_affected_scopes", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyFenceAttempt>
  FenceAttemptLocked(const ApplyId &apply_id,
                     const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyFenceAttempt>(
        {apply_id, apply_generation, 0},
        [&] { return FenceAttemptUncachedLocked(apply_id, apply_generation); });
  }

  std::optional<PersistedManagerApplyFenceAttempt>
  FenceAttemptUncachedLocked(const ApplyId &apply_id,
                             const std::int64_t apply_generation) const {
    Statement row(
        database_,
        "SELECT intent_digest,affected_scope_digest,request_key,"
        "source_label,components_encoding,"
        "domains_encoding,bindings_encoding,resources_encoding,"
        "busy_disposition,expected_retained_bundle_id,"
        "expected_graph_revision,expected_operation_resource_generation,"
        "expected_fence_generation,active_configurations_encoding,reason,"
        "fence_attempt_digest FROM manager_apply_fence_attempts "
        "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto intent_digest = row.Text(0);
    const auto affected_scope_digest = row.Text(1);
    const auto request_key = KeyFromBytes(row.Blob(2));
    const auto source_label = row.Text(3);
    const auto components = row.Text(4);
    const auto domains = row.Text(5);
    const auto bindings = row.Text(6);
    const auto resources = row.Text(7);
    const auto busy_disposition = row.Text(8);
    const auto retained_bundle = row.Text(9);
    const auto graph_revision = row.Text(10);
    const auto operation_generation = row.Integer(11);
    const auto fence_generation = row.Integer(12);
    const auto active_configurations = row.Text(13);
    const auto reason = row.Text(14);
    const auto stored_digest = row.Text(15);
    if (row.Step() || operation_generation < 0 || fence_generation < 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts", core::ProblemKind::integrity_failed);
    }
    try {
      const auto configurations =
          DecodeActiveConfigurations(active_configurations);
      ApplyConfigurationFenceIntentDTO intent{
          PublicRequestContextDTO{request_key, source_label},
          core::ApplyFenceOwnerDTO{
              apply_id,
              ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          },
          DecodeScope(components, domains, bindings, resources),
          DecodeBusyDisposition(busy_disposition),
          RetainedBundleId(retained_bundle),
          GraphRevision(graph_revision),
          static_cast<std::uint64_t>(operation_generation),
          ConfigurationFenceGeneration(
              static_cast<std::uint64_t>(fence_generation)),
          configurations,
          reason,
      };
      const ContentDigest parent_digest(intent_digest);
      const ContentDigest scope_digest(affected_scope_digest);
      const auto encoded =
          EncodeFenceAttempt(parent_digest, scope_digest, intent);
      if (!StoredDigestHolds(encoded.digest, stored_digest)) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.digest", core::ProblemKind::mismatch);
      }
      const auto parent = IntentLocked(apply_id, apply_generation);
      const auto affected_scope =
          AffectedScopeLocked(apply_id, apply_generation);
      if (!parent.has_value() || parent->intent_digest != parent_digest ||
          !affected_scope.has_value() ||
          affected_scope->affected_scope_digest != scope_digest ||
          affected_scope->affected_scope.scope != intent.scope ||
          affected_scope->affected_scope.busy_disposition !=
              intent.busy_disposition ||
          parent->intent.request_context != intent.owner_request_context ||
          parent->intent.expected_active_projection_revision
                  .retained_bundle_id != intent.expected_retained_bundle_id ||
          parent->intent.expected_active_projection_revision.graph_revision !=
              intent.expected_graph_revision) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts.intent_digest", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyFenceAttempt{
          std::move(intent),
          parent_digest,
          scope_digest,
          ContentDigest(stored_digest),
      };
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyFenceAcceptance>
  FenceAcceptanceLocked(const ApplyId &apply_id,
                        const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyFenceAcceptance>(
        {apply_id, apply_generation, 0}, [&] {
          return FenceAcceptanceUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyFenceAcceptance>
  FenceAcceptanceUncachedLocked(const ApplyId &apply_id,
                                const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT fence_attempt_digest,configuration_fence_id,"
                  "configuration_fence_generation,captured_components_encoding,"
                  "captured_domains_encoding,captured_bindings_encoding,"
                  "captured_resources_encoding,accepted_at_ns,replay_status,"
                  "acceptance_digest FROM manager_apply_fence_acceptances "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto attempt_digest = row.Text(0);
    const auto fence_id = row.Text(1);
    const auto fence_generation = row.Integer(2);
    const auto components = row.Text(3);
    const auto domains = row.Text(4);
    const auto bindings = row.Text(5);
    const auto resources = row.Text(6);
    const auto accepted_at_ns = row.Integer(7);
    const auto replay_status = row.Text(8);
    const auto stored_digest = row.Text(9);
    if (row.Step() || fence_generation <= 0 || accepted_at_ns < 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances", core::ProblemKind::integrity_failed);
    }
    try {
      core::RequestReplayStatusDTO status;
      if (replay_status == "accepted_new") {
        status = core::RequestReplayStatusDTO::kAcceptedNew;
      } else if (replay_status == "replayed_exact") {
        status = core::RequestReplayStatusDTO::kReplayedExact;
      } else {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances.status", core::ProblemKind::invalid_value);
      }
      ConfigurationFenceAcceptedDTO accepted{
          ConfigurationFenceId(fence_id),
          ConfigurationFenceGeneration(
              static_cast<std::uint64_t>(fence_generation)),
          DecodeScope(components, domains, bindings, resources),
          accepted_at_ns,
          status,
      };
      const ContentDigest parent_digest(attempt_digest);
      const auto encoded = EncodeFenceAcceptance(
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          parent_digest, accepted);
      if (!StoredDigestHolds(encoded.digest, stored_digest)) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances.digest", core::ProblemKind::mismatch);
      }
      const auto attempt = FenceAttemptLocked(apply_id, apply_generation);
      if (!attempt.has_value() ||
          attempt->fence_attempt_digest != parent_digest ||
          !accepted.matches(attempt->fence_intent)) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances.attempt_digest", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyFenceAcceptance{
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          parent_digest,
          std::move(accepted),
          ContentDigest(stored_digest),
      };
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyRuntimeConvergenceIntent>
  RuntimeConvergenceIntentLocked(const ApplyId &apply_id,
                                 const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyRuntimeConvergenceIntent>(
        {apply_id, apply_generation, 0}, [&] {
          return RuntimeConvergenceIntentUncachedLocked(apply_id,
                                                        apply_generation);
        });
  }

  std::optional<PersistedManagerApplyRuntimeConvergenceIntent>
  RuntimeConvergenceIntentUncachedLocked(
      const ApplyId &apply_id, const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT intent_digest,candidate_retained_bundle_id,"
                  "candidate_graph_revision,fence_acceptance_digest,"
                  "predecessor_publication_generation,"
                  "predecessor_public_pointer_digest,runtime_units_encoding,"
                  "runtime_convergence_intent_digest "
                  "FROM manager_apply_runtime_convergence_intents "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto intent_digest = row.Text(0);
    const auto candidate_bundle = row.Text(1);
    const auto candidate_graph = row.Text(2);
    const auto acceptance_digest = row.Text(3);
    const auto publication_generation = row.Integer(4);
    const auto public_pointer_digest = row.Text(5);
    const auto runtime_units = row.Text(6);
    const auto stored_digest = row.Text(7);
    if (row.Step() || publication_generation <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyRuntimeConvergenceIntentDTO intent{
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          RetainedBundleId(candidate_bundle),
          GraphRevision(candidate_graph),
          ContentDigest(acceptance_digest),
          core::ActiveBundlePublicationGeneration(
              static_cast<std::uint64_t>(publication_generation)),
          ContentDigest(public_pointer_digest),
          DecodeRuntimePlanRows(runtime_units),
      };
      const ContentDigest parent_digest(intent_digest);
      const auto encoded =
          EncodeRuntimeConvergenceIntent(parent_digest, intent);
      const auto parent = IntentLocked(apply_id, apply_generation);
      const auto acceptance = FenceAcceptanceLocked(apply_id, apply_generation);
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          !parent.has_value() ||
          parent->intent_digest != parent_digest ||
          parent->intent.candidate_retained_bundle_id !=
              intent.candidate_retained_bundle_id ||
          parent->intent.candidate_graph_revision !=
              intent.candidate_graph_revision ||
          !acceptance.has_value() ||
          acceptance->acceptance_digest != intent.fence_acceptance_digest) {
        throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyRuntimeConvergenceIntent{
          std::move(intent), parent_digest, ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyRuntimeStagedReady>
  RuntimeStagedReadyLocked(const ApplyId &apply_id,
                           const std::int64_t apply_generation,
                           const std::int64_t staged_ready_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyRuntimeStagedReady>(
        {apply_id, apply_generation, staged_ready_generation}, [&] {
          return RuntimeStagedReadyUncachedLocked(
              apply_id, apply_generation, staged_ready_generation);
        });
  }

  std::optional<PersistedManagerApplyRuntimeStagedReady>
  RuntimeStagedReadyUncachedLocked(
      const ApplyId &apply_id, const std::int64_t apply_generation,
      const std::int64_t staged_ready_generation) const {
    Statement row(database_,
                  "SELECT runtime_convergence_intent_digest,"
                  "predecessor_publication_generation,"
                  "predecessor_public_pointer_digest,evaluated_at_ns,"
                  "runtime_evidence_encoding,staged_ready_digest "
                  "FROM manager_apply_runtime_staged_ready_sets "
                  "WHERE apply_id=? AND apply_generation=? "
                  "AND staged_ready_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    row.Bind(3, staged_ready_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto convergence_digest = row.Text(0);
    const auto publication_generation = row.Integer(1);
    const auto public_pointer_digest = row.Text(2);
    const auto evaluated_at_ns = row.Integer(3);
    const auto runtime_evidence = row.Text(4);
    const auto stored_digest = row.Text(5);
    if (row.Step() || staged_ready_generation <= 0 ||
        publication_generation <= 0 || evaluated_at_ns <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyRuntimeStagedReadyDTO staged_ready{
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          static_cast<std::uint64_t>(staged_ready_generation),
          ContentDigest(convergence_digest),
          core::ActiveBundlePublicationGeneration(
              static_cast<std::uint64_t>(publication_generation)),
          ContentDigest(public_pointer_digest),
          static_cast<std::uint64_t>(evaluated_at_ns),
          DecodeRuntimeStagedReadyRows(runtime_evidence),
      };
      const auto encoded = EncodeRuntimeStagedReady(staged_ready);
      const auto intent =
          RuntimeConvergenceIntentLocked(apply_id, apply_generation);
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          !intent.has_value() ||
          intent->runtime_convergence_intent_digest !=
              staged_ready.runtime_convergence_intent_digest ||
          intent->runtime_convergence_intent
                  .predecessor_publication_generation !=
              staged_ready.predecessor_publication_generation ||
          intent->runtime_convergence_intent
                  .predecessor_public_pointer_digest !=
              staged_ready.predecessor_public_pointer_digest ||
          intent->runtime_convergence_intent.runtime_units.size() !=
              staged_ready.runtime_units.size()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.convergence_intent_digest", core::ProblemKind::mismatch);
      }
      for (std::size_t index = 0U; index < staged_ready.runtime_units.size();
           ++index) {
        const auto &plan =
            intent->runtime_convergence_intent.runtime_units[index];
        const auto &evidence = staged_ready.runtime_units[index];
        if (evidence.runtime_unit_id != plan.runtime_unit_id ||
            evidence.lifecycle_control != plan.lifecycle_control ||
            evidence.candidate_disposition != plan.candidate_disposition ||
            evidence.observed_product_identity != plan.product_identity ||
            evidence.observed_configuration_identity !=
                plan.configuration_identity ||
            evidence.observed_runtime_contract_offer_digest !=
                plan.runtime_contract_offer_digest ||
            evidence.ready_runtime_role_ids != plan.required_runtime_role_ids ||
            evidence.dependency_runtime_epochs.size() !=
                plan.dependency_runtime_unit_ids.size()) {
          throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::mismatch);
        }
        for (std::size_t dependency = 0U;
             dependency < evidence.dependency_runtime_epochs.size();
             ++dependency) {
          if (evidence.dependency_runtime_epochs[dependency].runtime_unit_id !=
              plan.dependency_runtime_unit_ids[dependency]) {
            throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.dependencies", core::ProblemKind::mismatch);
          }
        }
      }
      return PersistedManagerApplyRuntimeStagedReady{
          std::move(staged_ready), ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyRuntimeStagedReady>
  LatestRuntimeStagedReadyLocked(const ApplyId &apply_id,
                                 const std::int64_t apply_generation) const {
    Statement row(database_, "SELECT staged_ready_generation "
                             "FROM manager_apply_runtime_staged_ready_sets "
                             "WHERE apply_id=? AND apply_generation=? "
                             "ORDER BY staged_ready_generation DESC LIMIT 1");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto generation = row.Integer(0);
    if (generation <= 0 || row.Step()) {
      throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets.generation", core::ProblemKind::invalid_value);
    }
    return RuntimeStagedReadyLocked(apply_id, apply_generation, generation);
  }

  std::optional<PersistedManagerApplyPrivateMaterialization>
  PrivateMaterializationLocked(const ApplyId &apply_id,
                               const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyPrivateMaterialization>(
        {apply_id, apply_generation, 0}, [&] {
          return PrivateMaterializationUncachedLocked(apply_id,
                                                      apply_generation);
        });
  }

  std::optional<PersistedManagerApplyPrivateMaterialization>
  PrivateMaterializationUncachedLocked(
      const ApplyId &apply_id, const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT authoritative_scene_snapshot_digest,"
                  "candidate_retained_bundle_id,candidate_graph_revision,"
                  "candidate_scene_id,candidate_scene_revision_id,"
                  "candidate_scene_content_hash,"
                  "retained_bundle_canonical_content_digest,"
                  "retained_bundle_canonical_byte_size,"
                  "private_materialization_content_digest "
                  "FROM manager_apply_private_materializations "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto snapshot_digest = row.Text(0);
    const auto candidate_bundle = row.Text(1);
    const auto candidate_graph = row.Text(2);
    const auto candidate_scene_id = row.Text(3);
    const auto candidate_scene_revision = row.Integer(4);
    const auto candidate_scene_digest = row.Text(5);
    const auto canonical_digest = row.Text(6);
    const auto canonical_size = row.Integer(7);
    const auto stored_digest = row.Text(8);
    if (row.Step() || apply_generation <= 0 ||
        candidate_scene_revision <= 0 || canonical_size <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_private_materializations", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyPrivateMaterializationDTO materialization{
          ContentDigest(snapshot_digest),
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          ProjectionRevisionDTO{
              RetainedBundleId(candidate_bundle),
              GraphRevision(candidate_graph),
              SceneRevision{
                  SceneId(candidate_scene_id),
                  static_cast<std::uint64_t>(candidate_scene_revision),
                  ContentDigest(candidate_scene_digest),
              },
          },
          ContentDigest(canonical_digest),
          static_cast<std::uint64_t>(canonical_size),
      };
      const auto encoded = EncodePrivateMaterialization(materialization);
      const auto intent = IntentLocked(apply_id, apply_generation);
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          !intent.has_value() ||
          materialization.authoritative_scene_snapshot_digest !=
              materialization.candidate_projection_revision.scene_revision
                  .content_hash ||
          intent->intent.candidate_retained_bundle_id !=
              materialization.candidate_projection_revision
                  .retained_bundle_id ||
          intent->intent.candidate_graph_revision !=
              materialization.candidate_projection_revision.graph_revision) {
        throw ManagerApplyJournalIntegrityError("manager_apply_private_materializations", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyPrivateMaterialization{
          std::move(materialization), ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_private_materializations", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyPublicationReceipt>
  PublicationReceiptLocked(const ApplyId &apply_id,
                           const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyPublicationReceipt>(
        {apply_id, apply_generation, 0}, [&] {
          return PublicationReceiptUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyPublicationReceipt>
  PublicationReceiptUncachedLocked(const ApplyId &apply_id,
                                   const std::int64_t apply_generation) const {
    Statement row(
        database_,
        "SELECT candidate_retained_bundle_id,"
        "candidate_graph_revision,candidate_scene_id,"
        "candidate_scene_revision_id,candidate_scene_content_hash,"
        "expected_previous_publication_generation,"
        "private_materialization_content_digest,publication_generation,"
        "durable_public_pointer_content_digest,publication_receipt_digest "
        "FROM manager_apply_publication_receipts "
        "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto candidate_bundle = row.Text(0);
    const auto candidate_graph = row.Text(1);
    const auto candidate_scene_id = row.Text(2);
    const auto candidate_scene_revision = row.Integer(3);
    const auto candidate_scene_digest = row.Text(4);
    const auto previous_generation = row.Integer(5);
    const auto materialization_digest = row.Text(6);
    const auto publication_generation = row.Integer(7);
    const auto public_pointer_digest = row.Text(8);
    const auto stored_digest = row.Text(9);
    if (row.Step() || apply_generation <= 0 ||
        candidate_scene_revision <= 0 || previous_generation <= 0 ||
        previous_generation == std::numeric_limits<std::int64_t>::max() ||
        publication_generation <= 0 ||
        publication_generation != previous_generation + 1) {
      throw ManagerApplyJournalIntegrityError("manager_apply_publication_receipts", core::ProblemKind::integrity_failed);
    }
    try {
      const ProjectionRevisionDTO candidate{
          RetainedBundleId(candidate_bundle),
          GraphRevision(candidate_graph),
          SceneRevision{
              SceneId(candidate_scene_id),
              static_cast<std::uint64_t>(candidate_scene_revision),
              ContentDigest(candidate_scene_digest),
          },
      };
      ManagerApplyPublicationReceiptDTO publication{
          ContentDigest(materialization_digest),
          ActiveBundlePublicationReceiptDTO{
              ActiveBundlePublicationRequestDTO{
                  NamedApplyPublicationTransactionDTO{
                      apply_id,
                      ApplyGeneration(
                          static_cast<std::uint64_t>(apply_generation)),
                  },
                  candidate,
                  candidate.retained_bundle_id,
                  candidate.graph_revision,
                  ActiveBundlePublicationGeneration(
                      static_cast<std::uint64_t>(previous_generation)),
                  ContentDigest(materialization_digest),
              },
              ActiveBundlePublicationGeneration(
                  static_cast<std::uint64_t>(publication_generation)),
              ContentDigest(public_pointer_digest),
          },
      };
      const auto encoded = EncodePublicationReceipt(publication);
      const auto materialization =
          PrivateMaterializationLocked(apply_id, apply_generation);
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          !materialization.has_value() ||
          materialization->private_materialization_content_digest !=
              publication.private_materialization_content_digest) {
        throw ManagerApplyJournalIntegrityError("manager_apply_publication_receipts", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyPublicationReceipt{
          std::move(publication), ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_publication_receipts", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyFenceReleaseIntent>
  FenceReleaseIntentLocked(const ApplyId &apply_id,
                           const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyFenceReleaseIntent>(
        {apply_id, apply_generation, 0}, [&] {
          return FenceReleaseIntentUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyFenceReleaseIntent>
  FenceReleaseIntentUncachedLocked(const ApplyId &apply_id,
                                   const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT scene_completion_digest,fence_acceptance_digest,"
                  "release_request_encoding,fence_release_intent_digest "
                  "FROM manager_apply_fence_release_intents "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto scene_completion_digest = row.Text(0);
    const auto fence_acceptance_digest = row.Text(1);
    const auto request_encoding = row.Text(2);
    const auto stored_digest = row.Text(3);
    if (row.Step() || apply_generation <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyFenceReleaseIntentDTO intent{
          ContentDigest(scene_completion_digest),
          ContentDigest(fence_acceptance_digest),
          DecodeFenceReleaseRequest(request_encoding),
      };
      const auto encoded = EncodeFenceReleaseIntent(intent);
      const auto &evidence = intent.release_request.reconciliation_evidence;
      const auto acceptance = FenceAcceptanceLocked(apply_id, apply_generation);
      const auto publication =
          PublicationReceiptLocked(apply_id, apply_generation);
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          evidence.owner_transaction.apply_id != apply_id ||
          evidence.owner_transaction.apply_generation.value() !=
              static_cast<std::uint64_t>(apply_generation) ||
          !publication.has_value() ||
          publication->publication_receipt_digest !=
              intent.scene_completion_digest ||
          !acceptance.has_value() ||
          acceptance->acceptance_digest != intent.fence_acceptance_digest ||
          acceptance->accepted_fence.configuration_fence_id !=
              evidence.configuration_fence_id ||
          acceptance->accepted_fence.configuration_fence_generation !=
              evidence.configuration_fence_generation ||
          acceptance->accepted_fence.captured_scope !=
              evidence.reconciled_scope ||
          publication->publication.publication_receipt.request
                  .candidate_projection_revision !=
              evidence.active_projection_revision ||
          publication->publication.publication_receipt.publication_generation !=
              evidence.active_publication_generation ||
          publication->publication.publication_receipt
                  .durable_public_pointer_content_digest !=
              evidence.active_public_pointer_digest) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyFenceReleaseIntent{
          std::move(intent), ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyFenceReleased>
  FenceReleasedLocked(const ApplyId &apply_id,
                      const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyFenceReleased>(
        {apply_id, apply_generation, 0}, [&] {
          return FenceReleasedUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyFenceReleased>
  FenceReleasedUncachedLocked(const ApplyId &apply_id,
                              const std::int64_t apply_generation) const {
    Statement row(database_, "SELECT fence_release_intent_digest,"
                             "released_fence_encoding,fence_released_digest "
                             "FROM manager_apply_fence_released_records "
                             "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto release_intent_digest = row.Text(0);
    const auto released_encoding = row.Text(1);
    const auto stored_digest = row.Text(2);
    if (row.Step() || apply_generation <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyFenceReleasedDTO released{
          ContentDigest(release_intent_digest),
          DecodeFenceReleased(released_encoding),
      };
      const auto encoded = EncodeFenceReleasedRecord(released);
      const auto intent = FenceReleaseIntentLocked(apply_id, apply_generation);
      const auto &owner = released.released_fence.request
                              .reconciliation_evidence.owner_transaction;
      if (!StoredDigestHolds(encoded.digest, stored_digest) ||
          owner.apply_generation.value() !=
              static_cast<std::uint64_t>(apply_generation) ||
          !intent.has_value() ||
          intent->fence_release_intent_digest !=
              released.fence_release_intent_digest ||
          intent->fence_release_intent.release_request !=
              released.released_fence.request) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records.intent_digest", core::ProblemKind::mismatch);
      }
      return PersistedManagerApplyFenceReleased{std::move(released),
                                                ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedManagerApplyTerminalOutcome>
  TerminalOutcomeLocked(const ApplyId &apply_id,
                        const std::int64_t apply_generation) const {
    return ReadVerifiedRecord<PersistedManagerApplyTerminalOutcome>(
        {apply_id, apply_generation, 0}, [&] {
          return TerminalOutcomeUncachedLocked(apply_id, apply_generation);
        });
  }

  std::optional<PersistedManagerApplyTerminalOutcome>
  TerminalOutcomeUncachedLocked(const ApplyId &apply_id,
                                const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT fence_released_digest,scene_completion_digest,"
                  "publication_receipt_digest,candidate_retained_bundle_id,"
                  "candidate_graph_revision,candidate_scene_id,"
                  "candidate_scene_revision_id,candidate_scene_content_hash,"
                  "intent_digest,failure_phase,failure_error,"
                  "effect_disposition,outcome_state,terminal_outcome_digest,"
                  "effect_boundary,failure_external_text,"
                  "failure_cause_external_text "
                  "FROM manager_apply_terminal_outcomes "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto state = row.Text(12);
    const auto stored_digest = row.Text(13);
    const auto stored_external_text = row.OptionalText(15);
    const auto stored_cause_external_text = row.OptionalText(16);
    if (apply_generation <= 0) {
      throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::integrity_failed);
    }
    try {
      ManagerApplyTerminalOutcomeDTO outcome{
          apply_id,
          ApplyGeneration(static_cast<std::uint64_t>(apply_generation)),
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          ParseTerminalOutcomeState(state),
          std::nullopt,
      };
      if (outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded) {
        const auto candidate_scene_revision = row.Integer(6);
        if (candidate_scene_revision <= 0) {
          throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.candidate_scene_revision_id", core::ProblemKind::out_of_range);
        }
        outcome.candidate_projection_revision = ProjectionRevisionDTO{
            RetainedBundleId(row.Text(3)),
            GraphRevision(row.Text(4)),
            SceneRevision{
                SceneId(row.Text(5)),
                static_cast<std::uint64_t>(candidate_scene_revision),
                ContentDigest(row.Text(7)),
            },
        };
        outcome.publication_receipt_digest = ContentDigest(row.Text(2));
        outcome.scene_completion_digest = ContentDigest(row.Text(1));
        outcome.fence_released_digest = ContentDigest(row.Text(0));
      } else {
        const auto disposition = ParseEffectDisposition(row.Text(11));
        const auto required_disposition =
            outcome.state == ManagerApplyTerminalOutcomeState::kFailed
                ? ManagerApplyEffectDisposition::kKnown
                : ManagerApplyEffectDisposition::kUnknown;
        if (disposition != required_disposition) {
          throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.effect_disposition", core::ProblemKind::mismatch);
        }
        outcome.failure = ManagerApplyFailureEvidenceDTO{
            ContentDigest(row.Text(8)),
            ParseManagerApplyPhase(row.Text(9)),
            core::ErrorFromCanonicalValue(
                content_identity::parse_canonical_json(row.Text(10))),
            disposition,
            ParseEffectBoundary(row.Text(14)),
        };
      }
      // The outside texts' bytes go back into the canonical error's text
      // tables (their `cut` and History id are kept there): a stored text
      // needs its table, a table needs its stored text.
      if (outcome.failure.has_value()) {
        auto &error = outcome.failure->error;
        const auto restore = [](std::unique_ptr<core::ExternalText> &text,
                                const std::optional<std::string> &bytes,
                                const std::string_view path) {
          if ((text != nullptr) != bytes.has_value()) {
            throw ManagerApplyJournalIntegrityError(
                std::string(path), core::ProblemKind::mismatch);
          }
          if (text != nullptr) {
            if (!text->text.empty()) {
              throw ManagerApplyJournalIntegrityError(
                  "manager_apply_terminal_outcomes.failure_error",
                  core::ProblemKind::not_canonical);
            }
            text->text = *bytes;
          }
        };
        restore(error.external_text, stored_external_text,
                "manager_apply_terminal_outcomes.failure_external_text");
        if (error.cause != nullptr) {
          restore(error.cause->external_text, stored_cause_external_text,
                  "manager_apply_terminal_outcomes.failure_cause_external_text");
        } else if (stored_cause_external_text.has_value()) {
          throw ManagerApplyJournalIntegrityError(
              "manager_apply_terminal_outcomes.failure_cause_external_text",
              core::ProblemKind::mismatch);
        }
      } else if (stored_external_text.has_value() ||
                 stored_cause_external_text.has_value()) {
        throw ManagerApplyJournalIntegrityError(
            "manager_apply_terminal_outcomes.failure_external_text",
            core::ProblemKind::mismatch);
      }
      const auto encoded = EncodeTerminalOutcome(outcome);
      RequireStoredDigest(encoded.digest, stored_digest,
                          "manager_apply_terminal_outcomes.terminal_outcome_digest");
      if (outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded) {
        const auto released = FenceReleasedLocked(apply_id, apply_generation);
        const auto publication =
            PublicationReceiptLocked(apply_id, apply_generation);
        if (!released.has_value() ||
            released->fence_released_digest != outcome.fence_released_digest ||
            !publication.has_value() ||
            publication->publication_receipt_digest !=
                outcome.scene_completion_digest ||
            publication->publication.publication_receipt.request
                    .candidate_projection_revision !=
                outcome.candidate_projection_revision ||
            publication->publication_receipt_digest !=
                outcome.publication_receipt_digest) {
          throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::mismatch);
        }
      } else {
        const auto intent = IntentLocked(apply_id, apply_generation);
        if (!intent.has_value() ||
            intent->intent_digest != outcome.failure->intent_digest) {
          throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes.failure.intent_digest", core::ProblemKind::mismatch);
        }
      }
      if (row.Step()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::duplicate);
      }
      return PersistedManagerApplyTerminalOutcome{std::move(outcome),
                                                  ContentDigest(stored_digest)};
    } catch (const ManagerApplyJournalIntegrityError &) {
      throw;
    } catch (const std::exception &) {
      throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::invalid_value);
    }
  }

  std::optional<PersistedFailedApplyRelease>
  FailedApplyReleaseLocked(const ApplyId &apply_id,
                           const std::int64_t apply_generation) const {
    Statement row(database_,
                  "SELECT terminal_outcome_digest,fence_acceptance_digest,"
                  "acknowledgement_request_key,acknowledgement_source_label,"
                  "release_request_encoding,released_fence_encoding,acknowledged "
                  "FROM manager_apply_failed_release "
                  "WHERE apply_id=? AND apply_generation=?");
    row.Bind(1, apply_id.value());
    row.Bind(2, apply_generation);
    if (!row.Step()) return std::nullopt;
    const auto terminal_digest = row.Text(0);
    const auto acceptance_digest = row.OptionalText(1);
    const auto acknowledgement_request_key = KeyFromBytes(row.Blob(2));
    const auto acknowledgement_source_label = row.Text(3);
    ValidateBoundedText(acknowledgement_source_label, kMaximumManagerApplySourceLabelBytes,
                        "acknowledgement_source_label");
    const auto request_encoding = row.OptionalText(4);
    std::optional<ConfigurationFenceReleaseDTO> request;
    if (request_encoding) request = DecodeFenceReleaseRequest(*request_encoding);
    const auto released_encoding = row.OptionalText(5);
    const auto acknowledged = row.Integer(6);
    if (row.Step() || apply_generation <= 0 || acknowledged < 0 || acknowledged > 1 ||
        (released_encoding && !request) ||
        (acknowledged == 1 && !released_encoding && request))
      throw ManagerApplyJournalIntegrityError("manager_apply_failed_release", core::ProblemKind::integrity_failed);
    const auto status = StatusLocked(apply_id, apply_generation);
    if (!status || !IsFailedTerminal(*status) ||
        status->terminal_outcome->terminal_outcome_digest.value() != terminal_digest ||
        (acceptance_digest && (!status->fence_acceptance ||
                               status->fence_acceptance->acceptance_digest.value() != *acceptance_digest)))
      throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.owner_evidence", core::ProblemKind::missing);
    if (request) {
      const auto &evidence = request->reconciliation_evidence;
      const auto &intent = status->intent.intent;
      const auto &predecessor = intent.expected_active_projection_revision;
      const auto &active = evidence.active_projection_revision;
      // The release names the fence New found by its attempt when no acceptance is recorded.
      const bool fence_named =
          status->fence_acceptance
              ? evidence.configuration_fence_id == status->fence_acceptance->accepted_fence.configuration_fence_id &&
                    evidence.configuration_fence_generation ==
                        status->fence_acceptance->accepted_fence.configuration_fence_generation &&
                    evidence.reconciled_scope == status->fence_acceptance->accepted_fence.captured_scope
              : status->fence_attempt && evidence.reconciled_scope == status->fence_attempt->fence_intent.scope;
      // After a publication receipt the active Deployment may be the published candidate.
      const bool names_predecessor = active.retained_bundle_id == predecessor.retained_bundle_id &&
                                     active.graph_revision == predecessor.graph_revision;
      const bool names_candidate = status->publication_receipt &&
                                   active.retained_bundle_id == intent.candidate_retained_bundle_id &&
                                   active.graph_revision == intent.candidate_graph_revision;
      if (evidence.owner_transaction.apply_id != apply_id ||
          evidence.owner_transaction.apply_generation.value() != static_cast<std::uint64_t>(apply_generation) ||
          !fence_named || !(names_predecessor || names_candidate) ||
          active.scene_revision.scene_id != predecessor.scene_revision.scene_id)
        throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.held_predecessor", core::ProblemKind::missing);
    }
    std::optional<ConfigurationFenceReleasedDTO> released;
    if (released_encoding) {
      released = DecodeFenceReleased(*released_encoding);
      if (released->request != *request)
        throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.receipt", core::ProblemKind::mismatch);
    }
    return PersistedFailedApplyRelease{
        ContentDigest(terminal_digest),
        acceptance_digest ? std::optional(ContentDigest(*acceptance_digest)) : std::nullopt,
        acknowledgement_request_key,
        acknowledgement_source_label, request,
        std::move(released), acknowledged == 1};
  }

  std::optional<PersistedManagerApplyStatus>
  StatusWithFailedReleaseLocked(const ApplyId &apply_id,
                                const std::int64_t generation) const {
    const auto status = StatusLocked(apply_id, generation);
    if (status)
      static_cast<void>(FailedApplyReleaseLocked(apply_id, generation));
    return status;
  }

  // Fills memory from a file that already holds records (a reopen), through
  // the verified readers above. Runs once, at open.
  void LoadLocked() {
    Statement rows(database_,
                   "SELECT apply_id,apply_generation,accepted_sequence "
                   "FROM manager_apply_intents ORDER BY apply_id,apply_generation");
    while (rows.Step()) {
      const ApplyId apply_id(static_cast<std::uint64_t>(rows.Integer(0)));
      const auto generation = rows.Integer(1);
      ApplyRecords held{*StatusLocked(apply_id, generation), {}, std::nullopt,
                        std::nullopt, std::nullopt, rows.Integer(2), 0U};
      Statement staged(database_,
                       "SELECT staged_ready_generation "
                       "FROM manager_apply_runtime_staged_ready_sets "
                       "WHERE apply_id=? AND apply_generation=?");
      staged.Bind(1, static_cast<std::int64_t>(apply_id.value()));
      staged.Bind(2, generation);
      while (staged.Step()) {
        const auto staged_generation = staged.Integer(0);
        held.staged_ready.emplace(
            staged_generation,
            *RuntimeStagedReadyLocked(apply_id, generation, staged_generation));
      }
      if (auto release = FailedApplyReleaseLocked(apply_id, generation)) {
        if (release->request) {
          held.release_request_encoding =
              EncodeFenceReleaseRequest(*release->request);
        }
        if (release->released) {
          held.released_fence_encoding = EncodeFenceReleased(*release->released);
        }
        held.failed_release = std::move(release);
      }
      newest_accepted_sequence_ =
          std::max(newest_accepted_sequence_, held.accepted_sequence);
      const ApplyKey key{apply_id.value(), generation};
      requests_.emplace(held.status.intent.intent.request_context.request_key,
                        key);
      applies_.emplace(key, std::move(held));
    }
    // The file bytes of every row, sized as the write that made it sized it.
    for (const auto &table : kApplyTables) {
      Statement stored(database_, "SELECT * FROM " + std::string(table.name));
      while (stored.Step()) {
        std::vector<SqlValue> columns;
        for (int column = 0; column < stored.Columns(); ++column) {
          switch (stored.Type(column)) {
          case SQLITE_INTEGER:
            columns.push_back(SqlInteger(stored.Integer(column)));
            break;
          case SQLITE_TEXT:
            columns.push_back(SqlText(stored.Text(column)));
            break;
          case SQLITE_BLOB:
            columns.push_back(SqlBlob(stored.Blob(column)));
            break;
          default:
            columns.push_back(SqlNull());
            break;
          }
        }
        auto &held = applies_.at(
            {static_cast<std::uint64_t>(columns[0].integer), columns[1].integer});
        const auto bytes = RowFileBytesLocked(ThrowIfRecordTooBig(columns),
                                              table.unique_indexes);
        held.file_bytes += bytes;
        file_bytes_ += bytes;
      }
    }
  }

  // The checks a failed-release row passed when read back: it names its
  // failed terminal, its fence evidence and its held predecessor.
  void CheckFailedReleaseLocked(const ApplyId &apply_id,
                                const std::int64_t apply_generation,
                                const PersistedFailedApplyRelease &release) const {
    const auto *held = HeldLocked(apply_id, apply_generation);
    const auto *status = held == nullptr ? nullptr : &held->status;
    if (status == nullptr || !IsFailedTerminal(*status) ||
        status->terminal_outcome->terminal_outcome_digest !=
            release.terminal_outcome_digest ||
        (release.fence_acceptance_digest &&
         (!status->fence_acceptance ||
          status->fence_acceptance->acceptance_digest !=
              *release.fence_acceptance_digest)))
      throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.owner_evidence", core::ProblemKind::missing);
    if (release.request) {
      const auto &evidence = release.request->reconciliation_evidence;
      const auto &intent = status->intent.intent;
      const auto &predecessor = intent.expected_active_projection_revision;
      const auto &active = evidence.active_projection_revision;
      // The release names the fence New found by its attempt when no acceptance is recorded.
      const bool fence_named =
          status->fence_acceptance
              ? evidence.configuration_fence_id == status->fence_acceptance->accepted_fence.configuration_fence_id &&
                    evidence.configuration_fence_generation ==
                        status->fence_acceptance->accepted_fence.configuration_fence_generation &&
                    evidence.reconciled_scope == status->fence_acceptance->accepted_fence.captured_scope
              : status->fence_attempt && evidence.reconciled_scope == status->fence_attempt->fence_intent.scope;
      // After a publication receipt the active Deployment may be the published candidate.
      const bool names_predecessor = active.retained_bundle_id == predecessor.retained_bundle_id &&
                                     active.graph_revision == predecessor.graph_revision;
      const bool names_candidate = status->publication_receipt &&
                                   active.retained_bundle_id == intent.candidate_retained_bundle_id &&
                                   active.graph_revision == intent.candidate_graph_revision;
      if (evidence.owner_transaction.apply_id != apply_id ||
          evidence.owner_transaction.apply_generation.value() != static_cast<std::uint64_t>(apply_generation) ||
          !fence_named || !(names_predecessor || names_candidate) ||
          active.scene_revision.scene_id != predecessor.scene_revision.scene_id)
        throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.held_predecessor", core::ProblemKind::missing);
    }
    if (release.released && release.released->request != *release.request)
      throw ManagerApplyJournalIntegrityError("manager_apply_failed_release.receipt", core::ProblemKind::mismatch);
  }

  // The failed-release record, checked as every read of the row checked it.
  std::optional<PersistedFailedApplyRelease>
  HeldFailedReleaseLocked(const ApplyId &apply_id,
                          const std::int64_t apply_generation) const {
    const auto *held = HeldLocked(apply_id, apply_generation);
    if (held == nullptr || !held->failed_release) {
      return std::nullopt;
    }
    CheckFailedReleaseLocked(apply_id, apply_generation, *held->failed_release);
    return held->failed_release;
  }

  // The full failed-release row a write leaves behind, in column order.
  static std::vector<SqlValue>
  FailedReleaseColumns(const ApplyKey &key,
                       const PersistedFailedApplyRelease &release,
                       const std::optional<std::string> &request_encoding,
                       const std::optional<std::string> &released_encoding) {
    return {
        SqlInteger(static_cast<std::int64_t>(key.first)),
        SqlInteger(key.second),
        SqlText(release.terminal_outcome_digest.value()),
        release.fence_acceptance_digest
            ? SqlText(release.fence_acceptance_digest->value())
            : SqlNull(),
        SqlBlob(KeyBytes(release.acknowledgement_request_key)),
        SqlText(release.acknowledgement_source_label),
        request_encoding ? SqlText(*request_encoding) : SqlNull(),
        released_encoding ? SqlText(*released_encoding) : SqlNull(),
        SqlInteger(release.acknowledged ? 1 : 0),
    };
  }

  // The file bytes of the failed-release row one held Apply generation has.
  [[nodiscard]] std::uint64_t
  FailedReleaseFileBytesLocked(const std::uint64_t apply_id,
                               const std::int64_t apply_generation,
                               const ApplyRecords &held) const {
    return RowFileBytesLocked(
        ThrowIfRecordTooBig(FailedReleaseColumns(
            {apply_id, apply_generation}, *held.failed_release,
            held.release_request_encoding, held.released_fence_encoding)),
        UniqueIndexes("manager_apply_failed_release"));
  }

  ManagerApplyJournalIntegrityReport HeldIntegrityReportLocked() const {
    std::set<std::uint64_t> apply_ids;
    std::int64_t scopes = 0, attempts = 0, acceptances = 0, runtime_intents = 0,
                 staged_ready = 0, materializations = 0, publications = 0,
                 release_intents = 0, released = 0, terminals = 0;
    for (const auto &[key, held] : applies_) {
      const auto &status = held.status;
      apply_ids.insert(key.first);
      scopes += status.affected_scope ? 1 : 0;
      attempts += status.fence_attempt ? 1 : 0;
      acceptances += status.fence_acceptance ? 1 : 0;
      runtime_intents += status.runtime_convergence_intent ? 1 : 0;
      staged_ready += static_cast<std::int64_t>(held.staged_ready.size());
      materializations += status.private_materialization ? 1 : 0;
      publications += status.publication_receipt ? 1 : 0;
      release_intents += status.fence_release_intent ? 1 : 0;
      released += status.fence_released ? 1 : 0;
      terminals += status.terminal_outcome ? 1 : 0;
    }
    return {
        cell_id_,
        std::string(kManagerApplyJournalSchemaId),
        kManagerApplyJournalSchemaVersion,
        content_identity::sha256_digest(
            detail::kEmbeddedManagerApplyJournalSchema),
        static_cast<std::int64_t>(applies_.size()),
        static_cast<std::int64_t>(apply_ids.size()),
        static_cast<std::int64_t>(requests_.size()),
        scopes,
        attempts,
        acceptances,
        runtime_intents,
        staged_ready,
        materializations,
        publications,
        release_intents,
        released,
        terminals,
    };
  }

  ManagerApplyJournalIntegrityReport VerifyIntegrityLocked() const {
    JournalTimingSpan timing("manager_apply_integrity_total_intent_count");
    Statement integrity(database_, "PRAGMA integrity_check");
    if (!integrity.Step() || integrity.Text(0) != "ok" || integrity.Step()) {
      throw ManagerApplyJournalIntegrityError("sqlite", core::ProblemKind::integrity_failed);
    }
    Statement foreign_keys(database_, "PRAGMA foreign_key_check");
    if (foreign_keys.Step()) {
      throw ManagerApplyJournalIntegrityError("sqlite", core::ProblemKind::integrity_failed);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ManagerApplyJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    if (page_count < 0 || page_size <= 0 ||
        page_count >
            kMaximumManagerApplyJournalDatabasePageImageBytes / page_size) {
      throw ManagerApplyJournalLimitError("sqlite.page_image", core::ProblemKind::too_large);
    }
    const auto intent_count =
        ScalarInteger(database_, "SELECT COUNT(*) FROM manager_apply_intents");
    timing.Rows(intent_count);
    const auto distinct_apply_ids = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM ("
        "SELECT apply_id FROM manager_apply_intents GROUP BY apply_id)");
    if (intent_count < 0 ||
        intent_count > static_cast<std::int64_t>(kMaximumManagerApplyIntents) ||
        distinct_apply_ids < 0 || distinct_apply_ids > intent_count) {
      throw ManagerApplyJournalIntegrityError("manager_apply_journal.counts", core::ProblemKind::cardinality);
    }

    Statement rows(
        database_,
        "SELECT apply_id,apply_generation,request_key "
        "FROM manager_apply_intents "
        "ORDER BY apply_id,apply_generation LIMIT ?");
    rows.Bind(1, static_cast<std::int64_t>(kMaximumManagerApplyIntents + 1U));
    std::map<ApplyId, std::int64_t> expected_generations;
    std::set<RequestKey> request_identities;
    std::int64_t observed = 0;
    while (rows.Step()) {
      ++observed;
      if (observed > static_cast<std::int64_t>(kMaximumManagerApplyIntents)) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents", core::ProblemKind::cardinality);
      }
      const auto apply_id = ApplyId(static_cast<std::uint64_t>(rows.Integer(0)));
      const auto generation = rows.Integer(1);
      const auto request_key = KeyFromBytes(rows.Blob(2));
      auto [expected, inserted] = expected_generations.emplace(apply_id, 1);
      if (generation != expected->second) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents.apply_generation", core::ProblemKind::incomplete);
      }
      ++expected->second;
      if (!request_identities.emplace(request_key).second) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents.request_key", core::ProblemKind::duplicate);
      }
      if (!IntentLocked(apply_id, generation).has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_intents", core::ProblemKind::missing);
      }
      static_cast<void>(inserted);
    }
    if (observed != intent_count ||
        expected_generations.size() !=
            static_cast<std::size_t>(distinct_apply_ids) ||
        request_identities.size() != static_cast<std::size_t>(intent_count)) {
      throw ManagerApplyJournalIntegrityError("manager_apply_intents", core::ProblemKind::mismatch);
    }
    const auto affected_scope_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_affected_scopes");
    const auto attempt_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_fence_attempts");
    const auto acceptance_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_fence_acceptances");
    const auto runtime_intent_count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM manager_apply_runtime_convergence_intents");
    const auto runtime_staged_ready_count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM manager_apply_runtime_staged_ready_sets");
    const auto private_materialization_count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM manager_apply_private_materializations");
    const auto publication_receipt_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_publication_receipts");
    const auto fence_release_intent_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_fence_release_intents");
    const auto fence_released_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_fence_released_records");
    const auto terminal_outcome_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_apply_terminal_outcomes");
    if (affected_scope_count < 0 || attempt_count < 0 || acceptance_count < 0 ||
        runtime_intent_count < 0 || runtime_staged_ready_count < 0 ||
        private_materialization_count < 0 || publication_receipt_count < 0 ||
        fence_release_intent_count < 0 || fence_released_count < 0 ||
        terminal_outcome_count < 0 ||
        affected_scope_count >
            static_cast<std::int64_t>(kMaximumManagerApplyAffectedScopes) ||
        attempt_count >
            static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts) ||
        acceptance_count > attempt_count ||
        runtime_intent_count > acceptance_count ||
        runtime_intent_count >
            static_cast<std::int64_t>(kMaximumManagerApplyIntents) ||
        runtime_staged_ready_count >
            static_cast<std::int64_t>(kMaximumRuntimeStagedReadySets) ||
        private_materialization_count >
            static_cast<std::int64_t>(
                kMaximumManagerApplyPrivateMaterializations) ||
        publication_receipt_count >
            static_cast<std::int64_t>(
                kMaximumManagerApplyPublicationReceipts) ||
        fence_release_intent_count >
            static_cast<std::int64_t>(
                kMaximumManagerApplyFenceReleaseIntents) ||
        fence_released_count > static_cast<std::int64_t>(
                                   kMaximumManagerApplyFenceReleasedRecords) ||
        terminal_outcome_count >
            static_cast<std::int64_t>(kMaximumManagerApplyTerminalOutcomes) ||
        terminal_outcome_count > intent_count ||
        fence_released_count > fence_release_intent_count ||
        fence_release_intent_count > publication_receipt_count ||
        publication_receipt_count > private_materialization_count ||
        private_materialization_count > runtime_staged_ready_count ||
        attempt_count > affected_scope_count ||
        affected_scope_count > intent_count) {
      throw ManagerApplyJournalIntegrityError("manager_apply_journal.counts", core::ProblemKind::cardinality);
    }
    Statement affected_scopes(
        database_,
        "SELECT apply_id,apply_generation FROM manager_apply_affected_scopes "
        "ORDER BY apply_id,apply_generation LIMIT ?");
    affected_scopes.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyAffectedScopes + 1U));
    std::int64_t observed_affected_scopes = 0;
    while (affected_scopes.Step()) {
      ++observed_affected_scopes;
      if (observed_affected_scopes >
              static_cast<std::int64_t>(kMaximumManagerApplyAffectedScopes) ||
          !AffectedScopeLocked(ApplyId(static_cast<std::uint64_t>(affected_scopes.Integer(0))),
                               affected_scopes.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_affected_scopes", core::ProblemKind::mismatch);
      }
    }
    Statement attempts(
        database_,
        "SELECT apply_id,apply_generation FROM manager_apply_fence_attempts "
        "ORDER BY apply_id,apply_generation LIMIT ?");
    attempts.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts + 1U));
    std::int64_t observed_attempts = 0;
    while (attempts.Step()) {
      ++observed_attempts;
      if (observed_attempts >
              static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts) ||
          !FenceAttemptLocked(ApplyId(static_cast<std::uint64_t>(attempts.Integer(0))), attempts.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_attempts", core::ProblemKind::mismatch);
      }
    }
    Statement acceptances(database_,
                          "SELECT apply_id,apply_generation "
                          "FROM manager_apply_fence_acceptances "
                          "ORDER BY apply_id,apply_generation LIMIT ?");
    acceptances.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts + 1U));
    std::int64_t observed_acceptances = 0;
    while (acceptances.Step()) {
      ++observed_acceptances;
      if (observed_acceptances >
              static_cast<std::int64_t>(kMaximumManagerApplyFenceAttempts) ||
          !FenceAcceptanceLocked(ApplyId(static_cast<std::uint64_t>(acceptances.Integer(0))),
                                 acceptances.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_acceptances", core::ProblemKind::mismatch);
      }
    }
    if (observed_affected_scopes != affected_scope_count ||
        observed_attempts != attempt_count ||
        observed_acceptances != acceptance_count) {
      throw ManagerApplyJournalIntegrityError("manager_apply_journal.counts", core::ProblemKind::mismatch);
    }
    Statement runtime_intents(database_,
                              "SELECT apply_id,apply_generation "
                              "FROM manager_apply_runtime_convergence_intents "
                              "ORDER BY apply_id,apply_generation LIMIT ?");
    runtime_intents.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyIntents + 1U));
    std::int64_t observed_runtime_intents = 0;
    while (runtime_intents.Step()) {
      ++observed_runtime_intents;
      if (observed_runtime_intents >
              static_cast<std::int64_t>(kMaximumManagerApplyIntents) ||
          !RuntimeConvergenceIntentLocked(ApplyId(static_cast<std::uint64_t>(runtime_intents.Integer(0))),
                                          runtime_intents.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_runtime_convergence_intents", core::ProblemKind::mismatch);
      }
    }
    Statement staged_ready_sets(
        database_, "SELECT apply_id,apply_generation,staged_ready_generation "
                   "FROM manager_apply_runtime_staged_ready_sets "
                   "ORDER BY apply_id,apply_generation,staged_ready_generation "
                   "LIMIT ?");
    staged_ready_sets.Bind(
        1, static_cast<std::int64_t>(kMaximumRuntimeStagedReadySets + 1U));
    std::int64_t observed_staged_ready = 0;
    std::map<std::pair<ApplyId, std::int64_t>, std::int64_t>
        expected_staged_ready_generations;
    while (staged_ready_sets.Step()) {
      ++observed_staged_ready;
      const auto apply = ApplyId(static_cast<std::uint64_t>(staged_ready_sets.Integer(0)));
      const auto apply_generation = staged_ready_sets.Integer(1);
      const auto staged_generation = staged_ready_sets.Integer(2);
      auto [expected, inserted] = expected_staged_ready_generations.emplace(
          std::make_pair(apply, apply_generation), 1);
      if (observed_staged_ready >
              static_cast<std::int64_t>(kMaximumRuntimeStagedReadySets) ||
          staged_generation != expected->second ||
          !RuntimeStagedReadyLocked(apply, apply_generation, staged_generation)
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_runtime_staged_ready_sets", core::ProblemKind::mismatch);
      }
      ++expected->second;
      static_cast<void>(inserted);
    }
    if (observed_runtime_intents != runtime_intent_count ||
        observed_staged_ready != runtime_staged_ready_count) {
      throw ManagerApplyJournalIntegrityError("manager_apply_journal.counts", core::ProblemKind::mismatch);
    }
    Statement private_materializations(
        database_, "SELECT apply_id,apply_generation "
                   "FROM manager_apply_private_materializations "
                   "ORDER BY apply_id,apply_generation LIMIT ?");
    private_materializations.Bind(
        1, static_cast<std::int64_t>(
               kMaximumManagerApplyPrivateMaterializations + 1U));
    std::int64_t observed_private_materializations = 0;
    while (private_materializations.Step()) {
      ++observed_private_materializations;
      if (observed_private_materializations >
              static_cast<std::int64_t>(
                  kMaximumManagerApplyPrivateMaterializations) ||
          !PrivateMaterializationLocked(
               ApplyId(static_cast<std::uint64_t>(private_materializations.Integer(0))),
               private_materializations.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_private_materializations", core::ProblemKind::mismatch);
      }
    }
    Statement publication_receipts(
        database_, "SELECT apply_id,apply_generation "
                   "FROM manager_apply_publication_receipts "
                   "ORDER BY apply_id,apply_generation LIMIT ?");
    publication_receipts.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyPublicationReceipts +
                                     1U));
    std::int64_t observed_publication_receipts = 0;
    while (publication_receipts.Step()) {
      ++observed_publication_receipts;
      if (observed_publication_receipts >
              static_cast<std::int64_t>(
                  kMaximumManagerApplyPublicationReceipts) ||
          !PublicationReceiptLocked(ApplyId(static_cast<std::uint64_t>(publication_receipts.Integer(0))),
                                    publication_receipts.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_publication_receipts", core::ProblemKind::mismatch);
      }
    }
    if (observed_private_materializations != private_materialization_count ||
        observed_publication_receipts != publication_receipt_count) {
      throw ManagerApplyJournalIntegrityError("selected_bundle_transition", core::ProblemKind::mismatch);
    }
    Statement fence_release_intents(
        database_, "SELECT apply_id,apply_generation "
                   "FROM manager_apply_fence_release_intents "
                   "ORDER BY apply_id,apply_generation LIMIT ?");
    fence_release_intents.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyFenceReleaseIntents +
                                     1U));
    std::int64_t observed_fence_release_intents = 0;
    while (fence_release_intents.Step()) {
      ++observed_fence_release_intents;
      if (observed_fence_release_intents >
              static_cast<std::int64_t>(
                  kMaximumManagerApplyFenceReleaseIntents) ||
          !FenceReleaseIntentLocked(ApplyId(static_cast<std::uint64_t>(fence_release_intents.Integer(0))),
                                    fence_release_intents.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_release_intents", core::ProblemKind::mismatch);
      }
    }
    Statement fence_released_records(
        database_, "SELECT apply_id,apply_generation "
                   "FROM manager_apply_fence_released_records "
                   "ORDER BY apply_id,apply_generation LIMIT ?");
    fence_released_records.Bind(
        1, static_cast<std::int64_t>(kMaximumManagerApplyFenceReleasedRecords +
                                     1U));
    std::int64_t observed_fence_released = 0;
    while (fence_released_records.Step()) {
      ++observed_fence_released;
      if (observed_fence_released >
              static_cast<std::int64_t>(
                  kMaximumManagerApplyFenceReleasedRecords) ||
          !FenceReleasedLocked(ApplyId(static_cast<std::uint64_t>(fence_released_records.Integer(0))),
                               fence_released_records.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_fence_released_records", core::ProblemKind::mismatch);
      }
    }
    Statement terminal_outcomes(database_,
                                "SELECT apply_id,apply_generation "
                                "FROM manager_apply_terminal_outcomes "
                                "ORDER BY apply_id,apply_generation LIMIT ?");
    terminal_outcomes.Bind(1, static_cast<std::int64_t>(
                                  kMaximumManagerApplyTerminalOutcomes + 1U));
    std::int64_t observed_terminal_outcomes = 0;
    while (terminal_outcomes.Step()) {
      ++observed_terminal_outcomes;
      if (observed_terminal_outcomes >
              static_cast<std::int64_t>(kMaximumManagerApplyTerminalOutcomes) ||
          !TerminalOutcomeLocked(ApplyId(static_cast<std::uint64_t>(terminal_outcomes.Integer(0))),
                                 terminal_outcomes.Integer(1))
               .has_value()) {
        throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::mismatch);
      }
    }
    if (observed_fence_release_intents != fence_release_intent_count ||
        observed_fence_released != fence_released_count ||
        observed_terminal_outcomes != terminal_outcome_count) {
      throw ManagerApplyJournalIntegrityError("manager_apply_terminal_outcomes", core::ProblemKind::mismatch);
    }
    Statement failed_releases(database_,
                              "SELECT apply_id,apply_generation FROM manager_apply_failed_release "
                              "ORDER BY apply_id,apply_generation LIMIT ?");
    failed_releases.Bind(1, static_cast<std::int64_t>(kMaximumManagerApplyTerminalOutcomes + 1U));
    std::size_t failed_release_count = 0U;
    while (failed_releases.Step()) {
      if (++failed_release_count > kMaximumManagerApplyTerminalOutcomes ||
          !FailedApplyReleaseLocked(ApplyId(static_cast<std::uint64_t>(failed_releases.Integer(0))), failed_releases.Integer(1)))
        throw ManagerApplyJournalIntegrityError("manager_apply_failed_release", core::ProblemKind::mismatch);
    }
    // These are table cardinalities already read by the integrity check. The
    // elapsed time is for the whole check, not an individual COUNT query.
    timing.Count("manager_apply_integrity_scope_count", affected_scope_count);
    timing.Count("manager_apply_integrity_attempt_count", attempt_count);
    timing.Count("manager_apply_integrity_acceptance_count", acceptance_count);
    timing.Count("manager_apply_integrity_runtime_intent_count", runtime_intent_count);
    timing.Count("manager_apply_integrity_staged_count", runtime_staged_ready_count);
    timing.Count("manager_apply_integrity_materialization_count", private_materialization_count);
    timing.Count("manager_apply_integrity_publication_count", publication_receipt_count);
    timing.Count("manager_apply_integrity_release_intent_count", fence_release_intent_count);
    timing.Count("manager_apply_integrity_released_count", fence_released_count);
    timing.Count("manager_apply_integrity_terminal_count", terminal_outcome_count);
    timing.Count("manager_apply_integrity_failed_release_count",
                 static_cast<std::int64_t>(failed_release_count));
    return {
        cell_id_,
        std::string(kManagerApplyJournalSchemaId),
        kManagerApplyJournalSchemaVersion,
        content_identity::sha256_digest(
            detail::kEmbeddedManagerApplyJournalSchema),
        intent_count,
        distinct_apply_ids,
        static_cast<std::int64_t>(request_identities.size()),
        affected_scope_count,
        attempt_count,
        acceptance_count,
        runtime_intent_count,
        runtime_staged_ready_count,
        private_materialization_count,
        publication_receipt_count,
        fence_release_intent_count,
        fence_released_count,
        terminal_outcome_count,
    };
  }

  std::filesystem::path database_path_;
  CellId cell_id_;
  sqlite3 *database_{};
  mutable std::mutex mutex_;
  mutable VerifiedReads *verified_reads_{};
  bool closed_{};
  /// While a v25 store is migrated on first open (and only then): every record
  /// digest the store holds, each recomputed from its own row under the 0.4.2
  /// rules and found equal (VerifyV25RecordDigests). Empty otherwise.
  std::unordered_set<std::string> v25_verified_digests_;

  /// Verified records of the last read transactions and the database change
  /// identity they were read under. Guarded by `mutex_`.
  struct ChangeGatedReads final {
    std::int64_t data_version{};
    sqlite3_int64 own_total_changes{};
    VerifiedReads reads;
  };
  mutable std::optional<ChangeGatedReads> change_gated_reads_;
  mutable std::uint64_t record_verifications_{};

  // The authority after open, guarded by `mutex_`; the file follows it.
  std::map<ApplyKey, ApplyRecords> applies_;
  std::map<RequestKey, ApplyKey> requests_;
  // Rises with each posted change of `applies_` (PostLocked).
  std::uint64_t status_revision_{};
  std::int64_t newest_accepted_sequence_{};
  // The file bytes the held rows take (RowFileBytes) and the part of the
  // page limit they may take (od212). Set at open.
  std::uint64_t file_bytes_{};
  std::uint64_t file_byte_budget_{};
  std::uint64_t page_size_{};
  std::unique_ptr<persistence::SqliteRecordWriter> owned_writer_;
  persistence::SqliteRecordWriter *writer_;
  persistence::SqliteRecordWriter::StoreSlot slot_{};
};

SqliteManagerApplyJournal::SqliteManagerApplyJournal(
    std::filesystem::path database_path, CellId cell_id,
    persistence::SqliteRecordWriter *record_writer)
    : impl_(std::make_unique<Impl>(std::move(database_path),
                                   std::move(cell_id), record_writer)) {}

SqliteManagerApplyJournal::~SqliteManagerApplyJournal() = default;

SqliteManagerApplyJournal::SqliteManagerApplyJournal(
    SqliteManagerApplyJournal &&) noexcept = default;

SqliteManagerApplyJournal &SqliteManagerApplyJournal::operator=(
    SqliteManagerApplyJournal &&) noexcept = default;

const std::filesystem::path &
SqliteManagerApplyJournal::database_path() const noexcept {
  return impl_->database_path_;
}

const CellId &SqliteManagerApplyJournal::cell_id() const noexcept {
  return impl_->cell_id_;
}

ManagerApplyIntentWriteResult
SqliteManagerApplyJournal::EnsureIntent(const ManagerApplyIntentDTO &intent) {
  // Preserve the ordinary acceptance/replay semantics and digest bytes.
  static_cast<void>(EncodeIntent(intent));
  if (intent.cell_id != impl_->cell_id_) {
    throw ManagerApplyJournalConflictError("cell_id", core::ProblemKind::mismatch);
  }
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->EnsureIntentValueLocked(intent);
}

std::optional<PersistedManagerApplyIntent>
SqliteManagerApplyJournal::ReadIntent(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.intent;
}

std::vector<PersistedManagerApplyStatus>
SqliteManagerApplyJournal::ReadStatusInventory() const {
  return ReadRevisedStatusInventory().statuses;
}

ManagerApplyStatusInventory
SqliteManagerApplyJournal::ReadRevisedStatusInventory() const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  ManagerApplyStatusInventory result{impl_->status_revision_, {}};
  result.statuses.reserve(impl_->applies_.size());
  for (const auto &entry : impl_->applies_) {
    result.statuses.push_back(entry.second.status);
  }
  return result;
}

bool SqliteManagerApplyJournal::HasIncompleteApply() const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return std::any_of(impl_->applies_.begin(), impl_->applies_.end(), [](const auto &entry) {
    return !entry.second.status.terminal_outcome.has_value();
  });
}

std::uint64_t SqliteManagerApplyJournal::record_verification_count() const {
  std::lock_guard lock(impl_->mutex_);
  return impl_->record_verifications_;
}

std::uint64_t SqliteManagerApplyJournal::record_file_bytes() const {
  std::lock_guard lock(impl_->mutex_);
  return impl_->file_bytes_;
}

std::optional<PersistedManagerApplyStatus>
SqliteManagerApplyJournal::ReadStatus(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status;
}

std::optional<PersistedManagerApplyIntent>
SqliteManagerApplyJournal::ReadRequest(const RequestKey &request_key) const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->RequestLocked(request_key);
}

std::optional<ApplyGeneration>
SqliteManagerApplyJournal::ReadApplyGenerationHighWater(
    const ApplyId &apply_id) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto result = impl_->GenerationHighWaterLocked(apply_id);
  if (!result.has_value()) {
    return std::nullopt;
  }
  return ApplyGeneration(static_cast<std::uint64_t>(*result));
}

ManagerApplyAffectedScopeWriteResult
SqliteManagerApplyJournal::EnsureAffectedScope(
    const ContentDigest &intent_digest,
    const ManagerApplyAffectedScopeDTO &affected_scope) {
  const auto encoded = EncodeAffectedScope(intent_digest, affected_scope);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(affected_scope.apply_id, encoded.apply_generation);
  if (held == nullptr || held->status.intent.intent_digest != intent_digest) {
    throw ManagerApplyJournalConflictError("affected_scope.intent_digest", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.affected_scope; existing.has_value()) {
    if (existing->intent_digest != intent_digest ||
        existing->affected_scope_digest.value() != encoded.digest ||
        existing->affected_scope != affected_scope) {
      throw ManagerApplyJournalConflictError("manager_apply_affected_scopes.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.affected_scope.has_value();
      }) >= kMaximumManagerApplyAffectedScopes) {
    throw ManagerApplyJournalLimitError("affected_scope", core::ProblemKind::too_large);
  }
  SqlWrite insert{
      "INSERT INTO manager_apply_affected_scopes ("
      "apply_id,apply_generation,intent_digest,components_encoding,"
      "domains_encoding,bindings_encoding,resources_encoding,"
      "busy_disposition,affected_scope_digest,component_delta_encoding) "
      "VALUES (?,?,?,?,?,?,?,?,?,?)",
      {
          SqlInteger(affected_scope.apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(intent_digest.value()),
          SqlText(encoded.components),
          SqlText(encoded.domains),
          SqlText(encoded.bindings),
          SqlText(encoded.resources),
          SqlText(encoded.busy_disposition),
          SqlText(encoded.digest),
          SqlText(encoded.component_delta),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto delta_length = SqliteTextLength(encoded.component_delta);
  if (delta_length < 2U || delta_length > kMaximumComponentDeltaCharacters) {
    throw ManagerApplyJournalConflictError("component_delta", core::ProblemKind::mismatch);
  }
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_affected_scopes"));
  const PersistedManagerApplyAffectedScope record{
      affected_scope, intent_digest, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.affected_scope = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyAffectedScope>
SqliteManagerApplyJournal::ReadAffectedScope(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.affected_scope;
}

ManagerApplyFenceAttemptWriteResult
SqliteManagerApplyJournal::EnsureFenceAttempt(
    const ContentDigest &intent_digest,
    const ContentDigest &affected_scope_digest,
    const ApplyConfigurationFenceIntentDTO &fence_intent) {
  const auto encoded =
      EncodeFenceAttempt(intent_digest, affected_scope_digest, fence_intent);
  const auto &apply_id = fence_intent.owner_transaction.apply_id;
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(apply_id, encoded.apply_generation);
  if (held == nullptr || held->status.intent.intent_digest != intent_digest) {
    throw ManagerApplyJournalConflictError("fence_attempt.intent_digest", core::ProblemKind::mismatch);
  }
  const auto *parent = &held->status.intent;
  const auto &affected_scope = held->status.affected_scope;
  if (!affected_scope.has_value() ||
      affected_scope->affected_scope_digest != affected_scope_digest ||
      affected_scope->affected_scope.scope != fence_intent.scope ||
      affected_scope->affected_scope.busy_disposition !=
          fence_intent.busy_disposition) {
    throw ManagerApplyJournalConflictError("fence_attempt.scope_digest", core::ProblemKind::mismatch);
  }
  if (parent->intent.request_context != fence_intent.owner_request_context ||
      parent->intent.expected_active_projection_revision.retained_bundle_id !=
          fence_intent.expected_retained_bundle_id ||
      parent->intent.expected_active_projection_revision.graph_revision !=
          fence_intent.expected_graph_revision) {
    throw ManagerApplyJournalConflictError("fence_attempt.intent", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.fence_attempt; existing.has_value()) {
    if (existing->intent_digest != intent_digest ||
        existing->affected_scope_digest != affected_scope_digest ||
        existing->fence_attempt_digest.value() != encoded.digest ||
        !SameFenceIntent(existing->fence_intent, fence_intent)) {
      throw ManagerApplyJournalConflictError("manager_apply_fence_attempts.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.fence_attempt.has_value();
      }) >= kMaximumManagerApplyFenceAttempts) {
    throw ManagerApplyJournalLimitError("fence_attempt", core::ProblemKind::too_large);
  }
  SqlWrite insert{
      "INSERT INTO manager_apply_fence_attempts ("
      "apply_id,apply_generation,intent_digest,affected_scope_digest,"
      "request_key,source_label,"
      "components_encoding,domains_encoding,bindings_encoding,"
      "resources_encoding,busy_disposition,expected_retained_bundle_id,"
      "expected_graph_revision,expected_operation_resource_generation,"
      "expected_fence_generation,active_configurations_encoding,reason,"
      "fence_attempt_digest) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {
          SqlInteger(apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(intent_digest.value()),
          SqlText(affected_scope_digest.value()),
          SqlBlob(KeyBytes(fence_intent.owner_request_context.request_key)),
          SqlText(fence_intent.owner_request_context.source_label),
          SqlText(encoded.components),
          SqlText(encoded.domains),
          SqlText(encoded.bindings),
          SqlText(encoded.resources),
          SqlText(core::to_string(fence_intent.busy_disposition)),
          SqlText(fence_intent.expected_retained_bundle_id.value()),
          SqlText(fence_intent.expected_graph_revision.value()),
          SqlInteger(encoded.operation_generation),
          SqlInteger(encoded.fence_generation),
          SqlText(encoded.active_configurations),
          SqlText(fence_intent.reason),
          SqlText(encoded.digest),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_fence_attempts"));
  const PersistedManagerApplyFenceAttempt record{
      fence_intent, intent_digest, affected_scope_digest,
      ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.fence_attempt = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyFenceAttempt>
SqliteManagerApplyJournal::ReadFenceAttempt(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.fence_attempt;
}

ManagerApplyFenceAcceptanceWriteResult
SqliteManagerApplyJournal::EnsureFenceAcceptance(
    const ApplyId &apply_id, const ApplyGeneration apply_generation,
    const ContentDigest &fence_attempt_digest,
    const ConfigurationFenceAcceptedDTO &accepted_fence) {
  const auto encoded = EncodeFenceAcceptance(
      apply_id, apply_generation, fence_attempt_digest, accepted_fence);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(apply_id, encoded.apply_generation);
  const auto *attempt = held != nullptr && held->status.fence_attempt
                            ? &*held->status.fence_attempt
                            : nullptr;
  if (attempt == nullptr ||
      attempt->fence_attempt_digest != fence_attempt_digest) {
    throw ManagerApplyJournalConflictError("fence_acceptance.attempt_digest", core::ProblemKind::mismatch);
  }
  if (!accepted_fence.matches(attempt->fence_intent)) {
    throw ManagerApplyJournalConflictError("fence_acceptance", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.fence_acceptance;
      existing.has_value()) {
    if (existing->fence_attempt_digest != fence_attempt_digest ||
        existing->acceptance_digest.value() != encoded.digest ||
        !SameAcceptedFence(existing->accepted_fence, accepted_fence)) {
      throw ManagerApplyJournalConflictError("manager_apply_fence_acceptances.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.fence_acceptance.has_value();
      }) >= kMaximumManagerApplyFenceAttempts) {
    throw ManagerApplyJournalLimitError("fence_acceptance", core::ProblemKind::too_large);
  }
  SqlWrite insert{"INSERT INTO manager_apply_fence_acceptances ("
                  "apply_id,apply_generation,fence_attempt_digest,"
                  "configuration_fence_id,configuration_fence_generation,"
                  "captured_components_encoding,captured_domains_encoding,"
                  "captured_bindings_encoding,captured_resources_encoding,"
                  "accepted_at_ns,replay_status,acceptance_digest) "
                  "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
                  {
                      SqlInteger(apply_id),
                      SqlInteger(encoded.apply_generation),
                      SqlText(fence_attempt_digest.value()),
                      SqlText(accepted_fence.configuration_fence_id.value()),
                      SqlInteger(encoded.fence_generation),
                      SqlText(encoded.components),
                      SqlText(encoded.domains),
                      SqlText(encoded.bindings),
                      SqlText(encoded.resources),
                      SqlInteger(accepted_fence.accepted_at_ns),
                      SqlText(encoded.replay_status),
                      SqlText(encoded.digest),
                  },
                  std::nullopt};
  ThrowIfValueTooBig(insert.values);
  // UNIQUE (configuration_fence_id, configuration_fence_generation).
  if (impl_->CountLocked([&](const auto &other) {
        return other.status.fence_acceptance &&
               other.status.fence_acceptance->accepted_fence
                       .configuration_fence_id ==
                   accepted_fence.configuration_fence_id &&
               other.status.fence_acceptance->accepted_fence
                       .configuration_fence_generation ==
                   accepted_fence.configuration_fence_generation;
      }) != 0U) {
    throw ManagerApplyJournalConflictError("fence_acceptance", core::ProblemKind::duplicate);
  }
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_fence_acceptances"));
  const PersistedManagerApplyFenceAcceptance record{
      apply_id, apply_generation, fence_attempt_digest, accepted_fence,
      ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.fence_acceptance = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyFenceAcceptance>
SqliteManagerApplyJournal::ReadFenceAcceptance(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.fence_acceptance;
}

ManagerApplyRuntimeConvergenceIntentWriteResult
SqliteManagerApplyJournal::EnsureRuntimeConvergenceIntent(
    const ContentDigest &intent_digest,
    const ManagerApplyRuntimeConvergenceIntentDTO &runtime_intent) {
  const auto encoded =
      EncodeRuntimeConvergenceIntent(intent_digest, runtime_intent);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held =
      impl_->HeldLocked(runtime_intent.apply_id, encoded.apply_generation);
  if (held == nullptr || held->status.intent.intent_digest != intent_digest ||
      !held->status.fence_acceptance.has_value() ||
      held->status.fence_acceptance->acceptance_digest !=
          runtime_intent.fence_acceptance_digest) {
    throw ManagerApplyJournalConflictError("runtime_convergence_intent", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.runtime_convergence_intent;
      existing.has_value()) {
    if (existing->intent_digest != intent_digest ||
        existing->runtime_convergence_intent != runtime_intent ||
        existing->runtime_convergence_intent_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_runtime_convergence_intents.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.runtime_convergence_intent.has_value();
      }) >= kMaximumManagerApplyIntents) {
    throw ManagerApplyJournalLimitError("runtime_convergence_intent", core::ProblemKind::too_large);
  }
  SqlWrite insert{
      "INSERT INTO manager_apply_runtime_convergence_intents ("
      "apply_id,apply_generation,intent_digest,"
      "candidate_retained_bundle_id,candidate_graph_revision,"
      "fence_acceptance_digest,predecessor_publication_generation,"
      "predecessor_public_pointer_digest,runtime_units_encoding,"
      "runtime_convergence_intent_digest) "
      "VALUES (?,?,?,?,?,?,?,?,?,?)",
      {
          SqlInteger(runtime_intent.apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(intent_digest.value()),
          SqlText(runtime_intent.candidate_retained_bundle_id.value()),
          SqlText(runtime_intent.candidate_graph_revision.value()),
          SqlText(runtime_intent.fence_acceptance_digest.value()),
          SqlInteger(encoded.predecessor_publication_generation),
          SqlText(runtime_intent.predecessor_public_pointer_digest.value()),
          SqlText(encoded.runtime_units),
          SqlText(encoded.digest),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_runtime_convergence_intents"));
  const PersistedManagerApplyRuntimeConvergenceIntent record{
      runtime_intent, intent_digest, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.runtime_convergence_intent = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyRuntimeConvergenceIntent>
SqliteManagerApplyJournal::ReadRuntimeConvergenceIntent(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.runtime_convergence_intent;
}

ManagerApplyRuntimeStagedReadyWriteResult
SqliteManagerApplyJournal::EnsureRuntimeStagedReady(
    const ManagerApplyRuntimeStagedReadyDTO &staged_ready) {
  const auto encoded = EncodeRuntimeStagedReady(staged_ready);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held =
      impl_->HeldLocked(staged_ready.apply_id, encoded.apply_generation);
  const auto *intent = held != nullptr && held->status.runtime_convergence_intent
                           ? &*held->status.runtime_convergence_intent
                           : nullptr;
  if (intent == nullptr ||
      intent->runtime_convergence_intent_digest !=
          staged_ready.runtime_convergence_intent_digest ||
      intent->runtime_convergence_intent.predecessor_publication_generation !=
          staged_ready.predecessor_publication_generation ||
      intent->runtime_convergence_intent.predecessor_public_pointer_digest !=
          staged_ready.predecessor_public_pointer_digest) {
    throw ManagerApplyJournalConflictError("runtime_staged_ready_set", core::ProblemKind::mismatch);
  }
  if (const auto existing =
          held->staged_ready.find(encoded.staged_ready_generation);
      existing != held->staged_ready.end()) {
    if (existing->second.staged_ready != staged_ready ||
        existing->second.staged_ready_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_runtime_staged_ready_sets.generation", core::ProblemKind::duplicate);
    }
    return {existing->second, false};
  }
  if (staged_ready.staged_ready_generation != 1U) {
    throw ManagerApplyJournalConflictError("runtime_staged_ready_set.generation", core::ProblemKind::incomplete);
  }
  std::size_t count = 0U;
  for (const auto &entry : impl_->applies_) {
    count += entry.second.staged_ready.size();
  }
  if (count >= kMaximumRuntimeStagedReadySets) {
    throw ManagerApplyJournalLimitError("runtime_staged_ready_set", core::ProblemKind::too_large);
  }
  SqlWrite insert{"INSERT INTO manager_apply_runtime_staged_ready_sets ("
                  "apply_id,apply_generation,staged_ready_generation,"
                  "runtime_convergence_intent_digest,"
                  "predecessor_publication_generation,"
                  "predecessor_public_pointer_digest,evaluated_at_ns,"
                  "runtime_evidence_encoding,staged_ready_digest) "
                  "VALUES (?,?,?,?,?,?,?,?,?)",
                  {
                      SqlInteger(staged_ready.apply_id),
                      SqlInteger(encoded.apply_generation),
                      SqlInteger(encoded.staged_ready_generation),
                      SqlText(staged_ready.runtime_convergence_intent_digest.value()),
                      SqlInteger(encoded.predecessor_publication_generation),
                      SqlText(staged_ready.predecessor_public_pointer_digest.value()),
                      SqlInteger(encoded.evaluated_at_ns),
                      SqlText(encoded.runtime_evidence),
                      SqlText(encoded.digest),
                  },
                  std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_runtime_staged_ready_sets"));
  const PersistedManagerApplyRuntimeStagedReady record{
      staged_ready, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->staged_ready.emplace(encoded.staged_ready_generation, record);
  held->status.latest_runtime_staged_ready = held->staged_ready.rbegin()->second;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyRuntimeStagedReady>
SqliteManagerApplyJournal::ReadLatestRuntimeStagedReady(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.latest_runtime_staged_ready;
}

ManagerApplyPrivateMaterializationWriteResult
SqliteManagerApplyJournal::EnsurePrivateMaterialization(
    const ManagerApplyPrivateMaterializationDTO &private_materialization) {
  const auto encoded = EncodePrivateMaterialization(private_materialization);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(private_materialization.apply_id,
                                 encoded.apply_generation);
  const auto *intent = held == nullptr ? nullptr : &held->status.intent;
  if (intent == nullptr ||
      private_materialization.authoritative_scene_snapshot_digest !=
          private_materialization.candidate_projection_revision.scene_revision
              .content_hash ||
      intent->intent.candidate_retained_bundle_id !=
          private_materialization.candidate_projection_revision
              .retained_bundle_id ||
      intent->intent.candidate_graph_revision !=
          private_materialization.candidate_projection_revision
              .graph_revision) {
    throw ManagerApplyJournalConflictError("private_materialization", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.private_materialization;
      existing.has_value()) {
    if (existing->private_materialization != private_materialization ||
        existing->private_materialization_content_digest.value() !=
            encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_private_materializations.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.private_materialization.has_value();
      }) >= kMaximumManagerApplyPrivateMaterializations) {
    throw ManagerApplyJournalLimitError("private_materialization", core::ProblemKind::too_large);
  }
  const auto &candidate = private_materialization.candidate_projection_revision;
  SqlWrite insert{
      "INSERT INTO manager_apply_private_materializations ("
      "apply_id,apply_generation,authoritative_scene_snapshot_digest,"
      "candidate_retained_bundle_id,"
      "candidate_graph_revision,candidate_scene_id,"
      "candidate_scene_revision_id,candidate_scene_content_hash,"
      "retained_bundle_canonical_content_digest,"
      "retained_bundle_canonical_byte_size,"
      "private_materialization_content_digest) "
      "VALUES (?,?,?,?,?,?,?,?,?,?,?)",
      {
          SqlInteger(private_materialization.apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(private_materialization.authoritative_scene_snapshot_digest.value()),
          SqlText(candidate.retained_bundle_id.value()),
          SqlText(candidate.graph_revision.value()),
          SqlText(candidate.scene_revision.scene_id.value()),
          SqlInteger(encoded.candidate_scene_revision_id),
          SqlText(candidate.scene_revision.content_hash.value()),
          SqlText(private_materialization.retained_bundle_canonical_content_digest.value()),
          SqlInteger(encoded.retained_bundle_canonical_byte_size),
          SqlText(encoded.digest),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_private_materializations"));
  const PersistedManagerApplyPrivateMaterialization stored{
      private_materialization, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.private_materialization = stored;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {stored, true};
}

std::optional<PersistedManagerApplyPrivateMaterialization>
SqliteManagerApplyJournal::ReadPrivateMaterialization(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.private_materialization;
}

ManagerApplyPublicationReceiptWriteResult
SqliteManagerApplyJournal::EnsurePublicationReceipt(
    const ManagerApplyPublicationReceiptDTO &publication) {
  const auto encoded = EncodePublicationReceipt(publication);
  const auto &receipt = publication.publication_receipt;
  const auto &request = receipt.request;
  const auto *named = std::get_if<NamedApplyPublicationTransactionDTO>(
      &request.transaction_ref);
  if (named == nullptr) {
    throw core::ProblemError("apply_publication.transaction", core::ProblemKind::invalid_value);
  }
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(named->apply_id, encoded.apply_generation);
  const auto *materialization =
      held != nullptr && held->status.private_materialization
          ? &*held->status.private_materialization
          : nullptr;
  if (materialization == nullptr ||
      materialization->private_materialization_content_digest !=
          publication.private_materialization_content_digest ||
      publication.private_materialization_content_digest !=
          request.private_materialization_content_digest) {
    throw ManagerApplyJournalConflictError("publication_receipt", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.publication_receipt;
      existing.has_value()) {
    if (existing->publication != publication ||
        existing->publication_receipt_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_publication_receipts.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([&](const auto &other) {
        return other.status.publication_receipt &&
               static_cast<std::int64_t>(
                   other.status.publication_receipt->publication
                       .publication_receipt.publication_generation.value()) ==
                   encoded.publication_generation;
      }) != 0U) {
    throw ManagerApplyJournalConflictError("publication_generation", core::ProblemKind::duplicate);
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.publication_receipt.has_value();
      }) >= kMaximumManagerApplyPublicationReceipts) {
    throw ManagerApplyJournalLimitError("publication_receipt", core::ProblemKind::too_large);
  }
  const auto &candidate = request.candidate_projection_revision;
  SqlWrite insert{
      "INSERT INTO manager_apply_publication_receipts ("
      "apply_id,apply_generation,"
      "candidate_retained_bundle_id,"
      "candidate_graph_revision,candidate_scene_id,"
      "candidate_scene_revision_id,candidate_scene_content_hash,"
      "expected_previous_publication_generation,"
      "private_materialization_content_digest,publication_generation,"
      "durable_public_pointer_content_digest,publication_receipt_digest) "
      "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
      {
          SqlInteger(named->apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(candidate.retained_bundle_id.value()),
          SqlText(candidate.graph_revision.value()),
          SqlText(candidate.scene_revision.scene_id.value()),
          SqlInteger(encoded.candidate_scene_revision_id),
          SqlText(candidate.scene_revision.content_hash.value()),
          SqlInteger(encoded.expected_previous_publication_generation),
          SqlText(request.private_materialization_content_digest.value()),
          SqlInteger(encoded.publication_generation),
          SqlText(receipt.durable_public_pointer_content_digest.value()),
          SqlText(encoded.digest),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_publication_receipts"));
  const PersistedManagerApplyPublicationReceipt record{
      publication, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.publication_receipt = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyPublicationReceipt>
SqliteManagerApplyJournal::ReadPublicationReceipt(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.publication_receipt;
}

ManagerApplyFenceReleaseIntentWriteResult
SqliteManagerApplyJournal::EnsureFenceReleaseIntent(
    const ManagerApplyFenceReleaseIntentDTO &fence_release_intent) {
  const auto encoded = EncodeFenceReleaseIntent(fence_release_intent);
  const auto &owner = fence_release_intent.release_request
                          .reconciliation_evidence.owner_transaction;
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(owner.apply_id, encoded.apply_generation);
  const std::optional<PersistedManagerApplyFenceAcceptance> no_acceptance;
  const std::optional<PersistedManagerApplyPublicationReceipt> no_publication;
  const auto &acceptance =
      held == nullptr ? no_acceptance : held->status.fence_acceptance;
  const auto &publication =
      held == nullptr ? no_publication : held->status.publication_receipt;
  const auto &evidence =
      fence_release_intent.release_request.reconciliation_evidence;
  if (!publication.has_value() ||
      publication->publication_receipt_digest !=
          fence_release_intent.scene_completion_digest ||
      !acceptance.has_value() ||
      acceptance->acceptance_digest !=
          fence_release_intent.fence_acceptance_digest ||
      acceptance->accepted_fence.configuration_fence_id !=
          evidence.configuration_fence_id ||
      acceptance->accepted_fence.configuration_fence_generation !=
          evidence.configuration_fence_generation ||
      acceptance->accepted_fence.captured_scope != evidence.reconciled_scope ||
      publication->publication.publication_receipt.request
              .candidate_projection_revision !=
          evidence.active_projection_revision ||
      publication->publication.publication_receipt.publication_generation !=
          evidence.active_publication_generation ||
      publication->publication.publication_receipt
              .durable_public_pointer_content_digest !=
          evidence.active_public_pointer_digest) {
    throw ManagerApplyJournalConflictError("fence_release_intent", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.fence_release_intent;
      existing.has_value()) {
    if (existing->fence_release_intent != fence_release_intent ||
        existing->fence_release_intent_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_fence_release_intents.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.fence_release_intent.has_value();
      }) >= kMaximumManagerApplyFenceReleaseIntents) {
    throw ManagerApplyJournalLimitError("fence_release_intent", core::ProblemKind::too_large);
  }
  SqlWrite insert{"INSERT INTO manager_apply_fence_release_intents ("
                  "apply_id,apply_generation,scene_completion_digest,"
                  "fence_acceptance_digest,release_request_encoding,"
                  "fence_release_intent_digest) VALUES (?,?,?,?,?,?)",
                  {
                      SqlInteger(owner.apply_id),
                      SqlInteger(encoded.apply_generation),
                      SqlText(fence_release_intent.scene_completion_digest.value()),
                      SqlText(fence_release_intent.fence_acceptance_digest.value()),
                      SqlText(encoded.release_request),
                      SqlText(encoded.digest),
                  },
                  std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_fence_release_intents"));
  const PersistedManagerApplyFenceReleaseIntent record{
      fence_release_intent, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.fence_release_intent = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyFenceReleaseIntent>
SqliteManagerApplyJournal::ReadFenceReleaseIntent(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.fence_release_intent;
}

ManagerApplyFenceReleasedWriteResult
SqliteManagerApplyJournal::EnsureFenceReleased(
    const ManagerApplyFenceReleasedDTO &fence_released) {
  const auto encoded = EncodeFenceReleasedRecord(fence_released);
  const auto &owner = fence_released.released_fence.request
                          .reconciliation_evidence.owner_transaction;
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(owner.apply_id, encoded.apply_generation);
  const auto *intent = held != nullptr && held->status.fence_release_intent
                           ? &*held->status.fence_release_intent
                           : nullptr;
  if (intent == nullptr ||
      intent->fence_release_intent_digest !=
          fence_released.fence_release_intent_digest ||
      intent->fence_release_intent.release_request !=
          fence_released.released_fence.request) {
    throw ManagerApplyJournalConflictError("fence_released_record", core::ProblemKind::mismatch);
  }
  if (const auto &existing = held->status.fence_released;
      existing.has_value()) {
    if (existing->fence_released != fence_released ||
        existing->fence_released_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_fence_released_records.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.fence_released.has_value();
      }) >= kMaximumManagerApplyFenceReleasedRecords) {
    throw ManagerApplyJournalLimitError("fence_released_record", core::ProblemKind::too_large);
  }
  SqlWrite insert{
      "INSERT INTO manager_apply_fence_released_records ("
      "apply_id,apply_generation,fence_release_intent_digest,"
      "released_fence_encoding,fence_released_digest) VALUES (?,?,?,?,?)",
      {
          SqlInteger(owner.apply_id),
          SqlInteger(encoded.apply_generation),
          SqlText(fence_released.fence_release_intent_digest.value()),
          SqlText(encoded.released_fence),
          SqlText(encoded.digest),
      },
      std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_fence_released_records"));
  const PersistedManagerApplyFenceReleased record{
      fence_released, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.fence_released = record;
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert));
  return {record, true};
}

std::optional<PersistedManagerApplyFenceReleased>
SqliteManagerApplyJournal::ReadFenceReleased(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.fence_released;
}

ManagerApplyTerminalOutcomeWriteResult
SqliteManagerApplyJournal::EnsureTerminalOutcome(
    const ManagerApplyTerminalOutcomeDTO &terminal_outcome) {
  const auto encoded = EncodeTerminalOutcome(terminal_outcome);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held =
      impl_->HeldLocked(terminal_outcome.apply_id, encoded.apply_generation);
  const bool succeeded =
      terminal_outcome.state == ManagerApplyTerminalOutcomeState::kSucceeded;
  if (succeeded) {
    const std::optional<PersistedManagerApplyFenceReleased> no_released;
    const std::optional<PersistedManagerApplyPublicationReceipt> no_publication;
    const auto &released =
        held == nullptr ? no_released : held->status.fence_released;
    const auto &publication =
        held == nullptr ? no_publication : held->status.publication_receipt;
    if (!released.has_value() ||
        released->fence_released_digest !=
            terminal_outcome.fence_released_digest ||
        !publication.has_value() ||
        publication->publication_receipt_digest !=
            terminal_outcome.scene_completion_digest ||
        publication->publication.publication_receipt.request
                .candidate_projection_revision !=
            terminal_outcome.candidate_projection_revision ||
        publication->publication_receipt_digest !=
            terminal_outcome.publication_receipt_digest) {
      throw ManagerApplyJournalConflictError("terminal_outcome", core::ProblemKind::mismatch);
    }
  } else {
    // A destructive failure is retained against the exact accepted intent and
    // is never repaired, retried, rolled back or repaired from current state.
    if (held == nullptr ||
        held->status.intent.intent_digest !=
            terminal_outcome.failure->intent_digest) {
      throw ManagerApplyJournalConflictError("terminal_outcome.failure.intent_digest", core::ProblemKind::mismatch);
    }
  }
  if (const auto &existing = held->status.terminal_outcome;
      existing.has_value()) {
    if (existing->terminal_outcome != terminal_outcome ||
        existing->terminal_outcome_digest.value() != encoded.digest) {
      throw ManagerApplyJournalConflictError("manager_apply_terminal_outcomes.apply_generation", core::ProblemKind::duplicate);
    }
    return {*existing, false};
  }
  if (impl_->CountLocked([](const auto &other) {
        return other.status.terminal_outcome.has_value();
      }) >= kMaximumManagerApplyTerminalOutcomes) {
    throw ManagerApplyJournalLimitError("terminal_outcome", core::ProblemKind::too_large);
  }
  std::vector<SqlValue> values(19U, SqlNull());
  values[0] = SqlInteger(terminal_outcome.apply_id);
  values[1] = SqlInteger(encoded.apply_generation);
  if (succeeded) {
    const auto &candidate = *terminal_outcome.candidate_projection_revision;
    values[2] = SqlText(terminal_outcome.fence_released_digest->value());
    values[3] = SqlText(terminal_outcome.scene_completion_digest->value());
    values[4] = SqlText(terminal_outcome.publication_receipt_digest->value());
    values[5] = SqlText(candidate.retained_bundle_id.value());
    values[6] = SqlText(candidate.graph_revision.value());
    values[7] = SqlText(candidate.scene_revision.scene_id.value());
    values[8] = SqlInteger(*encoded.candidate_scene_revision_id);
    values[9] = SqlText(candidate.scene_revision.content_hash.value());
  } else {
    const auto &failure = *terminal_outcome.failure;
    values[10] = SqlText(failure.intent_digest.value());
    values[11] = SqlText(ToString(failure.phase));
    values[12] = SqlText(encoded.failure_error);
    values[13] = SqlText(ToString(failure.effect_disposition));
    values[16] = SqlText(ToString(failure.effect_boundary));
    if (encoded.failure_external_text.has_value()) {
      values[17] = SqlText(*encoded.failure_external_text);
    }
    if (encoded.failure_cause_external_text.has_value()) {
      values[18] = SqlText(*encoded.failure_cause_external_text);
    }
  }
  values[14] = SqlText(encoded.state);
  values[15] = SqlText(encoded.digest);
  SqlWrite insert{
      "INSERT INTO manager_apply_terminal_outcomes ("
      "apply_id,apply_generation,fence_released_digest,"
      "scene_completion_digest,publication_receipt_digest,"
      "candidate_retained_bundle_id,candidate_graph_revision,"
      "candidate_scene_id,candidate_scene_revision_id,"
      "candidate_scene_content_hash,intent_digest,failure_phase,failure_error,"
      "effect_disposition,outcome_state,terminal_outcome_digest,"
      "effect_boundary,failure_external_text,failure_cause_external_text) "
      "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      std::move(values), std::nullopt};
  ThrowIfValueTooBig(insert.values);
  const auto file_bytes = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(insert.values), UniqueIndexes("manager_apply_terminal_outcomes"));
  const PersistedManagerApplyTerminalOutcome record{
      terminal_outcome, ContentDigest(encoded.digest)};
  auto room = impl_->MakeRoomLocked(
      file_bytes, static_cast<std::uint64_t>(insert.values[0].integer));
  held->status.terminal_outcome = record;
  // Once, for the generation's first terminal, after its record committed
  // (G slice 2: the Manager's own Apply record): the record writer calls it
  // on its thread, with no journal lock held. A record not written never
  // calls it.
  std::function<void()> on_committed;
  if (impl_->terminal_observer_) {
    on_committed = [observer = impl_->terminal_observer_,
                    status = held->status] { observer(status); };
  }
  impl_->AcceptRowLocked(*held, 0U, file_bytes, std::move(room),
                         std::move(insert), std::move(on_committed));
  return {record, true};
}

void SqliteManagerApplyJournal::SetTerminalObserver(
    ManagerApplyTerminalObserver observer) {
  impl_->terminal_observer_ = std::move(observer);
}

void SqliteManagerApplyJournal::SetChangeObserver(ManagerApplyChangeObserver observer) {
  impl_->change_observer_ = std::move(observer);
}

std::optional<PersistedManagerApplyTerminalOutcome>
SqliteManagerApplyJournal::ReadTerminalOutcome(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation =
      CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto *held = impl_->HeldLocked(apply_id, generation);
  if (held == nullptr) {
    return std::nullopt;
  }
  return held->status.terminal_outcome;
}

void SqliteManagerApplyJournal::BeginFailedApplyRelease(
    const ApplyId &apply_id, const ApplyGeneration apply_generation,
    const RequestKey &acknowledgement_request_key,
    const std::string &acknowledgement_source_label,
    const std::optional<ConfigurationFenceReleaseDTO> &request, const bool for_new) {
  ValidateBoundedIdentity(apply_id, "apply_id");
  ValidateBoundedText(acknowledgement_source_label, kMaximumManagerApplySourceLabelBytes,
                      "source_label");
  const auto generation = CheckedSigned(apply_generation.value(), "apply_generation");
  const auto encoded = request ? std::optional(EncodeFenceReleaseRequest(*request)) : std::nullopt;
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto *held = impl_->HeldLocked(apply_id, generation);
  const auto existing = impl_->HeldFailedReleaseLocked(apply_id, generation);
  // New begins an incomplete attempt (its own or an acknowledgement's) again.
  const bool again = for_new && existing && !existing->released && !existing->acknowledged;
  if (held == nullptr ||
      !(for_new ? IsFailedTerminal(held->status) : HasFailedApplyReleaseEvidence(held->status)) ||
      (existing && !again))
    throw ManagerApplyJournalConflictError("failed_apply_release", core::ProblemKind::not_allowed);
  const auto &status = held->status;
  const auto terminal_digest =
      again ? existing->terminal_outcome_digest : status.terminal_outcome->terminal_outcome_digest;
  const auto acceptance_digest =
      again ? existing->fence_acceptance_digest
            : (status.fence_acceptance ? std::optional(status.fence_acceptance->acceptance_digest)
                                       : std::nullopt);
  SqlWrite write{again ? "UPDATE manager_apply_failed_release SET "
                         "acknowledgement_request_key=?3,acknowledgement_source_label=?4,"
                         "release_request_encoding=?5 WHERE apply_id=?1 AND apply_generation=?2 "
                         "AND released_fence_encoding IS NULL AND acknowledged=0"
                       : "INSERT INTO manager_apply_failed_release "
                         "(apply_id,apply_generation,acknowledgement_request_key,"
                         "acknowledgement_source_label,release_request_encoding,"
                         "terminal_outcome_digest,fence_acceptance_digest,released_fence_encoding) "
                         "VALUES (?1,?2,?3,?4,?5,?6,?7,NULL)",
                 {
                     SqlInteger(apply_id),
                     SqlInteger(generation),
                     SqlBlob(KeyBytes(acknowledgement_request_key)),
                     SqlText(acknowledgement_source_label),
                     encoded ? SqlText(*encoded) : SqlNull(),
                 },
                 again ? std::optional(1) : std::nullopt};
  if (!again) {
    write.values.push_back(SqlText(terminal_digest.value()));
    write.values.push_back(acceptance_digest ? SqlText(acceptance_digest->value()) : SqlNull());
  }
  ThrowIfValueTooBig(write.values);
  // The row as read back afterwards: its request decoded from the encoding.
  const PersistedFailedApplyRelease next{
      terminal_digest,
      acceptance_digest,
      acknowledgement_request_key,
      acknowledgement_source_label,
      encoded ? std::optional(DecodeFenceReleaseRequest(*encoded)) : std::nullopt,
      std::nullopt,
      false};
  const auto after = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(Impl::FailedReleaseColumns({apply_id.value(), generation}, next,
                                                     encoded, std::nullopt)),
      UniqueIndexes("manager_apply_failed_release"));
  impl_->CheckFailedReleaseLocked(apply_id, generation, next);
  const auto before =
      existing ? impl_->FailedReleaseFileBytesLocked(apply_id.value(), generation, *held) : 0U;
  auto room = impl_->MakeRoomLocked(after > before ? after - before : 0U, apply_id.value());
  held->failed_release = next;
  held->release_request_encoding = encoded;
  held->released_fence_encoding.reset();
  impl_->AcceptRowLocked(*held, before, after, std::move(room), std::move(write));
}

void SqliteManagerApplyJournal::CompleteFailedApplyRelease(
    const ApplyId &apply_id, const ApplyGeneration apply_generation,
    const ConfigurationFenceReleasedDTO &released) {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation = CheckedSigned(apply_generation.value(), "apply_generation");
  const auto encoded = EncodeFenceReleased(released);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto existing = impl_->HeldFailedReleaseLocked(apply_id, generation);
  if (!existing || existing->request != released.request)
    throw ManagerApplyJournalConflictError("failed_apply_release.receipt", core::ProblemKind::mismatch);
  if (existing->released) {
    if (*existing->released != released)
      throw ManagerApplyJournalConflictError("failed_apply_release", core::ProblemKind::duplicate);
    return;
  }
  auto *held = impl_->HeldLocked(apply_id, generation);
  SqlWrite write{"UPDATE manager_apply_failed_release SET released_fence_encoding=? "
                 "WHERE apply_id=? AND apply_generation=? AND released_fence_encoding IS NULL",
                 {SqlText(encoded), SqlInteger(apply_id), SqlInteger(generation)},
                 1};
  ThrowIfValueTooBig(write.values);
  auto next = *existing;
  next.released = DecodeFenceReleased(encoded);
  const auto after = impl_->RowFileBytesLocked(
      ThrowIfRecordTooBig(Impl::FailedReleaseColumns({apply_id.value(), generation}, next,
                                                     held->release_request_encoding, encoded)),
      UniqueIndexes("manager_apply_failed_release"));
  impl_->CheckFailedReleaseLocked(apply_id, generation, next);
  const auto before = impl_->FailedReleaseFileBytesLocked(apply_id.value(), generation, *held);
  auto room = impl_->MakeRoomLocked(after > before ? after - before : 0U, apply_id.value());
  held->failed_release = std::move(next);
  held->released_fence_encoding = encoded;
  impl_->AcceptRowLocked(*held, before, after, std::move(room), std::move(write));
}

void SqliteManagerApplyJournal::CompleteFailedApplyAcknowledgement(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation = CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto existing = impl_->HeldFailedReleaseLocked(apply_id, generation);
  // An attempt that found no held fence has no fence release to complete.
  if (!existing || (existing->request && !existing->released))
    throw ManagerApplyJournalConflictError("failed_apply_release.terminal_outcome_digest", core::ProblemKind::missing);
  if (existing->acknowledged) {
    return;
  }
  auto *held = impl_->HeldLocked(apply_id, generation);
  SqlWrite write{"UPDATE manager_apply_failed_release SET acknowledged=1 "
                 "WHERE apply_id=? AND apply_generation=? AND acknowledged=0 "
                 "AND (released_fence_encoding IS NOT NULL OR release_request_encoding IS NULL)",
                 {SqlInteger(apply_id), SqlInteger(generation)},
                 1};
  auto next = *existing;
  next.acknowledged = true;
  ThrowIfRecordTooBig(Impl::FailedReleaseColumns({apply_id.value(), generation}, next,
                                                 held->release_request_encoding,
                                                 held->released_fence_encoding));
  impl_->CheckFailedReleaseLocked(apply_id, generation, next);
  held->failed_release = std::move(next);
  impl_->PostLocked(std::move(write));
}

std::optional<PersistedFailedApplyRelease>
SqliteManagerApplyJournal::ReadFailedApplyRelease(
    const ApplyId &apply_id, const ApplyGeneration apply_generation) const {
  ValidateBoundedIdentity(apply_id, "apply_id");
  const auto generation = CheckedSigned(apply_generation.value(), "apply_generation");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->HeldFailedReleaseLocked(apply_id, generation);
}

ManagerApplyJournalIntegrityReport
SqliteManagerApplyJournal::VerifyIntegrity() const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->HeldIntegrityReportLocked();
}

void SqliteManagerApplyJournal::Close() { impl_->Close(); }

} // namespace manyforge::component_manager
