

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp"
#include "manyforge_component_manager/manager_apply_journal.hpp"
#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include <manyforge_deployment/apply_affected_scope.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/build_manifest.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_core/runtime_contract_manifest_codec.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include "lite6_controllable_retention_fixture.hpp"

namespace manyforge::component_manager {

namespace {

using core::ActiveBundlePublicationGeneration;
using core::ApplyConfigurationFenceIntentDTO;
using core::ApplyGeneration;
using core::ApplyId;
using core::CellId;
using core::ConfigurationFenceAcceptedDTO;
using core::ConfigurationFenceGeneration;
using core::ConfigurationFenceId;
using core::ConfigurationFenceScopeDTO;
using core::ContentDigest;
using core::ControlBindingId;
using core::ControlBindingRevision;
using core::ControlDomainId;
using core::ControlDomainRevision;
using core::ControllableComponentId;
using core::EndpointRoleId;
using core::GraphRevision;
using core::ProductContractId;
using core::ProductContractRevision;
using core::ProductId;
using core::ProjectionHealthDTO;
using core::ProjectionHealthState;
using core::ProjectionExecutionHostBindingDTO;
using core::ProjectionRevisionDTO;
using core::PublicRequestContextDTO;
using core::RequestKey;
using core::ResourceId;
using core::RetainedBundleId;
using core::RuntimeEpoch;
using core::RuntimeProfileId;
using core::RuntimeProfileRevision;
using core::RuntimeRoleId;
using core::RuntimeUnitId;
using core::SceneId;
using core::SceneRevision;

class TemporaryDirectory final {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "manyforge-apply-journal-test-XXXXXX")
                       .string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = mkdtemp(buffer_.data());
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  std::vector<char> buffer_;
  std::filesystem::path path_;
};

constexpr std::string_view kDigestOne =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view kDigestTwo =
    "sha256:2222222222222222222222222222222222222222222222222222222222222222";
constexpr std::string_view kDigestThree =
    "sha256:3333333333333333333333333333333333333333333333333333333333333333";
constexpr std::string_view kSceneIdOne =
    "sha256:abababababababababababababababababababababababababababababababab";
constexpr std::string_view kSceneIdTwo =
    "sha256:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";

// A distinct Manager-minted request key per test request number.
RequestKey Key(const std::uint64_t sequence) {
  return RequestKey::Make(
      core::RequestKeyClass::kInternal, 0U,
      static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), sequence);
}

// The retained failure's one typed error: `code` names the failed Apply
// phase, its typed cause the producer's own code (and producer).
core::ErrorDTO FailureError(
    const std::string_view code, const std::string_view cause_code = {},
    const std::string_view producer = "component_manager",
    const std::optional<core::ErrorReason> cause_reason = std::nullopt) {
  auto error = core::MakeError(code);
  error.producer = std::string(producer);
  if (!cause_code.empty()) {
    auto cause = core::MakeError(cause_code);
    cause.reason = cause_reason;
    cause.producer = std::string(producer);
    core::SetCause(error, std::move(cause));
  }
  return error;
}

ManagerApplyFailureEvidenceDTO Failure(
    const ContentDigest &intent_digest, const ManagerApplyPhase phase,
    const std::string_view code,
    const ManagerApplyEffectDisposition disposition,
    const std::string_view cause_code = {},
    const std::string_view producer = "component_manager",
    const std::optional<core::ErrorReason> cause_reason = std::nullopt,
    const ManagerApplyEffectBoundary boundary =
        ManagerApplyEffectBoundary::kUnknown) {
  return {intent_digest, phase,
          FailureError(code, cause_code, producer, cause_reason), disposition,
          boundary};
}

ManagerApplyIntentDTO Intent(const std::uint64_t apply_id = 1U,
                             const std::uint64_t generation = 1U,
                             const std::uint64_t request = 1U,
                             std::string candidate = "candidate-bundle-1") {
  return {
      PublicRequestContextDTO{
          Key(request),
          "component-manager-test",
      },
      ApplyId(apply_id),
      ApplyGeneration(generation),
      CellId("cell-1"),
      ProjectionRevisionDTO{
          RetainedBundleId("predecessor-bundle"),
          GraphRevision("predecessor-graph"),
          SceneRevision{
              SceneId(std::string(kSceneIdOne)),
              7U,
              ContentDigest(std::string(kDigestOne)),
          },
      },
      RetainedBundleId(std::move(candidate)),
      GraphRevision("candidate-graph"),
      ManagerApplyPreparedActivationDTO{
          ContentDigest("sha256:1414141414141414141414141414141414141414141414141414141414141414"),
          core::DeploymentRevision(
              "sha256:1515151515151515151515151515151515151515151515151515151515151515"),
          core::ProgramBindingId(std::string(kDigestTwo)),
          ContentDigest("sha256:1616161616161616161616161616161616161616161616161616161616161616"),
          R"({"schema_version":"test.prepared_activation_receipt.v1"})",
      },
      core::AdmissionGeneration(7U),
      std::nullopt,
  };
}

ManagerApplyIntentDTO ParentClaimIntent() {
  auto intent = Intent();
  intent.expected_admission_generation.reset();
  intent.parent_authoring_claim = core::CellAdmissionClaimDTO{
      {
          core::CellAdmissionClaimKindDTO::kAuthoringMutation,
          core::ApplicationRole::kAuthoringOwner,
          std::nullopt,
          RequestKey::Make(
              core::RequestKeyClass::kInternal, 0U,
              static_cast<std::uint64_t>(core::RequestKeyMinter::kComposer),
              1U),
          core::AdmissionGeneration(7U),
          {},
          std::nullopt,
          std::nullopt,
      },
      core::CellAdmissionClaimGeneration(3U),
      core::AdmissionGeneration(7U),
      42,
  };
  return intent;
}

ApplyConfigurationFenceIntentDTO FenceIntent() {
  return {
      Intent().request_context,
      core::ApplyFenceOwnerDTO{ApplyId(1U), ApplyGeneration(1U)},
      ConfigurationFenceScopeDTO{
          {ControllableComponentId("robot-1")},
          {{ControlDomainId("arm"), ControlDomainRevision("domain-r1"),
            ControlDomainRevision("domain-r2")}},
          {{ControlBindingId("arm-jtc"), ControlBindingRevision("binding-r1"),
            ControlBindingRevision("binding-r2")}},
          {ResourceId("joint-1"), ResourceId("joint-2")},
      },
      core::ApplyFenceBusyDispositionDTO::kRejectIfAffectedBusy,
      RetainedBundleId("predecessor-bundle"),
      GraphRevision("predecessor-graph"),
      11U,
      ConfigurationFenceGeneration(4U),
      {{ControlDomainId("arm"),
        core::ActiveControlConfigurationId("trajectory-mode"),
        core::ActiveControlConfigurationGeneration(3U)}},
      "apply configuration transition",
  };
}

std::string FenceIdentifier(const char prefix, const std::size_t index) {
  auto ordinal = std::to_string(index);
  std::string value(1U, prefix);
  value.append(6U - ordinal.size(), '0');
  value.append(ordinal);
  value.append(128U - value.size(), 'x');
  return value;
}

ApplyConfigurationFenceIntentDTO MaximumFenceIntent() {
  auto intent = FenceIntent();
  intent.scope = {};
  for (std::size_t index = 0U; index < kMaximumManagerApplyFenceComponents;
       ++index) {
    intent.scope.controllable_component_ids.emplace_back(
        FenceIdentifier('c', index));
  }
  for (std::size_t index = 0U; index < kMaximumManagerApplyFenceDomains;
       ++index) {
    intent.scope.domains.push_back({
        ControlDomainId(FenceIdentifier('d', index)),
        index % 2U == 0U ? std::optional<ControlDomainRevision>(
                               ControlDomainRevision(std::string(kDigestOne)))
                         : std::nullopt,
        index % 2U == 1U ? std::optional<ControlDomainRevision>(
                               ControlDomainRevision(std::string(kDigestTwo)))
                         : std::nullopt,
    });
  }
  for (std::size_t index = 0U; index < kMaximumManagerApplyFenceBindings;
       ++index) {
    intent.scope.bindings.push_back({
        ControlBindingId(FenceIdentifier('b', index)),
        index % 2U == 0U ? std::optional<ControlBindingRevision>(
                               ControlBindingRevision(std::string(kDigestOne)))
                         : std::nullopt,
        index % 2U == 1U ? std::optional<ControlBindingRevision>(
                               ControlBindingRevision(std::string(kDigestTwo)))
                         : std::nullopt,
    });
  }
  for (std::size_t index = 0U; index < kMaximumManagerApplyFenceResources;
       ++index) {
    intent.scope.resources.emplace_back(FenceIdentifier('r', index));
  }
  intent.expected_active_control_configurations.clear();
  for (std::size_t index = 0U; index < intent.scope.domains.size();
       index += 2U) {
    intent.expected_active_control_configurations.push_back(
        {intent.scope.domains[index].control_domain_id,
         core::ActiveControlConfigurationId(FenceIdentifier('a', index)),
         core::ActiveControlConfigurationGeneration(3U)});
  }
  return intent;
}

ManagerApplyAffectedScopeDTO AffectedScope(
    const ApplyConfigurationFenceIntentDTO &fence_intent = FenceIntent()) {
  return {
      fence_intent.owner_transaction.apply_id,
      fence_intent.owner_transaction.apply_generation,
      fence_intent.scope,
      fence_intent.busy_disposition,
      manyforge::deployment::ApplyComponentDeltaDTO{},
  };
}

// A mixed decision inside FenceIntent()'s scope: robot-1 is rebuilt because
// its bindings changed, tool-1 owns no domain and keeps its runtime.
manyforge::deployment::ApplyComponentDeltaDTO ReplacingDelta() {
  const manyforge::deployment::ApplyComponentChangeDTO robot{
      ControllableComponentId("robot-1"),
      manyforge::deployment::ApplyComponentDisposition::kReplace,
      ContentDigest(std::string(kDigestOne)),
      ContentDigest(std::string(kDigestTwo)),
      {ControlDomainId("arm")},
      {ControlDomainId("arm")},
      {std::string(manyforge::deployment::kComponentSpecBindings)}};
  const manyforge::deployment::ApplyComponentChangeDTO tool{
      ControllableComponentId("tool-1"),
      manyforge::deployment::ApplyComponentDisposition::kRetain,
      ContentDigest(std::string(kDigestOne)),
      ContentDigest(std::string(kDigestOne)),
      {},
      {},
      {}};
  return {{robot, tool}, true, {ControllableComponentId("tool-1")}};
}

ManagerApplyFenceAttemptWriteResult EnsureAttempt(
    SqliteManagerApplyJournal &journal, const ContentDigest &intent_digest,
    const ApplyConfigurationFenceIntentDTO &fence_intent = FenceIntent()) {
  const auto affected =
      journal.EnsureAffectedScope(intent_digest, AffectedScope(fence_intent));
  return journal.EnsureFenceAttempt(
      intent_digest, affected.record.affected_scope_digest, fence_intent);
}

ConfigurationFenceAcceptedDTO
AcceptedFence(core::RequestReplayStatusDTO replay_status =
                  core::RequestReplayStatusDTO::kAcceptedNew) {
  return {
      ConfigurationFenceId("fence-1"),
      ConfigurationFenceGeneration(5U),
      FenceIntent().scope,
      123456789LL,
      replay_status,
  };
}

RuntimeUnitConvergencePlanRowDTO RuntimePlanRow() {
  const auto requirement = core::MakeRuntimeContractRequirement(
      core::RuntimeImplementationFamilyId("runtime-family"), {}, {});
  if (!requirement.ok()) {
    throw std::runtime_error("test runtime requirement is invalid");
  }
  return {
      RuntimeUnitId("runtime-1"),
      RuntimeProfileId("profile-1"),
      RuntimeProfileRevision("profile-r1"),
      core::RuntimeLifecycleControl::kManagerManaged,
      RuntimeUnitCandidateDisposition::kAdded,
      ProductId("runtime-product-1"),
      ProductContractId("manyforge.reference-runtime-product.v1"),
      ProductContractRevision("1"),
      ContentDigest(std::string(kDigestOne)),
      ContentDigest(std::string(kDigestTwo)),
      {},
      {RuntimeRoleId("runtime.role.reference")},
      EndpointRoleId("runtime.status"),
      "manyforge.reference-runtime-status.v2",
      "1",
      "stdout_line",
      "manyforge.process-adapter.posix-shell.v1",
      "1",
      "manyforge.retained-artifact-retrieval.v1",
      "1",
      ContentDigest(std::string(kDigestOne)),
      128U,
      "linux",
      "posix-sh",
      requirement.value(),
      core::RuntimeContractOfferDigest(std::string(kDigestOne)),
  };
}

ManagerApplyRuntimeConvergenceIntentDTO
RuntimeIntent(const ContentDigest &acceptance_digest,
              const bool empty = false) {
  return {
      ApplyId(1U),
      ApplyGeneration(1U),
      RetainedBundleId("candidate-bundle-1"),
      GraphRevision("candidate-graph"),
      acceptance_digest,
      ActiveBundlePublicationGeneration(3U),
      ContentDigest(std::string(kDigestOne)),
      empty ? std::vector<RuntimeUnitConvergencePlanRowDTO>{}
            : std::vector<RuntimeUnitConvergencePlanRowDTO>{RuntimePlanRow()},
  };
}

ManagerApplyRuntimeStagedReadyDTO
RuntimeStagedReady(const ContentDigest &convergence_digest,
                   const std::uint64_t generation, const bool empty = false) {
  std::vector<RuntimeUnitStagedReadyEvidenceDTO> runtime_units;
  if (!empty) {
    runtime_units.push_back({
        RuntimeUnitId("runtime-1"),
        core::RuntimeLifecycleControl::kManagerManaged,
        RuntimeUnitCandidateDisposition::kAdded,
        RuntimeEpoch("runtime-epoch-1"),
        "observer-1",
        generation,
        generation,
        generation,
        ContentDigest(std::string(kDigestOne)),
        ContentDigest(std::string(kDigestTwo)),
        RuntimeSourcePhase::kServing,
        RuntimeSourceHealth::kHealthy,
        {RuntimeRoleId("runtime.role.reference")},
        ManagedCommandSurfaceState::kClosedNoActiveEffect,
        {},
        generation,
        generation + 1U,
        generation + 2U,
        core::RuntimeContractOfferDigest(std::string(kDigestOne)),
    });
  }
  return {
      ApplyId(1U),
      ApplyGeneration(1U),
      generation,
      convergence_digest,
      ActiveBundlePublicationGeneration(3U),
      ContentDigest(std::string(kDigestOne)),
      100U + generation,
      std::move(runtime_units),
  };
}

ProjectionRevisionDTO CandidateProjection() {
  return {
      RetainedBundleId("candidate-bundle-1"),
      GraphRevision("candidate-graph"),
      SceneRevision{
          SceneId(std::string(kSceneIdTwo)),
          8U,
          ContentDigest(std::string(kDigestTwo)),
      },
  };
}

ManagerApplyPrivateMaterializationDTO
PrivateMaterialization() {
  const auto candidate = CandidateProjection();
  return {
      candidate.scene_revision.content_hash,
      ApplyId(1U),
      ApplyGeneration(1U),
      candidate,
      ContentDigest(std::string(kDigestTwo)),
      512U,
  };
}
ManagerApplyPublicationReceiptDTO PublicationReceipt(
    const PersistedManagerApplyPrivateMaterialization &materialization) {
  const auto &record = materialization.private_materialization;
  core::ActiveBundlePublicationRequestDTO request{
      core::NamedApplyPublicationTransactionDTO{
          record.apply_id,
          record.apply_generation,
      },
      record.candidate_projection_revision,
      record.candidate_projection_revision.retained_bundle_id,
      record.candidate_projection_revision.graph_revision,
      ActiveBundlePublicationGeneration(3U),
      materialization.private_materialization_content_digest,
  };
  return {
      materialization.private_materialization_content_digest,
      core::ActiveBundlePublicationReceiptDTO{
          std::move(request),
          ActiveBundlePublicationGeneration(4U),
          ContentDigest(std::string(kDigestOne)),
      },
  };
}

struct SelectedBundleTransitionRecords final {
  PersistedManagerApplyPrivateMaterialization materialization;
  PersistedManagerApplyPublicationReceipt publication;
};

ManagerApplyFenceReleaseIntentDTO
FenceReleaseIntent(const SelectedBundleTransitionRecords &records,
                   const PersistedManagerApplyFenceAcceptance &acceptance) {
  const auto &candidate =
      records.materialization.private_materialization.candidate_projection_revision;
  core::ConfigurationFenceReconciliationEvidenceDTO evidence{
      core::ExecutionHostEpochDTO{
          RuntimeUnitId("kernel-runtime"),
          RuntimeEpoch("kernel-epoch-1"),
          ContentDigest(std::string(kDigestTwo)),
          ActiveBundlePublicationGeneration(4U),
      },
      core::ApplyFenceOwnerDTO{ApplyId(1U), ApplyGeneration(1U)},
      acceptance.accepted_fence.configuration_fence_id,
      acceptance.accepted_fence.configuration_fence_generation,
      acceptance.accepted_fence.captured_scope,
      12U,
      candidate.graph_revision,
      candidate,
      records.publication.publication.publication_receipt
          .publication_generation,
      records.publication.publication.publication_receipt
          .durable_public_pointer_content_digest,
      {{ControlDomainId("arm"),
        core::ActiveControlConfigurationId("trajectory-mode-v2"),
        core::ActiveControlConfigurationGeneration(4U)}},
      0U,
      0U,
      ContentDigest(std::string(kDigestOne)),
  };
  return {
      records.publication.publication_receipt_digest,
      acceptance.acceptance_digest,
      core::ConfigurationFenceReleaseDTO{std::move(evidence)},
  };
}

ManagerApplyFenceReleasedDTO
FenceReleased(const PersistedManagerApplyFenceReleaseIntent &intent) {
  const auto &request = intent.fence_release_intent.release_request;
  return {
      intent.fence_release_intent_digest,
      core::ConfigurationFenceReleasedDTO{
          request,
          request.reconciliation_evidence.execution_host_epoch,
          987654321LL,
          core::RequestReplayStatusDTO::kAcceptedNew,
          ContentDigest(std::string(kDigestTwo)),
      },
  };
}

ManagerApplyTerminalOutcomeDTO
TerminalOutcome(const SelectedBundleTransitionRecords &records,
                const PersistedManagerApplyFenceReleased &released) {
  const auto &result = records.materialization.private_materialization;
  return {
      result.apply_id,
      result.apply_generation,
      result.candidate_projection_revision,
      records.publication.publication_receipt_digest,
      records.publication.publication_receipt_digest,
      released.fence_released_digest,
      ManagerApplyTerminalOutcomeState::kSucceeded,
      std::nullopt,
  };
}

struct ApplyCompletionRecords final {
  PersistedManagerApplyFenceReleaseIntent release_intent;
  PersistedManagerApplyFenceReleased released;
  PersistedManagerApplyTerminalOutcome terminal;
};

ApplyCompletionRecords
EnsureApplyCompletion(SqliteManagerApplyJournal &journal,
                      const SelectedBundleTransitionRecords &records) {
  const auto acceptance =
      journal.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
  if (!acceptance.has_value()) {
    throw std::runtime_error("test fixture lacks fence acceptance");
  }
  const auto release_intent = journal.EnsureFenceReleaseIntent(
      FenceReleaseIntent(records, *acceptance));
  const auto released =
      journal.EnsureFenceReleased(FenceReleased(release_intent.record));
  const auto terminal =
      journal.EnsureTerminalOutcome(TerminalOutcome(records, released.record));
  return {release_intent.record, released.record, terminal.record};
}

struct AcceptedApplyRecords final {
  PersistedManagerApplyIntent intent;
  PersistedManagerApplyFenceAcceptance acceptance;
};

AcceptedApplyRecords EnsureAcceptedApply(SqliteManagerApplyJournal &journal) {
  const auto intent = journal.EnsureIntent(Intent()).record;
  const auto attempt = EnsureAttempt(journal, intent.intent_digest).record;
  const auto acceptance = journal.EnsureFenceAcceptance(
      ApplyId(1U), ApplyGeneration(1U), attempt.fence_attempt_digest,
      AcceptedFence());
  return {intent, acceptance.record};
}

struct SceneParentRecords final {
  PersistedManagerApplyRuntimeStagedReady staged_ready;
};

SceneParentRecords EnsureSceneParents(SqliteManagerApplyJournal &journal,
                                      const bool empty_runtime = false) {
  const auto accepted = EnsureAcceptedApply(journal);
  const auto runtime_intent = journal.EnsureRuntimeConvergenceIntent(
      accepted.intent.intent_digest,
      RuntimeIntent(accepted.acceptance.acceptance_digest, empty_runtime));
  const auto staged_ready = journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
      runtime_intent.record.runtime_convergence_intent_digest, 1U,
      empty_runtime));
  return {staged_ready.record};
}

