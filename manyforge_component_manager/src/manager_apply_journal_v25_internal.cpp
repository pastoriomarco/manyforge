#include "manager_apply_journal_v25_internal.hpp"

#include "manyforge_component_manager/manager_apply_journal.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace manyforge::component_manager::detail {
namespace {

/// The rows of one read-only query; a SQLite failure is an integrity
/// failure of the store being migrated (`path`) with SQLite's text.
class Rows final {
public:
  Rows(sqlite3 *database, const std::string &sql, const std::string &path)
      : database_(database), path_(path) {
    if (sqlite3_prepare_v2(database_, sql.c_str(), -1, &statement_, nullptr) !=
        SQLITE_OK) {
      Fail();
    }
  }
  ~Rows() { sqlite3_finalize(statement_); }
  Rows(const Rows &) = delete;
  Rows &operator=(const Rows &) = delete;

  [[nodiscard]] bool Step() {
    const auto result = sqlite3_step(statement_);
    if (result == SQLITE_ROW) return true;
    if (result == SQLITE_DONE) return false;
    Fail();
  }
  [[nodiscard]] int Type(const int column) const {
    return sqlite3_column_type(statement_, column);
  }
  [[nodiscard]] bool IsNull(const int column) const {
    return Type(column) == SQLITE_NULL;
  }
  [[nodiscard]] std::string Text(const int column) const {
    const auto *text = sqlite3_column_text(statement_, column);
    return {reinterpret_cast<const char *>(text),
            static_cast<std::size_t>(sqlite3_column_bytes(statement_, column))};
  }
  [[nodiscard]] std::int64_t Integer(const int column) const {
    return sqlite3_column_int64(statement_, column);
  }
  [[nodiscard]] std::string Blob(const int column) const {
    const auto *bytes = sqlite3_column_blob(statement_, column);
    const auto size =
        static_cast<std::size_t>(sqlite3_column_bytes(statement_, column));
    return size == 0U ? std::string{}
                      : std::string(static_cast<const char *>(bytes), size);
  }

private:
  [[noreturn]] void Fail() const {
    throw ManagerApplyJournalIntegrityError(path_,
                                            core::ProblemKind::integrity_failed,
                                            std::nullopt, sqlite3_errmsg(database_));
  }

