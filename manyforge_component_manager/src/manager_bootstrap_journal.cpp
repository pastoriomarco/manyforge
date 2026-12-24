#include "manyforge_component_manager/manager_bootstrap_journal.hpp"

#include "embedded_manager_bootstrap_journal_schema.hpp"
#include "sqlite_store_startup_internal.hpp"
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_persistence/sqlite_read_only_preflight.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <sqlite3.h>

#if SQLITE_VERSION_NUMBER < 3037000
#error "manager bootstrap journal requires SQLite 3.37.0 or newer"
#endif

#ifndef SQLITE_OPEN_NOFOLLOW
#error "manager bootstrap journal requires SQLITE_OPEN_NOFOLLOW"
#endif

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace manyforge::component_manager {
namespace {

using manyforge::core::BootstrapGeneration;
using manyforge::core::BootstrapId;
using manyforge::core::CapabilityProviderBindingId;
using manyforge::core::CapabilityProviderBindingRevision;
using manyforge::core::CellId;
using manyforge::core::ContentDigest;
using manyforge::core::GraphRevision;
using manyforge::core::ProjectionExecutionHostBindingDTO;
using manyforge::core::ProjectionRevisionDTO;
using manyforge::core::RetainedBundleId;
using manyforge::core::RuntimeEpoch;
using manyforge::core::RuntimeUnitId;
using manyforge::core::SceneId;
using manyforge::core::SceneRevision;

constexpr std::string_view kDigestApiVersion =
    "manyforge.component-manager-bootstrap-journal.v2";
constexpr int kBusyTimeoutMilliseconds = 10000;
constexpr std::int64_t kWalCheckpointTargetBytes =
    16LL * 1024LL * 1024LL;
constexpr std::int64_t kExpectedSchemaObjectCardinality = 12;

[[noreturn]] void ThrowSqlite(
    sqlite3* database,
    const int result,
    const std::string_view operation) {
  const std::string detail =
      database == nullptr ? sqlite3_errstr(result) : sqlite3_errmsg(database);
  if (result == SQLITE_FULL || result == SQLITE_TOOBIG) {
    throw ManagerBootstrapJournalLimitError(
        std::string(operation), core::ProblemKind::too_large, std::nullopt,
        detail);
  }
  if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
    throw ManagerBootstrapJournalBusyError(
        std::string(operation), core::ProblemKind::not_allowed, std::nullopt,
        detail);
  }
  if (result == SQLITE_CONSTRAINT) {
    throw ManagerBootstrapJournalConflictError(
        std::string(operation), core::ProblemKind::mismatch, std::nullopt,
        detail);
  }
  throw ManagerBootstrapJournalError(
      std::string(operation), core::ProblemKind::integrity_failed,
      std::nullopt, detail);
}

void Check(
    sqlite3* database,
    const int result,
    const std::string_view operation) {
  if (result != SQLITE_OK && result != SQLITE_DONE && result != SQLITE_ROW) {
    ThrowSqlite(database, result, operation);
  }
}

void Exec(sqlite3* database, const std::string_view sql) {
  char* error = nullptr;
  const auto result = sqlite3_exec(
      database, std::string(sql).c_str(), nullptr, nullptr, &error);
  if (result != SQLITE_OK) {
    const std::string detail =
        error == nullptr ? sqlite3_errmsg(database) : error;
    sqlite3_free(error);
    if (result == SQLITE_FULL || result == SQLITE_TOOBIG) {
      throw ManagerBootstrapJournalLimitError(
          "sqlite.exec", core::ProblemKind::too_large, std::nullopt, detail);
    }
    if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
      throw ManagerBootstrapJournalBusyError(
          "sqlite.exec", core::ProblemKind::not_allowed, std::nullopt, detail);
    }
    if (result == SQLITE_CONSTRAINT) {
      throw ManagerBootstrapJournalConflictError(
          "sqlite.exec", core::ProblemKind::mismatch, std::nullopt, detail);
    }
    throw ManagerBootstrapJournalError(
        "sqlite.exec", core::ProblemKind::integrity_failed, std::nullopt,
        detail);
  }
}

class Statement final {
 public:
  Statement(sqlite3* database, const std::string_view sql)
      : database_(database) {
    Check(
        database_,
        sqlite3_prepare_v2(
            database_, std::string(sql).c_str(), -1, &statement_, nullptr),
        "sqlite.prepare");
  }

  ~Statement() {
    if (statement_ != nullptr) {
      sqlite3_finalize(statement_);
    }
  }

  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  void Bind(const int index, const std::string_view value) {
    Check(
        database_,
        sqlite3_bind_text(
            statement_,
            index,
            value.data(),
            static_cast<int>(value.size()),
            SQLITE_TRANSIENT),
        "sqlite.bind");
  }

  void Bind(const int index, const std::int64_t value) {
    Check(
        database_,
        sqlite3_bind_int64(statement_, index, value),
        "sqlite.bind");
  }

  [[nodiscard]] bool Step() {
    const auto result = sqlite3_step(statement_);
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
      throw ManagerBootstrapJournalIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    const auto* text = sqlite3_column_text(statement_, column);
    if (text == nullptr) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.column", core::ProblemKind::missing);
    }
    return {
        reinterpret_cast<const char*>(text),
        static_cast<std::size_t>(sqlite3_column_bytes(statement_, column)),
    };
  }

  [[nodiscard]] std::int64_t Integer(const int column) const {
    if (sqlite3_column_type(statement_, column) != SQLITE_INTEGER) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    return sqlite3_column_int64(statement_, column);
  }

 private:
  sqlite3* database_;
  sqlite3_stmt* statement_{};
};

class Transaction final {
 public:
  Transaction(sqlite3* database, const std::string_view begin)
      : database_(database) {
    Exec(database_, begin);
  }