SelectedBundleTransitionRecords
EnsureSelectedBundleTransition(SqliteManagerApplyJournal &journal) {
  static_cast<void>(EnsureSceneParents(journal, true));
  const auto materialization =
      journal.EnsurePrivateMaterialization(PrivateMaterialization());
  const auto publication = journal.EnsurePublicationReceipt(
      PublicationReceipt(materialization.record));
  return {materialization.record, publication.record};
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

bool SameAcceptedFence(const ConfigurationFenceAcceptedDTO &lhs,
                       const ConfigurationFenceAcceptedDTO &rhs) {
  return lhs.configuration_fence_id == rhs.configuration_fence_id &&
         lhs.configuration_fence_generation ==
             rhs.configuration_fence_generation &&
         lhs.captured_scope == rhs.captured_scope &&
         lhs.accepted_at_ns == rhs.accepted_at_ns &&
         lhs.replay_status == rhs.replay_status;
}

void ExecSql(const std::filesystem::path &path, const std::string &sql) {
  sqlite3 *database = nullptr;
  ASSERT_EQ(sqlite3_open_v2(path.string().c_str(), &database,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                SQLITE_OPEN_FULLMUTEX,
                            nullptr),
            SQLITE_OK);
  char *error = nullptr;
  const auto result =
      sqlite3_exec(database, sql.c_str(), nullptr, nullptr, &error);
  const std::string detail =
      error == nullptr ? std::string{} : std::string(error);
  sqlite3_free(error);
  EXPECT_EQ(result, SQLITE_OK) << detail;
  EXPECT_EQ(sqlite3_close(database), SQLITE_OK);
}

std::string ReadFileBytes(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("cannot open test file");
  }
  return {
      std::istreambuf_iterator<char>(input),
      std::istreambuf_iterator<char>(),
  };
}

void ExpectNoSqliteSidecars(const std::filesystem::path &path) {
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-wal"));
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-shm"));
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-journal"));
}

// The first column of the first row of `sql`, read from the file with a
// plain connection; -1 when there is no row.
std::int64_t QueryInteger(const std::filesystem::path &path,
                          const std::string &sql) {
  sqlite3 *database = nullptr;
  if (sqlite3_open_v2(path.string().c_str(), &database, SQLITE_OPEN_READWRITE,
                      nullptr) != SQLITE_OK) {
    sqlite3_close(database);
    throw std::runtime_error("cannot open test database");
  }
  sqlite3_stmt *statement = nullptr;
  std::int64_t result = -1;
  if (sqlite3_prepare_v2(database, sql.c_str(), -1, &statement, nullptr) ==
          SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_ROW) {
    result = sqlite3_column_int64(statement, 0);
  }
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return result;
}

// The text of the first column of the first row of `sql`; empty when there
// is no row.
std::string QueryText(const std::filesystem::path &path, const std::string &sql) {
  sqlite3 *database = nullptr;
  if (sqlite3_open_v2(path.string().c_str(), &database, SQLITE_OPEN_READONLY,
                      nullptr) != SQLITE_OK) {
    sqlite3_close(database);
    throw std::runtime_error("cannot open test database");
  }
  sqlite3_stmt *statement = nullptr;
  std::string result;
  if (sqlite3_prepare_v2(database, sql.c_str(), -1, &statement, nullptr) ==
          SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_ROW) {
    const auto *text = sqlite3_column_text(statement, 0);
    if (text != nullptr) result = reinterpret_cast<const char *>(text);
  }
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return result;
}

// A record writer whose thread is held inside a first record until released,
// so the journal's records queue behind it and nothing reaches the file.
class GatedWriter final {
public:
  explicit GatedWriter(const persistence::SqliteRecordWriterLimits limits =
                           persistence::kSqliteRecordWriterDefaultLimits)
      : writer_(limits) {
    auto entered = entered_.get_future();
    if (sqlite3_open_v2(":memory:", &gate_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                            SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK ||
        sqlite3_create_function(gate_, "gate", 0, SQLITE_UTF8, this, &Wait,
                                nullptr, nullptr) != SQLITE_OK) {
      throw std::runtime_error("cannot open the writer gate");
    }
    persistence::SqliteRecord record;
    record.Statement("SELECT gate()");
    static_cast<void>(writer_.Post(writer_.RegisterConnection(gate_, "gate", "SELECT 1"),
                                   std::move(record)));
    entered.wait();
  }

  ~GatedWriter() {
    ReleaseAndDrain();
    sqlite3_close(gate_);
  }

  GatedWriter(const GatedWriter &) = delete;
  GatedWriter &operator=(const GatedWriter &) = delete;

  [[nodiscard]] persistence::SqliteRecordWriter &writer() { return writer_; }

  void ReleaseAndDrain() {
    if (!released_) {
      released_ = true;
      release_.set_value();
    }
    writer_.DrainAndStop();
  }

private:
  static void Wait(sqlite3_context *context, int, sqlite3_value **) {
    auto *self = static_cast<GatedWriter *>(sqlite3_user_data(context));
    self->entered_.set_value();
    self->release_future_.wait();
    sqlite3_result_null(context);
  }

  persistence::SqliteRecordWriter writer_;
  sqlite3 *gate_{};
  std::promise<void> entered_;
  std::promise<void> release_;
  std::shared_future<void> release_future_{release_.get_future().share()};
  bool released_{};
};

// Declared after the journal: releases and drains the writer before the
// journal closes the connection the writer still holds.
struct DrainFirst final {
  GatedWriter &gated;
  ~DrainFirst() { gated.ReleaseAndDrain(); }
};

// Connections opened while a test captures them, to read the journal
// connection's own settings.
std::mutex captured_mutex;
std::filesystem::path capture_target;
std::vector<sqlite3 *> captured_connections;

int CaptureConnection(sqlite3 *database, char **,
                      const sqlite3_api_routines *) {
  const char *filename = sqlite3_db_filename(database, "main");
  std::lock_guard lock(captured_mutex);
  std::error_code error;
  if (filename != nullptr && *filename != '\0' &&
      sqlite3_db_readonly(database, "main") == 0 &&
      (capture_target.string() == filename ||
       std::filesystem::equivalent(capture_target, filename, error))) {
    captured_connections.push_back(database);
  }
  return SQLITE_OK;
}

// A complete manager_apply_intents row the journal does not hold.
std::string ForeignIntentRowSql(const std::uint64_t apply_id) {
  return "INSERT INTO manager_apply_intents ("
         "apply_id,apply_generation,request_key,"
         "source_label,predecessor_retained_bundle_id,"
         "predecessor_graph_revision,predecessor_scene_id,"
         "predecessor_scene_revision_id,predecessor_scene_content_hash,"
         "candidate_retained_bundle_id,candidate_graph_revision,"
         "captured_input_digest,deployment_revision,"
         "program_binding_id,prepared_activation_id,"
         "prepared_activation_receipt_json,"
         "expected_admission_generation,parent_authoring_claim,scene_"
         "initialization,intent_digest,accepted_sequence"
         ") VALUES (" +
         std::to_string(apply_id) + ",1,X'" + core::RequestKeyText(Key(99U)) +
         "','foreign','predecessor-bundle','predecessor-graph','" +
         std::string(kSceneIdOne) + "',7,'" + std::string(kDigestOne) +
         "','candidate-bundle','candidate-graph','" + std::string(kDigestOne) +
         "','" + std::string(kDigestOne) + "','" +
         std::string(kDigestTwo) + "','" + std::string(kDigestThree) +
         "','{}',7,NULL,'preserve','" + std::string(kDigestOne) + "',999);";
}

TEST(ManagerApplyJournalIntegrity,
     RejectsSchemaEmptyDatabaseWithForeignSqliteIdentity) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  ExecSql(path, "PRAGMA application_id=424242;"
                "PRAGMA user_version=77;");
  const auto before = ReadFileBytes(path);
  ExpectNoSqliteSidecars(path);

  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
  EXPECT_EQ(ReadFileBytes(path), before);
  ExpectNoSqliteSidecars(path);
}

TEST(ManagerApplyJournalIntegrity,
     RejectsForeignSchemaAndCellWithoutChangingAtRestSource) {
  TemporaryDirectory directory;
  const auto schema_path = directory.path() / "foreign-schema.sqlite3";
  ExecSql(schema_path, "CREATE TABLE foreign_table(value TEXT);");
  const auto schema_before = ReadFileBytes(schema_path);
  EXPECT_THROW(SqliteManagerApplyJournal(schema_path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
  EXPECT_EQ(ReadFileBytes(schema_path), schema_before);
  ExpectNoSqliteSidecars(schema_path);

  const auto cell_path = directory.path() / "foreign-cell.sqlite3";
  { SqliteManagerApplyJournal owner(cell_path, CellId("foreign-cell")); }
  ExpectNoSqliteSidecars(cell_path);
  const auto cell_before = ReadFileBytes(cell_path);
  EXPECT_THROW(SqliteManagerApplyJournal(cell_path, CellId("cell-1")),
               ManagerApplyJournalConflictError);
  EXPECT_EQ(ReadFileBytes(cell_path), cell_before);
  ExpectNoSqliteSidecars(cell_path);
}

TEST(ManagerApplyJournalIntegrity, RejectsPreUa4JournalVersion) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "older-format.sqlite3";
  { SqliteManagerApplyJournal initialized(path, CellId("cell-1")); }
  ExecSql(path, "PRAGMA user_version=12;");
  const auto before = ReadFileBytes(path);
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
  EXPECT_EQ(ReadFileBytes(path), before);
  ExpectNoSqliteSidecars(path);
}

TEST(ManagerApplyJournalIntegrity,
     RejectsOrphanShmWithoutWalWithoutChangingEitherFile) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "orphan-shm.sqlite3";
  {
    std::ofstream main(path, std::ios::binary);
    ASSERT_TRUE(main);
  }
  const auto shm_path = std::filesystem::path(path.string() + "-shm");
  {
    std::ofstream shm(shm_path, std::ios::binary);
    ASSERT_TRUE(shm);
    shm << "orphan-shm";
  }
  const auto database_before = ReadFileBytes(path);
  const auto shm_before = ReadFileBytes(shm_path);

  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
  EXPECT_EQ(ReadFileBytes(path), database_before);
  EXPECT_EQ(ReadFileBytes(shm_path), shm_before);
  EXPECT_FALSE(std::filesystem::exists(path.string() + "-wal"));
}

TEST(ManagerApplyJournalIntegrity,
     RejectsForeignCellFromWalCrashResidueWithoutChangingSource) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "wal-residue.sqlite3";
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    try {
      auto *owner = new SqliteManagerApplyJournal(path, CellId("foreign-cell"));
      static_cast<void>(owner);
      _exit(0);
    } catch (...) {
      _exit(1);
    }
  }
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  const auto wal_path = std::filesystem::path(path.string() + "-wal");
  const auto shm_path = std::filesystem::path(path.string() + "-shm");
  ASSERT_TRUE(std::filesystem::exists(wal_path));
  std::filesystem::remove(shm_path);
  const auto database_before = ReadFileBytes(path);
  const auto wal_before = ReadFileBytes(wal_path);

  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalConflictError);
  EXPECT_EQ(ReadFileBytes(path), database_before);
  EXPECT_EQ(ReadFileBytes(wal_path), wal_before);
  EXPECT_FALSE(std::filesystem::exists(shm_path));

  EXPECT_NO_THROW({
    SqliteManagerApplyJournal recovered(path, CellId("foreign-cell"));
    EXPECT_EQ(recovered.cell_id(), CellId("foreign-cell"));
  });
}

TEST(ManagerApplyIntent, ValidityRejectsMissingRequiredIdentity) {
  auto intent = Intent();
  EXPECT_TRUE(intent.valid());

  intent.apply_id = ApplyId(0U);
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.request_context.source_label.clear();
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.apply_generation = ApplyGeneration(0U);
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.expected_active_projection_revision.scene_revision.revision_id = 0U;
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.candidate_retained_bundle_id = RetainedBundleId("");
  EXPECT_FALSE(intent.valid());

  // The exact prepared activation is part of the operation identity: an
  // intent without it cannot name the input it accepted.
  intent = Intent();
  intent.prepared_activation.captured_input_digest = ContentDigest("");
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.prepared_activation.deployment_revision =
      core::DeploymentRevision("");
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.prepared_activation.program_binding_id = core::ProgramBindingId("");
  EXPECT_FALSE(intent.valid());
  intent = Intent();
  intent.prepared_activation.prepared_activation_id = ContentDigest("");
  EXPECT_FALSE(intent.valid());
}

TEST(ManagerApplyJournal,
     DerivesOneBoundedOperationStatusFromDurableMilestones) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "status.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;

  // An unknown durable identity is not an operation.
  EXPECT_FALSE(
      journal.ReadStatus(ApplyId(404U), ApplyGeneration(1U))
          .has_value());

  const auto accepted =
      journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(accepted.has_value());
  EXPECT_EQ(accepted->intent.intent_digest, intent.intent_digest);
  EXPECT_FALSE(accepted->terminal_outcome.has_value());
  const auto accepted_progress = DeriveManagerApplyProgress(*accepted);
  EXPECT_EQ(accepted_progress.phase, ManagerApplyPhase::kAccepted);
  EXPECT_EQ(accepted_progress.record_digest, intent.intent_digest);
  EXPECT_EQ(std::string(ToString(accepted_progress.phase)), "accepted");

  // The phase advances only with the exact parent-linked durable record; a
  // heartbeat or any elapsed time changes nothing.
  const auto scope =
      journal.EnsureAffectedScope(intent.intent_digest, AffectedScope()).record;
  const auto fenced =
      journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(fenced.has_value());
  const auto fenced_progress = DeriveManagerApplyProgress(*fenced);
  EXPECT_EQ(fenced_progress.phase, ManagerApplyPhase::kFenceAcquired);
  EXPECT_EQ(fenced_progress.record_digest, scope.affected_scope_digest);
  EXPECT_EQ(std::string(ToString(fenced_progress.phase)), "fence_acquired");
}

TEST(ManagerApplyTerminalOutcome, RequiresExactlyOneCompleteDisposition) {
  const auto projection = ProjectionRevisionDTO{
      RetainedBundleId("bundle.candidate"),
      GraphRevision("graph.candidate"),
      SceneRevision{
          SceneId(std::string(kSceneIdOne)),
          3U,
          ContentDigest(std::string(kDigestOne)),
      },
  };
  const auto failure = Failure(ContentDigest(std::string(kDigestThree)),
                               ManagerApplyPhase::kRuntimeConverged,
                               "runtime_initialization_failed",
                               ManagerApplyEffectDisposition::kKnown,
                               "typed_cause_code",
                               "component_manager",
                               std::nullopt,
                               ManagerApplyEffectBoundary::kUnknown);
  EXPECT_TRUE(failure.valid());

  const ManagerApplyTerminalOutcomeDTO full_success{
      ApplyId(1U),
      ApplyGeneration(1U),
      projection,
      ContentDigest(std::string(kDigestTwo)),
      ContentDigest(std::string(kDigestThree)),
      ContentDigest(std::string(kDigestOne)),
      ManagerApplyTerminalOutcomeState::kSucceeded,
      std::nullopt,
  };
  EXPECT_TRUE(full_success.valid());
  EXPECT_TRUE(full_success.succeeded());

  // A success carries the complete publication evidence and no failure.
  auto partial = full_success;
  partial.fence_released_digest.reset();
  EXPECT_FALSE(partial.valid());
  partial = full_success;
  partial.scene_completion_digest.reset();
  EXPECT_FALSE(partial.valid());
  partial = full_success;
  partial.publication_receipt_digest.reset();
  EXPECT_FALSE(partial.valid());
  partial = full_success;
  partial.candidate_projection_revision.reset();
  EXPECT_FALSE(partial.valid());
  partial = full_success;
  partial.publication_receipt_digest = ContentDigest(std::string());
  EXPECT_FALSE(partial.valid());
  partial = full_success;
  partial.failure = failure;
  EXPECT_FALSE(partial.valid());

  const ManagerApplyTerminalOutcomeDTO failed{
      ApplyId(1U),
      ApplyGeneration(1U),
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      ManagerApplyTerminalOutcomeState::kFailed,
      failure,
  };
  EXPECT_TRUE(failed.valid());
  EXPECT_FALSE(failed.succeeded());

  // A failure carries no publication evidence at all: one stray success field
  // is rejected even though the complete success set is obviously absent.
  auto stray = failed;
  stray.fence_released_digest = ContentDigest(std::string(kDigestOne));
  EXPECT_FALSE(stray.valid());
  stray = failed;
  stray.scene_completion_digest = ContentDigest(std::string(kDigestOne));
  EXPECT_FALSE(stray.valid());
  stray = failed;
  stray.publication_receipt_digest = ContentDigest(std::string(kDigestOne));
  EXPECT_FALSE(stray.valid());
  stray = failed;
  stray.candidate_projection_revision = projection;
  EXPECT_FALSE(stray.valid());

  // A known failure and an unknown effect are distinct dispositions.
  auto mismatched = failed;
  mismatched.failure->effect_disposition =
      ManagerApplyEffectDisposition::kUnknown;
  EXPECT_FALSE(mismatched.valid());
  auto uncertain = failed;
  uncertain.state = ManagerApplyTerminalOutcomeState::kUnknownEffect;
  EXPECT_FALSE(uncertain.valid());
  uncertain.failure->effect_disposition =
      ManagerApplyEffectDisposition::kUnknown;
  EXPECT_TRUE(uncertain.valid());
  EXPECT_FALSE(uncertain.succeeded());
  uncertain.state = ManagerApplyTerminalOutcomeState::kSucceeded;
  EXPECT_FALSE(uncertain.valid());

  // A terminal failure retains exactly one valid, bounded, intent-bound failure.
  auto missing = failed;
  missing.failure.reset();
  EXPECT_FALSE(missing.valid());
  auto unbound = failed;
  unbound.failure->intent_digest = ContentDigest(std::string());
  EXPECT_FALSE(unbound.valid());
  auto empty_code = failed;
  empty_code.failure->error.code.clear();
  EXPECT_FALSE(empty_code.valid());
  auto empty_producer = failed;
  empty_producer.failure->error.producer.clear();
  EXPECT_FALSE(empty_producer.valid());
  auto oversized_code = failed;
  oversized_code.failure->error.code =
      std::string(kMaximumManagerApplyFailureCodeBytes + 1U, 'c');
  EXPECT_FALSE(oversized_code.valid());
  // CHANGED-BY: error-text slice (OD-516/518): the failure's free message is
  // replaced by the one typed error, whose cause keeps the inner code; a
  // cause code over the identity capacity is refused.
  auto oversized_cause_code = failed;
  oversized_cause_code.failure->error.cause->code =
      std::string(kMaximumManagerApplyFailureCodeBytes + 1U, 'c');
  EXPECT_FALSE(oversized_cause_code.valid());

  // The persisted vocabulary never spells an unknown-effect failure as a
  // success or as clean absence.
  EXPECT_EQ(std::string(ToString(ManagerApplyEffectDisposition::kKnown)),
            "known");
  EXPECT_EQ(std::string(ToString(ManagerApplyEffectDisposition::kUnknown)),
            "unknown");
  EXPECT_EQ(std::string(ToString(ManagerApplyTerminalOutcomeState::kFailed)),
            "failed");
  EXPECT_EQ(
      std::string(ToString(ManagerApplyTerminalOutcomeState::kUnknownEffect)),
      "unknown_effect");
}

// G slice 2: the Manager writes each Apply's History record from the terminal
// outcome. The journal calls its observer once per generation, with the whole
// status, after the first terminal's record committed (the record writer's
// commit callback); a replay calls it never, also after a reopen.
ManagerApplyTerminalOutcomeDTO UnknownEffectOutcome(const ContentDigest &intent_digest) {
  return {ApplyId(1U), ApplyGeneration(1U), std::nullopt, std::nullopt, std::nullopt,
          std::nullopt, ManagerApplyTerminalOutcomeState::kUnknownEffect,
          Failure(intent_digest, ManagerApplyPhase::kAccepted, "apply_admission_failed",
                  ManagerApplyEffectDisposition::kUnknown)};
}

TEST(ManagerApplyJournal, CallsTheTerminalObserverOnceAfterTheTerminalCommitted) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "terminal-observer.sqlite3";
  std::mutex mutex;
  std::vector<PersistedManagerApplyStatus> seen;
  const auto observe = [&](const PersistedManagerApplyStatus &status) {
    std::lock_guard lock(mutex);
    seen.push_back(status);
  };
  std::optional<ManagerApplyTerminalOutcomeDTO> outcome;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    journal.SetTerminalObserver(observe);
    auto request = Intent();
    request.apply_kind = ManagerApplyKind::kRevert;
    const auto intent = journal.EnsureIntent(request).record;
    EXPECT_EQ(intent.intent.apply_kind, ManagerApplyKind::kRevert);
    outcome = UnknownEffectOutcome(intent.intent_digest);
    EXPECT_TRUE(journal.EnsureTerminalOutcome(*outcome).inserted);
    // The same terminal again is a replay: it posts no record.
    EXPECT_FALSE(journal.EnsureTerminalOutcome(*outcome).inserted);
    // Close drains the writer: the commit callback has run.
    journal.Close();
  }
  {
    std::lock_guard lock(mutex);
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen.front().intent.intent.apply_kind, ManagerApplyKind::kRevert);
    ASSERT_TRUE(seen.front().terminal_outcome.has_value());
    EXPECT_EQ(seen.front().terminal_outcome->terminal_outcome, *outcome);
  }
  // After a reopen the stored terminal is a replay: no second record.
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  reopened.SetTerminalObserver(observe);
  EXPECT_FALSE(reopened.EnsureTerminalOutcome(*outcome).inserted);
  reopened.Close();
  std::lock_guard lock(mutex);
  EXPECT_EQ(seen.size(), 1U);
}