  sqlite3 *database_;
  std::string path_;
  sqlite3_stmt *statement_{};
};

/// Where one field of a 0.4.2 (v25) record digest comes from in its row.
enum class V25Value : std::uint8_t {
  kConstant,              // `source` itself (the record's domain)
  kCellId,                // the journal's cell (the record has no column)
  kText,                  // column `source`, text
  kInteger,               // column `source`, integer as decimal text
  kOptionalText,          // column `source`, text; empty when NULL
  kOptionalInteger,       // column `source`, integer as decimal; empty when NULL
  kOptionalBlob,          // column `source`, exact bytes; empty when NULL
  kRequestKey,            // column `source`, 16 bytes as 32 lowercase hex
  kAdmissionContextKind,  // "direct" when column `source` is set, else
                          // "parent_authoring_claim"
};

struct V25Field final {
  std::string_view name;
  V25Value value;
  std::string_view source;
};

/// One v25 record kind: its table, digest column, the rows it covers and
/// its digest fields in 0.4.2's record order.
struct V25DigestRecord final {
  std::string_view table;
  std::string_view digest_column;
  std::string_view where;
  std::span<const V25Field> fields;
};

constexpr std::array kV25IntentFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-apply-intent.v3"},
    V25Field{"request_key", V25Value::kRequestKey, "request_key"},
    V25Field{"source_label", V25Value::kText, "source_label"},
    V25Field{"scene_initialization", V25Value::kText, "scene_initialization"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"cell_id", V25Value::kCellId, ""},
    V25Field{"predecessor_retained_bundle_id", V25Value::kText, "predecessor_retained_bundle_id"},
    V25Field{"predecessor_graph_revision", V25Value::kText, "predecessor_graph_revision"},
    V25Field{"predecessor_scene_id", V25Value::kText, "predecessor_scene_id"},
    V25Field{"predecessor_scene_revision_id", V25Value::kInteger, "predecessor_scene_revision_id"},
    V25Field{"predecessor_scene_content_hash", V25Value::kText, "predecessor_scene_content_hash"},
    V25Field{"candidate_retained_bundle_id", V25Value::kText, "candidate_retained_bundle_id"},
    V25Field{"candidate_graph_revision", V25Value::kText, "candidate_graph_revision"},
    V25Field{"captured_input_digest", V25Value::kText, "captured_input_digest"},
    V25Field{"deployment_revision", V25Value::kText, "deployment_revision"},
    V25Field{"program_binding_id", V25Value::kOptionalText, "program_binding_id"},
    V25Field{"prepared_activation_id", V25Value::kText, "prepared_activation_id"},
    V25Field{"prepared_activation_receipt_json", V25Value::kText, "prepared_activation_receipt_json"},
    V25Field{"admission_context_kind", V25Value::kAdmissionContextKind, "expected_admission_generation"},
    V25Field{"expected_admission_generation", V25Value::kOptionalInteger, "expected_admission_generation"},
    V25Field{"parent_authoring_claim", V25Value::kOptionalBlob, "parent_authoring_claim"},
};
constexpr std::array kV25AffectedScopeFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-apply-affected-scope.v2"},
    V25Field{"intent_digest", V25Value::kText, "intent_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"components_encoding", V25Value::kText, "components_encoding"},
    V25Field{"domains_encoding", V25Value::kText, "domains_encoding"},
    V25Field{"bindings_encoding", V25Value::kText, "bindings_encoding"},
    V25Field{"resources_encoding", V25Value::kText, "resources_encoding"},
    V25Field{"busy_disposition", V25Value::kText, "busy_disposition"},
    V25Field{"component_delta_encoding", V25Value::kText, "component_delta_encoding"},
};
constexpr std::array kV25FenceAttemptFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-apply-fence-attempt.v3"},
    V25Field{"intent_digest", V25Value::kText, "intent_digest"},
    V25Field{"affected_scope_digest", V25Value::kText, "affected_scope_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"request_key", V25Value::kRequestKey, "request_key"},
    V25Field{"source_label", V25Value::kText, "source_label"},
    V25Field{"components_encoding", V25Value::kText, "components_encoding"},
    V25Field{"domains_encoding", V25Value::kText, "domains_encoding"},
    V25Field{"bindings_encoding", V25Value::kText, "bindings_encoding"},
    V25Field{"resources_encoding", V25Value::kText, "resources_encoding"},
    V25Field{"busy_disposition", V25Value::kText, "busy_disposition"},
    V25Field{"expected_retained_bundle_id", V25Value::kText, "expected_retained_bundle_id"},
    V25Field{"expected_graph_revision", V25Value::kText, "expected_graph_revision"},
    V25Field{"expected_operation_resource_generation", V25Value::kInteger, "expected_operation_resource_generation"},
    V25Field{"expected_fence_generation", V25Value::kInteger, "expected_fence_generation"},
    V25Field{"active_configurations_encoding", V25Value::kText, "active_configurations_encoding"},
    V25Field{"reason", V25Value::kText, "reason"},
};
constexpr std::array kV25FenceAcceptanceFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-apply-fence-acceptance.v2"},
    V25Field{"fence_attempt_digest", V25Value::kText, "fence_attempt_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"configuration_fence_id", V25Value::kText, "configuration_fence_id"},
    V25Field{"configuration_fence_generation", V25Value::kInteger, "configuration_fence_generation"},
    V25Field{"captured_components_encoding", V25Value::kText, "captured_components_encoding"},
    V25Field{"captured_domains_encoding", V25Value::kText, "captured_domains_encoding"},
    V25Field{"captured_bindings_encoding", V25Value::kText, "captured_bindings_encoding"},
    V25Field{"captured_resources_encoding", V25Value::kText, "captured_resources_encoding"},
    V25Field{"accepted_at_ns", V25Value::kInteger, "accepted_at_ns"},
    V25Field{"replay_status", V25Value::kText, "replay_status"},
};
constexpr std::array kV25RuntimeConvergenceIntentFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-runtime-convergence-intent.v2"},
    V25Field{"intent_digest", V25Value::kText, "intent_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"candidate_retained_bundle_id", V25Value::kText, "candidate_retained_bundle_id"},
    V25Field{"candidate_graph_revision", V25Value::kText, "candidate_graph_revision"},
    V25Field{"fence_acceptance_digest", V25Value::kText, "fence_acceptance_digest"},
    V25Field{"predecessor_publication_generation", V25Value::kInteger, "predecessor_publication_generation"},
    V25Field{"predecessor_public_pointer_digest", V25Value::kText, "predecessor_public_pointer_digest"},
    V25Field{"runtime_units_encoding", V25Value::kText, "runtime_units_encoding"},
};
constexpr std::array kV25RuntimeStagedReadyFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-runtime-staged-ready.v3"},
    V25Field{"runtime_convergence_intent_digest", V25Value::kText, "runtime_convergence_intent_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"staged_ready_generation", V25Value::kInteger, "staged_ready_generation"},
    V25Field{"predecessor_publication_generation", V25Value::kInteger, "predecessor_publication_generation"},
    V25Field{"predecessor_public_pointer_digest", V25Value::kText, "predecessor_public_pointer_digest"},
    V25Field{"evaluated_at_ns", V25Value::kInteger, "evaluated_at_ns"},
    V25Field{"runtime_evidence_encoding", V25Value::kText, "runtime_evidence_encoding"},
};
constexpr std::array kV25PrivateMaterializationFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-private-selected-bundle.v2"},
    V25Field{"authoritative_scene_snapshot_digest", V25Value::kText, "authoritative_scene_snapshot_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"candidate_retained_bundle_id", V25Value::kText, "candidate_retained_bundle_id"},
    V25Field{"candidate_graph_revision", V25Value::kText, "candidate_graph_revision"},
    V25Field{"candidate_scene_id", V25Value::kText, "candidate_scene_id"},
    V25Field{"candidate_scene_revision_id", V25Value::kInteger, "candidate_scene_revision_id"},
    V25Field{"candidate_scene_content_hash", V25Value::kText, "candidate_scene_content_hash"},
    V25Field{"retained_bundle_canonical_content_digest", V25Value::kText, "retained_bundle_canonical_content_digest"},
    V25Field{"retained_bundle_canonical_byte_size", V25Value::kInteger, "retained_bundle_canonical_byte_size"},
};
constexpr std::array kV25PublicationReceiptFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-apply-publication-receipt.v1"},
    V25Field{"private_materialization_content_digest", V25Value::kText, "private_materialization_content_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"candidate_retained_bundle_id", V25Value::kText, "candidate_retained_bundle_id"},
    V25Field{"candidate_graph_revision", V25Value::kText, "candidate_graph_revision"},
    V25Field{"candidate_scene_id", V25Value::kText, "candidate_scene_id"},
    V25Field{"candidate_scene_revision_id", V25Value::kInteger, "candidate_scene_revision_id"},
    V25Field{"candidate_scene_content_hash", V25Value::kText, "candidate_scene_content_hash"},
    V25Field{"expected_previous_publication_generation", V25Value::kInteger, "expected_previous_publication_generation"},
    V25Field{"publication_generation", V25Value::kInteger, "publication_generation"},
    V25Field{"durable_public_pointer_content_digest", V25Value::kText, "durable_public_pointer_content_digest"},
};
constexpr std::array kV25FenceReleaseIntentFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-fence-release-intent.v2"},
    V25Field{"scene_completion_digest", V25Value::kText, "scene_completion_digest"},
    V25Field{"fence_acceptance_digest", V25Value::kText, "fence_acceptance_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"release_request_encoding", V25Value::kText, "release_request_encoding"},
};
constexpr std::array kV25FenceReleasedFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-fence-released.v1"},
    V25Field{"fence_release_intent_digest", V25Value::kText, "fence_release_intent_digest"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"released_fence_encoding", V25Value::kText, "released_fence_encoding"},
};
constexpr std::array kV25SucceededOutcomeFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-terminal-outcome.v4"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"outcome_state", V25Value::kText, "outcome_state"},
    V25Field{"fence_released_digest", V25Value::kText, "fence_released_digest"},
    V25Field{"scene_completion_digest", V25Value::kText, "scene_completion_digest"},
    V25Field{"publication_receipt_digest", V25Value::kText, "publication_receipt_digest"},
    V25Field{"candidate_retained_bundle_id", V25Value::kText, "candidate_retained_bundle_id"},
    V25Field{"candidate_graph_revision", V25Value::kText, "candidate_graph_revision"},
    V25Field{"candidate_scene_id", V25Value::kText, "candidate_scene_id"},
    V25Field{"candidate_scene_revision_id", V25Value::kInteger, "candidate_scene_revision_id"},
    V25Field{"candidate_scene_content_hash", V25Value::kText, "candidate_scene_content_hash"},
};
constexpr std::array kV25FailedOutcomeFields{
    V25Field{"domain", V25Value::kConstant, "manyforge.component-manager-terminal-outcome.v4"},
    V25Field{"apply_id", V25Value::kInteger, "apply_id"},
    V25Field{"apply_generation", V25Value::kInteger, "apply_generation"},
    V25Field{"outcome_state", V25Value::kText, "outcome_state"},
    V25Field{"intent_digest", V25Value::kText, "intent_digest"},
    V25Field{"failure_phase", V25Value::kText, "failure_phase"},
    V25Field{"failure_code", V25Value::kText, "failure_code"},
    V25Field{"failure_message", V25Value::kText, "failure_message"},
    V25Field{"effect_disposition", V25Value::kText, "effect_disposition"},
    V25Field{"cause_code", V25Value::kText, "cause_code"},
    V25Field{"cause_details", V25Value::kText, "cause_details"},
    V25Field{"producer", V25Value::kText, "producer"},
    V25Field{"effect_boundary", V25Value::kText, "effect_boundary"},
};