  ~Transaction() {
    if (!finished_) {
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }

  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  void Commit() {
    Exec(database_, "COMMIT");
    finished_ = true;
  }

 private:
  sqlite3* database_;
  bool finished_{};
};

std::int64_t ScalarInteger(sqlite3* database, const std::string_view sql) {
  Statement statement(database, sql);
  if (!statement.Step()) {
    throw ManagerBootstrapJournalIntegrityError("sqlite", core::ProblemKind::missing);
  }
  const auto result = statement.Integer(0);
  if (statement.Step()) {
    throw ManagerBootstrapJournalIntegrityError("sqlite", core::ProblemKind::cardinality);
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

SchemaObjects ReadSchemaObjects(sqlite3* database) {
  Statement statement(
      database,
      "SELECT type,name,sql FROM sqlite_master "
      "WHERE name NOT LIKE 'sqlite_%' ORDER BY type,name LIMIT ?");
  statement.Bind(1, kExpectedSchemaObjectCardinality + 1);
  SchemaObjects objects;
  std::int64_t count = 0;
  while (statement.Step()) {
    ++count;
    if (count > kExpectedSchemaObjectCardinality) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.schema", core::ProblemKind::cardinality);
    }
    objects.emplace(
        std::make_pair(statement.Text(0), statement.Text(1)),
        NormalizedSql(statement.Text(2)));
  }
  return objects;
}

const SchemaObjects& ExpectedSchemaObjects() {
  static const SchemaObjects expected = [] {
    sqlite3* database = nullptr;
    const auto result = sqlite3_open_v2(
        ":memory:",
        &database,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
        nullptr);
    if (result != SQLITE_OK) {
      const std::string detail =
          database == nullptr ? sqlite3_errstr(result) :
                                sqlite3_errmsg(database);
      if (database != nullptr) {
        sqlite3_close(database);
      }
      throw ManagerBootstrapJournalError(
          "database_path", core::ProblemKind::integrity_failed, std::nullopt,
          detail);
    }
    try {
      Exec(database, detail::kEmbeddedManagerBootstrapJournalSchema);
      auto objects = ReadSchemaObjects(database);
      if (objects.size() !=
          static_cast<std::size_t>(kExpectedSchemaObjectCardinality)) {
        throw ManagerBootstrapJournalError("sqlite.schema", core::ProblemKind::cardinality);
      }
      sqlite3_close(database);
      return objects;
    } catch (...) {
      sqlite3_close(database);
      throw;
    }
  }();
  return expected;
}

void ValidateBoundedIdentity(
    const std::string_view value,
    const std::string_view label) {
  if (value.empty() ||
      value.size() > kMaximumBootstrapJournalIdentifierBytes ||
      std::any_of(value.begin(), value.end(), [](const char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x21U || byte > 0x7EU;
      })) {
    throw core::ProblemError(std::string(label), core::ProblemKind::invalid_identifier);
  }
}

void ValidateDigest(
    const std::string_view value,
    const std::string_view label) {
  if (!core::IsExactLowercaseSha256Digest(value)) {
    throw core::ProblemError(std::string(label), core::ProblemKind::invalid_value);
  }
}

std::int64_t CheckedSigned(
    const std::uint64_t value,
    const std::string_view label) {
  if (value == 0U ||
      value >
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    throw core::ProblemError(std::string(label), core::ProblemKind::out_of_range);
  }
  return static_cast<std::int64_t>(value);
}

using content_identity::CanonicalValue;
using content_identity::nonnegative_int64_value;

CanonicalValue Text(const std::string_view value) {
  return CanonicalValue(std::string(value));
}

std::string SemanticDigest(
    const std::string_view domain,
    const CanonicalValue& payload) {
  return content_identity::framed_sha256(domain, kDigestApiVersion, payload);
}

CanonicalValue NativeBindingsProjection(
    const std::vector<ProjectionExecutionHostBindingDTO>& bindings) {
  CanonicalValue::Array result;
  result.reserve(bindings.size());
  for (const auto& binding : bindings) {
    result.emplace_back(CanonicalValue::Object{
        {"provider_binding_id", Text(binding.provider_binding_id.value())},
        {"provider_binding_revision",
         Text(binding.provider_binding_revision.value())},
        {"runtime_epoch", Text(binding.runtime_epoch.value())},
        {"runtime_unit_id", Text(binding.runtime_unit_id.value())},
    });
  }
  return CanonicalValue(std::move(result));
}

struct EncodedIntent final {
  std::int64_t generation;
  std::string native_bindings_digest;
  std::string intent_digest;
};

EncodedIntent EncodeIntent(const ManagerBootstrapIntentDTO& intent) {
  if (!intent.valid()) {
    throw core::ProblemError("bootstrap_intent", core::ProblemKind::invalid_value);
  }
  ValidateBoundedIdentity(intent.bootstrap_id.value(), "bootstrap_id");
  ValidateBoundedIdentity(intent.cell_id.value(), "cell_id");
  ValidateDigest(
      intent.canonical_empty_retained_bundle_id.value(),
      "canonical_empty_retained_bundle_id");
  ValidateDigest(
      intent.canonical_empty_graph_revision.value(),
      "canonical_empty_graph_revision");
  for (const auto& binding : intent.execution_host_bindings) {
    ValidateBoundedIdentity(
        binding.provider_binding_id.value(), "provider_binding_id");
    ValidateBoundedIdentity(
        binding.provider_binding_revision.value(),
        "provider_binding_revision");
    ValidateBoundedIdentity(
        binding.runtime_unit_id.value(), "runtime_unit_id");
    ValidateBoundedIdentity(binding.runtime_epoch.value(), "runtime_epoch");
  }
  const auto generation =
      CheckedSigned(intent.bootstrap_generation.value(), "bootstrap_generation");
  auto bindings_digest = SemanticDigest(
      "execution-host-binding-set",
      NativeBindingsProjection(intent.execution_host_bindings));
  auto intent_digest = SemanticDigest(
      "bootstrap-intent",
      CanonicalValue(CanonicalValue::Object{
          {"bootstrap_id", Text(intent.bootstrap_id.value())},
          {"bootstrap_generation", nonnegative_int64_value(generation)},
          {"canonical_empty_graph_revision",
           Text(intent.canonical_empty_graph_revision.value())},
          {"canonical_empty_retained_bundle_id",
           Text(intent.canonical_empty_retained_bundle_id.value())},
          {"cell_id", Text(intent.cell_id.value())},
          {"execution_host_binding_set_digest", Text(bindings_digest)},
      }));
  return {
      generation,
      std::move(bindings_digest),
      std::move(intent_digest),
  };
}

struct EncodedAcceptedTarget final {
  std::int64_t bootstrap_generation;
  std::int64_t scene_revision_id;
  std::string accepted_target_digest;
};

EncodedAcceptedTarget EncodeAcceptedTarget(
    const CellId& cell_id,
    const ManagerBootstrapAcceptedTargetDTO& accepted_target) {
  if (!accepted_target.valid()) {
    throw core::ProblemError("accepted_target", core::ProblemKind::invalid_value);
  }
  ValidateBoundedIdentity(
      accepted_target.bootstrap_id.value(), "bootstrap_id");
  ValidateDigest(
      accepted_target.canonical_empty_target.retained_bundle_id.value(),
      "candidate_retained_bundle_id");
  ValidateDigest(
      accepted_target.canonical_empty_target.graph_revision.value(),
      "candidate_graph_revision");
  ValidateBoundedIdentity(
      accepted_target.canonical_empty_target.scene_revision.scene_id.value(),
      "candidate_scene_id");
  ValidateDigest(
      accepted_target.canonical_empty_target.scene_revision.content_hash
          .value(),
      "candidate_scene_content_hash");
  const auto bootstrap_generation = CheckedSigned(
      accepted_target.bootstrap_generation.value(), "bootstrap_generation");
  const auto scene_revision_id = CheckedSigned(
      accepted_target.canonical_empty_target.scene_revision.revision_id,
      "candidate_scene_revision_id");
  return {
      bootstrap_generation,
      scene_revision_id,
      SemanticDigest(
          "accepted-target",
          CanonicalValue(CanonicalValue::Object{
              {"bootstrap_id", Text(accepted_target.bootstrap_id.value())},
              {"bootstrap_generation",
               nonnegative_int64_value(bootstrap_generation)},
              {"cell_id", Text(cell_id.value())},
              {"candidate_graph_revision",
               Text(accepted_target.canonical_empty_target.graph_revision
                        .value())},
              {"candidate_retained_bundle_id",
               Text(accepted_target.canonical_empty_target.retained_bundle_id
                        .value())},
              {"candidate_scene_content_hash",
               Text(accepted_target.canonical_empty_target.scene_revision
                        .content_hash.value())},
              {"candidate_scene_id",
               Text(accepted_target.canonical_empty_target.scene_revision
                        .scene_id.value())},
              {"candidate_scene_revision_id",
               nonnegative_int64_value(scene_revision_id)},
          })),
  };
}

std::filesystem::path ValidateDatabasePath(std::filesystem::path path) {
  if (path.empty() || path == ":memory:") {
    throw core::ProblemError("database_path", core::ProblemKind::empty);
  }
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  if (error &&
      error != std::make_error_code(std::errc::no_such_file_or_directory)) {
    throw core::ProblemError("database_path", core::ProblemKind::integrity_failed);
  }
  if (!error && std::filesystem::is_symlink(status)) {
    throw core::ProblemError("database_path", core::ProblemKind::wrong_type);
  }
  if (!error && std::filesystem::exists(status) &&
      !std::filesystem::is_regular_file(status)) {
    throw core::ProblemError("database_path", core::ProblemKind::wrong_type);
  }
  if (!error && std::filesystem::exists(status)) {
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
      throw core::ProblemError("database_path", core::ProblemKind::integrity_failed);
    }
    if (size >
        static_cast<std::uintmax_t>(
            kMaximumBootstrapJournalDatabasePageImageBytes)) {
      throw ManagerBootstrapJournalLimitError("database_path", core::ProblemKind::too_large);
    }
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

void ValidateBootstrapJournalMetadata(
    sqlite3* database,
    const CellId& cell_id) {
  Statement row(database, "SELECT * FROM bootstrap_journal_metadata");
  if (!row.Step()) {
    throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata", core::ProblemKind::missing);
  }
  if (row.Integer(0) != 1 ||
      row.Text(1) != kManagerBootstrapJournalSchemaId ||
      row.Integer(2) != kManagerBootstrapJournalSchemaVersion ||
      row.Text(3) !=
          content_identity::sha256_digest(
              detail::kEmbeddedManagerBootstrapJournalSchema)) {
    throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata", core::ProblemKind::mismatch);
  }
  if (row.Text(4) != cell_id.value()) {
    throw ManagerBootstrapJournalConflictError("cell_id", core::ProblemKind::mismatch);
  }
  if (row.Integer(5) !=
          static_cast<std::int64_t>(kMaximumBootstrapAttempts) ||
      row.Integer(6) !=
          static_cast<std::int64_t>(
              kMaximumBootstrapExecutionHostBindings) ||
      row.Integer(7) !=
          kMaximumBootstrapJournalDatabasePageImageBytes) {
    throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata.limits", core::ProblemKind::mismatch);
  }
  if (row.Step()) {
    throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata", core::ProblemKind::cardinality);
  }
}

void ValidateBootstrapJournalIdentityAndSchema(
    sqlite3* database,
    const CellId& cell_id) {
  const auto existing = ReadSchemaObjects(database);
  const auto application_id =
      ScalarInteger(database, "PRAGMA application_id");
  const auto user_version =
      ScalarInteger(database, "PRAGMA user_version");
  if (existing.empty()) {
    if (application_id != 0 || user_version != 0) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    return;
  }
  if (application_id != kManagerBootstrapJournalSqliteApplicationId) {
    throw ManagerBootstrapJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
  }
  if (user_version != kManagerBootstrapJournalSchemaVersion) {
    throw ManagerBootstrapJournalIntegrityError("sqlite.user_version", core::ProblemKind::version_unsupported);
  }
  if (existing != ExpectedSchemaObjects()) {
    throw ManagerBootstrapJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
  }
  ValidateBootstrapJournalMetadata(database, cell_id);
}

void PreflightBootstrapJournal(
    const std::filesystem::path& database_path,
    const CellId& cell_id) {
  try {
    static_cast<void>(persistence::PreflightExistingSqliteReadOnly(
        database_path,
        {
            static_cast<std::uintmax_t>(
                kMaximumBootstrapJournalDatabasePageImageBytes),
            static_cast<std::uintmax_t>(
                kMaximumBootstrapJournalDatabasePageImageBytes),
        },
        [&cell_id](sqlite3* database) {
          ValidateBootstrapJournalIdentityAndSchema(database, cell_id);
        }));
  } catch (const persistence::SqliteReadOnlyPreflightError& error) {
    throw ManagerBootstrapJournalIntegrityError(
        "sqlite.preflight", core::ProblemKind::integrity_failed, std::nullopt,
        error.what());
  }
}

}  // namespace

bool ManagerBootstrapIntentDTO::valid() const noexcept {
  if (bootstrap_id.empty() || !bootstrap_generation.nonzero() ||
      cell_id.empty() || canonical_empty_retained_bundle_id.empty() ||
      canonical_empty_graph_revision.empty() ||
      execution_host_bindings.size() >
          kMaximumBootstrapExecutionHostBindings) {
    return false;
  }
  for (std::size_t index = 0U; index < execution_host_bindings.size();
       ++index) {
    if (!execution_host_bindings[index].valid()) {
      return false;
    }
    if (index != 0U &&
        !manyforge::core::CanonicalProjectionNativeBindingLess(
            execution_host_bindings[index - 1U],
            execution_host_bindings[index])) {
      return false;
    }
  }
  return true;
}

bool ManagerBootstrapAcceptedTargetDTO::valid() const noexcept {
  return !bootstrap_id.empty() && bootstrap_generation.nonzero() &&
      canonical_empty_target.valid();
}

bool ManagerBootstrapJournalSnapshot::valid() const noexcept {
  if (cell_id.empty()) {
    return false;
  }
  switch (phase) {
    case ManagerBootstrapJournalPhase::kEmpty:
      return !intent.has_value() && !accepted_target.has_value();
    case ManagerBootstrapJournalPhase::kIntentPersisted:
      return intent.has_value() && intent->intent.valid() &&
          intent->intent.cell_id == cell_id &&
          !intent->intent_digest.empty() && !accepted_target.has_value();
    case ManagerBootstrapJournalPhase::kAcceptedTargetPersisted:
      return intent.has_value() && intent->intent.valid() &&
          intent->intent.cell_id == cell_id &&
          !intent->intent_digest.empty() && accepted_target.has_value() &&
          accepted_target->accepted_target.valid() &&
          !accepted_target->accepted_target_digest.empty() &&
          accepted_target->accepted_target.bootstrap_id ==
              intent->intent.bootstrap_id &&
          accepted_target->accepted_target.bootstrap_generation ==
              intent->intent.bootstrap_generation &&
          accepted_target->accepted_target.canonical_empty_target
                  .retained_bundle_id ==
              intent->intent.canonical_empty_retained_bundle_id &&
          accepted_target->accepted_target.canonical_empty_target
                  .graph_revision ==
              intent->intent.canonical_empty_graph_revision;
  }
  return false;
}

std::string_view ToString(
    const ManagerBootstrapJournalPhase phase) noexcept {
  switch (phase) {
    case ManagerBootstrapJournalPhase::kEmpty:
      return "empty";
    case ManagerBootstrapJournalPhase::kIntentPersisted:
      return "intent_persisted";
    case ManagerBootstrapJournalPhase::kAcceptedTargetPersisted:
      return "accepted_target_persisted";
  }
  return {};
}

class SqliteManagerBootstrapJournal::Impl final {
 public:
  Impl(
      std::filesystem::path database_path,
      CellId cell_id,
      persistence::SqliteRecordWriter* record_writer)
      : database_path_(ValidateDatabasePath(std::move(database_path))),
        cell_id_(std::move(cell_id)) {
    ValidateBoundedIdentity(cell_id_.value(), "cell_id");
    if (sqlite3_libversion_number() < 3037000) {
      throw ManagerBootstrapJournalError("sqlite.version", core::ProblemKind::unsupported);
    }
    auto startup_lock =
        sqlite_startup_internal::TryAcquireManagerSqliteStoreStartupLock(
            std::chrono::milliseconds(kBusyTimeoutMilliseconds));
    if (!startup_lock.owns_lock()) {
      throw ManagerBootstrapJournalBusyError("startup_lock", core::ProblemKind::not_allowed);
    }
    PreflightBootstrapJournal(database_path_, cell_id_);
    const int flags =
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX |
        SQLITE_OPEN_NOFOLLOW;
    const auto result = sqlite3_open_v2(
        database_path_.string().c_str(), &database_, flags, nullptr);
    if (result != SQLITE_OK) {
      const std::string error =
          database_ == nullptr ? sqlite3_errstr(result) :
                                 sqlite3_errmsg(database_);
      if (database_ != nullptr) {
        sqlite3_close(database_);
        database_ = nullptr;
      }
      throw ManagerBootstrapJournalError(
          "database_path", core::ProblemKind::integrity_failed, std::nullopt,
          error);
    }
    try {
      Check(
          database_,
          sqlite3_busy_timeout(database_, kBusyTimeoutMilliseconds),
          "sqlite.busy_timeout");
      Configure();
      // Read schema and SQLite identity from one serialized WAL snapshot.  A
      // non-transactional first-open check can otherwise interleave those
      // reads with a peer's schema commit and misclassify that legitimate
      // initializer as a foreign database.
      Transaction validation(database_, "BEGIN EXCLUSIVE");
      ValidateBootstrapJournalIdentityAndSchema(database_, cell_id_);
      validation.Commit();
      InitializeOrValidateSchema();
      Transaction transaction(database_, "BEGIN");
      static_cast<void>(VerifyIntegrityLocked());
      LoadLocked();
      transaction.Commit();
    } catch (...) {
      sqlite3_close(database_);
      database_ = nullptr;
      throw;
    }
    if (record_writer == nullptr) {
      owned_writer_ = std::make_unique<persistence::SqliteRecordWriter>();
      record_writer = owned_writer_.get();
    }
    writer_ = record_writer;
    slot_ = writer_->RegisterConnection(
        database_,
        "manager-bootstrap-journal",
        "UPDATE bootstrap_journal_metadata SET records_lost = 1 "
        "WHERE singleton = 1");
  }

  ~Impl() {
    try {
      Close();
    } catch (...) {
    }
  }

  void RequireOpen() const {
    if (closed_ || database_ == nullptr) {
      throw ManagerBootstrapJournalClosedError("journal", core::ProblemKind::not_allowed);
    }
  }

  void Close() {
    // A handed-in writer is drained by its owner before Close.
    if (owned_writer_ != nullptr) {
      owned_writer_->DrainAndStop();
    }
    auto startup_lock =
        sqlite_startup_internal::
            AcquireManagerSqliteStoreStartupLockForClose();
    std::lock_guard lock(mutex_);
    if (closed_) {
      return;
    }
    sqlite3_wal_checkpoint_v2(
        database_,
        nullptr,
        SQLITE_CHECKPOINT_TRUNCATE,
        nullptr,
        nullptr);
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
      throw ManagerBootstrapJournalIntegrityError("sqlite.foreign_keys", core::ProblemKind::not_allowed);
    }
    Check(
        database_,
        sqlite3_busy_timeout(database_, kBusyTimeoutMilliseconds),
        "sqlite.busy_timeout");
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kBusyTimeoutMilliseconds);
    while (true) {
      try {
        Statement journal_mode(database_, "PRAGMA journal_mode = WAL");
        if (!journal_mode.Step() || journal_mode.Text(0) != "wal") {
          throw ManagerBootstrapJournalIntegrityError("sqlite.journal_mode", core::ProblemKind::not_allowed);
        }
        break;
      } catch (const ManagerBootstrapJournalBusyError&) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    Exec(database_, "PRAGMA synchronous = NORMAL");
    if (ScalarInteger(database_, "PRAGMA synchronous") != 1) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.synchronous", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA trusted_schema = OFF");
    if (ScalarInteger(database_, "PRAGMA trusted_schema") != 0) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.trusted_schema", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA recursive_triggers = OFF");
    if (ScalarInteger(database_, "PRAGMA recursive_triggers") != 0) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.recursive_triggers", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA wal_autocheckpoint = 1000");
    if (ScalarInteger(database_, "PRAGMA wal_autocheckpoint") != 1000) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.wal_autocheckpoint", core::ProblemKind::not_allowed);
    }
    const auto journal_size_limit = ScalarInteger(
        database_,
        "PRAGMA journal_size_limit = " +
            std::to_string(kWalCheckpointTargetBytes));
    if (journal_size_limit != kWalCheckpointTargetBytes) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.journal_size_limit", core::ProblemKind::not_allowed);
    }
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    if (page_size <= 0) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.page_size", core::ProblemKind::invalid_value);
    }
    const auto maximum_pages = std::max<std::int64_t>(
        1,
        kMaximumBootstrapJournalDatabasePageImageBytes / page_size);
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    if (page_count < 0 || page_count > maximum_pages) {
      throw ManagerBootstrapJournalLimitError("sqlite.page_image", core::ProblemKind::too_large);
    }
    const auto effective_maximum_pages = ScalarInteger(
        database_,
        "PRAGMA max_page_count = " + std::to_string(maximum_pages));
    if (effective_maximum_pages != maximum_pages) {
      throw ManagerBootstrapJournalLimitError("sqlite.max_page_count", core::ProblemKind::too_large);
    }
    sqlite3_limit(database_, SQLITE_LIMIT_LENGTH, 1024 * 1024);
  }

  void InitializeOrValidateSchema() {
    std::lock_guard lock(mutex_);
    Transaction transaction(database_, "BEGIN EXCLUSIVE");
    const auto existing = ReadSchemaObjects(database_);
    if (existing.empty()) {
      if (ScalarInteger(database_, "PRAGMA application_id") != 0 ||
          ScalarInteger(database_, "PRAGMA user_version") != 0) {
        throw ManagerBootstrapJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
      }
      Exec(database_, detail::kEmbeddedManagerBootstrapJournalSchema);
      Statement metadata(
          database_,
          "INSERT INTO bootstrap_journal_metadata ("
          "singleton,schema_id,schema_version,schema_artifact_digest,cell_id,"
          "maximum_bootstrap_attempts,"
          "maximum_execution_host_bindings_per_attempt,"
          "maximum_main_database_page_image_bytes"
          ") VALUES (1,?,?,?,?,?,?,?)");
      metadata.Bind(1, kManagerBootstrapJournalSchemaId);
      metadata.Bind(2, kManagerBootstrapJournalSchemaVersion);
      metadata.Bind(
          3, content_identity::sha256_digest(
              detail::kEmbeddedManagerBootstrapJournalSchema));
      metadata.Bind(4, cell_id_.value());
      metadata.Bind(
          5,
          static_cast<std::int64_t>(kMaximumBootstrapAttempts));
      metadata.Bind(
          6,
          static_cast<std::int64_t>(
              kMaximumBootstrapExecutionHostBindings));
      metadata.Bind(7, kMaximumBootstrapJournalDatabasePageImageBytes);
      static_cast<void>(metadata.Step());
    } else if (
        !existing.contains({"table", "bootstrap_journal_metadata"})) {
      throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata", core::ProblemKind::missing);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    transaction.Commit();
  }

  void ValidateMetadataLocked() const {
    if (ScalarInteger(database_, "PRAGMA application_id") !=
        kManagerBootstrapJournalSqliteApplicationId) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    if (ScalarInteger(database_, "PRAGMA user_version") !=
        kManagerBootstrapJournalSchemaVersion) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.user_version", core::ProblemKind::version_unsupported);
    }
    ValidateBootstrapJournalMetadata(database_, cell_id_);
  }

  std::optional<BootstrapId> StoredBootstrapIdLocked() const {
    Statement row(
        database_,
        "SELECT bootstrap_id FROM manager_bootstrap_intents "
        "ORDER BY bootstrap_generation LIMIT 1");
    if (!row.Step()) {
      return std::nullopt;
    }
    auto bootstrap_id = BootstrapId(row.Text(0));
    if (row.Step()) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_id", core::ProblemKind::cardinality);
    }
    return bootstrap_id;
  }

  std::optional<std::int64_t> GenerationHighWaterLocked(
      const BootstrapId& bootstrap_id) const {
    Statement row(
        database_,
        "SELECT bootstrap_generation FROM manager_bootstrap_intents "
        "WHERE bootstrap_id=? ORDER BY bootstrap_generation DESC LIMIT 1");
    row.Bind(1, bootstrap_id.value());
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto generation = row.Integer(0);
    if (generation <= 0 || row.Step()) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_generation", core::ProblemKind::invalid_value);
    }
    return generation;
  }

  std::optional<PersistedManagerBootstrapIntent> IntentLocked(
      const BootstrapId& requested_bootstrap_id,
      const std::int64_t requested_generation) const {
    Statement row(
        database_,
        "SELECT bootstrap_id,bootstrap_generation,"
        "canonical_empty_retained_bundle_id,"
        "canonical_empty_graph_revision,"
        "execution_host_binding_set_digest,intent_digest "
        "FROM manager_bootstrap_intents "
        "WHERE bootstrap_id=? AND bootstrap_generation=?");
    row.Bind(1, requested_bootstrap_id.value());
    row.Bind(2, requested_generation);
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto bootstrap_id = row.Text(0);
    const auto generation = row.Integer(1);
    const auto retained_bundle_id = row.Text(2);
    const auto graph_revision = row.Text(3);
    const auto stored_binding_digest = row.Text(4);
    const auto stored_intent_digest = row.Text(5);
    if (row.Step()) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_id", core::ProblemKind::duplicate);
    }
    if (generation <= 0) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_generation", core::ProblemKind::invalid_value);
    }

    Statement binding_rows(
        database_,
        "SELECT ordinal,provider_binding_id,provider_binding_revision,"
        "runtime_unit_id,runtime_epoch "
        "FROM manager_bootstrap_execution_host_bindings "
        "WHERE bootstrap_id=? AND bootstrap_generation=? "
        "ORDER BY ordinal LIMIT ?");
    binding_rows.Bind(
        1,
        requested_bootstrap_id.value());
    binding_rows.Bind(2, requested_generation);
    binding_rows.Bind(
        3,
        static_cast<std::int64_t>(
            kMaximumBootstrapExecutionHostBindings + 1U));
    std::vector<ProjectionExecutionHostBindingDTO> bindings;
    while (binding_rows.Step()) {
      if (bindings.size() >= kMaximumBootstrapExecutionHostBindings) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.execution_host_bindings", core::ProblemKind::cardinality);
      }
      if (binding_rows.Integer(0) !=
          static_cast<std::int64_t>(bindings.size())) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.execution_host_bindings", core::ProblemKind::incomplete);
      }
      bindings.push_back(ProjectionExecutionHostBindingDTO{
          CapabilityProviderBindingId(binding_rows.Text(1)),
          CapabilityProviderBindingRevision(binding_rows.Text(2)),
          RuntimeUnitId(binding_rows.Text(3)),
          RuntimeEpoch(binding_rows.Text(4)),
      });
    }

    ManagerBootstrapIntentDTO intent{
        BootstrapId(bootstrap_id),
        BootstrapGeneration(static_cast<std::uint64_t>(generation)),
        cell_id_,
        RetainedBundleId(retained_bundle_id),
        GraphRevision(graph_revision),
        std::move(bindings),
    };
    EncodedIntent encoded;
    try {
      encoded = EncodeIntent(intent);
    } catch (const core::ProblemError& error) {
      throw ManagerBootstrapJournalIntegrityError(
          core::ProblemError(error.problem())
              .Within("manager_bootstrap_intents.request")
              .problem());
    } catch (const std::exception&) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents", core::ProblemKind::integrity_failed);
    }
    if (encoded.native_bindings_digest != stored_binding_digest ||
        encoded.intent_digest != stored_intent_digest) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.intent_digest", core::ProblemKind::mismatch);
    }
    return PersistedManagerBootstrapIntent{
        std::move(intent), ContentDigest(stored_intent_digest)};
  }

  std::optional<PersistedManagerBootstrapAcceptedTarget>
  AcceptedTargetLocked(
      const PersistedManagerBootstrapIntent& intent) const {
    Statement row(
        database_,
        "SELECT bootstrap_id,bootstrap_generation,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "candidate_scene_id,candidate_scene_revision_id,"
        "candidate_scene_content_hash,accepted_target_digest "
        "FROM manager_bootstrap_accepted_targets "
        "WHERE bootstrap_id=? AND bootstrap_generation=?");
    row.Bind(1, intent.intent.bootstrap_id.value());
    row.Bind(
        2,
        CheckedSigned(
            intent.intent.bootstrap_generation.value(),
            "bootstrap_generation"));
    if (!row.Step()) {
      return std::nullopt;
    }
    const auto bootstrap_id = row.Text(0);
    const auto generation = row.Integer(1);
    const auto retained_bundle_id = row.Text(2);
    const auto graph_revision = row.Text(3);
    const auto scene_id = row.Text(4);
    const auto scene_revision_id = row.Integer(5);
    const auto scene_content_hash = row.Text(6);
    const auto stored_digest = row.Text(7);
    if (row.Step()) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_accepted_targets.apply_id", core::ProblemKind::duplicate);
    }
    if (generation <= 0 || scene_revision_id <= 0) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_accepted_targets.apply_generation", core::ProblemKind::invalid_value);
    }
    ManagerBootstrapAcceptedTargetDTO accepted_target{
        BootstrapId(bootstrap_id),
        BootstrapGeneration(static_cast<std::uint64_t>(generation)),
        ProjectionRevisionDTO{
            RetainedBundleId(retained_bundle_id),
            GraphRevision(graph_revision),
            SceneRevision{
                SceneId(scene_id),
                static_cast<std::uint64_t>(scene_revision_id),
                ContentDigest(scene_content_hash),
            },
        },
    };
    EncodedAcceptedTarget encoded;
    try {
      encoded = EncodeAcceptedTarget(cell_id_, accepted_target);
    } catch (const core::ProblemError& error) {
      throw ManagerBootstrapJournalIntegrityError(
          core::ProblemError(error.problem())
              .Within("manager_bootstrap_accepted_targets.request")
              .problem());
    } catch (const std::exception&) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_accepted_targets", core::ProblemKind::integrity_failed);
    }
    if (accepted_target.bootstrap_id != intent.intent.bootstrap_id ||
        accepted_target.bootstrap_generation !=
            intent.intent.bootstrap_generation ||
        accepted_target.canonical_empty_target.retained_bundle_id !=
            intent.intent.canonical_empty_retained_bundle_id ||
        accepted_target.canonical_empty_target.graph_revision !=
            intent.intent.canonical_empty_graph_revision ||
        encoded.accepted_target_digest != stored_digest) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_accepted_targets", core::ProblemKind::mismatch);
    }
    return PersistedManagerBootstrapAcceptedTarget{
        std::move(accepted_target), ContentDigest(stored_digest)};
  }

  ManagerBootstrapJournalSnapshot SnapshotLocked() const {
    std::optional<PersistedManagerBootstrapIntent> intent;
    std::optional<PersistedManagerBootstrapAcceptedTarget> accepted;
    const auto bootstrap_id = StoredBootstrapIdLocked();
    if (bootstrap_id.has_value()) {
      const auto high_water = GenerationHighWaterLocked(*bootstrap_id);
      if (!high_water.has_value()) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_generation", core::ProblemKind::missing);
      }
      intent = IntentLocked(*bootstrap_id, *high_water);
      if (!intent.has_value()) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_generation", core::ProblemKind::missing);
      }
      accepted = AcceptedTargetLocked(*intent);
    }
    ManagerBootstrapJournalSnapshot snapshot{
        cell_id_,
        ManagerBootstrapJournalPhase::kEmpty,
        intent,
        accepted,
    };
    if (accepted.has_value()) {
      snapshot.phase =
          ManagerBootstrapJournalPhase::kAcceptedTargetPersisted;
    } else if (intent.has_value()) {
      snapshot.phase = ManagerBootstrapJournalPhase::kIntentPersisted;
    }
    if (!snapshot.valid()) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents", core::ProblemKind::mismatch);
    }
    return snapshot;
  }

  ManagerBootstrapJournalIntegrityReport VerifyIntegrityLocked() const {
    Statement integrity(database_, "PRAGMA integrity_check");
    if (!integrity.Step() || integrity.Text(0) != "ok" ||
        integrity.Step()) {
      throw ManagerBootstrapJournalIntegrityError("sqlite", core::ProblemKind::integrity_failed);
    }
    Statement foreign_keys(database_, "PRAGMA foreign_key_check");
    if (foreign_keys.Step()) {
      throw ManagerBootstrapJournalIntegrityError("sqlite", core::ProblemKind::integrity_failed);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ManagerBootstrapJournalIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    if (page_count < 0 || page_size <= 0 ||
        page_count >
            kMaximumBootstrapJournalDatabasePageImageBytes / page_size) {
      throw ManagerBootstrapJournalLimitError("sqlite.page_image", core::ProblemKind::too_large);
    }
    const auto intent_count = ScalarInteger(
        database_, "SELECT COUNT(*) FROM manager_bootstrap_intents");
    const auto binding_count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM manager_bootstrap_execution_host_bindings");
    const auto accepted_count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM manager_bootstrap_accepted_targets");
    constexpr auto kMaximumBindingRows =
        static_cast<std::int64_t>(kMaximumBootstrapAttempts) *
        static_cast<std::int64_t>(
            kMaximumBootstrapExecutionHostBindings);
    if (intent_count < 0 ||
        intent_count >
            static_cast<std::int64_t>(kMaximumBootstrapAttempts) ||
        accepted_count < 0 || accepted_count > intent_count ||
        binding_count < 0 ||
        binding_count > kMaximumBindingRows ||
        (intent_count == 0 && (binding_count != 0 || accepted_count != 0))) {
      throw ManagerBootstrapJournalIntegrityError("bootstrap_journal_metadata", core::ProblemKind::cardinality);
    }

    Statement attempts(
        database_,
        "SELECT bootstrap_id,bootstrap_generation "
        "FROM manager_bootstrap_intents "
        "ORDER BY bootstrap_generation LIMIT ?");
    attempts.Bind(
        1,
        static_cast<std::int64_t>(kMaximumBootstrapAttempts + 1U));
    std::optional<BootstrapId> bootstrap_id;
    std::int64_t expected_generation = 1;
    std::int64_t observed_binding_count = 0;
    std::int64_t observed_accepted_count = 0;
    while (attempts.Step()) {
      const auto row_bootstrap_id = BootstrapId(attempts.Text(0));
      const auto row_generation = attempts.Integer(1);
      if (!bootstrap_id.has_value()) {
        bootstrap_id = row_bootstrap_id;
      }
      if (row_bootstrap_id != *bootstrap_id ||
          row_generation != expected_generation) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents.apply_generation", core::ProblemKind::incomplete);
      }
      const auto intent =
          IntentLocked(row_bootstrap_id, row_generation);
      if (!intent.has_value()) {
        throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents", core::ProblemKind::missing);
      }
      observed_binding_count += static_cast<std::int64_t>(
          intent->intent.execution_host_bindings.size());
      if (AcceptedTargetLocked(*intent).has_value()) {
        ++observed_accepted_count;
      }
      ++expected_generation;
    }
    if (expected_generation - 1 != intent_count ||
        observed_binding_count != binding_count ||
        observed_accepted_count != accepted_count) {
      throw ManagerBootstrapJournalIntegrityError("manager_bootstrap_intents", core::ProblemKind::mismatch);
    }

    const auto snapshot = SnapshotLocked();
    std::optional<BootstrapGeneration> high_water;
    if (bootstrap_id.has_value()) {
      high_water = BootstrapGeneration(
          static_cast<std::uint64_t>(expected_generation - 1));
    }
    return {
        cell_id_,
        std::string(kManagerBootstrapJournalSchemaId),
        kManagerBootstrapJournalSchemaVersion,
        content_identity::sha256_digest(
              detail::kEmbeddedManagerBootstrapJournalSchema),
        intent_count,
        binding_count,
        accepted_count,
        bootstrap_id,
        high_water,
        snapshot.phase,
    };
  }

  struct HeldAttempt final {
    PersistedManagerBootstrapIntent intent;
    std::optional<PersistedManagerBootstrapAcceptedTarget> accepted_target;
  };

  // Loads the records of a reopened file at open; a new file loads nothing.
  void LoadLocked() {
    const auto bootstrap_id = StoredBootstrapIdLocked();
    if (!bootstrap_id.has_value()) {
      return;
    }
    const auto high_water = GenerationHighWaterLocked(*bootstrap_id);
    for (std::int64_t generation = 1; generation <= *high_water;
         ++generation) {
      auto intent = IntentLocked(*bootstrap_id, generation);
      auto accepted_target = AcceptedTargetLocked(*intent);
      held_binding_count_ += static_cast<std::int64_t>(
          intent->intent.execution_host_bindings.size());
      if (accepted_target.has_value()) {
        ++held_accepted_count_;
      }
      held_.push_back(
          HeldAttempt{std::move(*intent), std::move(accepted_target)});
    }
  }

  std::optional<BootstrapId> HeldBootstrapIdLocked() const {
    if (held_.empty()) {
      return std::nullopt;
    }
    return held_.front().intent.intent.bootstrap_id;
  }

  std::optional<std::int64_t> HeldHighWaterLocked(
      const BootstrapId& bootstrap_id) const {
    if (held_.empty() ||
        held_.front().intent.intent.bootstrap_id != bootstrap_id) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(held_.size());
  }

  HeldAttempt* HeldAttemptLocked(
      const BootstrapId& bootstrap_id,
      const std::int64_t generation) {
    const auto high_water = HeldHighWaterLocked(bootstrap_id);
    if (!high_water.has_value() || generation < 1 ||
        generation > *high_water) {
      return nullptr;
    }
    return &held_[static_cast<std::size_t>(generation - 1)];
  }

  ManagerBootstrapJournalSnapshot HeldSnapshotLocked() const {
    ManagerBootstrapJournalSnapshot snapshot{
        cell_id_,
        ManagerBootstrapJournalPhase::kEmpty,
        std::nullopt,
        std::nullopt,
    };
    if (!held_.empty()) {
      snapshot.intent = held_.back().intent;
      snapshot.accepted_target = held_.back().accepted_target;
      snapshot.phase = snapshot.accepted_target.has_value() ?
          ManagerBootstrapJournalPhase::kAcceptedTargetPersisted :
          ManagerBootstrapJournalPhase::kIntentPersisted;
    }
    return snapshot;
  }

  ManagerBootstrapJournalIntegrityReport HeldIntegrityReportLocked() const {
    std::optional<BootstrapGeneration> high_water;
    if (!held_.empty()) {
      high_water =
          BootstrapGeneration(static_cast<std::uint64_t>(held_.size()));
    }
    return {
        cell_id_,
        std::string(kManagerBootstrapJournalSchemaId),
        kManagerBootstrapJournalSchemaVersion,
        content_identity::sha256_digest(
              detail::kEmbeddedManagerBootstrapJournalSchema),
        static_cast<std::int64_t>(held_.size()),
        held_binding_count_,
        held_accepted_count_,
        HeldBootstrapIdLocked(),
        high_water,
        HeldSnapshotLocked().phase,
    };
  }

  std::filesystem::path database_path_;
  CellId cell_id_;
  sqlite3* database_{};
  mutable std::mutex mutex_;
  bool closed_{};
  // Index is the bootstrap generation minus one.
  std::vector<HeldAttempt> held_;
  std::int64_t held_binding_count_{};
  std::int64_t held_accepted_count_{};
  std::unique_ptr<persistence::SqliteRecordWriter> owned_writer_;
  persistence::SqliteRecordWriter* writer_{};
  persistence::SqliteRecordWriter::StoreSlot slot_{};
};