TEST(ManagerApplyJournal, ATerminalRecordNotWrittenCallsNoObserver) {
  TemporaryDirectory directory;
  // A writer whose queue holds nothing drops every record (counted).
  persistence::SqliteRecordWriter writer({1U, 1U});
  std::size_t seen = 0U;
  {
    SqliteManagerApplyJournal journal(directory.path() / "terminal-dropped.sqlite3",
                                      CellId("cell-1"), &writer);
    journal.SetTerminalObserver([&](const PersistedManagerApplyStatus &) { ++seen; });
    const auto intent = journal.EnsureIntent(Intent()).record;
    EXPECT_TRUE(journal.EnsureTerminalOutcome(UnknownEffectOutcome(intent.intent_digest)).inserted);
    writer.DrainAndStop();
  }
  EXPECT_EQ(seen, 0U);
  EXPECT_GT(writer.records_dropped(), 0U);
}

// Audit R2: every change of the held records calls the change observer
// (the Manager's observation wakes on it instead of polling), and
// HasIncompleteApply reads whether a generation still lacks its terminal.
TEST(ManagerApplyJournal, EveryChangeCallsTheChangeObserver) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "change-observer.sqlite3",
                                    CellId("cell-1"));
  std::size_t changes = 0U;
  journal.SetChangeObserver([&] { ++changes; });
  EXPECT_FALSE(journal.HasIncompleteApply());
  const auto before = journal.ReadRevisedStatusInventory().revision;
  const auto intent = journal.EnsureIntent(Intent()).record;
  EXPECT_EQ(changes, journal.ReadRevisedStatusInventory().revision - before);
  EXPECT_GT(changes, 0U);
  EXPECT_TRUE(journal.HasIncompleteApply());
  const auto at_intent = changes;
  EXPECT_TRUE(journal.EnsureTerminalOutcome(UnknownEffectOutcome(intent.intent_digest)).inserted);
  EXPECT_GT(changes, at_intent);
  EXPECT_EQ(changes, journal.ReadRevisedStatusInventory().revision - before);
  EXPECT_FALSE(journal.HasIncompleteApply());
  journal.Close();
}

TEST(ManagerApplyKind, IsTheClosedSetLoadNewApplyRevert) {
  for (const auto *name : {"load", "new", "apply", "revert"}) {
    const auto kind = ParseManagerApplyKind(name);
    ASSERT_TRUE(kind.has_value()) << name;
    EXPECT_EQ(std::string(ToString(*kind)), name);
  }
  for (const auto *name : {"scenario_load", "program_apply", "deployment_revert", ""})
    EXPECT_FALSE(ParseManagerApplyKind(name).has_value()) << name;
}

core::RequestAttributionDTO McpCaller() {
  core::RequestAttributionDTO attribution;
  attribution.transport = core::RequestTransportDTO::kMcp;
  attribution.assurance = core::RequestAssuranceDTO::kUnverified;
  attribution.client_address = *core::ParseClientAddress("192.0.2.7");
  return attribution;
}

// g4-Q1: the intent keeps who asked, typed, across a reopen; the attribution
// is not part of the intent digest.
TEST(ManagerApplyJournal, KeepsTheRequestAttributionOutsideTheIntentDigest) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "attribution.sqlite3";
  auto unattributed = Intent();
  unattributed.apply_kind = ManagerApplyKind::kApply;
  auto mcp = unattributed;
  mcp.request_attribution = McpCaller();
  core::RequestAttributionDTO authenticated;
  authenticated.transport = core::RequestTransportDTO::kHttp;
  authenticated.assurance = core::RequestAssuranceDTO::kExternallyAuthenticated;
  authenticated.principal_id = "operator-7";
  authenticated.client_address = *core::ParseClientAddress("2001:db8::7");
  auto http = Intent(2U, 1U, 2U);
  http.apply_kind = ManagerApplyKind::kLoad;
  http.request_attribution = authenticated;
  EXPECT_EQ(ComputeManagerApplyIntentDigest(mcp), ComputeManagerApplyIntentDigest(unattributed));
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    ASSERT_TRUE(journal.EnsureIntent(mcp).inserted);
    ASSERT_TRUE(journal.EnsureIntent(http).inserted);
    journal.Close();
  }
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto first = reopened.ReadStatus(ApplyId(1U), ApplyGeneration(1U));
  const auto second = reopened.ReadStatus(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(first->intent.intent.request_attribution, McpCaller());
  EXPECT_EQ(second->intent.intent.request_attribution, authenticated);
  EXPECT_EQ(second->intent.intent.apply_kind, ManagerApplyKind::kLoad);
}

TEST(ManagerApplyJournal, RefusesAnAttributionItCannotStore) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "attribution-refused.sqlite3",
                                    CellId("cell-1"));
  auto intent = Intent();
  intent.request_attribution = McpCaller();
  // Authenticated without a principal: the principal is NULL iff unverified.
  intent.request_attribution->assurance = core::RequestAssuranceDTO::kExternallyAuthenticated;
  EXPECT_FALSE(intent.valid());
  // Unverified with a principal.
  intent.request_attribution = McpCaller();
  intent.request_attribution->principal_id = "someone";
  EXPECT_FALSE(intent.valid());
}

TEST(ManagerApplyJournal, RetainsTheTypedCauseOfATerminalFailure) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "terminal-typed-cause.sqlite3";
  std::optional<ManagerApplyTerminalOutcomeDTO> expected;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    // The phase code names the failed Apply step; the typed cause keeps the
    // Kernel's own code, reason and producer.
    const ManagerApplyTerminalOutcomeDTO outcome{
        ApplyId(1U),
        ApplyGeneration(1U),
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        ManagerApplyTerminalOutcomeState::kFailed,
        Failure(intent.intent_digest, ManagerApplyPhase::kAccepted,
                "apply_admission_failed", ManagerApplyEffectDisposition::kKnown,
                "stale_generation", "kernel",
                core::ErrorReason::io_rule_generation_stale,
                ManagerApplyEffectBoundary::kBeforeEffect),
    };
    EXPECT_TRUE(journal.EnsureTerminalOutcome(outcome).inserted);
    expected = outcome;
    auto other_cause = outcome;
    other_cause.failure->error.cause->reason.reset();
    EXPECT_THROW(static_cast<void>(journal.EnsureTerminalOutcome(other_cause)),
                 ManagerApplyJournalConflictError);
  }
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto stored =
      reopened.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(stored.has_value() && expected.has_value());
  EXPECT_EQ(stored->terminal_outcome, *expected);
  EXPECT_EQ(stored->terminal_outcome.failure->error.code,
            "apply_admission_failed");
  ASSERT_NE(stored->terminal_outcome.failure->error.cause, nullptr);
  EXPECT_EQ(stored->terminal_outcome.failure->error.cause->code,
            "stale_generation");
  EXPECT_TRUE(core::HasReason(
      core::ErrorOf(*stored->terminal_outcome.failure->error.cause),
      core::ErrorReason::io_rule_generation_stale));
  EXPECT_EQ(stored->terminal_outcome.failure->error.producer, "kernel");
  EXPECT_EQ(stored->terminal_outcome.failure->effect_boundary,
            ManagerApplyEffectBoundary::kBeforeEffect);
}

// R9-6: an outside text comes back exactly as it went in: its bytes, its cut
// mark and its History id; an empty text stays distinct from no text.
TEST(ManagerApplyJournal, KeepsOutsideTextExactlyAcrossReopen) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "terminal-outside-text.sqlite3";
  std::optional<ManagerApplyTerminalOutcomeDTO> with_text;
  std::optional<ManagerApplyTerminalOutcomeDTO> without_text;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto first = journal.EnsureIntent(Intent(1U, 1U, 1U)).record;
    const auto second = journal.EnsureIntent(Intent(2U, 1U, 2U)).record;
    auto failure = Failure(first.intent_digest, ManagerApplyPhase::kAccepted,
                           "apply_admission_failed",
                           ManagerApplyEffectDisposition::kKnown,
                           "stale_generation", "kernel", std::nullopt,
                           ManagerApplyEffectBoundary::kBeforeEffect);
    // Present but empty on the error; cut, with bytes that are not NFC, on
    // the cause, which names its writer's record (OD-547 (3)).
    failure.error.external_text = std::make_unique<core::ExternalText>();
    ASSERT_NE(failure.error.cause, nullptr);
    auto cause = core::ErrorOf(*failure.error.cause);
    core::SetExternalText(cause, "A\xcc\x8a controller " + std::string(4096U, 'x'));
    {
      core::ErrorReference reference;
      reference.writer_epoch = 0x70ULL;
      reference.sequence = 7U;
      core::SetReference(cause, reference);
    }
    failure.error.cause =
        std::make_unique<core::ErrorCause>(core::AsCause(std::move(cause)));
    ASSERT_TRUE(failure.error.cause->external_text->cut);
    with_text = ManagerApplyTerminalOutcomeDTO{
        ApplyId(1U), ApplyGeneration(1U), std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, ManagerApplyTerminalOutcomeState::kFailed,
        std::move(failure)};
    EXPECT_TRUE(journal.EnsureTerminalOutcome(*with_text).inserted);
    without_text = ManagerApplyTerminalOutcomeDTO{
        ApplyId(2U), ApplyGeneration(1U), std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, ManagerApplyTerminalOutcomeState::kFailed,
        Failure(second.intent_digest, ManagerApplyPhase::kAccepted,
                "apply_admission_failed", ManagerApplyEffectDisposition::kKnown,
                "stale_generation", "kernel", std::nullopt,
                ManagerApplyEffectBoundary::kBeforeEffect)};
    EXPECT_TRUE(journal.EnsureTerminalOutcome(*without_text).inserted);
  }
  EXPECT_EQ(QueryInteger(path,
                         "SELECT COUNT(*) FROM manager_apply_terminal_outcomes "
                         "WHERE failure_external_text = ''"),
            1);
  EXPECT_EQ(QueryInteger(path,
                         "SELECT COUNT(*) FROM manager_apply_terminal_outcomes "
                         "WHERE failure_external_text IS NULL"),
            1);
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto stored =
      reopened.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->terminal_outcome, *with_text);
  const auto &error = stored->terminal_outcome.failure->error;
  ASSERT_NE(error.external_text, nullptr);
  EXPECT_TRUE(error.external_text->text.empty());
  ASSERT_NE(error.cause, nullptr);
  ASSERT_NE(error.cause->external_text, nullptr);
  EXPECT_TRUE(error.cause->external_text->cut);
  ASSERT_NE(error.cause->reference, nullptr);
  EXPECT_EQ(error.cause->reference->sequence, 7U);
  EXPECT_EQ(error.cause->external_text->text,
            with_text->failure->error.cause->external_text->text);
  const auto plain =
      reopened.ReadTerminalOutcome(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->terminal_outcome, *without_text);
  EXPECT_EQ(plain->terminal_outcome.failure->error.external_text, nullptr);
  EXPECT_EQ(reopened.VerifyIntegrity().terminal_outcome_count, 2);
}

TEST(ManagerApplyTerminalOutcome, TypedCauseIsBounded) {
  const auto valid =
      Failure(ContentDigest(std::string(kDigestThree)),
              ManagerApplyPhase::kAccepted, "apply_admission_failed",
              ManagerApplyEffectDisposition::kKnown, "stale_generation",
              "kernel", core::ErrorReason::io_rule_generation_stale);
  EXPECT_TRUE(valid.valid());
  auto invalid = valid;
  invalid.error.cause->code.clear();
  EXPECT_FALSE(invalid.valid());
  invalid = valid;
  invalid.error.producer.clear();
  EXPECT_FALSE(invalid.valid());
  invalid = valid;
  invalid.error.producer =
      std::string(kMaximumManagerApplyFailureProducerBytes + 1U, 'p');
  EXPECT_FALSE(invalid.valid());
  // CHANGED-BY: error-text slice (OD-516/518): the cause's open string map is
  // replaced by the schema's typed details, bounded by their own capacities;
  // the failure now bounds its one typed error's code instead.
  invalid = valid;
  invalid.error.code.clear();
  EXPECT_FALSE(invalid.valid());
  invalid = valid;
  invalid.error.code =
      std::string(kMaximumManagerApplyFailureCodeBytes + 1U, 'c');
  EXPECT_FALSE(invalid.valid());
  // A failure before any effect is a known one; an unknown effect cannot be.
  invalid = valid;
  invalid.effect_boundary = ManagerApplyEffectBoundary::kBeforeEffect;
  EXPECT_TRUE(invalid.valid());
  invalid.effect_disposition = ManagerApplyEffectDisposition::kUnknown;
  EXPECT_FALSE(invalid.valid());
  EXPECT_STREQ(ToString(ManagerApplyEffectBoundary::kBeforeEffect), "before_effect");
  EXPECT_STREQ(ToString(ManagerApplyEffectBoundary::kUnknown), "unknown");
}

TEST(ManagerApplyJournal, RetainsOneImmutableTerminalFailurePerOperation) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "terminal-failure.sqlite3";
  SqliteManagerApplyJournal journal(path, CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;

  // Initialization failed after destructive teardown, so the effects are not
  // established and the operation must not claim clean absence.
  const auto failure = Failure(intent.intent_digest,
                               ManagerApplyPhase::kRuntimeConverged,
                               "runtime_initialization_failed",
                               ManagerApplyEffectDisposition::kUnknown,
                               "typed_cause_code",
                               "component_manager",
                               std::nullopt,
                               ManagerApplyEffectBoundary::kUnknown);
  const auto retained = journal.EnsureTerminalOutcome({
      ApplyId(1U),
      ApplyGeneration(1U),
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      ManagerApplyTerminalOutcomeState::kUnknownEffect,
      failure,
  });
  EXPECT_TRUE(retained.inserted);

  // Exact replay is a read of the same immutable terminal outcome.
  const auto replay = journal.EnsureTerminalOutcome({
      ApplyId(1U),
      ApplyGeneration(1U),
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      ManagerApplyTerminalOutcomeState::kUnknownEffect,
      failure,
  });
  EXPECT_FALSE(replay.inserted);
  EXPECT_EQ(replay.record, retained.record);

  // A different failure for the same operation identity is rejected: the
  // terminal result is retained exactly once and is never rewritten.
  auto conflicting = failure;
  conflicting.error.cause->code = "another_cause";
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(1U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kUnknownEffect,
                   conflicting,
               }),
               ManagerApplyJournalConflictError);

  const auto status =
      journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(status.has_value());
  ASSERT_TRUE(status->terminal_outcome.has_value());
  const auto &terminal = status->terminal_outcome->terminal_outcome;
  EXPECT_FALSE(terminal.succeeded());
  EXPECT_EQ(terminal.state, ManagerApplyTerminalOutcomeState::kUnknownEffect);
  ASSERT_TRUE(terminal.failure.has_value());
  EXPECT_EQ(terminal.failure->error.code, "runtime_initialization_failed");
  EXPECT_EQ(terminal.failure->effect_disposition,
            ManagerApplyEffectDisposition::kUnknown);
  EXPECT_EQ(terminal.failure->intent_digest, intent.intent_digest);
  EXPECT_FALSE(terminal.candidate_projection_revision.has_value());
  // A terminal failure retains the phase that actually failed.
  EXPECT_EQ(DeriveManagerApplyProgress(*status).phase,
            ManagerApplyPhase::kRuntimeConverged);
  EXPECT_EQ(DeriveManagerApplyProgress(*status).record_digest,
            status->terminal_outcome->terminal_outcome_digest);

  journal.Close();

  // The retained first failure survives a Manager restart exactly.
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto stored = reopened.ReadTerminalOutcome(ApplyId(1U),
                                                   ApplyGeneration(1U));
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->terminal_outcome, retained.record.terminal_outcome);
  EXPECT_EQ(stored->terminal_outcome_digest,
            retained.record.terminal_outcome_digest);
  EXPECT_EQ(reopened.VerifyIntegrity().terminal_outcome_count, 1);
}

TEST(ManagerApplyJournal, RejectsATerminalFailureThatIsNotBoundToItsIntent) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "failure-binding.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;

  // An unknown operation is not a durable identity.
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(404U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kFailed,
                   Failure(intent.intent_digest,
                           ManagerApplyPhase::kAccepted,
                           "preflight_refused",
                           ManagerApplyEffectDisposition::kKnown,
                           "typed_cause_code",
                           "component_manager",
                           std::nullopt,
                           ManagerApplyEffectBoundary::kUnknown),
               }),
               ManagerApplyJournalConflictError);

  // A failure must name the exact accepted intent of the same generation.
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(1U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kFailed,
                   Failure(ContentDigest(std::string(kDigestThree)),
                           ManagerApplyPhase::kAccepted,
                           "preflight_refused",
                           ManagerApplyEffectDisposition::kKnown,
                           "typed_cause_code",
                           "component_manager",
                           std::nullopt,
                           ManagerApplyEffectBoundary::kUnknown),
               }),
               ManagerApplyJournalConflictError);

  // A mismatched state/disposition pair is rejected before any write.
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(1U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kFailed,
                   Failure(intent.intent_digest,
                           ManagerApplyPhase::kAccepted,
                           "preflight_refused",
                           ManagerApplyEffectDisposition::kUnknown,
                           "typed_cause_code",
                           "component_manager",
                           std::nullopt,
                           ManagerApplyEffectBoundary::kUnknown),
               }),
               std::invalid_argument);

  // Empty and oversized retained failure text is rejected before any write.
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(1U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kFailed,
                   Failure(intent.intent_digest,
                           ManagerApplyPhase::kAccepted,
                           "",
                           ManagerApplyEffectDisposition::kKnown,
                           "typed_cause_code",
                           "component_manager",
                           std::nullopt,
                           ManagerApplyEffectBoundary::kUnknown),
               }),
               std::invalid_argument);
  EXPECT_THROW(journal.EnsureTerminalOutcome({
                   ApplyId(1U),
                   ApplyGeneration(1U),
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   std::nullopt,
                   ManagerApplyTerminalOutcomeState::kFailed,
                   Failure(intent.intent_digest,
                           ManagerApplyPhase::kAccepted,
                           std::string(kMaximumManagerApplyFailureCodeBytes + 1U, 'c'),
                           ManagerApplyEffectDisposition::kKnown,
                           "typed_cause_code",
                           "component_manager",
                           std::nullopt,
                           ManagerApplyEffectBoundary::kUnknown),
               }),
               std::invalid_argument);

  // None of the refusals left a terminal record behind.
  EXPECT_FALSE(journal.ReadTerminalOutcome(ApplyId(1U),
                                           ApplyGeneration(1U))
                   .has_value());
}