/// Every v25 record kind that carries a digest, in 0.4.2's field order
/// (git show v0.4.2:manyforge_component_manager/src/manager_apply_journal.cpp,
/// the Encode* functions).
constexpr std::array kV25DigestRecords{
    V25DigestRecord{"manager_apply_intents", "intent_digest", "", kV25IntentFields},
    V25DigestRecord{"manager_apply_affected_scopes", "affected_scope_digest", "", kV25AffectedScopeFields},
    V25DigestRecord{"manager_apply_fence_attempts", "fence_attempt_digest", "", kV25FenceAttemptFields},
    V25DigestRecord{"manager_apply_fence_acceptances", "acceptance_digest", "", kV25FenceAcceptanceFields},
    V25DigestRecord{"manager_apply_runtime_convergence_intents", "runtime_convergence_intent_digest", "", kV25RuntimeConvergenceIntentFields},
    V25DigestRecord{"manager_apply_runtime_staged_ready_sets", "staged_ready_digest", "", kV25RuntimeStagedReadyFields},
    V25DigestRecord{"manager_apply_private_materializations", "private_materialization_content_digest", "", kV25PrivateMaterializationFields},
    V25DigestRecord{"manager_apply_publication_receipts", "publication_receipt_digest", "", kV25PublicationReceiptFields},
    V25DigestRecord{"manager_apply_fence_release_intents", "fence_release_intent_digest", "", kV25FenceReleaseIntentFields},
    V25DigestRecord{"manager_apply_fence_released_records", "fence_released_digest", "", kV25FenceReleasedFields},
    V25DigestRecord{"manager_apply_terminal_outcomes", "terminal_outcome_digest", "outcome_state='succeeded'", kV25SucceededOutcomeFields},
    V25DigestRecord{"manager_apply_terminal_outcomes", "terminal_outcome_digest", "outcome_state<>'succeeded'", kV25FailedOutcomeFields},
};