SqliteManagerBootstrapJournal::SqliteManagerBootstrapJournal(
    std::filesystem::path database_path,
    CellId cell_id,
    persistence::SqliteRecordWriter* record_writer)
    : impl_(std::make_unique<Impl>(
          std::move(database_path), std::move(cell_id), record_writer)) {}

SqliteManagerBootstrapJournal::~SqliteManagerBootstrapJournal() = default;

SqliteManagerBootstrapJournal::SqliteManagerBootstrapJournal(
    SqliteManagerBootstrapJournal&&) noexcept = default;

SqliteManagerBootstrapJournal&
SqliteManagerBootstrapJournal::operator=(
    SqliteManagerBootstrapJournal&&) noexcept = default;

const std::filesystem::path&
SqliteManagerBootstrapJournal::database_path() const noexcept {
  return impl_->database_path_;
}

const CellId& SqliteManagerBootstrapJournal::cell_id() const noexcept {
  return impl_->cell_id_;
}

ManagerBootstrapIntentWriteResult
SqliteManagerBootstrapJournal::EnsureIntent(
    const ManagerBootstrapIntentDTO& intent) {
  const auto encoded = EncodeIntent(intent);
  if (intent.cell_id != impl_->cell_id_) {
    throw ManagerBootstrapJournalConflictError("cell_id", core::ProblemKind::mismatch);
  }
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  if (const auto* existing =
          impl_->HeldAttemptLocked(intent.bootstrap_id, encoded.generation);
      existing != nullptr) {
    if (existing->intent.intent != intent ||
        existing->intent.intent_digest.value() != encoded.intent_digest) {
      throw ManagerBootstrapJournalConflictError("apply_id", core::ProblemKind::mismatch);
    }
    return {existing->intent, false};
  }

  const auto stored_bootstrap_id = impl_->HeldBootstrapIdLocked();
  if (stored_bootstrap_id.has_value() &&
      *stored_bootstrap_id != intent.bootstrap_id) {
    throw ManagerBootstrapJournalConflictError("bootstrap_id", core::ProblemKind::mismatch);
  }
  const auto high_water = impl_->HeldHighWaterLocked(intent.bootstrap_id);
  if (high_water.has_value() &&
      *high_water == std::numeric_limits<std::int64_t>::max()) {
    throw ManagerBootstrapJournalLimitError("bootstrap_generation", core::ProblemKind::too_large);
  }
  const auto expected_generation =
      high_water.has_value() ? *high_water + 1 : 1;
  if (encoded.generation != expected_generation) {
    throw ManagerBootstrapJournalConflictError("bootstrap_generation", core::ProblemKind::mismatch);
  }
  if (impl_->held_.size() >= kMaximumBootstrapAttempts) {
    throw ManagerBootstrapJournalLimitError("accept_intent", core::ProblemKind::too_large);
  }

  persistence::SqliteRecord record;
  record
      .Statement(
          "INSERT INTO manager_bootstrap_intents ("
          "bootstrap_id,bootstrap_generation,"
          "canonical_empty_retained_bundle_id,"
          "canonical_empty_graph_revision,"
          "execution_host_binding_set_digest,intent_digest"
          ") VALUES (?,?,?,?,?,?)")
      .Bind(1, intent.bootstrap_id.value())
      .Bind(2, encoded.generation)
      .Bind(3, intent.canonical_empty_retained_bundle_id.value())
      .Bind(4, intent.canonical_empty_graph_revision.value())
      .Bind(5, encoded.native_bindings_digest)
      .Bind(6, encoded.intent_digest);
  for (std::size_t index = 0U;
       index < intent.execution_host_bindings.size();
       ++index) {
    const auto& binding = intent.execution_host_bindings[index];
    record
        .Statement(
            "INSERT INTO manager_bootstrap_execution_host_bindings ("
            "bootstrap_id,bootstrap_generation,ordinal,provider_binding_id,"
            "provider_binding_revision,runtime_unit_id,runtime_epoch"
            ") VALUES (?,?,?,?,?,?,?)")
        .Bind(1, intent.bootstrap_id.value())
        .Bind(2, encoded.generation)
        .Bind(3, static_cast<std::int64_t>(index))
        .Bind(4, binding.provider_binding_id.value())
        .Bind(5, binding.provider_binding_revision.value())
        .Bind(6, binding.runtime_unit_id.value())
        .Bind(7, binding.runtime_epoch.value());
  }
  PersistedManagerBootstrapIntent stored{
      intent, ContentDigest(encoded.intent_digest)};
  impl_->held_.push_back(Impl::HeldAttempt{stored, std::nullopt});
  impl_->held_binding_count_ +=
      static_cast<std::int64_t>(intent.execution_host_bindings.size());
  impl_->writer_->Post(impl_->slot_, std::move(record));
  return {std::move(stored), true};
}