TEST(ManagerApplyJournalValues,
     EnforcesEveryTextBoundaryAndSignedCounterBoundary) {
  TemporaryDirectory directory;
  using Setter =
      std::function<void(ManagerApplyIntentDTO &, const std::string &)>;
  const std::vector<std::pair<std::string, Setter>> identities{
      {"predecessor_bundle",
       [](auto &value, const auto &text) {
         value.expected_active_projection_revision.retained_bundle_id =
             RetainedBundleId(text);
       }},
      {"predecessor_graph",
       [](auto &value, const auto &text) {
         value.expected_active_projection_revision.graph_revision =
             GraphRevision(text);
       }},
      {"candidate_bundle",
       [](auto &value, const auto &text) {
         value.candidate_retained_bundle_id = RetainedBundleId(text);
       }},
      {"candidate_graph",
       [](auto &value, const auto &text) {
         value.candidate_graph_revision = GraphRevision(text);
       }},
  };

  for (const auto &[label, set_value] : identities) {
    SCOPED_TRACE(label);
    auto exact = Intent();
    set_value(exact,
              std::string(kMaximumManagerApplyJournalIdentifierBytes, 'a'));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-exact.sqlite3"), CellId("cell-1"));
      EXPECT_TRUE(journal.EnsureIntent(exact).inserted);
    }

    auto excessive = Intent();
    set_value(
        excessive,
        std::string(kMaximumManagerApplyJournalIdentifierBytes + 1U, 'a'));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-excessive.sqlite3"), CellId("cell-1"));
      EXPECT_THROW(journal.EnsureIntent(excessive), std::invalid_argument);
    }

    auto control = Intent();
    set_value(control, std::string("a\0b", 3U));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-control.sqlite3"), CellId("cell-1"));
      EXPECT_THROW(journal.EnsureIntent(control), std::invalid_argument);
    }
  }

  {
    auto exact_scene = Intent();
    exact_scene.expected_active_projection_revision.scene_revision.scene_id =
        SceneId(std::string(kSceneIdTwo));
    SqliteManagerApplyJournal journal(
        directory.path() / "predecessor-scene-exact.sqlite3", CellId("cell-1"));
    EXPECT_TRUE(journal.EnsureIntent(exact_scene).inserted);
  }
  for (const auto &invalid_scene : {
           std::string(kMaximumManagerApplyJournalIdentifierBytes, 'a'),
           std::string("sha256:a\0b", 10U),
       }) {
    auto intent = Intent();
    intent.expected_active_projection_revision.scene_revision.scene_id =
        SceneId(invalid_scene);
    SqliteManagerApplyJournal journal(
        directory.path() / (invalid_scene.find('\0') == std::string::npos
                                ? "predecessor-scene-malformed.sqlite3"
                                : "predecessor-scene-control.sqlite3"),
        CellId("cell-1"));
    EXPECT_THROW(journal.EnsureIntent(intent), std::invalid_argument);
  }

  const auto maximum_identity =
      std::string(kMaximumManagerApplyJournalIdentifierBytes, 'c');
  EXPECT_NO_THROW({
    SqliteManagerApplyJournal journal(directory.path() / "cell-exact.sqlite3",
                                      CellId(maximum_identity));
    auto intent = Intent();
    intent.cell_id = CellId(maximum_identity);
    EXPECT_TRUE(journal.EnsureIntent(intent).inserted);
  });
  EXPECT_THROW(SqliteManagerApplyJournal(
                   directory.path() / "cell-excessive.sqlite3",
                   CellId(std::string(
                       kMaximumManagerApplyJournalIdentifierBytes + 1U, 'c'))),
               std::invalid_argument);
  EXPECT_THROW(
      SqliteManagerApplyJournal(directory.path() / "cell-control.sqlite3",
                                CellId(std::string("c\0d", 3U))),
      std::invalid_argument);

  for (const auto &[label, maximum, set_value] :
       std::vector<std::tuple<std::string, std::size_t, Setter>>{
           {"source_label", kMaximumManagerApplySourceLabelBytes,
            [](auto &value, const auto &text) {
              value.request_context.source_label = text;
            }},
       }) {
    SCOPED_TRACE(label);
    auto exact = Intent();
    set_value(exact, std::string(maximum, 't'));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-exact.sqlite3"), CellId("cell-1"));
      EXPECT_TRUE(journal.EnsureIntent(exact).inserted);
    }
    auto excessive = Intent();
    set_value(excessive, std::string(maximum + 1U, 't'));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-excessive.sqlite3"), CellId("cell-1"));
      EXPECT_THROW(journal.EnsureIntent(excessive), std::invalid_argument);
    }
    auto control = Intent();
    set_value(control, std::string("t\nx"));
    {
      SqliteManagerApplyJournal journal(
          directory.path() / (label + "-control.sqlite3"), CellId("cell-1"));
      EXPECT_THROW(journal.EnsureIntent(control), std::invalid_argument);
    }
  }

  // The Apply number is a positive safe integer.
  {
    SqliteManagerApplyJournal journal(
        directory.path() / "apply-number-exact.sqlite3", CellId("cell-1"));
    EXPECT_TRUE(journal.EnsureIntent(Intent(9007199254740991ULL)).inserted);
  }
  {
    SqliteManagerApplyJournal journal(
        directory.path() / "apply-number-excessive.sqlite3", CellId("cell-1"));
    EXPECT_THROW(journal.EnsureIntent(Intent(9007199254740992ULL)),
                 std::invalid_argument);
  }

  auto excessive_generation = Intent();
  excessive_generation.apply_generation = ApplyGeneration(
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) +
      1U);
  {
    SqliteManagerApplyJournal journal(
        directory.path() / "generation-excessive.sqlite3", CellId("cell-1"));
    EXPECT_THROW(journal.EnsureIntent(excessive_generation),
                 std::invalid_argument);
  }
  auto maximum_scene_revision = Intent();
  maximum_scene_revision.expected_active_projection_revision.scene_revision
      .revision_id =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  {
    SqliteManagerApplyJournal journal(
        directory.path() / "scene-revision-exact.sqlite3", CellId("cell-1"));
    EXPECT_TRUE(journal.EnsureIntent(maximum_scene_revision).inserted);
  }
  auto excessive_scene_revision = Intent();
  excessive_scene_revision.expected_active_projection_revision.scene_revision
      .revision_id =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U;
  {
    SqliteManagerApplyJournal journal(directory.path() /
                                          "scene-revision-excessive.sqlite3",
                                      CellId("cell-1"));
    EXPECT_THROW(journal.EnsureIntent(excessive_scene_revision),
                 std::invalid_argument);
  }
}

TEST(ManagerApplyJournal,
     SceneInitializationPurposeIsDurableAndChangesIntentDigest) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "ordinary-digest.sqlite3";
  const auto intent = Intent();
  auto initializing = intent;
  initializing.scene_initialization = ManagerSceneInitialization::kInitialize;
  const auto original_digest = ComputeManagerApplyIntentDigest(intent);
  EXPECT_NE(ComputeManagerApplyIntentDigest(initializing), original_digest);
  EXPECT_EQ(ComputeManagerApplyIntentDigest(intent), original_digest);
  {
    SqliteManagerApplyJournal journal(path, intent.cell_id);
    const auto accepted = journal.EnsureIntent(intent);
    EXPECT_TRUE(accepted.inserted);
    EXPECT_EQ(accepted.record.intent_digest, original_digest);
    EXPECT_FALSE(journal.EnsureIntent(intent).inserted);
    EXPECT_THROW(journal.EnsureIntent(initializing),
                 ManagerApplyJournalConflictError);
  }
  SqliteManagerApplyJournal reopened(path, intent.cell_id);
  const auto stored = reopened.ReadIntent(intent.apply_id, intent.apply_generation);
  ASSERT_TRUE(stored);
  EXPECT_EQ(stored->intent, intent);
  EXPECT_EQ(stored->intent_digest, original_digest);
  EXPECT_EQ(reopened.VerifyIntegrity().apply_intent_count, 1);
}

TEST(ManagerApplyJournalIntegrity,
     IntentDigestIsSensitiveToEveryPersistedField) {
  TemporaryDirectory directory;
  const auto base = Intent();
  std::vector<ManagerApplyIntentDTO> variants{base};
  const auto add = [&](const auto &mutate) {
    auto value = base;
    mutate(value);
    variants.push_back(std::move(value));
  };
  add([](auto &value) { value.request_context.request_key = Key(2U); });
  add([](auto &value) {
    value.request_context.source_label = "another-source";
  });
  add([](auto &value) { value.apply_id = ApplyId(2U); });
  add([](auto &value) { value.apply_generation = ApplyGeneration(2U); });
  add([](auto &value) { value.cell_id = CellId("cell-2"); });
  add([](auto &value) {
    value.expected_active_projection_revision.retained_bundle_id =
        RetainedBundleId("predecessor-bundle-2");
  });
  add([](auto &value) {
    value.expected_active_projection_revision.graph_revision =
        GraphRevision("predecessor-graph-2");
  });
  add([](auto &value) {
    value.expected_active_projection_revision.scene_revision.scene_id =
        SceneId(std::string(kSceneIdTwo));
  });
  add([](auto &value) {
    value.expected_active_projection_revision.scene_revision.revision_id = 8U;
  });
  add([](auto &value) {
    value.expected_active_projection_revision.scene_revision.content_hash =
        ContentDigest(std::string(kDigestTwo));
  });
  add([](auto &value) {
    value.candidate_retained_bundle_id = RetainedBundleId("candidate-bundle-2");
  });
  add([](auto &value) {
    value.candidate_graph_revision = GraphRevision("candidate-graph-2");
  });
  add([](auto &value) {
    value.prepared_activation.captured_input_digest =
        ContentDigest(std::string(kDigestTwo));
  });
  add([](auto &value) {
    value.prepared_activation.deployment_revision =
        core::DeploymentRevision(std::string(kDigestTwo));
  });
  add([](auto &value) {
    value.prepared_activation.program_binding_id =
        core::ProgramBindingId(std::string(kDigestThree));
  });
  // A non-executable Program outcome is its own durable identity.
  add([](auto &value) {
    value.prepared_activation.program_binding_id = std::nullopt;
  });
  add([](auto &value) {
    value.prepared_activation.prepared_activation_id =
        ContentDigest(std::string(kDigestTwo));
  });

  std::set<std::string> digests;
  for (std::size_t index = 0U; index < variants.size(); ++index) {
    const auto &intent = variants[index];
    SqliteManagerApplyJournal journal(
        directory.path() / ("digest-" + std::to_string(index) + ".sqlite3"),
        intent.cell_id);
    if (intent.apply_generation.value() == 2U) {
      EXPECT_TRUE(journal
                      .EnsureIntent(Intent(intent.apply_id.value(), 1U, 99U))
                      .inserted);
    }
    const auto result = journal.EnsureIntent(intent);
    ASSERT_TRUE(result.inserted);
    EXPECT_TRUE(digests.insert(result.record.intent_digest.value()).second);
  }
  EXPECT_EQ(digests.size(), variants.size());
}

TEST(ManagerApplyJournal,
     PersistsANonExecutableProgramIntentWithoutABindingAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  auto intent = Intent();
  intent.prepared_activation.program_binding_id = std::nullopt;
  ASSERT_TRUE(intent.valid());
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto inserted = journal.EnsureIntent(intent);
    EXPECT_TRUE(inserted.inserted);
    EXPECT_EQ(inserted.record.intent, intent);
    // The same Apply with a bound Program is a different, conflicting intent.
    EXPECT_THROW(static_cast<void>(journal.EnsureIntent(Intent())),
                 ManagerApplyJournalConflictError);
  }
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto read = reopened.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(read.has_value());
  EXPECT_FALSE(read->intent.prepared_activation.program_binding_id.has_value());
  EXPECT_EQ(read->intent, intent);
}

TEST(ManagerApplyJournal, PersistsExactIntentAndReplaysAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  const auto intent = Intent();
  ContentDigest digest("unset");
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto inserted = journal.EnsureIntent(intent);
    EXPECT_TRUE(inserted.inserted);
    EXPECT_EQ(inserted.record.intent, intent);
    EXPECT_TRUE(inserted.record.intent_digest.value().starts_with("sha256:"));
    digest = inserted.record.intent_digest;

    const auto replay = journal.EnsureIntent(intent);
    EXPECT_FALSE(replay.inserted);
    EXPECT_EQ(replay.record, inserted.record);
    ASSERT_TRUE(journal.ReadIntent(ApplyId(1U), ApplyGeneration(1U))
                    .has_value());
    EXPECT_EQ(journal
                  .ReadRequest(Key(1U))
                  ->intent,
              intent);
    EXPECT_EQ(journal.ReadApplyGenerationHighWater(ApplyId(1U)),
              ApplyGeneration(1U));
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto record =
      reopened.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->intent, intent);
  EXPECT_EQ(record->intent_digest, digest);
  const auto report = reopened.VerifyIntegrity();
  EXPECT_EQ(report.cell_id, CellId("cell-1"));
  EXPECT_EQ(report.apply_intent_count, 1);
  EXPECT_EQ(report.distinct_apply_id_count, 1);
  EXPECT_EQ(report.distinct_request_identity_count, 1);
}

TEST(ManagerApplyJournal, PersistsExactParentAuthoringClaimAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "parent-claim-apply.sqlite3";
  const auto intent = ParentClaimIntent();
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto inserted = journal.EnsureIntent(intent);
    ASSERT_TRUE(inserted.inserted);
    EXPECT_EQ(inserted.record.intent, intent);
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto record =
      reopened.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->intent, intent);
  EXPECT_EQ(reopened.VerifyIntegrity().apply_intent_count, 1);
}

// The stored claim is the binary cell-admission packet, not text: an Apply
// whose claim packet is not valid UTF-8 is accepted, and its digest binds the
// exact claim bytes.
TEST(ManagerApplyJournal, AcceptsAParentAuthoringClaimWhosePacketIsNotUtf8) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "binary-claim-apply.sqlite3";
  auto intent = ParentClaimIntent();
  intent.parent_authoring_claim->accepted_at_ns =
      std::numeric_limits<std::int64_t>::max();
  const auto packet = detail::EncodeKernelCellAdmissionRpcResponse(
      "cell_admission_acquire", *intent.parent_authoring_claim);
  // 0xFF never occurs in UTF-8.
  ASSERT_NE(packet.find('\xFF'), std::string::npos);

  ContentDigest digest("unset");
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto inserted = journal.EnsureIntent(intent);
    ASSERT_TRUE(inserted.inserted);
    EXPECT_EQ(inserted.record.intent, intent);
    digest = inserted.record.intent_digest;
    EXPECT_EQ(digest, ComputeManagerApplyIntentDigest(intent));

    auto other = intent;
    other.parent_authoring_claim->accepted_at_ns -= 1;
    EXPECT_NE(ComputeManagerApplyIntentDigest(other), digest);
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto record = reopened.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->intent, intent);
  EXPECT_EQ(record->intent_digest, digest);
  EXPECT_EQ(reopened.VerifyIntegrity().apply_intent_count, 1);
}

TEST(ManagerApplyJournal,
     ReadsOneTransactionallyConsistentStatusForEveryDurableIntent) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  EXPECT_TRUE(journal.ReadStatusInventory().empty());

  const auto intent = journal.EnsureIntent(Intent()).record;
  const auto scope =
      journal.EnsureAffectedScope(intent.intent_digest, AffectedScope()).record;
  const auto records = journal.ReadStatusInventory();
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(records[0].intent, intent);
  ASSERT_TRUE(records[0].affected_scope.has_value());
  EXPECT_EQ(records[0].affected_scope->affected_scope_digest,
            scope.affected_scope_digest);
  EXPECT_FALSE(records[0].fence_attempt.has_value());
  EXPECT_FALSE(records[0].fence_acceptance.has_value());
  EXPECT_FALSE(records[0].runtime_convergence_intent.has_value());
  EXPECT_FALSE(records[0].latest_runtime_staged_ready.has_value());
  EXPECT_FALSE(records[0].private_materialization.has_value());
  EXPECT_FALSE(records[0].publication_receipt.has_value());
  EXPECT_FALSE(records[0].fence_release_intent.has_value());
  EXPECT_FALSE(records[0].fence_released.has_value());
  EXPECT_FALSE(records[0].terminal_outcome.has_value());
}

TEST(ManagerApplyJournal, CommittedChildWriteSurvivesProcessExit) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  { SqliteManagerApplyJournal initialized(path, CellId("cell-1")); }
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    try {
      SqliteManagerApplyJournal journal(path, CellId("cell-1"));
      static_cast<void>(journal.EnsureIntent(Intent()));
      // Records are written afterwards; Close drains them to the file.
      journal.Close();
      _exit(0);
    } catch (...) {
      _exit(71);
    }
  }
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto durable =
      reopened.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(durable.has_value());
  EXPECT_EQ(durable->intent, Intent());
}

TEST(ManagerApplyJournal, UncommittedChildWriteDisappearsOnRecovery) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  { SqliteManagerApplyJournal initialized(path, CellId("cell-1")); }
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    sqlite3 *database = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &database,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
      _exit(72);
    }
    const std::string sql =
        "BEGIN IMMEDIATE;"
        "INSERT INTO manager_apply_intents ("
        "apply_id,apply_generation,request_key,"
        "source_label,predecessor_retained_bundle_id,"
        "predecessor_graph_revision,predecessor_scene_id,"
        "predecessor_scene_revision_id,predecessor_scene_content_hash,"
        "candidate_retained_bundle_id,candidate_graph_revision,"
        "captured_input_digest,deployment_revision,"
        "program_binding_id,prepared_activation_id,"
        "prepared_activation_receipt_json,"
        "expected_admission_generation,parent_authoring_claim,scene_"
        "initialization,intent_digest,accepted_sequence"
        ") VALUES ("
        "99,1,X'" +
        core::RequestKeyText(Key(99U)) +
        "',"
        "'child','predecessor-bundle','predecessor-graph','" +
        std::string(kSceneIdOne) +
        "',"
        "7,'" +
        std::string(kDigestOne) +
        "','candidate-bundle','candidate-graph',"
        "'sha256:14141414141414141414141414141414141414141414141414141414"
        "14141414',"
        "'sha256:15151515151515151515151515151515151515151515151515151515"
        "15151515','sha256:"
        "17171717171717171717171717171717171717171717171717171717"
        "17171717',"
        "'sha256:16161616161616161616161616161616161616161616161616161616"
        "16161616','{\"schema_version\":\"test.prepared_activation_receipt."
        "v1\"}',"
        "7,NULL,'preserve','sha256:"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',999"
        ");";
    if (sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr) !=
        SQLITE_OK) {
      sqlite3_close(database);
      _exit(73);
    }
    _exit(0);
  }
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_FALSE(
      reopened.ReadIntent(ApplyId(99U), ApplyGeneration(1U))
          .has_value());
  EXPECT_EQ(reopened.VerifyIntegrity().apply_intent_count, 0);
}

TEST(ManagerApplyJournal, RequiresContiguousGenerationPerApplyIdentity) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));

  EXPECT_THROW(
      journal.EnsureIntent(Intent(1U, 2U, 2U)),
      ManagerApplyJournalConflictError);
  EXPECT_TRUE(journal.EnsureIntent(Intent()).inserted);
  EXPECT_TRUE(journal
                  .EnsureIntent(Intent(1U, 2U, 2U, "candidate-bundle-2"))
                  .inserted);
  EXPECT_EQ(journal.ReadApplyGenerationHighWater(ApplyId(1U)),
            ApplyGeneration(2U));
  EXPECT_THROW(
      journal.EnsureIntent(Intent(1U, 4U, 4U)),
      ManagerApplyJournalConflictError);

  EXPECT_TRUE(journal
                  .EnsureIntent(Intent(2U, 1U, 3U, "candidate-bundle-3"))
                  .inserted);
  const auto report = journal.VerifyIntegrity();
  EXPECT_EQ(report.apply_intent_count, 3);
  EXPECT_EQ(report.distinct_apply_id_count, 2);
}

TEST(ManagerApplyJournal, PublicRequestIdentityCannotNameAnotherIntent) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  EXPECT_TRUE(journal.EnsureIntent(Intent()).inserted);

  EXPECT_THROW(
      journal.EnsureIntent(Intent(2U, 1U, 1U, "candidate-bundle-2")),
      ManagerApplyJournalConflictError);
  EXPECT_FALSE(
      journal.ReadIntent(ApplyId(2U), ApplyGeneration(1U)).has_value());
}

TEST(ManagerApplyJournal, ApplyIdentityCannotAcquireConflictingPayload) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  EXPECT_TRUE(journal.EnsureIntent(Intent()).inserted);

  auto conflicting = Intent();
  conflicting.candidate_retained_bundle_id =
      RetainedBundleId("different-candidate");
  EXPECT_THROW(journal.EnsureIntent(conflicting),
               ManagerApplyJournalConflictError);
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count, 1);
}

TEST(ManagerApplyJournal, RejectsForeignCellAndMalformedPersistedValues) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  SqliteManagerApplyJournal journal(path, CellId("cell-1"));

  auto foreign = Intent();
  foreign.cell_id = CellId("cell-2");
  EXPECT_THROW(journal.EnsureIntent(foreign), ManagerApplyJournalConflictError);

  auto malformed = Intent();
  malformed.expected_active_projection_revision.scene_revision.content_hash =
      ContentDigest("not-a-digest");
  EXPECT_THROW(journal.EnsureIntent(malformed), std::invalid_argument);
  journal.Close();
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-2")),
               ManagerApplyJournalConflictError);
}

TEST(ManagerApplyJournal, ExactConcurrentDuplicateHasOneDurableEffect) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  // One owner per file; its two callers race on the same journal.
  SqliteManagerApplyJournal first(path, CellId("cell-1"));
  const auto intent = Intent();
  std::barrier start(2);
  auto write = [&](SqliteManagerApplyJournal &journal) {
    start.arrive_and_wait();
    return journal.EnsureIntent(intent);
  };
  auto first_result = std::async(std::launch::async, write, std::ref(first));
  auto second_result = std::async(std::launch::async, write, std::ref(first));
  const auto one = first_result.get();
  const auto two = second_result.get();
  EXPECT_NE(one.inserted, two.inserted);
  EXPECT_EQ(one.record, two.record);
  EXPECT_EQ(first.VerifyIntegrity().apply_intent_count, 1);
}

TEST(ManagerApplyJournal, ConcurrentFirstOpenConvergesOneExactSchema) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  std::promise<void> start_promise;
  const auto start = start_promise.get_future().share();
  std::barrier open_together(2);
  const auto open = [&, start](const bool explicit_close) {
    start.get();
    open_together.arrive_and_wait();
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto report = journal.VerifyIntegrity();
    if (explicit_close) {
      journal.Close();
    }
    return report;
  };
  auto first = std::async(std::launch::async, open, true);
  std::future<ManagerApplyJournalIntegrityReport> second;
  try {
    second = std::async(std::launch::async, open, false);
  } catch (...) {
    const auto launch_error = std::current_exception();
    start_promise.set_exception(launch_error);
    try {
      static_cast<void>(first.get());
    } catch (...) {
    }
    std::rethrow_exception(launch_error);
  }
  start_promise.set_value();
  EXPECT_EQ(first.get().apply_intent_count, 0);
  EXPECT_EQ(second.get().apply_intent_count, 0);
  ExpectNoSqliteSidecars(path);

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(reopened.VerifyIntegrity().apply_intent_count, 0);
}