/// One 0.4.2 digest-record field: `len:name=len:value\n`.
void AppendV25Field(std::string &record, const std::string_view name,
                    const std::string_view value) {
  record.append(std::to_string(name.size()));
  record.push_back(':');
  record.append(name);
  record.push_back('=');
  record.append(std::to_string(value.size()));
  record.push_back(':');
  record.append(value);
  record.push_back('\n');
}

}  // namespace

/// Re-checks every record digest of a v25 store under the 0.4.2 rules (OD-518
/// U, R9-A): each is recomputed from its own stored row and must equal the
/// stored one, as 0.4.2 required on every open. A row that does not verify
/// refuses the migration (`migration.v25.<table>.<digest column>`). Returns
/// the verified digests.
std::unordered_set<std::string>
VerifyV25RecordDigests(sqlite3 *database, const std::string_view cell_id) {
  std::unordered_set<std::string> verified;
  for (const auto &kind : kV25DigestRecords) {
    const auto path = "migration.v25." + std::string(kind.table) + "." +
                      std::string(kind.digest_column);
    std::string sql = "SELECT " + std::string(kind.digest_column);
    for (const auto &field : kind.fields) {
      if (field.value != V25Value::kConstant && field.value != V25Value::kCellId) {
        sql += ",";
        sql += field.source;
      }
    }
    sql += " FROM ";
    sql += kind.table;
    if (!kind.where.empty()) {
      sql += " WHERE ";
      sql += kind.where;
    }
    Rows rows(database, sql, path);
    while (rows.Step()) {
      const auto require_type = [&](const int column, const int type) {
        if (rows.Type(column) != type) {
          throw ManagerApplyJournalIntegrityError(path,
                                                  core::ProblemKind::wrong_type);
        }
      };
      std::string record;
      int column = 1;
      for (const auto &field : kind.fields) {
        std::string value;
        switch (field.value) {
        case V25Value::kConstant:
          value = std::string(field.source);
          break;
        case V25Value::kCellId:
          value = std::string(cell_id);
          break;
        case V25Value::kText:
          require_type(column, SQLITE_TEXT);
          value = rows.Text(column++);
          break;
        case V25Value::kInteger:
          require_type(column, SQLITE_INTEGER);
          value = std::to_string(rows.Integer(column++));
          break;
        case V25Value::kOptionalText:
          if (!rows.IsNull(column)) {
            require_type(column, SQLITE_TEXT);
            value = rows.Text(column);
          }
          ++column;
          break;
        case V25Value::kOptionalInteger:
          if (!rows.IsNull(column)) {
            require_type(column, SQLITE_INTEGER);
            value = std::to_string(rows.Integer(column));
          }
          ++column;
          break;
        case V25Value::kOptionalBlob:
          if (!rows.IsNull(column)) {
            require_type(column, SQLITE_BLOB);
            value = rows.Blob(column);
          }
          ++column;
          break;
        case V25Value::kRequestKey: {
          require_type(column, SQLITE_BLOB);
          const auto bytes = rows.Blob(column++);
          if (bytes.size() != 16U) {
            throw ManagerApplyJournalIntegrityError(
                path, core::ProblemKind::invalid_value);
          }
          core::RequestKey key;
          std::copy(bytes.begin(), bytes.end(), key.bytes.begin());
          const auto text = core::FormatRequestKey(key);
          value.assign(text.data(), text.size());
          break;
        }
        case V25Value::kAdmissionContextKind:
          value = rows.IsNull(column++) ? "parent_authoring_claim" : "direct";
          break;
        }
        AppendV25Field(record, field.name, value);
      }
      require_type(0, SQLITE_TEXT);
      auto stored = rows.Text(0);
      if (content_identity::sha256_digest(record) != stored) {
        throw ManagerApplyJournalIntegrityError(
            path, core::ProblemKind::integrity_failed);
      }
      verified.insert(std::move(stored));
    }
  }
  return verified;
}


}  // namespace manyforge::component_manager::detail