ManagerBootstrapAcceptedTargetWriteResult
SqliteManagerBootstrapJournal::RecordAcceptedTarget(
    const ManagerBootstrapAcceptedTargetDTO& accepted_target) {
  const auto encoded =
      EncodeAcceptedTarget(impl_->cell_id_, accepted_target);
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  auto* const attempt = impl_->HeldAttemptLocked(
      accepted_target.bootstrap_id, encoded.bootstrap_generation);
  if (attempt == nullptr) {
    throw ManagerBootstrapJournalConflictError("accepted_target.apply_generation", core::ProblemKind::stale);
  }
  const auto& intent = attempt->intent;
  if (accepted_target.bootstrap_id != intent.intent.bootstrap_id ||
      accepted_target.bootstrap_generation !=
          intent.intent.bootstrap_generation ||
      accepted_target.canonical_empty_target.retained_bundle_id !=
          intent.intent.canonical_empty_retained_bundle_id ||
      accepted_target.canonical_empty_target.graph_revision !=
          intent.intent.canonical_empty_graph_revision) {
    throw ManagerBootstrapJournalConflictError("accepted_target.intent_digest", core::ProblemKind::mismatch);
  }
  if (attempt->accepted_target.has_value()) {
    const auto& existing = *attempt->accepted_target;
    if (existing.accepted_target != accepted_target ||
        existing.accepted_target_digest.value() !=
            encoded.accepted_target_digest) {
      throw ManagerBootstrapJournalConflictError("manager_bootstrap_accepted_targets.apply_generation", core::ProblemKind::duplicate);
    }
    return {existing, false};
  }

  const auto high_water =
      impl_->HeldHighWaterLocked(accepted_target.bootstrap_id);
  if (!high_water.has_value() ||
      *high_water != encoded.bootstrap_generation) {
    throw ManagerBootstrapJournalConflictError("accepted_target.apply_generation", core::ProblemKind::stale);
  }

  persistence::SqliteRecord record;
  record
      .Statement(
          "INSERT INTO manager_bootstrap_accepted_targets ("
          "bootstrap_id,bootstrap_generation,"
          "candidate_retained_bundle_id,candidate_graph_revision,"
          "candidate_scene_id,candidate_scene_revision_id,"
          "candidate_scene_content_hash,accepted_target_digest"
          ") VALUES (?,?,?,?,?,?,?,?)")
      .Bind(1, accepted_target.bootstrap_id.value())
      .Bind(2, encoded.bootstrap_generation)
      .Bind(
          3, accepted_target.canonical_empty_target.retained_bundle_id.value())
      .Bind(4, accepted_target.canonical_empty_target.graph_revision.value())
      .Bind(
          5,
          accepted_target.canonical_empty_target.scene_revision.scene_id
              .value())
      .Bind(6, encoded.scene_revision_id)
      .Bind(
          7,
          accepted_target.canonical_empty_target.scene_revision.content_hash
              .value())
      .Bind(8, encoded.accepted_target_digest);
  attempt->accepted_target = PersistedManagerBootstrapAcceptedTarget{
      accepted_target, ContentDigest(encoded.accepted_target_digest)};
  ++impl_->held_accepted_count_;
  impl_->writer_->Post(impl_->slot_, std::move(record));
  return {*attempt->accepted_target, true};
}