TEST(ManagerApplyJournal, ConcurrentConflictsDoNotCreateMixedIntent) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  // One owner per file; its two callers race on the same journal.
  SqliteManagerApplyJournal first(path, CellId("cell-1"));
  auto &second = first;
  auto one = Intent();
  auto two = Intent();
  two.candidate_retained_bundle_id = RetainedBundleId("candidate-bundle-2");
  std::barrier start(2);
  auto write = [&](SqliteManagerApplyJournal &journal,
                   const ManagerApplyIntentDTO &intent) {
    start.arrive_and_wait();
    try {
      return std::optional<ManagerApplyIntentDTO>(
          journal.EnsureIntent(intent).record.intent);
    } catch (const ManagerApplyJournalConflictError &) {
      return std::optional<ManagerApplyIntentDTO>{};
    }
  };
  auto first_result =
      std::async(std::launch::async, write, std::ref(first), std::cref(one));
  auto second_result =
      std::async(std::launch::async, write, std::ref(second), std::cref(two));
  const auto stored_one = first_result.get();
  const auto stored_two = second_result.get();
  EXPECT_NE(stored_one.has_value(), stored_two.has_value());
  const auto durable =
      first.ReadIntent(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(durable.has_value());
  EXPECT_TRUE(durable->intent == one || durable->intent == two);
  EXPECT_EQ(first.VerifyIntegrity().apply_intent_count, 1);
}

TEST(ManagerApplyJournal, DetectsPayloadTamperingWithRestoredSchemaShape) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    EXPECT_TRUE(journal.EnsureIntent(Intent()).inserted);
  }
  ExecSql(path,
          "DROP TRIGGER manager_apply_intents_no_update;"
          "UPDATE manager_apply_intents "
          "SET predecessor_scene_content_hash='" +
              std::string(kDigestTwo) +
              "';"
              "CREATE TRIGGER manager_apply_intents_no_update "
              "BEFORE UPDATE ON manager_apply_intents "
              "BEGIN "
              "SELECT RAISE(ABORT, 'manager_apply_intents is immutable'); "
              "END;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyJournal, DetectsUnexpectedSchemaObjects) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  { SqliteManagerApplyJournal journal(path, CellId("cell-1")); }
  ExecSql(path, "CREATE TABLE unexpected(value TEXT) STRICT;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyJournalIntegrity, DetectsRawGenerationDeletionOnReopen) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    EXPECT_TRUE(journal.EnsureIntent(Intent()).inserted);
    EXPECT_TRUE(journal
                    .EnsureIntent(Intent(1U, 2U, 2U, "candidate-bundle-2"))
                    .inserted);
  }
  ExecSql(path, "DELETE FROM manager_apply_intents "
                "WHERE apply_id=1 AND apply_generation=1;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyJournalIntegrity,
     RejectsOversizedPreexistingDatabaseBeforeOpeningIt) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "oversized.sqlite3";
  {
    std::ofstream stream(path);
    ASSERT_TRUE(stream);
  }
  std::filesystem::resize_file(
      path, static_cast<std::uintmax_t>(
                kMaximumManagerApplyJournalDatabasePageImageBytes) +
                1U);
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalLimitError);
}

TEST(ManagerApplyJournal, RejectsSymlinkAndClosedUse) {
  TemporaryDirectory directory;
  const auto real = directory.path() / "real.sqlite3";
  const auto link = directory.path() / "link.sqlite3";
  {
    SqliteManagerApplyJournal journal(real, CellId("cell-1"));
    journal.Close();
    EXPECT_THROW(journal.EnsureIntent(Intent()),
                 ManagerApplyJournalClosedError);
    EXPECT_THROW(journal.VerifyIntegrity(), ManagerApplyJournalClosedError);
  }
  std::filesystem::create_symlink(real, link);
  EXPECT_THROW(SqliteManagerApplyJournal(link, CellId("cell-1")),
               std::invalid_argument);
}

TEST(ManagerApplyJournal, IntentInventoryIsExhaustionBounded) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  std::optional<PersistedManagerApplyIntent> first_record;
  for (std::size_t index = 0U; index < kMaximumManagerApplyIntents; ++index) {
    const auto number = static_cast<std::uint64_t>(index) + 1U;
    const auto result = journal.EnsureIntent(
        Intent(number, 1U, number, "candidate-" + std::to_string(index)));
    EXPECT_TRUE(result.inserted);
    if (index == 0U) {
      first_record = result.record;
    }
  }
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count,
            static_cast<std::int64_t>(kMaximumManagerApplyIntents));
  EXPECT_THROW(
      journal.EnsureIntent(Intent(kMaximumManagerApplyIntents + 1U, 1U,
                                  kMaximumManagerApplyIntents + 1U,
                                  "candidate-overflow")),
      ManagerApplyJournalLimitError);
  ASSERT_TRUE(first_record.has_value());
  const auto replay = journal.EnsureIntent(Intent(1U, 1U, 1U, "candidate-0"));
  EXPECT_FALSE(replay.inserted);
  EXPECT_EQ(replay.record, *first_record);
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count,
            static_cast<std::int64_t>(kMaximumManagerApplyIntents));
}

// One complete successful Apply whose fence and publication identities are
// unique to `index`. Returns its fence-release request for reuse.
core::ConfigurationFenceReleaseDTO EnsureSucceededApply(SqliteManagerApplyJournal &journal,
                                                  const std::uint64_t apply_id,
                                                  const std::size_t index) {
  const ApplyId id(apply_id);
  const ApplyGeneration generation(1U);
  const auto intent =
      journal.EnsureIntent(Intent(apply_id, 1U, apply_id)).record;
  auto fence_intent = FenceIntent();
  fence_intent.owner_request_context = intent.intent.request_context;
  fence_intent.owner_transaction = {id, generation};
  const auto attempt =
      EnsureAttempt(journal, intent.intent_digest, fence_intent).record;
  auto accepted = AcceptedFence();
  accepted.configuration_fence_id = ConfigurationFenceId("fence-" + std::to_string(index));
  const auto acceptance = journal.EnsureFenceAcceptance(
      id, generation, attempt.fence_attempt_digest, accepted).record;
  auto runtime = RuntimeIntent(acceptance.acceptance_digest, true);
  runtime.apply_id = id;
  const auto runtime_record =
      journal.EnsureRuntimeConvergenceIntent(intent.intent_digest, runtime).record;
  auto staged = RuntimeStagedReady(
      runtime_record.runtime_convergence_intent_digest, 1U, true);
  staged.apply_id = id;
  static_cast<void>(journal.EnsureRuntimeStagedReady(staged));
  auto materialization_value = PrivateMaterialization();
  materialization_value.apply_id = id;
  const auto materialization =
      journal.EnsurePrivateMaterialization(materialization_value).record;
  auto publication_value = PublicationReceipt(materialization);
  publication_value.publication_receipt.request.expected_previous_publication_generation =
      ActiveBundlePublicationGeneration(999U + index);
  publication_value.publication_receipt.publication_generation =
      ActiveBundlePublicationGeneration(1000U + index);
  const auto publication =
      journal.EnsurePublicationReceipt(publication_value).record;
  const SelectedBundleTransitionRecords records{materialization, publication};
  auto release = FenceReleaseIntent(records, acceptance);
  release.release_request.reconciliation_evidence.owner_transaction = {id, generation};
  release.release_request.reconciliation_evidence.execution_host_epoch
      .publication_generation = ActiveBundlePublicationGeneration(1000U + index);
  const auto release_intent = journal.EnsureFenceReleaseIntent(release).record;
  const auto released =
      journal.EnsureFenceReleased(FenceReleased(release_intent)).record;
  static_cast<void>(
      journal.EnsureTerminalOutcome(TerminalOutcome(records, released)));
  return release.release_request;
}

// A failure proven before effect at acceptance: no claim or fence remains.
void EnsureRefusedApply(SqliteManagerApplyJournal &journal,
                        const std::uint64_t apply_id) {
  const auto intent =
      journal.EnsureIntent(Intent(apply_id, 1U, apply_id)).record;
  static_cast<void>(journal.EnsureTerminalOutcome({
      ApplyId(apply_id), ApplyGeneration(1U), std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, ManagerApplyTerminalOutcomeState::kFailed,
      Failure(intent.intent_digest,
              ManagerApplyPhase::kAccepted,
              "apply_admission_failed",
              ManagerApplyEffectDisposition::kKnown,
              "admission_refused",
              "component_manager",
              std::nullopt,
              ManagerApplyEffectBoundary::kBeforeEffect),
  }));
}

TEST(ManagerApplyJournal, FullInventoryEvictsOnlyAppliesNoOwnerStillNeeds) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  // Apply numbers: 1 is held, 2 is in flight, 100 + index is apply-index.
  const auto number = [](const std::size_t index) {
    return static_cast<std::uint64_t>(100U + index);
  };
  // An unknown-effect failure that still holds its accepted fence.
  const ApplyId held(1U);
  const auto held_intent = journal.EnsureIntent(Intent(1U, 1U, 1U)).record;
  auto held_fence = FenceIntent();
  held_fence.owner_request_context = held_intent.intent.request_context;
  held_fence.owner_transaction = {held, ApplyGeneration(1U)};
  const auto held_attempt =
      EnsureAttempt(journal, held_intent.intent_digest, held_fence).record;
  auto held_accepted = AcceptedFence();
  held_accepted.configuration_fence_id = ConfigurationFenceId("fence-held");
  const auto held_acceptance =
      journal.EnsureFenceAcceptance(held, ApplyGeneration(1U),
                                    held_attempt.fence_attempt_digest, held_accepted)
          .record;
  static_cast<void>(journal.EnsureTerminalOutcome({
      held, ApplyGeneration(1U), std::nullopt, std::nullopt, std::nullopt,
      std::nullopt, ManagerApplyTerminalOutcomeState::kUnknownEffect,
      Failure(held_intent.intent_digest,
              ManagerApplyPhase::kFenceAccepted,
              "runtime_initialization_failed",
              ManagerApplyEffectDisposition::kUnknown,
              "typed_cause_code",
              "component_manager",
              std::nullopt,
              ManagerApplyEffectBoundary::kUnknown),
  }));
  ASSERT_TRUE(FailedApplyNewReleaseEligible(
      *journal.ReadStatus(held, ApplyGeneration(1U))));

  // 300+ sequential terminal, released Applies: every tenth succeeds.
  std::optional<core::ConfigurationFenceReleaseDTO> donor_release;
  std::size_t successes = 0U;
  for (std::size_t index = 0U; index < 320U; ++index) {
    const auto apply_id = number(index);
    if (index % 10U == 0U)
      donor_release = EnsureSucceededApply(journal, apply_id, ++successes);
    else
      EnsureRefusedApply(journal, apply_id);
    ASSERT_TRUE(journal.ReadStatus(held, ApplyGeneration(1U))) << index;
    if (index % 10U != 9U)
      continue;
    const auto report = journal.VerifyIntegrity();
    ASSERT_LE(report.apply_intent_count,
              static_cast<std::int64_t>(kMaximumManagerApplyIntents)) << index;
    ASSERT_LE(report.terminal_outcome_count, report.apply_intent_count);
    ASSERT_LE(report.publication_receipt_count,
              static_cast<std::int64_t>(kMaximumManagerApplyPublicationReceipts));
    ASSERT_TRUE(journal.ReadStatus(ApplyId(apply_id), ApplyGeneration(1U)));
  }
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count,
            static_cast<std::int64_t>(kMaximumManagerApplyIntents));
  EXPECT_FALSE(journal.ReadStatus(ApplyId(number(0U)), ApplyGeneration(1U)));
  // The newest success (apply-310) is retained although older than the rest.
  EXPECT_TRUE(journal.ReadStatus(ApplyId(number(310U)), ApplyGeneration(1U)));

  // An in-flight Apply is never evicted.
  static_cast<void>(journal.EnsureIntent(Intent(2U, 1U, 2U)));
  for (std::size_t index = 320U; index < 600U; ++index) {
    EnsureRefusedApply(journal, number(index));
    ASSERT_TRUE(journal.ReadStatus(ApplyId(2U), ApplyGeneration(1U)));
    ASSERT_TRUE(journal.ReadStatus(held, ApplyGeneration(1U)));
  }
  EXPECT_TRUE(journal.ReadStatus(ApplyId(number(310U)), ApplyGeneration(1U)));

  // Once its fence and claim are released the held Apply is the oldest
  // evictable one.
  ASSERT_TRUE(donor_release.has_value());
  auto release = *donor_release;
  auto &evidence = release.reconciliation_evidence;
  evidence.owner_transaction = {held, ApplyGeneration(1U)};
  evidence.configuration_fence_id = held_acceptance.accepted_fence.configuration_fence_id;
  evidence.configuration_fence_generation =
      held_acceptance.accepted_fence.configuration_fence_generation;
  const auto &predecessor = held_intent.intent.expected_active_projection_revision;
  evidence.active_projection_revision.retained_bundle_id = predecessor.retained_bundle_id;
  evidence.active_projection_revision.graph_revision = predecessor.graph_revision;
  evidence.active_graph_revision = predecessor.graph_revision;
  evidence.active_projection_revision.scene_revision.scene_id =
      predecessor.scene_revision.scene_id;
  journal.BeginFailedApplyRelease(held, ApplyGeneration(1U),
                                  Key(9001U), "test", release);
  EnsureRefusedApply(journal, number(600U));
  EXPECT_TRUE(journal.ReadStatus(held, ApplyGeneration(1U)));
  journal.CompleteFailedApplyRelease(
      held, ApplyGeneration(1U),
      core::ConfigurationFenceReleasedDTO{
          release, release.reconciliation_evidence.execution_host_epoch,
          987654321LL, core::RequestReplayStatusDTO::kAcceptedNew,
          ContentDigest(std::string(kDigestTwo))});
  EnsureRefusedApply(journal, number(601U));
  EXPECT_TRUE(journal.ReadStatus(held, ApplyGeneration(1U)));
  journal.CompleteFailedApplyAcknowledgement(held, ApplyGeneration(1U));
  EnsureRefusedApply(journal, number(602U));
  EXPECT_FALSE(journal.ReadStatus(held, ApplyGeneration(1U)));
  EXPECT_FALSE(journal.ReadRequest(Key(1U)));
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count,
            static_cast<std::int64_t>(kMaximumManagerApplyIntents));
}

// The file bytes the held records may take on the default 4096-byte pages.
std::uint64_t FileByteBudget() {
  return static_cast<std::uint64_t>(
      kMaximumManagerApplyJournalDatabasePageImageBytes -
      kManagerApplyJournalReservedFileBytes);
}

// An intent with the largest prepared receipt.
ManagerApplyIntentDTO LargeIntent(const std::uint64_t apply_id) {
  auto intent = Intent(apply_id, 1U, apply_id);
  intent.prepared_activation.canonical_receipt_json =
      std::string(kMaximumManagerApplyPreparedReceiptBytes, 'r');
  return intent;
}

// The largest fence scope, written as the Apply's affected scope and attempt.
void EnsureLargeAttempt(SqliteManagerApplyJournal &journal,
                        const PersistedManagerApplyIntent &intent) {
  auto fence_intent = MaximumFenceIntent();
  fence_intent.owner_request_context = intent.intent.request_context;
  fence_intent.owner_transaction = {intent.intent.apply_id, ApplyGeneration(1U)};
  static_cast<void>(EnsureAttempt(journal, intent.intent_digest, fence_intent));
}

// A failure known at acceptance that accepted no fence: deletable once a
// later Apply exists.
void EnsureKnownFailure(SqliteManagerApplyJournal &journal,
                        const PersistedManagerApplyIntent &intent) {
  static_cast<void>(journal.EnsureTerminalOutcome({
      intent.intent.apply_id, ApplyGeneration(1U), std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, ManagerApplyTerminalOutcomeState::kFailed,
      Failure(intent.intent_digest,
              ManagerApplyPhase::kAccepted,
              "apply_admission_failed",
              ManagerApplyEffectDisposition::kKnown,
              "admission_refused",
              "component_manager",
              std::nullopt,
              ManagerApplyEffectBoundary::kBeforeEffect),
  }));
}

void EnsureLargeRefusedApply(SqliteManagerApplyJournal &journal,
                             const std::uint64_t apply_id) {
  const auto intent = journal.EnsureIntent(LargeIntent(apply_id)).record;
  EnsureLargeAttempt(journal, intent);
  EnsureKnownFailure(journal,
                     intent);
}

TEST(ManagerApplyJournal, FileByteLimitDeletesWhatTheCountRuleWouldDelete) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "file-bytes.sqlite3";
  // The test posts about one file budget of bytes in two seconds: a queue
  // that holds all of it, so a slow disk cannot drop records (OD-185 drops
  // over the bound by design, which is not what this test is about).
  persistence::SqliteRecordWriter writer({4096U, 1024U * 1024U * 1024U});
  std::uint64_t file_bytes = 0U;
  std::uint64_t oldest = 100U;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"), &writer);
    // Still needed: an Apply in flight and the newest success.
    static_cast<void>(journal.EnsureIntent(Intent(1U, 1U, 1U)));
    static_cast<void>(EnsureSucceededApply(journal, 2U, 1U));
    for (std::uint64_t apply_id = 100U; apply_id < 400U; ++apply_id) {
      EnsureLargeRefusedApply(journal, apply_id);
      ASSERT_LE(journal.record_file_bytes(), FileByteBudget()) << apply_id;
      while (!journal.ReadStatus(ApplyId(oldest), ApplyGeneration(1U))) {
        ++oldest;
      }
      // The oldest that no owner needs went first, as the count rule takes
      // them: the rest is the needed two and an unbroken run of the newest.
      const auto report = journal.VerifyIntegrity();
      ASSERT_EQ(report.apply_intent_count,
                static_cast<std::int64_t>(2U + apply_id + 1U - oldest))
          << apply_id;
      ASSERT_LT(report.apply_intent_count,
                static_cast<std::int64_t>(kMaximumManagerApplyIntents));
      ASSERT_TRUE(journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U)));
      ASSERT_TRUE(journal.ReadStatus(ApplyId(2U), ApplyGeneration(1U)));
    }
    EXPECT_GT(oldest, 100U);
    EXPECT_FALSE(journal.ReadRequest(Key(100U)));
    file_bytes = journal.record_file_bytes();
    writer.DrainAndStop();
    journal.Close();
  }
  // Every record reached the file: it never met its page limit.
  EXPECT_EQ(writer.records_not_written(), 0U);
  EXPECT_EQ(writer.records_dropped(), 0U);
  EXPECT_EQ(QueryInteger(path, "SELECT records_lost FROM apply_journal_metadata"),
            0);
  EXPECT_LE(QueryInteger(path, "PRAGMA page_count") * 4096,
            kMaximumManagerApplyJournalDatabasePageImageBytes);
  // Reopening rebuilds the same total from the file.
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(reopened.record_file_bytes(), file_bytes);
  EXPECT_TRUE(reopened.ReadStatus(ApplyId(oldest), ApplyGeneration(1U)));
  EXPECT_FALSE(reopened.ReadStatus(ApplyId(oldest - 1U), ApplyGeneration(1U)));
}

TEST(ManagerApplyJournal, AnApplyGrowingPastTheFileByteLimitDeletesOlderApplies) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "growing.sqlite3",
                                    CellId("cell-1"));
  const auto room = [&] { return FileByteBudget() - journal.record_file_bytes(); };
  // The sizes, measured: a small intent, a large scope and attempt, a large
  // Apply, and a large intent with its failure.
  auto before = journal.record_file_bytes();
  const auto small = journal.EnsureIntent(Intent(1U, 1U, 1U)).record;
  const auto small_intent = journal.record_file_bytes() - before;
  EnsureKnownFailure(journal,
                     small);
  before = journal.record_file_bytes();
  const auto large = journal.EnsureIntent(LargeIntent(2U)).record;
  const auto attempt_before = journal.record_file_bytes();
  EnsureLargeAttempt(journal, large);
  const auto growth = journal.record_file_bytes() - attempt_before;
  EnsureKnownFailure(journal,
                     large);
  const auto large_apply = journal.record_file_bytes() - before;
  before = journal.record_file_bytes();
  EnsureKnownFailure(journal,
                     journal.EnsureIntent(LargeIntent(3U)).record);
  const auto medium_apply = journal.record_file_bytes() - before;
  constexpr std::uint64_t kMargin = 4096U;
  ASSERT_GT(growth, medium_apply + 2U * kMargin);

  // Fill until the next small intent fits and its scope and attempt do not.
  std::uint64_t next = 4U;
  while (room() >= large_apply + small_intent + growth) {
    EnsureLargeRefusedApply(journal, next++);
  }
  while (room() >= small_intent + growth - kMargin) {
    EnsureKnownFailure(journal,
                       journal.EnsureIntent(LargeIntent(next++)).record);
  }
  const auto retained = journal.VerifyIntegrity().apply_intent_count;
  ASSERT_LT(retained, static_cast<std::int64_t>(kMaximumManagerApplyIntents) - 1);
  ASSERT_TRUE(journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U)));

  // The intent fits: nothing is deleted.
  const auto growing = journal.EnsureIntent(Intent(next, 1U, next)).record;
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count, retained + 1);
  EXPECT_TRUE(journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U)));
  // Its child rows do not: the oldest Applies give way, it and the newest
  // older one stay.
  EnsureLargeAttempt(journal, growing);
  EXPECT_LE(journal.record_file_bytes(), FileByteBudget());
  EXPECT_FALSE(journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U)));
  EXPECT_LE(journal.VerifyIntegrity().apply_intent_count, retained);
  const auto status = journal.ReadStatus(ApplyId(next), ApplyGeneration(1U));
  ASSERT_TRUE(status.has_value());
  EXPECT_TRUE(status->fence_attempt.has_value());
  EXPECT_TRUE(journal.ReadStatus(ApplyId(next - 1U), ApplyGeneration(1U)));
}

