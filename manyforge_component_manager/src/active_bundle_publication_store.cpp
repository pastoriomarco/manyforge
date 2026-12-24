#include "manyforge_component_manager/active_bundle_publication_store.hpp"

#include "embedded_active_bundle_publication_schema.hpp"
#include "sqlite_store_startup_internal.hpp"
#include <manyforge_core/types/projection_common.hpp>
#include <charconv>
#include <manyforge_persistence/sqlite_read_only_preflight.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <sqlite3.h>

#if SQLITE_VERSION_NUMBER < 3037000
#error "active-bundle publication storage requires SQLite 3.37.0 or newer"
#endif

#ifndef SQLITE_OPEN_NOFOLLOW
#error "active-bundle publication storage requires SQLITE_OPEN_NOFOLLOW"
#endif

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::component_manager {
namespace {

using manyforge::core::ActiveBundlePublicationGeneration;
using manyforge::core::ActiveBundlePublicationReceiptDTO;
using manyforge::core::ActiveBundlePublicationRequestDTO;
using manyforge::core::BootstrapPublicationTransactionDTO;
using manyforge::core::ContentDigest;
using manyforge::core::ErrorDTO;
using manyforge::core::NamedApplyPublicationTransactionDTO;
using manyforge::core::Result;

constexpr std::string_view kDigestApiVersion =
    "manyforge.active-bundle-publication-store.v2";
constexpr int kBusyTimeoutMilliseconds = 10000;
constexpr std::int64_t kWalCheckpointTargetBytes =
    16LL * 1024LL * 1024LL;
constexpr std::int64_t kExpectedSchemaObjectCardinality = 8;

[[noreturn]] void ThrowSqlite(
    sqlite3* database,
    const int result,
    const std::string_view operation) {
  const std::string detail =
      database == nullptr ? sqlite3_errstr(result) : sqlite3_errmsg(database);
  if (result == SQLITE_FULL || result == SQLITE_TOOBIG) {
    throw ActiveBundlePublicationLimitError(
        std::string(operation), core::ProblemKind::too_large, std::nullopt,
        detail);
  }
  if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
    throw ActiveBundlePublicationConflictError(
        std::string(operation), core::ProblemKind::not_allowed, std::nullopt,
        detail);
  }
  if (result == SQLITE_CONSTRAINT) {
    throw ActiveBundlePublicationConflictError(
        std::string(operation), core::ProblemKind::mismatch, std::nullopt,
        detail);
  }
  throw ActiveBundlePublicationStoreError(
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
      throw ActiveBundlePublicationLimitError(
          "sqlite.exec", core::ProblemKind::too_large, std::nullopt, detail);
    }
    if (result == SQLITE_BUSY || result == SQLITE_LOCKED) {
      throw ActiveBundlePublicationConflictError(
          "sqlite.exec", core::ProblemKind::not_allowed, std::nullopt, detail);
    }
    if (result == SQLITE_CONSTRAINT) {
      throw ActiveBundlePublicationConflictError(
          "sqlite.exec", core::ProblemKind::mismatch, std::nullopt, detail);
    }
    throw ActiveBundlePublicationStoreError(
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
      throw ActiveBundlePublicationIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
    }
    const auto* text = sqlite3_column_text(statement_, column);
    if (text == nullptr) {
      throw ActiveBundlePublicationIntegrityError("sqlite.column", core::ProblemKind::missing);
    }
    return {
        reinterpret_cast<const char*>(text),
        static_cast<std::size_t>(sqlite3_column_bytes(statement_, column)),
    };
  }

  [[nodiscard]] std::int64_t Integer(const int column) const {
    if (sqlite3_column_type(statement_, column) != SQLITE_INTEGER) {
      throw ActiveBundlePublicationIntegrityError("sqlite.column", core::ProblemKind::wrong_type);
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
    throw ActiveBundlePublicationIntegrityError("sqlite", core::ProblemKind::missing);
  }
  const auto result = statement.Integer(0);
  if (statement.Step()) {
    throw ActiveBundlePublicationIntegrityError("sqlite", core::ProblemKind::cardinality);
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
      throw ActiveBundlePublicationIntegrityError("sqlite.schema", core::ProblemKind::cardinality);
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
      throw ActiveBundlePublicationStoreError(
          "database_path", core::ProblemKind::integrity_failed, std::nullopt,
          detail);
    }
    try {
      Exec(database, detail::kEmbeddedActiveBundlePublicationSchema);
      auto objects = ReadSchemaObjects(database);
      if (objects.size() !=
          static_cast<std::size_t>(kExpectedSchemaObjectCardinality)) {
        throw ActiveBundlePublicationStoreError("sqlite.schema", core::ProblemKind::cardinality);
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
      value.size() > kMaximumActiveBundlePublicationIdentifierBytes ||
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
    CanonicalValue::Object members) {
  return content_identity::framed_sha256(
      domain, kDigestApiVersion, CanonicalValue(std::move(members)));
}

enum class TransactionKind {
  kBootstrap,
  kNamedApply,
};

// A named Apply's transaction id is its Apply number in decimal (contract
// 1.16.1); anything else is a corrupt row.
[[nodiscard]] std::uint64_t ApplyNumberText(const std::string &text) {
  std::uint64_t value = 0U;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0U ||
      std::to_string(value) != text)
    throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.transaction_id", core::ProblemKind::invalid_value);
  return value;
}

struct RequestEncoding final {
  TransactionKind kind;
  std::string transaction_id;
  std::int64_t transaction_generation;
  std::int64_t projection_stage_generation;
  std::int64_t expected_previous_generation;
  std::int64_t scene_revision_id;
};

// A receipt's transaction identity, as Publish replay looks it up.
using TransactionKey = std::tuple<TransactionKind, std::string, std::int64_t>;

TransactionKey KeyOf(const RequestEncoding& encoded) {
  return {encoded.kind, encoded.transaction_id,
          encoded.transaction_generation};
}

std::string_view ToString(const TransactionKind kind) {
  switch (kind) {
    case TransactionKind::kBootstrap:
      return "bootstrap";
    case TransactionKind::kNamedApply:
      return "named_apply";
  }
  throw core::ProblemError("publication_transaction.kind", core::ProblemKind::invalid_value);
}

TransactionKind ParseTransactionKind(const std::string_view value) {
  if (value == "bootstrap") {
    return TransactionKind::kBootstrap;
  }
  if (value == "named_apply") {
    return TransactionKind::kNamedApply;
  }
  throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.transaction_kind", core::ProblemKind::invalid_value);
}

RequestEncoding ValidateAndEncodeRequest(
    const ActiveBundlePublicationRequestDTO& request) {
  if (!request.valid()) {
    throw core::ProblemError("publication_request", core::ProblemKind::invalid_value);
  }
  ValidateDigest(
      request.candidate_retained_bundle_id.value(),
      "candidate_retained_bundle_id");
  ValidateDigest(
      request.candidate_graph_revision.value(),
      "candidate_graph_revision");
  ValidateBoundedIdentity(
      request.candidate_projection_revision.scene_revision.scene_id.value(),
      "candidate_scene_id");
  ValidateDigest(
      request.candidate_projection_revision.scene_revision.content_hash.value(),
      "candidate_scene_content_hash");
  ValidateDigest(
      request.private_materialization_content_digest.value(),
      "private_materialization_content_digest");
  RequestEncoding encoded{
      TransactionKind::kBootstrap,
      {},
      0,
      0,
      0,
      CheckedSigned(
          request.candidate_projection_revision.scene_revision.revision_id,
          "candidate_scene_revision_id"),
  };
  std::visit(
      [&encoded](const auto& transaction) {
        using Transaction = std::decay_t<decltype(transaction)>;
        if constexpr (
            std::is_same_v<Transaction,
                           NamedApplyPublicationTransactionDTO>) {
          encoded.kind = TransactionKind::kNamedApply;
          encoded.transaction_id = std::to_string(transaction.apply_id.value());
          encoded.transaction_generation = CheckedSigned(
              transaction.apply_generation.value(), "apply_generation");
          // Version-1 storage used a per-Stage coordinate. Idle maintenance
          // has one initialization, so the compatibility coordinate is fixed.
          encoded.projection_stage_generation = 1;
        } else {
          encoded.kind = TransactionKind::kBootstrap;
          encoded.transaction_id = transaction.bootstrap_id.value();
          encoded.transaction_generation = CheckedSigned(
              transaction.bootstrap_generation.value(),
              "bootstrap_generation");
        }
      },
      request.transaction_ref);
  ValidateBoundedIdentity(encoded.transaction_id, "transaction_id");
  if (request.expected_previous_publication_generation.has_value()) {
    encoded.expected_previous_generation = CheckedSigned(
        request.expected_previous_publication_generation->value(),
        "expected_previous_publication_generation");
  }
  return encoded;
}

std::string PublicationRequestDigest(
    const core::CellId& cell_id,
    const ActiveBundlePublicationRequestDTO& request,
    const RequestEncoding& encoded,
    const ContentDigest& compatibility_retirement_digest) {
  ValidateDigest(compatibility_retirement_digest.value(),
                 "stored compatibility retirement digest");
  return SemanticDigest(
      "publication-request",
      {
          {"candidate_graph_revision",
           Text(request.candidate_graph_revision.value())},
          {"candidate_retained_bundle_id",
           Text(request.candidate_retained_bundle_id.value())},
          {"candidate_scene_content_hash",
           Text(request.candidate_projection_revision.scene_revision
                    .content_hash.value())},
          {"candidate_scene_id",
           Text(request.candidate_projection_revision.scene_revision.scene_id
                    .value())},
          {"candidate_scene_revision_id",
           nonnegative_int64_value(encoded.scene_revision_id)},
          {"cell_id", Text(cell_id.value())},
          {"expected_previous_publication_generation",
           nonnegative_int64_value(encoded.expected_previous_generation)},
          {"obsolete_managed_command_surfaces_retired_evidence_digest",
           Text(compatibility_retirement_digest.value())},
          {"private_materialization_content_digest",
           Text(request.private_materialization_content_digest.value())},
          {"projection_stage_generation",
           nonnegative_int64_value(encoded.projection_stage_generation)},
          {"transaction_generation",
           nonnegative_int64_value(encoded.transaction_generation)},
          {"transaction_id", Text(encoded.transaction_id)},
          {"transaction_kind", Text(ToString(encoded.kind))},
      });
}

std::string PublicPointerDigest(
    const core::CellId& cell_id,
    const std::int64_t publication_generation,
    const std::string_view request_digest) {
  return SemanticDigest(
      "public-pointer",
      {
          {"cell_id", Text(cell_id.value())},
          {"publication_generation",
           nonnegative_int64_value(publication_generation)},
          {"request_digest", Text(request_digest)},
      });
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
            kMaximumActiveBundlePublicationDatabasePageImageBytes)) {
      throw ActiveBundlePublicationLimitError("database_path", core::ProblemKind::too_large);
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

void ValidatePublicationStoreMetadata(
    sqlite3* database,
    const core::CellId& cell_id) {
  Statement row(database, "SELECT * FROM publication_store_metadata");
  if (!row.Step() || row.Integer(0) != 1 ||
      row.Text(1) != kActiveBundlePublicationStoreSchemaId ||
      row.Integer(2) != kActiveBundlePublicationStoreSchemaVersion ||
      row.Text(3) !=
          content_identity::sha256_digest(
              detail::kEmbeddedActiveBundlePublicationSchema)) {
    throw ActiveBundlePublicationIntegrityError("publication_store_metadata", core::ProblemKind::mismatch);
  }
  if (row.Text(4) != cell_id.value()) {
    throw ActiveBundlePublicationConflictError("cell_id", core::ProblemKind::mismatch);
  }
  if (row.Integer(5) != kMaximumActiveBundlePublicationReceipts ||
      row.Integer(6) !=
          kMaximumActiveBundlePublicationDatabasePageImageBytes) {
    throw ActiveBundlePublicationIntegrityError("publication_store_metadata.limits", core::ProblemKind::mismatch);
  }
  if (row.Step()) {
    throw ActiveBundlePublicationIntegrityError("publication_store_metadata", core::ProblemKind::cardinality);
  }
}

void ValidatePublicationStoreIdentityAndSchema(
    sqlite3* database,
    const core::CellId& cell_id) {
  const auto existing = ReadSchemaObjects(database);
  const auto application_id =
      ScalarInteger(database, "PRAGMA application_id");
  const auto user_version =
      ScalarInteger(database, "PRAGMA user_version");
  if (existing.empty()) {
    if (application_id != 0 || user_version != 0) {
      throw ActiveBundlePublicationIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    return;
  }
  if (application_id != kActiveBundlePublicationStoreSqliteApplicationId) {
    throw ActiveBundlePublicationIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
  }
  if (user_version != kActiveBundlePublicationStoreSchemaVersion) {
    throw ActiveBundlePublicationIntegrityError("sqlite.user_version", core::ProblemKind::version_unsupported);
  }
  if (existing != ExpectedSchemaObjects()) {
    throw ActiveBundlePublicationIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
  }
  ValidatePublicationStoreMetadata(database, cell_id);
}

void PreflightPublicationStore(
    const std::filesystem::path& database_path,
    const core::CellId& cell_id) {
  try {
    static_cast<void>(persistence::PreflightExistingSqliteReadOnly(
        database_path,
        {
            static_cast<std::uintmax_t>(
                kMaximumActiveBundlePublicationDatabasePageImageBytes),
            static_cast<std::uintmax_t>(
                kMaximumActiveBundlePublicationDatabasePageImageBytes),
        },
        [&cell_id](sqlite3* database) {
          ValidatePublicationStoreIdentityAndSchema(database, cell_id);
        }));
  } catch (const persistence::SqliteReadOnlyPreflightError& error) {
    throw ActiveBundlePublicationIntegrityError(
        "sqlite.preflight", core::ProblemKind::integrity_failed, std::nullopt,
        error.what());
  }
}

struct StoredReceipt final {
  ActiveBundlePublicationReceiptDTO receipt;
  std::string request_digest;
};

}  // namespace

class SqliteActiveBundlePublicationStore::Impl final {
 public:
  Impl(
      std::filesystem::path database_path,
      core::CellId cell_id,
      persistence::SqliteRecordWriter* record_writer)
      : database_path_(ValidateDatabasePath(std::move(database_path))),
        cell_id_(std::move(cell_id)),
        schema_artifact_digest_(
            content_identity::sha256_digest(
              detail::kEmbeddedActiveBundlePublicationSchema)) {
    ValidateBoundedIdentity(cell_id_.value(), "cell_id");
    if (sqlite3_libversion_number() < 3037000) {
      throw ActiveBundlePublicationStoreError("sqlite.version", core::ProblemKind::unsupported);
    }
    auto startup_lock =
        sqlite_startup_internal::TryAcquireManagerSqliteStoreStartupLock(
            std::chrono::milliseconds(kBusyTimeoutMilliseconds));
    if (!startup_lock.owns_lock()) {
      throw ActiveBundlePublicationConflictError("startup_lock", core::ProblemKind::not_allowed);
    }
    PreflightPublicationStore(database_path_, cell_id_);
    const int flags =
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX |
        SQLITE_OPEN_NOFOLLOW;
    const auto result = sqlite3_open_v2(
        database_path_.string().c_str(), &database_, flags, nullptr);
    if (result != SQLITE_OK) {
      const std::string detail =
          database_ == nullptr ? sqlite3_errstr(result) :
                                 sqlite3_errmsg(database_);
      if (database_ != nullptr) {
        sqlite3_close(database_);
        database_ = nullptr;
      }
      throw ActiveBundlePublicationStoreError(
          "database_path", core::ProblemKind::integrity_failed, std::nullopt,
          detail);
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
      ValidatePublicationStoreIdentityAndSchema(database_, cell_id_);
      validation.Commit();
      InitializeOrValidateSchema();
      Transaction transaction(database_, "BEGIN");
      static_cast<void>(VerifyIntegrityLocked());
      ++complete_verifications_;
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
        "active-bundle-publication",
        "UPDATE publication_store_metadata SET records_lost = 1 "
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
      throw ActiveBundlePublicationStoreClosedError("journal", core::ProblemKind::not_allowed);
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
      throw ActiveBundlePublicationIntegrityError("sqlite.foreign_keys", core::ProblemKind::not_allowed);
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
          throw ActiveBundlePublicationIntegrityError("sqlite.journal_mode", core::ProblemKind::not_allowed);
        }
        break;
      } catch (const ActiveBundlePublicationConflictError&) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    Exec(database_, "PRAGMA synchronous = NORMAL");
    if (ScalarInteger(database_, "PRAGMA synchronous") != 1) {
      throw ActiveBundlePublicationIntegrityError("sqlite.synchronous", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA trusted_schema = OFF");
    if (ScalarInteger(database_, "PRAGMA trusted_schema") != 0) {
      throw ActiveBundlePublicationIntegrityError("sqlite.trusted_schema", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA recursive_triggers = OFF");
    if (ScalarInteger(database_, "PRAGMA recursive_triggers") != 0) {
      throw ActiveBundlePublicationIntegrityError("sqlite.recursive_triggers", core::ProblemKind::not_allowed);
    }
    Exec(database_, "PRAGMA wal_autocheckpoint = 1000");
    if (ScalarInteger(database_, "PRAGMA wal_autocheckpoint") != 1000) {
      throw ActiveBundlePublicationIntegrityError("sqlite.wal_autocheckpoint", core::ProblemKind::not_allowed);
    }
    const auto journal_size_limit = ScalarInteger(
        database_,
        "PRAGMA journal_size_limit = " +
            std::to_string(kWalCheckpointTargetBytes));
    if (journal_size_limit != kWalCheckpointTargetBytes) {
      throw ActiveBundlePublicationIntegrityError("sqlite.journal_size_limit", core::ProblemKind::not_allowed);
    }
    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    if (page_size <= 0) {
      throw ActiveBundlePublicationIntegrityError("sqlite.page_size", core::ProblemKind::invalid_value);
    }
    const auto maximum_pages = std::max<std::int64_t>(
        1,
        kMaximumActiveBundlePublicationDatabasePageImageBytes / page_size);
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    if (page_count < 0 || page_count > maximum_pages) {
      throw ActiveBundlePublicationLimitError("sqlite.page_image", core::ProblemKind::too_large);
    }
    const auto effective_maximum_pages = ScalarInteger(
        database_,
        "PRAGMA max_page_count = " + std::to_string(maximum_pages));
    if (effective_maximum_pages != maximum_pages) {
      throw ActiveBundlePublicationLimitError("sqlite.max_page_count", core::ProblemKind::too_large);
    }
    sqlite3_limit(
        database_,
        SQLITE_LIMIT_LENGTH,
        static_cast<int>(
            16U * kMaximumActiveBundlePublicationIdentifierBytes +
            64U * 1024U));
  }

  void InitializeOrValidateSchema() {
    std::lock_guard lock(mutex_);
    Transaction transaction(database_, "BEGIN EXCLUSIVE");
    const auto existing = ReadSchemaObjects(database_);
    if (existing.empty()) {
      if (ScalarInteger(database_, "PRAGMA application_id") != 0 ||
          ScalarInteger(database_, "PRAGMA user_version") != 0) {
        throw ActiveBundlePublicationIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
      }
      Exec(database_, detail::kEmbeddedActiveBundlePublicationSchema);
      Statement metadata(
          database_,
          "INSERT INTO publication_store_metadata ("
          "singleton,schema_id,schema_version,schema_artifact_digest,cell_id,"
          "maximum_receipts,maximum_main_database_page_image_bytes"
          ") VALUES (1,?,?,?,?,?,?)");
      metadata.Bind(1, kActiveBundlePublicationStoreSchemaId);
      metadata.Bind(2, kActiveBundlePublicationStoreSchemaVersion);
      metadata.Bind(
          3, content_identity::sha256_digest(
              detail::kEmbeddedActiveBundlePublicationSchema));
      metadata.Bind(4, cell_id_.value());
      metadata.Bind(5, kMaximumActiveBundlePublicationReceipts);
      metadata.Bind(
          6, kMaximumActiveBundlePublicationDatabasePageImageBytes);
      static_cast<void>(metadata.Step());
      Exec(
          database_,
          "INSERT INTO active_bundle_publication_head ("
          "singleton,publication_generation,request_digest,"
          "durable_public_pointer_content_digest"
          ") VALUES (1,0,'','')");
    } else if (
        !existing.contains({"table", "publication_store_metadata"})) {
      throw ActiveBundlePublicationIntegrityError("publication_store_metadata", core::ProblemKind::missing);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ActiveBundlePublicationIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    transaction.Commit();
  }

  void ValidateMetadataLocked() const {
    if (ScalarInteger(database_, "PRAGMA application_id") !=
        kActiveBundlePublicationStoreSqliteApplicationId) {
      throw ActiveBundlePublicationIntegrityError("sqlite.application_id", core::ProblemKind::mismatch);
    }
    if (ScalarInteger(database_, "PRAGMA user_version") !=
        kActiveBundlePublicationStoreSchemaVersion) {
      throw ActiveBundlePublicationIntegrityError("sqlite.user_version", core::ProblemKind::version_unsupported);
    }
    ValidatePublicationStoreMetadata(database_, cell_id_);
  }

  [[nodiscard]] StoredReceipt ReceiptFromRow(Statement& row) const {
    const auto publication_generation = row.Integer(0);
    const auto transaction_kind = ParseTransactionKind(row.Text(1));
    const auto transaction_id = row.Text(2);
    const auto transaction_generation = row.Integer(3);
    const auto projection_stage_generation = row.Integer(4);
    const auto expected_previous_generation = row.Integer(5);
    const auto candidate_retained_bundle_id = row.Text(6);
    const auto candidate_graph_revision = row.Text(7);
    const auto candidate_scene_id = row.Text(8);
    const auto candidate_scene_revision_id = row.Integer(9);
    const auto candidate_scene_content_hash = row.Text(10);
    const auto private_materialization_digest = row.Text(11);
    const auto compatibility_retirement_digest = row.Text(12);
    const auto request_digest = row.Text(13);
    const auto public_pointer_digest = row.Text(14);
    if (publication_generation <= 0 || transaction_generation <= 0 ||
        candidate_scene_revision_id <= 0 ||
        expected_previous_generation < 0 || projection_stage_generation < 0) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.generation", core::ProblemKind::invalid_value);
    }

    core::ActiveBundlePublicationTransactionRefDTO transaction_ref =
        transaction_kind == TransactionKind::kBootstrap
        ? core::ActiveBundlePublicationTransactionRefDTO{
              BootstrapPublicationTransactionDTO{
                  core::BootstrapId{transaction_id},
                  core::BootstrapGeneration{
                      static_cast<std::uint64_t>(transaction_generation)}}}
        : core::ActiveBundlePublicationTransactionRefDTO{
              NamedApplyPublicationTransactionDTO{
                  core::ApplyId{ApplyNumberText(transaction_id)},
                  core::ApplyGeneration{
                      static_cast<std::uint64_t>(transaction_generation)}}};
    std::optional<ActiveBundlePublicationGeneration> expected_previous;
    if (expected_previous_generation != 0) {
      expected_previous = ActiveBundlePublicationGeneration{
          static_cast<std::uint64_t>(expected_previous_generation)};
    }
    const ActiveBundlePublicationRequestDTO request{
        std::move(transaction_ref),
        core::ProjectionRevisionDTO{
            core::RetainedBundleId{candidate_retained_bundle_id},
            core::GraphRevision{candidate_graph_revision},
            core::SceneRevision{
                core::SceneId{candidate_scene_id},
                static_cast<std::uint64_t>(candidate_scene_revision_id),
                ContentDigest{candidate_scene_content_hash}}},
        core::RetainedBundleId{candidate_retained_bundle_id},
        core::GraphRevision{candidate_graph_revision},
        expected_previous,
        ContentDigest{private_materialization_digest},
    };
    RequestEncoding encoded;
    try {
      encoded = ValidateAndEncodeRequest(request);
    } catch (const core::ProblemError& error) {
      throw ActiveBundlePublicationIntegrityError(
          core::ProblemError(error.problem())
              .Within("manager_apply_publication_receipts.request")
              .problem());
    } catch (const std::invalid_argument&) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.request", core::ProblemKind::integrity_failed);
    }
    if ((encoded.kind == TransactionKind::kBootstrap &&
         projection_stage_generation != 0) ||
        (encoded.kind == TransactionKind::kNamedApply &&
         projection_stage_generation <= 0)) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.projection_stage_generation", core::ProblemKind::invalid_value);
    }
    encoded.projection_stage_generation = projection_stage_generation;
    const auto expected_request_digest =
        PublicationRequestDigest(cell_id_, request, encoded,
                                 ContentDigest{compatibility_retirement_digest});
    const auto expected_pointer_digest = PublicPointerDigest(
        cell_id_, publication_generation, expected_request_digest);
    if (request_digest != expected_request_digest ||
        public_pointer_digest != expected_pointer_digest) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.digest", core::ProblemKind::mismatch);
    }
    return StoredReceipt{
        ActiveBundlePublicationReceiptDTO{
            request,
            ActiveBundlePublicationGeneration{
                static_cast<std::uint64_t>(publication_generation)},
            ContentDigest{public_pointer_digest}},
        request_digest,
    };
  }

  struct Head final {
    std::int64_t generation;
    std::string request_digest;
    std::string pointer_digest;
  };

  [[nodiscard]] Head HeadLocked() const {
    Statement row(
        database_,
        "SELECT singleton,publication_generation,request_digest,"
        "durable_public_pointer_content_digest "
        "FROM active_bundle_publication_head");
    if (!row.Step() || row.Integer(0) != 1) {
      throw ActiveBundlePublicationIntegrityError("active_bundle_publication_head", core::ProblemKind::cardinality);
    }
    const Head result{row.Integer(1), row.Text(2), row.Text(3)};
    if (row.Step()) {
      throw ActiveBundlePublicationIntegrityError("active_bundle_publication_head", core::ProblemKind::cardinality);
    }
    return result;
  }

  struct HeldReceipt final {
    StoredReceipt stored;
    TransactionKey key;
  };

  // Loads the records of a reopened file at open; a new file loads nothing.
  // The open's complete verification has already checked them.
  void LoadLocked() {
    Statement rows(
        database_,
        "SELECT publication_generation,transaction_kind,transaction_id,"
        "transaction_generation,projection_stage_generation,"
        "expected_previous_publication_generation,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "candidate_scene_id,candidate_scene_revision_id,"
        "candidate_scene_content_hash,private_materialization_content_digest,"
        "obsolete_managed_command_surfaces_retired_evidence_digest,"
        "request_digest,durable_public_pointer_content_digest "
        "FROM active_bundle_publication_receipts "
        "ORDER BY publication_generation");
    while (rows.Step()) {
      auto stored = ReceiptFromRow(rows);
      const auto generation = static_cast<std::int64_t>(
          stored.receipt.publication_generation.value());
      auto key = KeyOf(ValidateAndEncodeRequest(stored.receipt.request));
      transaction_generations_.emplace(key, generation);
      receipts_.emplace(
          generation, HeldReceipt{std::move(stored), std::move(key)});
    }
    head_ = HeadLocked();
  }

  [[nodiscard]] ActiveBundlePublicationStoreIntegrityReport
  VerifyIntegrityLocked() const {
    Statement integrity(database_, "PRAGMA integrity_check");
    if (!integrity.Step() || integrity.Text(0) != "ok" ||
        integrity.Step()) {
      throw ActiveBundlePublicationIntegrityError("sqlite", core::ProblemKind::integrity_failed);
    }
    Statement foreign_keys(database_, "PRAGMA foreign_key_check");
    if (foreign_keys.Step()) {
      throw ActiveBundlePublicationIntegrityError("sqlite.foreign_keys", core::ProblemKind::integrity_failed);
    }
    ValidateMetadataLocked();
    if (ReadSchemaObjects(database_) != ExpectedSchemaObjects()) {
      throw ActiveBundlePublicationIntegrityError("sqlite.schema", core::ProblemKind::mismatch);
    }
    const auto count = ScalarInteger(
        database_,
        "SELECT COUNT(*) FROM active_bundle_publication_receipts");
    if (count < 0 || count > kMaximumActiveBundlePublicationReceipts) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts", core::ProblemKind::cardinality);
    }

    Statement rows(
        database_,
        "SELECT publication_generation,transaction_kind,transaction_id,"
        "transaction_generation,projection_stage_generation,"
        "expected_previous_publication_generation,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "candidate_scene_id,candidate_scene_revision_id,"
        "candidate_scene_content_hash,private_materialization_content_digest,"
        "obsolete_managed_command_surfaces_retired_evidence_digest,"
        "request_digest,durable_public_pointer_content_digest "
        "FROM active_bundle_publication_receipts "
        "ORDER BY publication_generation LIMIT ?");
    rows.Bind(1, kMaximumActiveBundlePublicationReceipts + 1);
    // Eviction removes the oldest receipts, so the retained receipts are one
    // contiguous generation window ending at the head (starting at 1 until the
    // first eviction).
    std::optional<StoredReceipt> last;
    std::int64_t observed_count = 0;
    std::int64_t first_generation = 0;
    while (rows.Step()) {
      ++observed_count;
      if (observed_count > kMaximumActiveBundlePublicationReceipts) {
        throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts", core::ProblemKind::cardinality);
      }
      auto receipt = ReceiptFromRow(rows);
      const auto generation = static_cast<std::int64_t>(
          receipt.receipt.publication_generation.value());
      if (observed_count == 1)
        first_generation = generation;
      const bool bootstrap =
          std::holds_alternative<BootstrapPublicationTransactionDTO>(
              receipt.receipt.request.transaction_ref);
      if (generation != first_generation + observed_count - 1 ||
          bootstrap != (generation == 1) ||
          receipt.receipt.request
                  .expected_previous_publication_generation.has_value() !=
              (generation != 1) ||
          (generation != 1 &&
           receipt.receipt.request
                   .expected_previous_publication_generation->value() !=
               static_cast<std::uint64_t>(generation - 1))) {
        throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts.apply_generation", core::ProblemKind::incomplete);
      }
      last = std::move(receipt);
    }
    if (observed_count != count) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts", core::ProblemKind::mismatch);
    }

    const auto head = HeadLocked();
    if (!last.has_value()) {
      if (head.generation != 0 || !head.request_digest.empty() ||
          !head.pointer_digest.empty()) {
        throw ActiveBundlePublicationIntegrityError("active_bundle_publication_head", core::ProblemKind::mismatch);
      }
    } else if (
        head.generation !=
            static_cast<std::int64_t>(
                last->receipt.publication_generation.value()) ||
        head.request_digest != last->request_digest ||
        head.pointer_digest !=
            last->receipt.durable_public_pointer_content_digest.value()) {
      throw ActiveBundlePublicationIntegrityError("active_bundle_publication_head", core::ProblemKind::mismatch);
    }

    const auto page_size = ScalarInteger(database_, "PRAGMA page_size");
    const auto page_count = ScalarInteger(database_, "PRAGMA page_count");
    if (page_size <= 0 || page_count < 0 ||
        page_count >
            kMaximumActiveBundlePublicationDatabasePageImageBytes /
                page_size) {
      throw ActiveBundlePublicationIntegrityError("sqlite.page_image", core::ProblemKind::too_large);
    }
    return ActiveBundlePublicationStoreIntegrityReport{
        cell_id_,
        std::string(kActiveBundlePublicationStoreSchemaId),
        kActiveBundlePublicationStoreSchemaVersion,
        content_identity::sha256_digest(
              detail::kEmbeddedActiveBundlePublicationSchema),
        count,
        ActiveBundlePublicationGeneration{
            static_cast<std::uint64_t>(head.generation)},
        head.pointer_digest,
    };
  }

  [[nodiscard]] ActiveBundlePublicationReceiptDTO Publish(
      const ActiveBundlePublicationRequestDTO& request) {
    const auto encoded = ValidateAndEncodeRequest(request);
    // Version-1 persisted receipts contain a retired-surface digest. New idle
    // maintenance has no retirement phase, so the already-authoritative
    // materialization digest is repeated in that compatibility-only column.
    const auto compatibility_retirement_digest =
        request.private_materialization_content_digest;
    const auto request_digest =
        PublicationRequestDigest(
            cell_id_, request, encoded, compatibility_retirement_digest);
    auto key = KeyOf(encoded);
    std::lock_guard lock(mutex_);
    RequireOpen();
    const auto current_generation = head_.generation;

    if (const auto existing = transaction_generations_.find(key);
        existing != transaction_generations_.end()) {
      const auto& receipt = receipts_.at(existing->second).stored.receipt;
      if (receipt.request != request) {
        throw ActiveBundlePublicationConflictError("manager_apply_publication_receipts.transaction", core::ProblemKind::duplicate);
      }
      return receipt;
    }
    if (encoded.expected_previous_generation != current_generation) {
      throw ActiveBundlePublicationConflictError("publication_generation", core::ProblemKind::stale);
    }
    if ((current_generation == 0) !=
        (encoded.kind == TransactionKind::kBootstrap)) {
      throw ActiveBundlePublicationConflictError("publication_transaction.kind", core::ProblemKind::not_allowed);
    }
    if (current_generation ==
        std::numeric_limits<std::int64_t>::max()) {
      throw ActiveBundlePublicationLimitError("publication_generation", core::ProblemKind::too_large);
    }
    const auto publication_generation = current_generation + 1;
    const auto pointer_digest = PublicPointerDigest(
        cell_id_, publication_generation, request_digest);
    const ActiveBundlePublicationReceiptDTO receipt{
        request,
        ActiveBundlePublicationGeneration{
            static_cast<std::uint64_t>(publication_generation)},
        ContentDigest{pointer_digest},
    };
    if (!receipt.valid()) {
      throw ActiveBundlePublicationIntegrityError("manager_apply_publication_receipts", core::ProblemKind::integrity_failed);
    }

    persistence::SqliteRecord record;
    // Bound by eviction, never refusal: drop the oldest receipt in this same
    // record. It is never the head (the inventory is full), and no reader
    // needs it: Read answers only for the head (an older generation is
    // stale_generation either way), and exact Publish replay matters only for
    // the in-flight transaction, whose receipt is the head or not yet
    // written. A replay of an evicted old transaction cannot republish: its
    // expected previous generation is older than the head, so the
    // compare-and-swap above refuses it.
    if (receipts_.size() >=
        static_cast<std::size_t>(kMaximumActiveBundlePublicationReceipts)) {
      record.Statement(
          "DELETE FROM active_bundle_publication_receipts WHERE "
          "publication_generation=(SELECT MIN(publication_generation) FROM "
          "active_bundle_publication_receipts)");
      const auto oldest = receipts_.begin();
      transaction_generations_.erase(oldest->second.key);
      receipts_.erase(oldest);
    }
    record
        .Statement(
            "INSERT INTO active_bundle_publication_receipts ("
            "publication_generation,transaction_kind,transaction_id,"
            "transaction_generation,projection_stage_generation,"
            "expected_previous_publication_generation,"
            "candidate_retained_bundle_id,candidate_graph_revision,"
            "candidate_scene_id,candidate_scene_revision_id,"
            "candidate_scene_content_hash,"
            "private_materialization_content_digest,"
            "obsolete_managed_command_surfaces_retired_evidence_digest,"
            "request_digest,durable_public_pointer_content_digest"
            ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")
        .Bind(1, publication_generation)
        .Bind(2, ToString(encoded.kind))
        .Bind(3, encoded.transaction_id)
        .Bind(4, encoded.transaction_generation)
        .Bind(5, encoded.projection_stage_generation)
        .Bind(6, encoded.expected_previous_generation)
        .Bind(7, request.candidate_retained_bundle_id.value())
        .Bind(8, request.candidate_graph_revision.value())
        .Bind(
            9,
            request.candidate_projection_revision.scene_revision.scene_id
                .value())
        .Bind(10, encoded.scene_revision_id)
        .Bind(
            11,
            request.candidate_projection_revision.scene_revision.content_hash
                .value())
        .Bind(12, request.private_materialization_content_digest.value())
        .Bind(13, compatibility_retirement_digest.value())
        .Bind(14, request_digest)
        .Bind(15, pointer_digest);
    record
        .Statement(
            "UPDATE active_bundle_publication_head SET "
            "publication_generation=?,request_digest=?,"
            "durable_public_pointer_content_digest=? "
            "WHERE singleton=1 AND publication_generation=?")
        .Bind(1, publication_generation)
        .Bind(2, request_digest)
        .Bind(3, pointer_digest)
        .Bind(4, current_generation)
        .ExpectChanges(1);
    transaction_generations_.emplace(key, publication_generation);
    receipts_.emplace(
        publication_generation,
        HeldReceipt{StoredReceipt{receipt, request_digest}, std::move(key)});
    head_ = Head{publication_generation, request_digest, pointer_digest};
    writer_->Post(slot_, std::move(record));
    return receipt;
  }

  [[nodiscard]] Result<ActiveBundlePublicationReceiptDTO> Read(
      const ActiveBundlePublicationGeneration generation) const {
    if (!generation.nonzero() ||
        generation.value() >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
      link::ErrorDetailsInvalidRequestT details;
      details.publication_generation = generation.value();
      return Result<ActiveBundlePublicationReceiptDTO>::Err(
          core::MakeError("invalid_request", std::move(details)));
    }
    try {
      std::lock_guard lock(mutex_);
      RequireOpen();
      const auto requested = static_cast<std::int64_t>(generation.value());
      const auto receipt = receipts_.find(requested);
      // An evicted older generation is still answered as stale.
      if (receipt == receipts_.end() && requested >= head_.generation) {
        link::ErrorDetailsSceneObjectT details;
        details.reference_type = "active_bundle_publication_generation";
        details.reference_id = std::to_string(generation.value());
        return Result<ActiveBundlePublicationReceiptDTO>::Err(
            core::MakeError("missing_reference", std::move(details)));
      }
      if (head_.generation != requested) {
        link::ErrorDetailsStateMismatchT details;
        details.expected_generation = generation.value();
        details.current_generation =
            static_cast<std::uint64_t>(head_.generation);
        return Result<ActiveBundlePublicationReceiptDTO>::Err(
            core::MakeError("stale_generation", std::move(details)));
      }
      return Result<ActiveBundlePublicationReceiptDTO>::Ok(
          receipt->second.stored.receipt);
    } catch (const std::exception& error) {
      return Result<ActiveBundlePublicationReceiptDTO>::Err(
          ManagerCauseOf<link::ErrorDetailsExecutionTimingT>(
              error, "internal_error", "component_manager",
              core::ErrorReason::durable_read_failed));
    }
  }

  // Answers from memory; the file itself is verified once, at open.
  [[nodiscard]] ActiveBundlePublicationStoreIntegrityReport
  VerifyIntegrity() const {
    std::lock_guard lock(mutex_);
    RequireOpen();
    return ActiveBundlePublicationStoreIntegrityReport{
        cell_id_,
        std::string(kActiveBundlePublicationStoreSchemaId),
        kActiveBundlePublicationStoreSchemaVersion,
        schema_artifact_digest_,
        static_cast<std::int64_t>(receipts_.size()),
        ActiveBundlePublicationGeneration{
            static_cast<std::uint64_t>(head_.generation)},
        head_.pointer_digest,
    };
  }

  std::filesystem::path database_path_;
  core::CellId cell_id_;
  std::string schema_artifact_digest_;
  sqlite3* database_{};
  mutable std::mutex mutex_;
  bool closed_{};
  // The retained receipts by generation, the head, and each receipt's
  // generation by transaction identity. Guarded by `mutex_`.
  std::map<std::int64_t, HeldReceipt> receipts_;
  Head head_{};
  std::map<TransactionKey, std::int64_t> transaction_generations_;
  std::uint64_t complete_verifications_{};
  std::unique_ptr<persistence::SqliteRecordWriter> owned_writer_;
  persistence::SqliteRecordWriter* writer_{};
  persistence::SqliteRecordWriter::StoreSlot slot_{};
};

SqliteActiveBundlePublicationStore::SqliteActiveBundlePublicationStore(
    std::filesystem::path database_path,
    core::CellId cell_id,
    persistence::SqliteRecordWriter* record_writer)
    : impl_(std::make_unique<Impl>(
          std::move(database_path), std::move(cell_id), record_writer)) {}

SqliteActiveBundlePublicationStore::~SqliteActiveBundlePublicationStore() =
    default;

SqliteActiveBundlePublicationStore::SqliteActiveBundlePublicationStore(
    SqliteActiveBundlePublicationStore&&) noexcept = default;

SqliteActiveBundlePublicationStore&
SqliteActiveBundlePublicationStore::operator=(
    SqliteActiveBundlePublicationStore&&) noexcept = default;

const std::filesystem::path&
SqliteActiveBundlePublicationStore::database_path() const noexcept {
  return impl_->database_path_;
}

const core::CellId&
SqliteActiveBundlePublicationStore::cell_id() const noexcept {
  return impl_->cell_id_;
}

ActiveBundlePublicationReceiptDTO
SqliteActiveBundlePublicationStore::PublishActiveBundle(
    const ActiveBundlePublicationRequestDTO& request) {
  return impl_->Publish(request);
}

Result<ActiveBundlePublicationReceiptDTO>
SqliteActiveBundlePublicationStore::ReadActiveBundlePublication(
    const ActiveBundlePublicationGeneration publication_generation) const {
  return impl_->Read(publication_generation);
}

ActiveBundlePublicationStoreIntegrityReport
SqliteActiveBundlePublicationStore::VerifyIntegrity() const {
  return impl_->VerifyIntegrity();
}

std::uint64_t
SqliteActiveBundlePublicationStore::complete_verification_count() const {
  std::lock_guard lock(impl_->mutex_);
  return impl_->complete_verifications_;
}

void SqliteActiveBundlePublicationStore::Close() {
  impl_->Close();
}

}  // namespace manyforge::component_manager