std::optional<BootstrapGeneration>
SqliteManagerBootstrapJournal::ReadBootstrapGenerationHighWater(
    const BootstrapId& bootstrap_id) const {
  ValidateBoundedIdentity(bootstrap_id.value(), "bootstrap_id");
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  const auto stored_bootstrap_id = impl_->HeldBootstrapIdLocked();
  if (stored_bootstrap_id.has_value() &&
      *stored_bootstrap_id != bootstrap_id) {
    throw ManagerBootstrapJournalConflictError("bootstrap_id", core::ProblemKind::mismatch);
  }
  const auto high_water = impl_->HeldHighWaterLocked(bootstrap_id);
  if (!high_water.has_value()) {
    return std::nullopt;
  }
  return BootstrapGeneration(
      static_cast<std::uint64_t>(*high_water));
}

ManagerBootstrapJournalSnapshot
SqliteManagerBootstrapJournal::ReadSnapshot() const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->HeldSnapshotLocked();
}

// Answers from memory; the file itself is verified once, at open.
ManagerBootstrapJournalIntegrityReport
SqliteManagerBootstrapJournal::VerifyIntegrity() const {
  std::lock_guard lock(impl_->mutex_);
  impl_->RequireOpen();
  return impl_->HeldIntegrityReportLocked();
}

void SqliteManagerBootstrapJournal::Close() {
  impl_->Close();
}

}  // namespace manyforge::component_manager