TEST(ManagerApplyJournal, FileByteLimitRefusesAnApplyOnlyWhenNoneMayBeDeleted) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "needed.sqlite3",
                                    CellId("cell-1"));
  const auto room = [&] { return FileByteBudget() - journal.record_file_bytes(); };
  // Applies in flight are all still needed.
  auto before = journal.record_file_bytes();
  const auto first = journal.EnsureIntent(LargeIntent(1U)).record;
  const auto large_intent = journal.record_file_bytes() - before;
  EnsureLargeAttempt(journal, first);
  const auto in_flight = journal.record_file_bytes() - before;
  std::uint64_t next = 2U;
  while (room() >= in_flight) {
    EnsureLargeAttempt(journal, journal.EnsureIntent(LargeIntent(next++)).record);
  }
  while (room() >= large_intent) {
    static_cast<void>(journal.EnsureIntent(LargeIntent(next++)));
  }
  const auto retained = journal.VerifyIntegrity().apply_intent_count;
  ASSERT_LT(retained, static_cast<std::int64_t>(kMaximumManagerApplyIntents));
  const auto file_bytes = journal.record_file_bytes();

  // A new Apply is refused as at the count limit; nothing changes.
  EXPECT_THROW(static_cast<void>(journal.EnsureIntent(LargeIntent(next))),
               ManagerApplyJournalLimitError);
  EXPECT_FALSE(journal.ReadRequest(Key(next)));
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count, retained);
  EXPECT_EQ(journal.record_file_bytes(), file_bytes);
  for (std::uint64_t apply_id = 1U; apply_id < next; ++apply_id) {
    ASSERT_TRUE(journal.ReadStatus(ApplyId(apply_id), ApplyGeneration(1U)));
  }

  // A row of an Apply already accepted is never refused for its bytes.
  EnsureLargeAttempt(journal, *journal.ReadIntent(ApplyId(next - 1U),
                                                  ApplyGeneration(1U)));
  EXPECT_GT(journal.record_file_bytes(), FileByteBudget());
  EXPECT_TRUE(journal.ReadStatus(ApplyId(next - 1U), ApplyGeneration(1U))
                  ->fence_attempt.has_value());
  EXPECT_EQ(journal.VerifyIntegrity().apply_intent_count, retained);
}

TEST(ManagerApplyJournal, ReopeningRebuildsTheFileBytesOfEveryRecordKind) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "file-bytes-reload.sqlite3";
  std::uint64_t file_bytes = 0U;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    EXPECT_EQ(journal.record_file_bytes(), 0U);
    const auto transition = EnsureSelectedBundleTransition(journal);
    static_cast<void>(EnsureApplyCompletion(journal, transition));
    EnsureRefusedApply(journal, 2U);
    journal.BeginFailedApplyRelease(ApplyId(2U), ApplyGeneration(1U), Key(9001U),
                                    "operator", std::nullopt, true);
    journal.CompleteFailedApplyAcknowledgement(ApplyId(2U), ApplyGeneration(1U));
    EnsureLargeRefusedApply(journal, 3U);
    file_bytes = journal.record_file_bytes();
    EXPECT_GT(file_bytes, 0U);
    journal.Close();
  }
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(reopened.record_file_bytes(), file_bytes);
}

TEST(ManagerApplyFenceJournal,
     PersistsAttemptAndAcceptanceExactlyAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  ContentDigest intent_digest("unset");
  ContentDigest attempt_digest("unset");
  ContentDigest acceptance_digest("unset");
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    intent_digest = journal.EnsureIntent(Intent()).record.intent_digest;
    const auto attempt = EnsureAttempt(journal, intent_digest);
    EXPECT_TRUE(attempt.inserted);
    EXPECT_EQ(attempt.record.intent_digest, intent_digest);
    EXPECT_TRUE(SameFenceIntent(attempt.record.fence_intent, FenceIntent()));
    attempt_digest = attempt.record.fence_attempt_digest;
    const auto attempt_replay = EnsureAttempt(journal, intent_digest);
    EXPECT_FALSE(attempt_replay.inserted);
    EXPECT_EQ(attempt_replay.record.fence_attempt_digest, attempt_digest);

    const auto accepted =
        journal.EnsureFenceAcceptance(ApplyId(1U), ApplyGeneration(1U),
                                      attempt_digest, AcceptedFence());
    EXPECT_TRUE(accepted.inserted);
    EXPECT_TRUE(
        SameAcceptedFence(accepted.record.accepted_fence, AcceptedFence()));
    acceptance_digest = accepted.record.acceptance_digest;
    const auto accepted_replay =
        journal.EnsureFenceAcceptance(ApplyId(1U), ApplyGeneration(1U),
                                      attempt_digest, AcceptedFence());
    EXPECT_FALSE(accepted_replay.inserted);
    EXPECT_EQ(accepted_replay.record.acceptance_digest, acceptance_digest);
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto attempt =
      reopened.ReadFenceAttempt(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(attempt.has_value());
  EXPECT_EQ(attempt->intent_digest, intent_digest);
  EXPECT_EQ(attempt->fence_attempt_digest, attempt_digest);
  EXPECT_TRUE(SameFenceIntent(attempt->fence_intent, FenceIntent()));
  const auto accepted =
      reopened.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(accepted.has_value());
  EXPECT_EQ(accepted->fence_attempt_digest, attempt_digest);
  EXPECT_EQ(accepted->acceptance_digest, acceptance_digest);
  EXPECT_TRUE(SameAcceptedFence(accepted->accepted_fence, AcceptedFence()));
  const auto report = reopened.VerifyIntegrity();
  EXPECT_EQ(report.affected_scope_count, 1);
  EXPECT_EQ(report.fence_attempt_count, 1);
  EXPECT_EQ(report.fence_acceptance_count, 1);
}

TEST(ManagerApplyJournal, UnrelatedCorruptionIsDetectedOnReopen) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  const auto target = Intent();
  {
    SqliteManagerApplyJournal journal(path, target.cell_id);
    const auto intent = journal.EnsureIntent(target).record;
    static_cast<void>(journal.EnsureIntent(Intent(2U, 1U, 2U)));
    EXPECT_TRUE(journal.EnsureAffectedScope(intent.intent_digest,
                                            AffectedScope()).inserted);
    EXPECT_TRUE(journal.ReadStatus(target.apply_id, target.apply_generation)
                    .has_value());
    // Close drains the writer, so the file holds every record.
    journal.Close();
  }
  ExecSql(path,
          "DROP TRIGGER manager_apply_intents_no_update;"
          "UPDATE manager_apply_intents SET source_label='tampered' "
          "WHERE apply_id=2;"
          "CREATE TRIGGER manager_apply_intents_no_update BEFORE UPDATE ON "
          "manager_apply_intents BEGIN SELECT RAISE(ABORT, "
          "'manager_apply_intents is immutable'); END;");
  EXPECT_THROW((SqliteManagerApplyJournal(path, target.cell_id)),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyFenceJournal,
     AffectedScopeIsImmutableAndRequiredBeforeFenceAttempt) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;
  const auto affected =
      journal.EnsureAffectedScope(intent.intent_digest, AffectedScope());
  EXPECT_TRUE(affected.inserted);
  const auto replay =
      journal.EnsureAffectedScope(intent.intent_digest, AffectedScope());
  EXPECT_FALSE(replay.inserted);
  EXPECT_EQ(replay.record.affected_scope_digest,
            affected.record.affected_scope_digest);

  auto different = AffectedScope();
  different.scope.resources.push_back(ResourceId("joint-3"));
  EXPECT_THROW(journal.EnsureAffectedScope(intent.intent_digest, different),
               ManagerApplyJournalConflictError);
  EXPECT_THROW(journal.EnsureFenceAttempt(
                   intent.intent_digest, ContentDigest(std::string(kDigestTwo)),
                   FenceIntent()),
               ManagerApplyJournalConflictError);
  EXPECT_EQ(journal.VerifyIntegrity().affected_scope_count, 1);
  EXPECT_EQ(journal.VerifyIntegrity().fence_attempt_count, 0);
}

TEST(ManagerApplyFenceJournal,
     PersistsTheExactComponentDeltaWithTheScopeAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply.sqlite3";
  auto affected_scope = AffectedScope();
  affected_scope.component_delta = ReplacingDelta();
  ASSERT_TRUE(affected_scope.valid());
  ContentDigest intent_digest{std::string(kDigestOne)};
  ContentDigest scope_digest{std::string(kDigestOne)};
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    intent_digest = journal.EnsureIntent(Intent()).record.intent_digest;
    const auto written =
        journal.EnsureAffectedScope(intent_digest, affected_scope);
    ASSERT_TRUE(written.inserted);
    scope_digest = written.record.affected_scope_digest;
    // The same scope with another decision is a conflicting record.
    auto retained_only = affected_scope;
    retained_only.component_delta = {};
    EXPECT_THROW(journal.EnsureAffectedScope(intent_digest, retained_only),
                 ManagerApplyJournalConflictError);
  }
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto read =
      reopened.ReadAffectedScope(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(read.has_value());
  EXPECT_EQ(read->affected_scope, affected_scope);
  EXPECT_EQ(read->affected_scope.component_delta, ReplacingDelta());
  EXPECT_EQ(read->affected_scope_digest, scope_digest);
  EXPECT_FALSE(reopened.EnsureAffectedScope(intent_digest, affected_scope)
                   .inserted);
}

TEST(ManagerApplyFenceJournal, RefusesAComponentDeltaOutsideTheFenceScope) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;
  auto affected_scope = AffectedScope();
  affected_scope.component_delta = ReplacingDelta();
  // robot-1 is rebuilt, so it must be fenced.
  affected_scope.scope.controllable_component_ids.clear();
  EXPECT_FALSE(affected_scope.valid());
  EXPECT_THROW(journal.EnsureAffectedScope(intent.intent_digest, affected_scope),
               std::invalid_argument);
  EXPECT_EQ(journal.VerifyIntegrity().affected_scope_count, 0);
}

TEST(ManagerApplyFenceJournal, DetectsComponentDeltaCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "affected-delta.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    auto affected_scope = AffectedScope();
    affected_scope.component_delta = ReplacingDelta();
    static_cast<void>(
        journal.EnsureAffectedScope(intent.intent_digest, affected_scope));
  }
  ExecSql(path,
          "DROP TRIGGER manager_apply_affected_scopes_no_update;"
          // Still a valid delta, but a different decision than was sealed.
          "UPDATE manager_apply_affected_scopes SET component_delta_encoding="
          "replace(component_delta_encoding,"
          "'\"shared_scene_projection_changed\":true',"
          "'\"shared_scene_projection_changed\":false');"
          "CREATE TRIGGER manager_apply_affected_scopes_no_update "
          "BEFORE UPDATE ON manager_apply_affected_scopes BEGIN "
          "SELECT RAISE(ABORT, 'manager_apply_affected_scopes is immutable'); "
          "END;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyFenceJournal, DetectsAffectedScopePayloadCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "affected-scope.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    static_cast<void>(
        journal.EnsureAffectedScope(intent.intent_digest, AffectedScope()));
  }
  ExecSql(path,
          "DROP TRIGGER manager_apply_affected_scopes_no_update;"
          "UPDATE manager_apply_affected_scopes SET resources_encoding='0;';"
          "CREATE TRIGGER manager_apply_affected_scopes_no_update "
          "BEFORE UPDATE ON manager_apply_affected_scopes BEGIN "
          "SELECT RAISE(ABORT, 'manager_apply_affected_scopes is immutable'); "
          "END;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyFenceJournal,
     RequiresExactParentAndRejectsDifferingReplayEvidence) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;
  EXPECT_THROW(EnsureAttempt(journal, ContentDigest(std::string(kDigestTwo)),
                             FenceIntent()),
               ManagerApplyJournalConflictError);
  const auto attempt = EnsureAttempt(journal, intent.intent_digest).record;

  auto differing_attempt = FenceIntent();
  differing_attempt.reason = "different exact evidence";
  EXPECT_THROW(EnsureAttempt(journal, intent.intent_digest, differing_attempt),
               ManagerApplyJournalConflictError);
  EXPECT_THROW(journal.EnsureFenceAcceptance(
                   ApplyId(1U), ApplyGeneration(1U),
                   ContentDigest(std::string(kDigestTwo)), AcceptedFence()),
               ManagerApplyJournalConflictError);

  EXPECT_TRUE(
      journal
          .EnsureFenceAcceptance(ApplyId(1U), ApplyGeneration(1U),
                                 attempt.fence_attempt_digest, AcceptedFence())
          .inserted);
  auto differing_acceptance = AcceptedFence();
  differing_acceptance.replay_status =
      core::RequestReplayStatusDTO::kReplayedExact;
  EXPECT_THROW(journal.EnsureFenceAcceptance(
                   ApplyId(1U), ApplyGeneration(1U),
                   attempt.fence_attempt_digest, differing_acceptance),
               ManagerApplyJournalConflictError);
}

TEST(ManagerApplyFenceJournal, RejectsAcceptanceWithDifferentCapturedScope) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;
  const auto attempt = EnsureAttempt(journal, intent.intent_digest).record;
  auto accepted = AcceptedFence();
  accepted.captured_scope.resources.push_back(ResourceId("joint-3"));
  EXPECT_THROW(
      journal.EnsureFenceAcceptance(ApplyId(1U), ApplyGeneration(1U),
                                    attempt.fence_attempt_digest, accepted),
      ManagerApplyJournalConflictError);
  EXPECT_FALSE(
      journal.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U))
          .has_value());

  auto wrong_generation = AcceptedFence();
  wrong_generation.configuration_fence_generation =
      ConfigurationFenceGeneration(6U);
  EXPECT_THROW(journal.EnsureFenceAcceptance(
                   ApplyId(1U), ApplyGeneration(1U),
                   attempt.fence_attempt_digest, wrong_generation),
               ManagerApplyJournalConflictError);
}

TEST(ManagerApplyFenceJournal,
     OneAcceptedFenceIdentityCannotBindTwoApplyGenerations) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto first_intent = journal.EnsureIntent(Intent()).record;
  const auto first_attempt =
      EnsureAttempt(journal, first_intent.intent_digest).record;
  EXPECT_TRUE(journal
                  .EnsureFenceAcceptance(
                      ApplyId(1U), ApplyGeneration(1U),
                      first_attempt.fence_attempt_digest, AcceptedFence())
                  .inserted);

  const auto second_input =
      Intent(2U, 1U, 2U, "candidate-bundle-2");
  const auto second_intent = journal.EnsureIntent(second_input).record;
  auto second_fence_intent = FenceIntent();
  second_fence_intent.owner_request_context = second_input.request_context;
  second_fence_intent.owner_transaction =
      core::ApplyFenceOwnerDTO{ApplyId(2U), ApplyGeneration(1U)};
  const auto second_attempt =
      EnsureAttempt(journal, second_intent.intent_digest, second_fence_intent)
          .record;
  EXPECT_THROW(journal.EnsureFenceAcceptance(
                   ApplyId(2U), ApplyGeneration(1U),
                   second_attempt.fence_attempt_digest, AcceptedFence()),
               ManagerApplyJournalConflictError);
  // The refusal names the duplicate fence acceptance before the write.
  try {
    static_cast<void>(journal.EnsureFenceAcceptance(
        ApplyId(2U), ApplyGeneration(1U), second_attempt.fence_attempt_digest,
        AcceptedFence()));
    FAIL() << "a second Apply cannot bind an accepted fence identity";
  } catch (const ManagerApplyJournalConflictError &error) {
    EXPECT_EQ(error.problem().path, "fence_acceptance");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::duplicate);
  }
  EXPECT_FALSE(
      journal.ReadFenceAcceptance(ApplyId(2U), ApplyGeneration(1U))
          .has_value());
  EXPECT_EQ(journal.VerifyIntegrity().fence_acceptance_count, 1);
}

TEST(ManagerApplyFenceJournal, EnforcesCardinalityAndTextLimits) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "apply.sqlite3",
                                    CellId("cell-1"));
  const auto intent = journal.EnsureIntent(Intent()).record;
  auto too_many_resources = FenceIntent();
  too_many_resources.scope.resources.clear();
  for (std::size_t index = 0U; index <= kMaximumManagerApplyFenceResources;
       ++index) {
    too_many_resources.scope.resources.emplace_back("resource-" +
                                                    std::to_string(index));
  }
  EXPECT_THROW(EnsureAttempt(journal, intent.intent_digest, too_many_resources),
               ManagerApplyJournalLimitError);
  auto long_reason = FenceIntent();
  long_reason.reason.assign(kMaximumManagerApplyFenceReasonBytes + 1U, 'x');
  EXPECT_THROW(EnsureAttempt(journal, intent.intent_digest, long_reason),
               std::invalid_argument);
  auto invalid_identifier = FenceIntent();
  invalid_identifier.scope.resources = {ResourceId("bad\nresource")};
  EXPECT_THROW(EnsureAttempt(journal, intent.intent_digest, invalid_identifier),
               std::invalid_argument);
  EXPECT_EQ(journal.VerifyIntegrity().fence_attempt_count, 0);
}

TEST(ManagerApplyFenceJournal,
     PersistsAndReloadsTheExactQualifiedTransitionEnvelope) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "maximum-fence.sqlite3";
  const auto fence_intent = MaximumFenceIntent();
  ASSERT_TRUE(fence_intent.valid());
  std::optional<PersistedManagerApplyAffectedScope> expected_scope;
  std::optional<PersistedManagerApplyFenceAttempt> expected_attempt;
  std::optional<PersistedManagerApplyFenceAcceptance> expected_acceptance;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    expected_scope = journal
                         .EnsureAffectedScope(intent.intent_digest,
                                              AffectedScope(fence_intent))
                         .record;
    expected_attempt =
        journal
            .EnsureFenceAttempt(intent.intent_digest,
                                expected_scope->affected_scope_digest,
                                fence_intent)
            .record;
    expected_acceptance =
        journal
            .EnsureFenceAcceptance(
                ApplyId(1U), ApplyGeneration(1U),
                expected_attempt->fence_attempt_digest,
                ConfigurationFenceAcceptedDTO{
                    ConfigurationFenceId("fence-maximum"),
                    ConfigurationFenceGeneration(5U), fence_intent.scope,
                    123456789LL, core::RequestReplayStatusDTO::kAcceptedNew})
            .record;
    const auto report = journal.VerifyIntegrity();
    EXPECT_EQ(report.affected_scope_count, 1);
    EXPECT_EQ(report.fence_attempt_count, 1);
    EXPECT_EQ(report.fence_acceptance_count, 1);
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto stored_scope =
      reopened.ReadAffectedScope(ApplyId(1U), ApplyGeneration(1U));
  const auto stored_attempt =
      reopened.ReadFenceAttempt(ApplyId(1U), ApplyGeneration(1U));
  const auto stored_acceptance =
      reopened.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(stored_scope.has_value());
  ASSERT_TRUE(stored_attempt.has_value());
  ASSERT_TRUE(stored_acceptance.has_value());
  EXPECT_EQ(stored_scope->affected_scope.scope, fence_intent.scope);
  EXPECT_EQ(stored_scope->affected_scope_digest,
            expected_scope->affected_scope_digest);
  EXPECT_EQ(stored_attempt->fence_intent, fence_intent);
  EXPECT_EQ(stored_attempt->fence_attempt_digest,
            expected_attempt->fence_attempt_digest);
  EXPECT_EQ(stored_acceptance->accepted_fence.captured_scope,
            fence_intent.scope);
  EXPECT_EQ(stored_acceptance->acceptance_digest,
            expected_acceptance->acceptance_digest);
}

TEST(ManagerApplyFenceJournal,
     DetectsAttemptAndAcceptancePayloadCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto attempt_path = directory.path() / "attempt.sqlite3";
  {
    SqliteManagerApplyJournal journal(attempt_path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    static_cast<void>(EnsureAttempt(journal, intent.intent_digest));
  }
  ExecSql(
      attempt_path,
      "DROP TRIGGER manager_apply_fence_attempts_no_update;"
      "UPDATE manager_apply_fence_attempts SET reason='tampered';"
      "CREATE TRIGGER manager_apply_fence_attempts_no_update "
      "BEFORE UPDATE ON manager_apply_fence_attempts BEGIN "
      "SELECT RAISE(ABORT, 'manager_apply_fence_attempts is immutable'); END;");
  EXPECT_THROW(SqliteManagerApplyJournal(attempt_path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);

  const auto acceptance_path = directory.path() / "acceptance.sqlite3";
  {
    SqliteManagerApplyJournal journal(acceptance_path, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    const auto attempt = EnsureAttempt(journal, intent.intent_digest).record;
    static_cast<void>(journal.EnsureFenceAcceptance(
        ApplyId(1U), ApplyGeneration(1U), attempt.fence_attempt_digest,
        AcceptedFence()));
  }
  ExecSql(
      acceptance_path,
      "DROP TRIGGER manager_apply_fence_acceptances_no_update;"
      "UPDATE manager_apply_fence_acceptances SET accepted_at_ns=1;"
      "CREATE TRIGGER manager_apply_fence_acceptances_no_update "
      "BEFORE UPDATE ON manager_apply_fence_acceptances BEGIN "
      "SELECT RAISE(ABORT, 'manager_apply_fence_acceptances is immutable'); "
      "END;");
  EXPECT_THROW(SqliteManagerApplyJournal(acceptance_path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyRuntimeJournal,
     PersistsIntentAndStagedReadyExactlyAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "runtime.sqlite3";
  PersistedManagerApplyRuntimeConvergenceIntent expected_intent{
      RuntimeIntent(ContentDigest(std::string(kDigestOne))),
      ContentDigest(std::string(kDigestOne)),
      ContentDigest(std::string(kDigestOne)),
  };
  PersistedManagerApplyRuntimeStagedReady expected_staged{
      RuntimeStagedReady(ContentDigest(std::string(kDigestOne)), 1U),
      ContentDigest(std::string(kDigestOne)),
  };
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto accepted = EnsureAcceptedApply(journal);
    const auto runtime_intent = journal.EnsureRuntimeConvergenceIntent(
        accepted.intent.intent_digest,
        RuntimeIntent(accepted.acceptance.acceptance_digest));
    EXPECT_TRUE(runtime_intent.inserted);
    EXPECT_TRUE(runtime_intent.record.runtime_convergence_intent.valid());
    const auto runtime_replay = journal.EnsureRuntimeConvergenceIntent(
        accepted.intent.intent_digest,
        RuntimeIntent(accepted.acceptance.acceptance_digest));
    EXPECT_FALSE(runtime_replay.inserted);
    EXPECT_EQ(runtime_replay.record, runtime_intent.record);
    expected_intent = runtime_intent.record;

    const auto staged = journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
        runtime_intent.record.runtime_convergence_intent_digest, 1U));
    EXPECT_TRUE(staged.inserted);
    EXPECT_TRUE(staged.record.staged_ready.valid());
    const auto staged_replay =
        journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
            runtime_intent.record.runtime_convergence_intent_digest, 1U));
    EXPECT_FALSE(staged_replay.inserted);
    EXPECT_EQ(staged_replay.record, staged.record);
    expected_staged = staged.record;
  }

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(reopened.ReadRuntimeConvergenceIntent(ApplyId(1U),
                                                  ApplyGeneration(1U)),
            expected_intent);
  EXPECT_EQ(reopened.ReadLatestRuntimeStagedReady(ApplyId(1U),
                                                  ApplyGeneration(1U)),
            expected_staged);
  const auto report = reopened.VerifyIntegrity();
  EXPECT_EQ(report.runtime_convergence_intent_count, 1);
  EXPECT_EQ(report.runtime_staged_ready_count, 1);
}

TEST(ManagerApplyRuntimeJournal,
     RequiresAcceptedParentAndRejectsConflictingReplay) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "runtime.sqlite3",
                                    CellId("cell-1"));
  const auto parent = journal.EnsureIntent(Intent()).record;
  EXPECT_THROW(journal.EnsureRuntimeConvergenceIntent(
                   parent.intent_digest,
                   RuntimeIntent(ContentDigest(std::string(kDigestOne)))),
               ManagerApplyJournalConflictError);

  const auto attempt = EnsureAttempt(journal, parent.intent_digest).record;
  const auto acceptance = journal.EnsureFenceAcceptance(
      ApplyId(1U), ApplyGeneration(1U), attempt.fence_attempt_digest,
      AcceptedFence());
  const auto runtime_intent = journal.EnsureRuntimeConvergenceIntent(
      parent.intent_digest, RuntimeIntent(acceptance.record.acceptance_digest));

  auto conflicting_intent = RuntimeIntent(acceptance.record.acceptance_digest);
  conflicting_intent.runtime_units.front().product_identity =
      ContentDigest(std::string(kDigestTwo));
  EXPECT_THROW(journal.EnsureRuntimeConvergenceIntent(parent.intent_digest,
                                                      conflicting_intent),
               ManagerApplyJournalConflictError);

  EXPECT_THROW(journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
                   ContentDigest(std::string(kDigestTwo)), 1U)),
               ManagerApplyJournalConflictError);
  EXPECT_THROW(
      journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
          runtime_intent.record.runtime_convergence_intent_digest, 2U)),
      ManagerApplyJournalConflictError);

  const auto first = journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
      runtime_intent.record.runtime_convergence_intent_digest, 1U));
  auto conflicting_staged = first.record.staged_ready;
  conflicting_staged.runtime_units.front().process_observation_sequence = 2U;
  EXPECT_THROW(journal.EnsureRuntimeStagedReady(conflicting_staged),
               ManagerApplyJournalConflictError);
  EXPECT_EQ(journal.VerifyIntegrity().runtime_staged_ready_count, 1);
}

TEST(ManagerApplyRuntimeJournal,
     EmptyRuntimeSetIsExplicit) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "runtime.sqlite3",
                                    CellId("cell-1"));
  const auto accepted = EnsureAcceptedApply(journal);
  const auto runtime_intent = journal.EnsureRuntimeConvergenceIntent(
      accepted.intent.intent_digest,
      RuntimeIntent(accepted.acceptance.acceptance_digest, true));
  ASSERT_TRUE(
      runtime_intent.record.runtime_convergence_intent.runtime_units.empty());

  EXPECT_TRUE(journal
                  .EnsureRuntimeStagedReady(RuntimeStagedReady(
                      runtime_intent.record.runtime_convergence_intent_digest,
                      1U, true))
                  .inserted);
  EXPECT_EQ(journal.VerifyIntegrity().runtime_staged_ready_count, 1);
}

TEST(ManagerApplyRuntimeJournal,
     DetectsConvergenceAndStagedReadyPayloadCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto intent_path = directory.path() / "runtime-intent.sqlite3";
  {
    SqliteManagerApplyJournal journal(intent_path, CellId("cell-1"));
    const auto accepted = EnsureAcceptedApply(journal);
    static_cast<void>(journal.EnsureRuntimeConvergenceIntent(
        accepted.intent.intent_digest,
        RuntimeIntent(accepted.acceptance.acceptance_digest)));
  }
  ExecSql(intent_path,
          "DROP TRIGGER manager_apply_runtime_convergence_intents_no_update;"
          "UPDATE manager_apply_runtime_convergence_intents "
          "SET runtime_units_encoding='0;';"
          "CREATE TRIGGER manager_apply_runtime_convergence_intents_no_update "
          "BEFORE UPDATE ON manager_apply_runtime_convergence_intents BEGIN "
          "SELECT RAISE(ABORT, 'manager_apply_runtime_convergence_intents is "
          "immutable'); END;");
  EXPECT_THROW(SqliteManagerApplyJournal(intent_path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);

  const auto staged_path = directory.path() / "runtime-staged.sqlite3";
  {
    SqliteManagerApplyJournal journal(staged_path, CellId("cell-1"));
    const auto accepted = EnsureAcceptedApply(journal);
    const auto runtime_intent = journal.EnsureRuntimeConvergenceIntent(
        accepted.intent.intent_digest,
        RuntimeIntent(accepted.acceptance.acceptance_digest));
    static_cast<void>(journal.EnsureRuntimeStagedReady(RuntimeStagedReady(
        runtime_intent.record.runtime_convergence_intent_digest, 1U)));
  }
  ExecSql(staged_path,
          "DROP TRIGGER manager_apply_runtime_staged_ready_sets_no_update;"
          "UPDATE manager_apply_runtime_staged_ready_sets "
          "SET runtime_evidence_encoding='0;';"
          "CREATE TRIGGER manager_apply_runtime_staged_ready_sets_no_update "
          "BEFORE UPDATE ON manager_apply_runtime_staged_ready_sets BEGIN "
          "SELECT RAISE(ABORT, 'manager_apply_runtime_staged_ready_sets is "
          "immutable'); END;");
  EXPECT_THROW(SqliteManagerApplyJournal(staged_path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplySelectedBundleJournal,
     PersistsCompleteForwardChainAndExactReplayAcrossRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "selected-bundle.sqlite3";
  std::optional<SelectedBundleTransitionRecords> expected;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    expected = EnsureSelectedBundleTransition(journal);

    const auto materialization =
        journal.EnsurePrivateMaterialization(PrivateMaterialization());
    EXPECT_FALSE(materialization.inserted);
    EXPECT_EQ(materialization.record, expected->materialization);
    const auto publication = journal.EnsurePublicationReceipt(
        PublicationReceipt(expected->materialization));
    EXPECT_FALSE(publication.inserted);
    EXPECT_EQ(publication.record, expected->publication);
    const auto report = journal.VerifyIntegrity();
    EXPECT_EQ(report.private_materialization_count, 1);
    EXPECT_EQ(report.publication_receipt_count, 1);
  }

  ASSERT_TRUE(expected.has_value());
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(reopened.ReadPrivateMaterialization(ApplyId(1U),
                                                ApplyGeneration(1U)),
            expected->materialization);
  EXPECT_EQ(
      reopened.ReadPublicationReceipt(ApplyId(1U), ApplyGeneration(1U)),
      expected->publication);
}

TEST(ManagerApplySelectedBundleJournal,
     RejectsConflictingReplayAtEveryForwardBoundary) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(
      directory.path() / "selected-bundle-conflict.sqlite3", CellId("cell-1"));
  const auto records = EnsureSelectedBundleTransition(journal);

  auto materialization = PrivateMaterialization();
  materialization.retained_bundle_canonical_byte_size += 1U;
  EXPECT_THROW(journal.EnsurePrivateMaterialization(materialization),
               ManagerApplyJournalConflictError);

  auto publication = PublicationReceipt(records.materialization);
  publication.publication_receipt.durable_public_pointer_content_digest =
      ContentDigest(std::string(kDigestTwo));
  EXPECT_THROW(journal.EnsurePublicationReceipt(publication),
               ManagerApplyJournalConflictError);

}

TEST(ManagerApplySelectedBundleJournal,
     DetectsForwardChainPayloadCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "selected-bundle-corrupt.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    static_cast<void>(EnsureSelectedBundleTransition(journal));
  }
  ExecSql(path,
          "DROP TRIGGER manager_apply_private_materializations_no_update;"
          "UPDATE manager_apply_private_materializations "
          "SET retained_bundle_canonical_byte_size=513;"
          "CREATE TRIGGER manager_apply_private_materializations_no_update "
          "BEFORE UPDATE ON manager_apply_private_materializations BEGIN "
          "SELECT RAISE(ABORT, 'manager_apply_private_materializations is "
          "immutable'); END;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyCompletionJournal,
     PersistsReleaseAndTerminalChainWithExactRestartReplay) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply-completion.sqlite3";
  std::optional<SelectedBundleTransitionRecords> transition;
  std::optional<ApplyCompletionRecords> expected;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    transition = EnsureSelectedBundleTransition(journal);
    expected = EnsureApplyCompletion(journal, *transition);

    const auto acceptance =
        journal.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
    ASSERT_TRUE(acceptance.has_value());
    const auto release_intent = journal.EnsureFenceReleaseIntent(
        FenceReleaseIntent(*transition, *acceptance));
    EXPECT_FALSE(release_intent.inserted);
    EXPECT_EQ(release_intent.record, expected->release_intent);
    const auto released =
        journal.EnsureFenceReleased(FenceReleased(expected->release_intent));
    EXPECT_FALSE(released.inserted);
    EXPECT_EQ(released.record, expected->released);
    const auto terminal = journal.EnsureTerminalOutcome(
        TerminalOutcome(*transition, expected->released));
    EXPECT_FALSE(terminal.inserted);
    EXPECT_EQ(terminal.record, expected->terminal);
    const auto status = journal.ReadStatus(ApplyId(1U),
                                           ApplyGeneration(1U));
    ASSERT_TRUE(status.has_value());
    const auto progress = DeriveManagerApplyProgress(*status);
    EXPECT_EQ(progress.phase, ManagerApplyPhase::kSettled);
    EXPECT_EQ(progress.record_digest,
              expected->terminal.terminal_outcome_digest);

    const auto report = journal.VerifyIntegrity();
    EXPECT_EQ(report.fence_release_intent_count, 1);
    EXPECT_EQ(report.fence_released_count, 1);
    EXPECT_EQ(report.terminal_outcome_count, 1);
  }

  ASSERT_TRUE(expected.has_value());
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  EXPECT_EQ(
      reopened.ReadFenceReleaseIntent(ApplyId(1U), ApplyGeneration(1U)),
      expected->release_intent);
  EXPECT_EQ(reopened.ReadFenceReleased(ApplyId(1U), ApplyGeneration(1U)),
            expected->released);
  EXPECT_EQ(
      reopened.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U)),
      expected->terminal);
}

TEST(ManagerApplyCompletionJournal,
     RejectsPrematureTerminalAndConflictingCompletionRecords) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(
      directory.path() / "apply-completion-conflict.sqlite3", CellId("cell-1"));
  const auto transition = EnsureSelectedBundleTransition(journal);
  const auto acceptance =
      journal.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(acceptance.has_value());
  const auto release_intent = journal.EnsureFenceReleaseIntent(
      FenceReleaseIntent(transition, *acceptance));
  EXPECT_FALSE(
      journal.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U))
          .has_value());

  auto impossible_terminal = ManagerApplyTerminalOutcomeDTO{
      ApplyId(1U),
      ApplyGeneration(1U),
      transition.materialization.private_materialization
          .candidate_projection_revision,
      transition.publication.publication_receipt_digest,
      transition.publication.publication_receipt_digest,
      ContentDigest(std::string(kDigestOne)),
      ManagerApplyTerminalOutcomeState::kSucceeded,
      std::nullopt,
  };
  EXPECT_THROW(journal.EnsureTerminalOutcome(impossible_terminal),
               ManagerApplyJournalConflictError);

  auto conflicting_intent = FenceReleaseIntent(transition, *acceptance);
  conflicting_intent.release_request.reconciliation_evidence
      .operation_resource_generation += 1U;
  EXPECT_THROW(journal.EnsureFenceReleaseIntent(conflicting_intent),
               ManagerApplyJournalConflictError);

  const auto released =
      journal.EnsureFenceReleased(FenceReleased(release_intent.record));
  auto conflicting_release = FenceReleased(release_intent.record);
  conflicting_release.released_fence.released_at_ns += 1;
  EXPECT_THROW(journal.EnsureFenceReleased(conflicting_release),
               ManagerApplyJournalConflictError);

  static_cast<void>(journal.EnsureTerminalOutcome(
      TerminalOutcome(transition, released.record)));
  auto conflicting_terminal = TerminalOutcome(transition, released.record);
  conflicting_terminal.publication_receipt_digest =
      ContentDigest(std::string(kDigestTwo));
  EXPECT_THROW(journal.EnsureTerminalOutcome(conflicting_terminal),
               ManagerApplyJournalConflictError);
}

TEST(ManagerApplyCompletionJournal,
     DetectsReleaseRequestPayloadCorruptionOnRestart) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "apply-completion-corrupt.sqlite3";
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto transition = EnsureSelectedBundleTransition(journal);
    static_cast<void>(EnsureApplyCompletion(journal, transition));
  }
  ExecSql(path, "DROP TRIGGER manager_apply_fence_release_intents_no_update;"
                "UPDATE manager_apply_fence_release_intents "
                "SET release_request_encoding='0;';"
                "CREATE TRIGGER manager_apply_fence_release_intents_no_update "
                "BEFORE UPDATE ON manager_apply_fence_release_intents BEGIN "
                "SELECT RAISE(ABORT, 'manager_apply_fence_release_intents is "
                "immutable'); END;");
  EXPECT_THROW(SqliteManagerApplyJournal(path, CellId("cell-1")),
               ManagerApplyJournalIntegrityError);
}

TEST(ManagerApplyJournalWriter, EveryWriteAnswersWhileTheWriterIsBlocked) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "blocked-writer.sqlite3";
  GatedWriter gated;
  SqliteManagerApplyJournal journal(path, CellId("cell-1"), &gated.writer());
  const DrainFirst drain_first{gated};

  // A successful Apply, intent to terminal outcome.
  const auto transition = EnsureSelectedBundleTransition(journal);
  const auto completion = EnsureApplyCompletion(journal, transition);

  // A failure before effect that holds its accepted fence, then its release.
  const ApplyId failed(2U);
  const auto failed_intent = journal.EnsureIntent(Intent(2U, 1U, 2U)).record;
  auto failed_fence = FenceIntent();
  failed_fence.owner_request_context = failed_intent.intent.request_context;
  failed_fence.owner_transaction = {failed, ApplyGeneration(1U)};
  const auto failed_attempt =
      EnsureAttempt(journal, failed_intent.intent_digest, failed_fence).record;
  auto failed_accepted = AcceptedFence();
  failed_accepted.configuration_fence_id = ConfigurationFenceId("fence-2");
  const auto failed_acceptance =
      journal
          .EnsureFenceAcceptance(failed, ApplyGeneration(1U),
                                 failed_attempt.fence_attempt_digest,
                                 failed_accepted)
          .record;
  const auto failed_terminal =
      journal
          .EnsureTerminalOutcome({
              failed, ApplyGeneration(1U), std::nullopt, std::nullopt,
              std::nullopt, std::nullopt,
              ManagerApplyTerminalOutcomeState::kFailed,
              Failure(failed_intent.intent_digest,
                      ManagerApplyPhase::kFenceAccepted,
                      "runtime_staging_refused",
                      ManagerApplyEffectDisposition::kKnown,
                      "typed_cause_code",
                      "component_manager",
                      std::nullopt,
                      ManagerApplyEffectBoundary::kBeforeEffect),
          })
          .record;
  ASSERT_TRUE(FailedApplyAcknowledgementEligible(
      *journal.ReadStatus(failed, ApplyGeneration(1U))));
  const auto donor =
      journal.ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(donor.has_value());
  auto release = FenceReleaseIntent(transition, *donor).release_request;
  auto &evidence = release.reconciliation_evidence;
  evidence.owner_transaction = {failed, ApplyGeneration(1U)};
  evidence.configuration_fence_id =
      failed_acceptance.accepted_fence.configuration_fence_id;
  evidence.configuration_fence_generation =
      failed_acceptance.accepted_fence.configuration_fence_generation;
  const auto &predecessor =
      failed_intent.intent.expected_active_projection_revision;
  evidence.active_projection_revision.retained_bundle_id =
      predecessor.retained_bundle_id;
  evidence.active_projection_revision.graph_revision =
      predecessor.graph_revision;
  evidence.active_graph_revision = predecessor.graph_revision;
  evidence.active_projection_revision.scene_revision.scene_id =
      predecessor.scene_revision.scene_id;
  journal.BeginFailedApplyRelease(failed, ApplyGeneration(1U), Key(9001U),
                                  "operator", release);
  journal.CompleteFailedApplyRelease(
      failed, ApplyGeneration(1U),
      core::ConfigurationFenceReleasedDTO{
          release, release.reconciliation_evidence.execution_host_epoch,
          987654321LL, core::RequestReplayStatusDTO::kAcceptedNew,
          ContentDigest(std::string(kDigestTwo))});
  journal.CompleteFailedApplyAcknowledgement(failed, ApplyGeneration(1U));

  // Every answer comes from memory while nothing has reached the file.
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM manager_apply_intents"),
            0);
  const auto inventory = journal.ReadStatusInventory();
  ASSERT_EQ(inventory.size(), 2U);
  EXPECT_EQ(inventory[0].terminal_outcome, completion.terminal);
  EXPECT_EQ(DeriveManagerApplyProgress(inventory[0]).phase,
            ManagerApplyPhase::kSettled);
  EXPECT_EQ(inventory[1].terminal_outcome, failed_terminal);
  EXPECT_EQ(journal.ReadRequest(Key(2U))->intent, failed_intent.intent);
  EXPECT_EQ(journal.ReadApplyGenerationHighWater(failed), ApplyGeneration(1U));
  const auto failed_release =
      journal.ReadFailedApplyRelease(failed, ApplyGeneration(1U));
  ASSERT_TRUE(failed_release.has_value());
  EXPECT_TRUE(failed_release->acknowledged);
  EXPECT_TRUE(failed_release->request.has_value());
  EXPECT_TRUE(failed_release->released.has_value());
  EXPECT_EQ(failed_release->terminal_outcome_digest,
            failed_terminal.terminal_outcome_digest);
  EXPECT_EQ(failed_release->fence_acceptance_digest,
            failed_acceptance.acceptance_digest);
  EXPECT_EQ(journal.VerifyIntegrity().terminal_outcome_count, 2);

  gated.ReleaseAndDrain();
  EXPECT_EQ(gated.writer().records_dropped(), 0U);
  EXPECT_EQ(gated.writer().records_not_written(), 0U);
  journal.Close();
  ExpectNoSqliteSidecars(path);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM manager_apply_intents"),
            2);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM manager_apply_fence_acceptances"),
            2);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM manager_apply_fence_released_records"),
            1);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM manager_apply_terminal_outcomes"),
            2);
  EXPECT_EQ(QueryInteger(path,
                         "SELECT COUNT(*) FROM manager_apply_failed_release "
                         "WHERE apply_id=2 AND acknowledged=1 "
                         "AND released_fence_encoding IS NOT NULL"),
            1);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM pragma_foreign_key_check"),
            0);

  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto reloaded =
      reopened.ReadFailedApplyRelease(failed, ApplyGeneration(1U));
  ASSERT_TRUE(reloaded.has_value());
  EXPECT_TRUE(reloaded->acknowledged);
  EXPECT_EQ(reopened.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U)),
            completion.terminal);
}

TEST(ManagerApplyJournalWriter, AFailedFileWriteLeavesTheAnswersUnchanged) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "failing-writer.sqlite3";
  persistence::SqliteRecordWriter writer;
  SqliteManagerApplyJournal journal(path, CellId("cell-1"), &writer);
  // A row the journal does not hold makes the writer's insert fail.
  ExecSql(path, ForeignIntentRowSql(1U));
  const auto inserted = journal.EnsureIntent(Intent());
  EXPECT_TRUE(inserted.inserted);
  writer.DrainAndStop();
  EXPECT_GE(writer.records_not_written(), 1U);
  EXPECT_EQ(journal.ReadIntent(ApplyId(1U), ApplyGeneration(1U)),
            inserted.record);
  EXPECT_EQ(journal.ReadRequest(Key(1U)), inserted.record);
  EXPECT_FALSE(journal.EnsureIntent(Intent()).inserted);
  journal.Close();
  // The writer marked the file: records of this start were not written.
  EXPECT_EQ(QueryInteger(path, "SELECT records_lost FROM apply_journal_metadata"),
            1);
}

TEST(ManagerApplyJournalWriter, ADroppedRecordLeavesTheAnswersUnchanged) {
  TemporaryDirectory directory;
  GatedWriter gated(persistence::SqliteRecordWriterLimits{
      1U, persistence::kSqliteRecordWriterDefaultLimits.maximum_bytes});
  SqliteManagerApplyJournal journal(directory.path() / "dropping.sqlite3",
                                    CellId("cell-1"), &gated.writer());
  const DrainFirst drain_first{gated};
  const auto intent = journal.EnsureIntent(Intent()).record;
  const auto scope =
      journal.EnsureAffectedScope(intent.intent_digest, AffectedScope()).record;
  EXPECT_GT(gated.writer().records_dropped(), 0U);
  const auto status = journal.ReadStatus(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->intent, intent);
  EXPECT_EQ(status->affected_scope, scope);
  gated.ReleaseAndDrain();
  journal.Close();
}

TEST(ManagerApplyJournalWriter, TheJournalConnectionUsesNormalSynchronousMode) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "synchronous.sqlite3";
  {
    std::lock_guard lock(captured_mutex);
    capture_target = path;
    captured_connections.clear();
  }
  ASSERT_EQ(sqlite3_auto_extension(
                reinterpret_cast<void (*)()>(&CaptureConnection)),
            SQLITE_OK);
  SqliteManagerApplyJournal journal(path, CellId("cell-1"));
  sqlite3_cancel_auto_extension(
      reinterpret_cast<void (*)()>(&CaptureConnection));
  std::vector<sqlite3 *> connections;
  {
    std::lock_guard lock(captured_mutex);
    connections = captured_connections;
  }
  ASSERT_EQ(connections.size(), 1U);
  // The writer is idle: nothing was posted.
  sqlite3_stmt *statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(connections.front(), "PRAGMA synchronous", -1,
                               &statement, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_step(statement), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(statement, 0), 1);
  sqlite3_finalize(statement);
  journal.Close();
}

TEST(ManagerApplyJournalWriter, ACleanCloseLeavesEveryRecordInTheFile) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "clean-close.sqlite3";
  std::optional<ManagerApplyJournalIntegrityReport> report;
  {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
    const auto transition = EnsureSelectedBundleTransition(journal);
    static_cast<void>(EnsureApplyCompletion(journal, transition));
    EnsureRefusedApply(journal, 2U);
    report = journal.VerifyIntegrity();
    journal.Close();
  }
  ASSERT_TRUE(report.has_value());
  ExpectNoSqliteSidecars(path);
  const auto count = [&](const std::string &table) {
    return QueryInteger(path, "SELECT COUNT(*) FROM " + table);
  };
  EXPECT_EQ(count("manager_apply_intents"), report->apply_intent_count);
  EXPECT_EQ(count("manager_apply_affected_scopes"), report->affected_scope_count);
  EXPECT_EQ(count("manager_apply_fence_attempts"), report->fence_attempt_count);
  EXPECT_EQ(count("manager_apply_fence_acceptances"),
            report->fence_acceptance_count);
  EXPECT_EQ(count("manager_apply_runtime_convergence_intents"),
            report->runtime_convergence_intent_count);
  EXPECT_EQ(count("manager_apply_runtime_staged_ready_sets"),
            report->runtime_staged_ready_count);
  EXPECT_EQ(count("manager_apply_private_materializations"),
            report->private_materialization_count);
  EXPECT_EQ(count("manager_apply_publication_receipts"),
            report->publication_receipt_count);
  EXPECT_EQ(count("manager_apply_fence_release_intents"),
            report->fence_release_intent_count);
  EXPECT_EQ(count("manager_apply_fence_released_records"),
            report->fence_released_count);
  EXPECT_EQ(count("manager_apply_terminal_outcomes"),
            report->terminal_outcome_count);
  EXPECT_EQ(QueryInteger(path, "SELECT accepted_sequence FROM "
                               "manager_apply_intents WHERE apply_id=2"),
            2);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM pragma_quick_check "
                               "WHERE quick_check <> 'ok'"),
            0);
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM pragma_foreign_key_check"),
            0);

  // Reopening loads the same records; reads then decode nothing.
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto loaded = reopened.VerifyIntegrity();
  EXPECT_EQ(loaded.apply_intent_count, report->apply_intent_count);
  EXPECT_EQ(loaded.terminal_outcome_count, report->terminal_outcome_count);
  EXPECT_EQ(loaded.runtime_staged_ready_count,
            report->runtime_staged_ready_count);
  const auto verified = reopened.record_verification_count();
  EXPECT_GT(verified, 0U);
  EXPECT_EQ(reopened.ReadStatusInventory().size(), 2U);
  EXPECT_EQ(reopened.record_verification_count(), verified);
}

TEST(ManagerApplyJournal, RefusesAnAdmissionGenerationTheFileCannotHold) {
  TemporaryDirectory directory;
  SqliteManagerApplyJournal journal(directory.path() / "admission.sqlite3",
                                    CellId("cell-1"));
  auto intent = Intent();
  intent.expected_admission_generation =
      core::AdmissionGeneration(9007199254740992ULL);
  try {
    static_cast<void>(journal.EnsureIntent(intent));
    FAIL() << "the file's CHECK bounds the admission generation";
  } catch (const ManagerApplyJournalConflictError &error) {
    // Refused before the write, at the bound the file's CHECK holds.
    EXPECT_EQ(error.problem().path, "admission_generation");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::mismatch);
  }
  EXPECT_FALSE(
      journal.ReadIntent(ApplyId(1U), ApplyGeneration(1U)).has_value());
}

} // namespace
// Only v25 (0.4.2) migrates: a development v26 or v27 store is refused as it
// is (the deploy note clears the Manager journals at rollout).
TEST(ManagerApplyJournalIntegrity, RefusesADevelopmentV26OrV27Store) {
  for (const auto version : {26, 27}) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "development.sqlite3";
    {
      SqliteManagerApplyJournal owner(path, CellId("cell-1"));
      static_cast<void>(owner.EnsureIntent(Intent()));
    }
    ExecSql(path, "PRAGMA user_version=" + std::to_string(version) + ";");
    try {
      SqliteManagerApplyJournal refused(path, CellId("cell-1"));
      FAIL() << "a v" << version << " journal must be refused";
    } catch (const ManagerApplyJournalIntegrityError &error) {
      EXPECT_EQ(error.problem().path, "sqlite.user_version");
      EXPECT_EQ(error.problem().problem, core::ProblemKind::version_unsupported);
    }
  }
}

TEST(ManagerApplyJournalIntegrity,
     RefusesV20InterruptedIntentByTypedVersionProblem) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "interrupted-v20.sqlite3";
  {
    SqliteManagerApplyJournal owner(path, CellId("cell-1"));
    static_cast<void>(owner.EnsureIntent(Intent()));
  }
  ExecSql(path, "PRAGMA user_version=20;");
  const auto before = ReadFileBytes(path);
  try {
    SqliteManagerApplyJournal refused(path, CellId("cell-1"));
    FAIL() << "older interrupted journal must be refused";
  } catch (const ManagerApplyJournalIntegrityError &error) {
    EXPECT_EQ(error.problem().path, "sqlite.user_version");
    EXPECT_EQ(error.problem().problem,
              core::ProblemKind::version_unsupported);
  }
  EXPECT_EQ(ReadFileBytes(path), before);
  ExpectNoSqliteSidecars(path);
}

TEST(ManagerApplyJournal, InitializingPurposeSurvivesJournalReopen) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "initializing.sqlite3";
  auto intent = Intent();
  intent.scene_initialization = ManagerSceneInitialization::kInitialize;
  {
    SqliteManagerApplyJournal journal(path, intent.cell_id);
    EXPECT_TRUE(journal.EnsureIntent(intent).inserted);
  }
  SqliteManagerApplyJournal reopened(path, intent.cell_id);
  const auto stored =
      reopened.ReadIntent(intent.apply_id, intent.apply_generation);
  ASSERT_TRUE(stored);
  EXPECT_EQ(stored->intent, intent);
  EXPECT_EQ(stored->intent.scene_initialization,
            ManagerSceneInitialization::kInitialize);
  EXPECT_FALSE(reopened.EnsureIntent(intent).inserted);
}

TEST(ManagerApplyJournal,
     ProviderFenceProofSurvivesDurableScopeAndAttemptReopen) {
  TemporaryDirectory directory;
  const auto database = directory.path() / "provider-fence.sqlite3";
  auto fence = FenceIntent();
  const core::ProviderConfigurationFenceOccurrenceDTO occurrence{
      ControllableComponentId("robot-1"),
      core::ProviderInstanceId("provider.io"),
      ContentDigest(std::string(kDigestOne)),
      {ResourceId("io.output")}};
  fence.scope = {
      {occurrence.controllable_component_id},
      {{ControlDomainId("io.domain"), ControlDomainRevision("old"),
        ControlDomainRevision("new"),
        core::ProviderConfigurationFenceDomainDTO{occurrence, occurrence}}},
      {},
      occurrence.output_resources};
  fence.expected_active_control_configurations.clear();
  ASSERT_TRUE(fence.valid());
  {
    SqliteManagerApplyJournal journal(database, CellId("cell-1"));
    const auto intent = journal.EnsureIntent(Intent()).record;
    const auto affected =
        journal.EnsureAffectedScope(intent.intent_digest, AffectedScope(fence))
            .record;
    const auto attempt =
        journal
            .EnsureFenceAttempt(intent.intent_digest,
                                affected.affected_scope_digest, fence)
            .record;
    EXPECT_EQ(attempt.fence_intent.scope, fence.scope);
  }
  SqliteManagerApplyJournal reopened(database, CellId("cell-1"));
  const auto scope =
      reopened.ReadAffectedScope(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(scope);
  EXPECT_EQ(scope->affected_scope.scope, fence.scope);
  const auto attempt =
      reopened.ReadFenceAttempt(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(attempt);
  EXPECT_EQ(attempt->fence_intent.scope, fence.scope);
  EXPECT_TRUE(
      attempt->fence_intent.expected_active_control_configurations.empty());
}


// A v25 store written by 0.4.2 itself (test/data/manager_apply_journal_v25_store.sql:
// v0.4.2 built in the build container, the store written through the 0.4.2
// journal API and verified by 0.4.2 on reopen, then dumped). Every digest in it
// was computed by 0.4.2.
std::string V25StoreSql() {
  return ReadFileBytes(MANYFORGE_MANAGER_APPLY_JOURNAL_V25_STORE);
}

/// `sql` with `from` (which occurs exactly once) replaced by `to`.
std::string ReplacedOnce(std::string sql, const std::string_view from,
                         const std::string_view to) {
  const auto at = sql.find(from);
  EXPECT_NE(at, std::string::npos);
  EXPECT_EQ(sql.find(from, at + 1U), std::string::npos);
  sql.replace(at, from.size(), to);
  return sql;
}

/// The typed problem path a v25 store's open was refused with.
std::string RefusedOpenPath(const std::filesystem::path &path) {
  try {
    SqliteManagerApplyJournal journal(path, CellId("cell-1"));
  } catch (const ManagerApplyJournalIntegrityError &error) {
    return error.problem().path;
  }
  return "opened";
}

TEST(ManagerApplyJournalIntegrity, MigratesAStoreWrittenBy042ToV28) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "migrated-v25.sqlite3";
  ExecSql(path, V25StoreSql());
  ASSERT_EQ(QueryInteger(path, "PRAGMA user_version"), 25);

  SqliteManagerApplyJournal journal(path, CellId("cell-1"));
  EXPECT_EQ(QueryInteger(path, "PRAGMA user_version"), 28);
  EXPECT_EQ(
      QueryInteger(path, "SELECT schema_version FROM apply_journal_metadata"),
      28);
  // The v28 intent columns the migration added read exactly as a fresh
  // store's (ALTER appends them after the last column, in schema order).
  const auto fresh_path = directory.path() / "fresh-v28.sqlite3";
  SqliteManagerApplyJournal(fresh_path, CellId("cell-1")).Close();
  const std::string schema_sql =
      "SELECT group_concat(type || ':' || name || ':' || ifnull(sql, ''), "
      "char(10)) FROM (SELECT * FROM sqlite_schema ORDER BY type, name)";
  EXPECT_EQ(QueryText(path, schema_sql), QueryText(fresh_path, schema_sql));
  // A 0.4.2 intent recorded neither its kind nor its caller.
  EXPECT_EQ(QueryInteger(path,
                         "SELECT COUNT(*) FROM manager_apply_intents WHERE "
                         "apply_kind IS NOT NULL OR request_transport IS NOT NULL "
                         "OR request_assurance IS NOT NULL OR "
                         "request_principal_id IS NOT NULL OR "
                         "request_client_address IS NOT NULL"),
            0);
  for (const auto apply : {1U, 2U, 3U, 4U}) {
    const auto migrated = journal.ReadIntent(ApplyId(apply), ApplyGeneration(1U));
    ASSERT_TRUE(migrated.has_value()) << apply;
    EXPECT_FALSE(migrated->intent.apply_kind.has_value()) << apply;
    EXPECT_FALSE(migrated->intent.request_attribution.has_value()) << apply;
  }
  EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM pragma_foreign_key_check"),
            0);
  EXPECT_EQ(QueryInteger(path,
                         "SELECT COUNT(*) FROM "
                         "pragma_table_info('manager_apply_terminal_outcomes') "
                         "WHERE name IN ('failure_code','failure_message',"
                         "'cause_code','cause_details','producer')"),
            0);

  // Apply 1: every record kind, succeeded.
  const auto succeeded =
      journal.ReadTerminalOutcome(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(succeeded.has_value());
  EXPECT_EQ(succeeded->terminal_outcome.state,
            ManagerApplyTerminalOutcomeState::kSucceeded);
  ASSERT_TRUE(journal.ReadFenceReleased(ApplyId(1U), ApplyGeneration(1U)));
  EXPECT_EQ(succeeded->terminal_outcome.fence_released_digest,
            journal.ReadFenceReleased(ApplyId(1U), ApplyGeneration(1U))
                ->fence_released_digest);
  // The v25 terminal row's digests are read from their own columns (a key
  // column read as a digest refused the migration): the migrated outcome
  // names the migrated publication receipt.
  const auto receipt = journal.ReadPublicationReceipt(ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(receipt.has_value());
  EXPECT_EQ(succeeded->terminal_outcome.publication_receipt_digest, receipt->publication_receipt_digest);
  EXPECT_EQ(succeeded->terminal_outcome.scene_completion_digest, receipt->publication_receipt_digest);

  // Apply 2: the 0.4.2 failure becomes one typed error: Manager's phase
  // failure, its typed cause the old cause with its own code and producer;
  // the message and details (stored order) become the cause's marked outside
  // text.
  const auto intent = journal.ReadIntent(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(intent.has_value());
  const auto failed =
      journal.ReadTerminalOutcome(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(failed.has_value());
  ASSERT_TRUE(failed->terminal_outcome.failure.has_value());
  const auto &failure = *failed->terminal_outcome.failure;
  EXPECT_EQ(failed->terminal_outcome.state,
            ManagerApplyTerminalOutcomeState::kFailed);
  EXPECT_EQ(failure.error.code, "apply_admission_failed");
  EXPECT_EQ(failure.error.producer, "component_manager");
  EXPECT_EQ(failure.error.external_text, nullptr);
  ASSERT_NE(failure.error.cause, nullptr);
  EXPECT_EQ(failure.error.cause->code, "stale_generation");
  EXPECT_EQ(failure.error.cause->producer, "kernel");
  ASSERT_NE(failure.error.cause->external_text, nullptr);
  EXPECT_EQ(failure.error.cause->external_text->text,
            "Kernel rejected Manager Apply admission: stale_generation: moved\n"
            "odd=key:=value\nwith=separators:9\n"
            "reason=expected_generation_stale");
  EXPECT_FALSE(failure.error.cause->external_text->cut);
  EXPECT_EQ(failure.effect_boundary,
            ManagerApplyEffectBoundary::kBeforeEffect);
  EXPECT_EQ(failure.intent_digest, intent->intent_digest);

  // Apply 4: the cause's code is the phase failure code, so the cause is the
  // failure itself and is used as it is, with its own producer.
  const auto own =
      journal.ReadTerminalOutcome(ApplyId(4U), ApplyGeneration(1U));
  ASSERT_TRUE(own.has_value());
  ASSERT_TRUE(own->terminal_outcome.failure.has_value());
  const auto &own_error = own->terminal_outcome.failure->error;
  EXPECT_EQ(own_error.code, "apply_fence_acquire_failed");
  EXPECT_EQ(own_error.producer, "kernel");
  EXPECT_EQ(own_error.cause, nullptr);
  ASSERT_NE(own_error.external_text, nullptr);
  EXPECT_EQ(own_error.external_text->text,
            "Kernel refused the configuration fence");

  // Apply 3: accepted with a parent authoring claim, stopped after its fence
  // acceptance.
  const auto claimed = journal.ReadIntent(ApplyId(3U), ApplyGeneration(1U));
  ASSERT_TRUE(claimed.has_value());
  EXPECT_TRUE(claimed->intent.parent_authoring_claim.has_value());
  EXPECT_TRUE(
      journal.ReadFenceAcceptance(ApplyId(3U), ApplyGeneration(1U)).has_value());
  EXPECT_FALSE(
      journal.ReadTerminalOutcome(ApplyId(3U), ApplyGeneration(1U)).has_value());
  EXPECT_EQ(journal.VerifyIntegrity().terminal_outcome_count, 3);

  // The rewritten store is an ordinary v28 store from then on.
  journal.Close();
  ExpectNoSqliteSidecars(path);
  SqliteManagerApplyJournal reopened(path, CellId("cell-1"));
  const auto reopened_intent = reopened.ReadIntent(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(reopened_intent.has_value());
  EXPECT_EQ(*reopened_intent, *intent);
  const auto reloaded =
      reopened.ReadTerminalOutcome(ApplyId(2U), ApplyGeneration(1U));
  ASSERT_TRUE(reloaded.has_value());
  EXPECT_EQ(reloaded->terminal_outcome, failed->terminal_outcome);
  const auto own_reloaded =
      reopened.ReadTerminalOutcome(ApplyId(4U), ApplyGeneration(1U));
  ASSERT_TRUE(own_reloaded.has_value());
  EXPECT_EQ(own_reloaded->terminal_outcome, own->terminal_outcome);
  EXPECT_EQ(reopened.VerifyIntegrity().terminal_outcome_count, 3);
}

// A v25 row whose digest no longer matches it under the 0.4.2 rules refuses
// the open, as 0.4.2 did, and the store is left as it was.
TEST(ManagerApplyJournalIntegrity, RefusesAV25StoreWithACorruptRecord) {
  struct Case final {
    std::string_view from;
    std::string_view to;
    std::string_view path;
  };
  const std::array<Case, 2> cases{{
      {"stale_generation: moved'", "stale_generation: moveD'",
       "migration.v25.manager_apply_terminal_outcomes.terminal_outcome_digest"},
      {"'apply configuration transition','sha256:5269ca1f",
       "'apply configuration transitioN','sha256:5269ca1f",
       "migration.v25.manager_apply_fence_attempts.fence_attempt_digest"},
  }};
  for (const auto &corruption : cases) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "corrupt-v25.sqlite3";
    ExecSql(path, ReplacedOnce(V25StoreSql(), corruption.from, corruption.to));
    EXPECT_EQ(RefusedOpenPath(path), corruption.path);
    EXPECT_EQ(QueryInteger(path, "PRAGMA user_version"), 25);
    EXPECT_EQ(QueryInteger(path,
                           "SELECT schema_version FROM apply_journal_metadata"),
              25);
    EXPECT_EQ(QueryInteger(path, "SELECT COUNT(*) FROM "
                                 "pragma_table_info('manager_apply_terminal_"
                                 "outcomes') WHERE name = 'failure_message'"),
              1);
  }
}

// The SQLite identity is checked before anything of a v25 store is read.
TEST(ManagerApplyJournalIntegrity, RefusesAV25StoreOfAnotherApplication) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "foreign-v25.sqlite3";
  ExecSql(path, ReplacedOnce(V25StoreSql(), "PRAGMA application_id = 1296450128;",
                             "PRAGMA application_id = 1;"));
  EXPECT_EQ(RefusedOpenPath(path), "sqlite.application_id");
  EXPECT_EQ(QueryInteger(path, "PRAGMA user_version"), 25);
}

} // namespace manyforge::component_manager
