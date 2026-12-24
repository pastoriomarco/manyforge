#include "manyforge_component_manager/canonical_empty_bootstrap_coordinator.hpp"

#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <cstddef>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>

namespace manyforge::component_manager {
namespace {

using manyforge::core::BootstrapGeneration;
using manyforge::core::BootstrapId;
using manyforge::core::ActiveBundlePublicationGeneration;
using manyforge::core::ActiveBundlePublicationReceiptDTO;
using manyforge::core::ActiveBundlePublicationRequestDTO;
using manyforge::core::BootstrapPublicationTransactionDTO;
using manyforge::core::ContentDigest;
using manyforge::core::ProjectionBootstrapAcceptedDTO;
using manyforge::core::ProjectionBootstrapEvidenceDTO;
using manyforge::core::ProjectionBootstrapFinalizeDTO;
using manyforge::core::ProjectionBootstrapFinalizeResultDTO;
using manyforge::core::ProjectionBootstrapFinalizeResultState;
using manyforge::core::ProjectionBootstrapIntentDTO;
using manyforge::core::ProjectionBootstrapPrerequisiteQueryDTO;
using manyforge::core::ProjectionBootstrapRebuildRequestDTO;
using manyforge::core::ProjectionBootstrapRebuildResultDTO;
using manyforge::core::ProjectionBootstrapRebuildResultState;
using manyforge::core::ProjectionBootstrapStatusDTO;
using manyforge::core::ProjectionBootstrapStatusQueryDTO;
using manyforge::core::ProjectionBootstrapStatusState;

inline constexpr std::size_t kBootstrapRandomBytes = 16U;
inline constexpr std::string_view kBootstrapIdPrefix = "bootstrap-";
inline constexpr std::string_view kMaterializationDigestDomain =
    "manyforge.component-manager.canonical-empty."
    "private-materialization.v1";
inline constexpr std::string_view kSemanticDigestApiVersion =
    "manyforge.component-manager.canonical-empty.v2";

[[noreturn]] void Fail(std::string path, const core::ProblemKind kind,
                       std::optional<core::ErrorDTO> cause = std::nullopt) {
  throw CanonicalEmptyBootstrapCoordinatorError(
      std::move(path), kind, std::nullopt, {}, std::move(cause));
}

core::ErrorDTO StartupCause(const std::exception& error) {
  return ManagerCauseOf(error, "manager_startup_failed", "component_manager");
}

bool HasCoordinatorBootstrapIdShape(const BootstrapId& bootstrap_id) {
  const auto& value = bootstrap_id.value();
  if (value.size() !=
          kBootstrapIdPrefix.size() + (kBootstrapRandomBytes * 2U) ||
      value.compare(0U, kBootstrapIdPrefix.size(), kBootstrapIdPrefix) != 0) {
    return false;
  }
  for (auto index = kBootstrapIdPrefix.size(); index < value.size(); ++index) {
    const char character = value[index];
    if (!((character >= '0' && character <= '9') ||
          (character >= 'a' && character <= 'f'))) {
      return false;
    }
  }
  return true;
}

BootstrapId MintBootstrapId() {
  static_assert(kBootstrapRandomBytes * 8U >= 128U);
  std::array<unsigned char, kBootstrapRandomBytes> random_bytes{};
  if (RAND_bytes(
          random_bytes.data(),
          static_cast<int>(random_bytes.size())) != 1) {
    Fail("bootstrap_id", core::ProblemKind::integrity_failed);
  }

  static constexpr char kHex[] = "0123456789abcdef";
  std::string value(kBootstrapIdPrefix);
  value.reserve(kBootstrapIdPrefix.size() + (random_bytes.size() * 2U));
  for (const auto byte : random_bytes) {
    value.push_back(kHex[(byte >> 4U) & 0x0fU]);
    value.push_back(kHex[byte & 0x0fU]);
  }
  return BootstrapId(std::move(value));
}

ContentDigest BootstrapSemanticDigest(
    const std::string_view domain,
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission,
    const ManagerBootstrapIntentDTO& intent,
    const core::ProjectionRevisionDTO& target,
    const std::string_view semantic_count_name) {
  using content_identity::CanonicalValue;
  using content_identity::nonnegative_int64_value;
  const auto text = [](const std::string_view value) {
    return CanonicalValue(std::string(value));
  };
  // Generations and revisions are positive int64 by the DTO contracts; one
  // outside that range is this coordinator's own failure, as before.
  const auto count = [](const auto value, const char *label) {
    if (std::cmp_less(value, 0) ||
        std::cmp_greater(value, std::numeric_limits<std::int64_t>::max()))
      Fail(label, core::ProblemKind::out_of_range);
    return nonnegative_int64_value(static_cast<std::int64_t>(value));
  };
  return ContentDigest(content_identity::framed_sha256(
      domain,
      kSemanticDigestApiVersion,
      CanonicalValue(CanonicalValue::Object{
          {"admission_digest", text(admission.admission_digest().value())},
          {"cell_id", text(admission.cell_id().value())},
          {"retained_bundle_id", text(admission.retained_bundle_id().value())},
          {"graph_revision", text(admission.graph_revision().value())},
          {"bootstrap_id", text(intent.bootstrap_id.value())},
          {"bootstrap_generation",
           count(intent.bootstrap_generation.value(), "bootstrap_generation")},
          {"target_retained_bundle_id",
           text(target.retained_bundle_id.value())},
          {"target_graph_revision", text(target.graph_revision.value())},
          {"target_scene_id", text(target.scene_revision.scene_id.value())},
          {"target_scene_revision",
           count(target.scene_revision.revision_id, "target_scene_revision")},
          {"target_scene_content_digest",
           text(target.scene_revision.content_hash.value())},
          {std::string(semantic_count_name), nonnegative_int64_value(0)},
      })));
}

ProjectionBootstrapPrerequisiteQueryDTO AdmissionQuery(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission) {
  ProjectionBootstrapPrerequisiteQueryDTO query{
      admission.cell_id(),
      admission.retained_bundle_id(),
      admission.graph_revision(),
  };
  if (!query.valid()) {
    Fail("admission", core::ProblemKind::invalid_value);
  }
  return query;
}

void VerifyAdmission(
    const bool store_admission_matches,
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission) {
  const auto& bundle = admission.retained_bundle();
  const auto& value = bundle.value();
  if (admission.api_version() !=
          deployment::kCanonicalEmptyAdmissionApiVersion ||
      admission.admission_digest().empty() ||
      admission.canonical_bytes().empty() ||
      !store_admission_matches ||
      !deployment::verify_retained_bundle_identity(bundle) ||
      bundle.retained_bundle_id() != admission.retained_bundle_id() ||
      value.retained_bundle_id != admission.retained_bundle_id() ||
      value.cell_graph.cell_id != admission.cell_id() ||
      value.cell_graph.graph_revision != admission.graph_revision()) {
    Fail("admission", core::ProblemKind::mismatch);
  }
}

ManagerBootstrapIntentDTO ManagerIntent(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission,
    const BootstrapId& bootstrap_id) {
  ManagerBootstrapIntentDTO intent{
      bootstrap_id,
      BootstrapGeneration(1U),
      admission.cell_id(),
      admission.retained_bundle_id(),
      admission.graph_revision(),
      {},
  };
  if (!intent.valid() || !HasCoordinatorBootstrapIdShape(bootstrap_id)) {
    Fail("bootstrap_intent", core::ProblemKind::invalid_value);
  }
  return intent;
}

ProjectionBootstrapIntentDTO SceneIntent(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission,
    const ManagerBootstrapIntentDTO& manager_intent) {
  ProjectionBootstrapIntentDTO intent{
      manager_intent.bootstrap_id,
      manager_intent.bootstrap_generation,
      manager_intent.cell_id,
      admission.retained_bundle().value(),
      {},
  };
  if (!intent.valid() || !intent.execution_host_bindings.empty()) {
    Fail("scene_bootstrap_intent", core::ProblemKind::invalid_value);
  }
  return intent;
}

bool IntentExactlyMatchesAdmission(
    const ManagerBootstrapIntentDTO& intent,
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission) {
  return intent.valid() &&
         HasCoordinatorBootstrapIdShape(intent.bootstrap_id) &&
         intent.bootstrap_generation == BootstrapGeneration(1U) &&
         intent.cell_id == admission.cell_id() &&
         intent.canonical_empty_retained_bundle_id ==
             admission.retained_bundle_id() &&
         intent.canonical_empty_graph_revision ==
             admission.graph_revision() &&
         intent.execution_host_bindings.empty();
}

bool TargetExactlyMatches(
    const ManagerBootstrapAcceptedTargetDTO& target,
    const ManagerBootstrapIntentDTO& intent) {
  return target.valid() &&
         target.bootstrap_id == intent.bootstrap_id &&
         target.bootstrap_generation == intent.bootstrap_generation &&
         target.canonical_empty_target.retained_bundle_id ==
             intent.canonical_empty_retained_bundle_id &&
         target.canonical_empty_target.graph_revision ==
             intent.canonical_empty_graph_revision;
}

ActiveBundlePublicationRequestDTO PublicationRequest(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target) {
  ActiveBundlePublicationRequestDTO request{
      BootstrapPublicationTransactionDTO{
          intent.bootstrap_id,
          intent.bootstrap_generation,
      },
      target.canonical_empty_target,
      intent.canonical_empty_retained_bundle_id,
      intent.canonical_empty_graph_revision,
      std::nullopt,
      BootstrapSemanticDigest(
          kMaterializationDigestDomain,
          admission,
          intent,
          target.canonical_empty_target,
          "native_materialization_count"),
  };
  if (!request.valid()) {
    Fail("publication_request", core::ProblemKind::invalid_value);
  }
  return request;
}

bool IsExactGenerationOneReceipt(
    const ActiveBundlePublicationReceiptDTO& receipt,
    const ActiveBundlePublicationRequestDTO& request) {
  return receipt.valid() &&
         receipt.publication_generation ==
             ActiveBundlePublicationGeneration(1U) &&
         receipt.request == request;
}

std::optional<ActiveBundlePublicationReceiptDTO> ReadPublicationHead(
    ExternallyProvisionedManagerStores& stores,
    const ActiveBundlePublicationRequestDTO& expected_request) {
  const auto inventory =
      stores.active_bundle_publication_store().VerifyIntegrity();
  if (inventory.cell_id != stores.cell_id()) {
    Fail("publication_store.cell_id", core::ProblemKind::mismatch);
  }
  if (inventory.receipt_count == 0 &&
      inventory.current_generation.value() == 0U) {
    return std::nullopt;
  }
  if (inventory.receipt_count != 1 ||
      inventory.current_generation !=
          ActiveBundlePublicationGeneration(1U)) {
    Fail("publication_store", core::ProblemKind::mismatch);
  }
  const auto read =
      stores.active_bundle_publication_store().ReadActiveBundlePublication(
          inventory.current_generation);
  if (!read.ok() ||
      !IsExactGenerationOneReceipt(read.value(), expected_request)) {
    Fail("publication_head", core::ProblemKind::mismatch);
  }
  return read.value();
}

bool ZeroNativeEvidenceExactlyMatches(
    const ProjectionBootstrapEvidenceDTO& evidence,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target) {
  return intent.execution_host_bindings.empty() &&
         evidence.matches_bootstrap(
             intent.bootstrap_id,
             intent.bootstrap_generation,
             target.canonical_empty_target) &&
         evidence.rebuild_results.empty() &&
         evidence.candidate_aggregate_health.native_projection_health
             .empty();
}

void RequireExactZeroNativeEvidence(
    const ProjectionBootstrapEvidenceDTO& evidence,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target) {
  if (!ZeroNativeEvidenceExactlyMatches(evidence, intent, target)) {
    Fail("bootstrap_evidence", core::ProblemKind::invalid_value);
  }
}

void RequireExactZeroNativeFinalHealth(
    const core::ProjectionAggregateHealthDTO& health,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target,
    const ProjectionBootstrapEvidenceDTO& evidence) {
  if (!health.matches_bootstrap(
          intent.bootstrap_id,
          intent.bootstrap_generation,
          target.canonical_empty_target) ||
      !health.healthy_for_target(target.canonical_empty_target) ||
      !health.native_projection_health.empty() ||
      !evidence.final_health_bindings_match(health)) {
    Fail("finalized_aggregate_health", core::ProblemKind::invalid_value);
  }
}

ManagerBootstrapAcceptedTargetDTO AcceptedTarget(
    const ProjectionBootstrapAcceptedDTO& accepted,
    const ManagerBootstrapIntentDTO& intent) {
  ManagerBootstrapAcceptedTargetDTO target{
      accepted.bootstrap_id,
      accepted.bootstrap_generation,
      accepted.canonical_empty_target,
  };
  if (!accepted.valid() ||
      accepted.bootstrap_id != intent.bootstrap_id ||
      accepted.bootstrap_generation != intent.bootstrap_generation ||
      accepted.cell_id != intent.cell_id ||
      !TargetExactlyMatches(target, intent)) {
    Fail("scene_owner.begin", core::ProblemKind::mismatch);
  }
  return target;
}

ManagerBootstrapAcceptedTargetDTO AcceptedTarget(
    const ProjectionBootstrapStatusDTO& status,
    const ManagerBootstrapIntentDTO& intent) {
  if (!status.presence_valid() ||
      status.bootstrap_id != intent.bootstrap_id ||
      status.bootstrap_generation != intent.bootstrap_generation ||
      status.state != ProjectionBootstrapStatusState::kAccepted ||
      !status.canonical_empty_target.has_value()) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::incomplete);
  }
  ManagerBootstrapAcceptedTargetDTO target{
      status.bootstrap_id,
      status.bootstrap_generation,
      *status.canonical_empty_target,
  };
  if (!TargetExactlyMatches(target, intent)) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::mismatch);
  }
  return target;
}

void RequireReadyPrerequisites(
    core::IManagerSceneProjectionBootstrapPort& scene_owner,
    const ProjectionBootstrapPrerequisiteQueryDTO& query) {
  try {
    const auto status =
        scene_owner.ObserveProjectionBootstrapPrerequisites(query);
    if (!status.ready_for(query)) {
      Fail("scene_owner.prerequisites", core::ProblemKind::not_allowed);
    }
  } catch (const CanonicalEmptyBootstrapCoordinatorError&) {
    throw;
  } catch (const std::exception& error) {
    Fail("scene_owner.prerequisites", core::ProblemKind::integrity_failed,
         StartupCause(error));
  } catch (...) {
    Fail("scene_owner.prerequisites", core::ProblemKind::integrity_failed);
  }
}

ProjectionBootstrapStatusDTO ReadStatus(
    core::IManagerSceneProjectionBootstrapPort& scene_owner,
    const ManagerBootstrapIntentDTO& intent) {
  try {
    auto status = scene_owner.ProjectionBootstrapStatus(
        ProjectionBootstrapStatusQueryDTO{
            intent.bootstrap_id,
            intent.bootstrap_generation,
        });
    if (!status.presence_valid() ||
        status.bootstrap_id != intent.bootstrap_id ||
        status.bootstrap_generation != intent.bootstrap_generation) {
      Fail("scene_owner.bootstrap_status", core::ProblemKind::mismatch);
    }
    return status;
  } catch (const CanonicalEmptyBootstrapCoordinatorError&) {
    throw;
  } catch (const std::exception& error) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::integrity_failed,
         StartupCause(error));
  } catch (...) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::integrity_failed);
  }
}

void RequireExactAcceptedContext(
    const ProjectionBootstrapStatusDTO& status,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target) {
  if (!status.presence_valid() ||
      status.bootstrap_id != intent.bootstrap_id ||
      status.bootstrap_generation != intent.bootstrap_generation ||
      !status.canonical_empty_target.has_value() ||
      *status.canonical_empty_target != target.canonical_empty_target ||
      !status.native_rebuild_observations.empty()) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::mismatch);
  }
}

void RequireExactLaterStatus(
    const ProjectionBootstrapStatusDTO& status,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target,
    const ActiveBundlePublicationRequestDTO& publication_request,
    const std::optional<ActiveBundlePublicationReceiptDTO>& publication_head) {
  RequireExactAcceptedContext(status, intent, target);
  switch (status.state) {
    case ProjectionBootstrapStatusState::kReadyToPublish:
      if (!status.bootstrap_evidence.has_value() ||
          status.publication_receipt.has_value() ||
          status.finalized_aggregate_health.has_value()) {
        Fail("scene_owner.bootstrap_status", core::ProblemKind::invalid_value);
      }
      RequireExactZeroNativeEvidence(
          *status.bootstrap_evidence, intent, target);
      return;
    case ProjectionBootstrapStatusState::kPublished:
      if (!status.bootstrap_evidence.has_value() ||
          !status.publication_receipt.has_value() ||
          status.finalized_aggregate_health.has_value() ||
          !publication_head.has_value() ||
          *status.publication_receipt != *publication_head ||
          !IsExactGenerationOneReceipt(
              *status.publication_receipt, publication_request)) {
        Fail("scene_owner.bootstrap_status", core::ProblemKind::incomplete);
      }
      RequireExactZeroNativeEvidence(
          *status.bootstrap_evidence, intent, target);
      return;
    case ProjectionBootstrapStatusState::kFinalized:
      if (!status.bootstrap_evidence.has_value() ||
          !status.publication_receipt.has_value() ||
          !status.finalized_aggregate_health.has_value() ||
          !publication_head.has_value() ||
          *status.publication_receipt != *publication_head ||
          !IsExactGenerationOneReceipt(
              *status.publication_receipt, publication_request)) {
        Fail("scene_owner.bootstrap_status", core::ProblemKind::incomplete);
      }
      RequireExactZeroNativeEvidence(
          *status.bootstrap_evidence, intent, target);
      RequireExactZeroNativeFinalHealth(
          *status.finalized_aggregate_health,
          intent,
          target,
          *status.bootstrap_evidence);
      return;
    case ProjectionBootstrapStatusState::kAccepted:
    case ProjectionBootstrapStatusState::kRebuilding:
      if (publication_head.has_value()) {
        Fail("scene_owner.bootstrap_status", core::ProblemKind::not_allowed);
      }
      return;
    case ProjectionBootstrapStatusState::kAbsent:
    case ProjectionBootstrapStatusState::kFailedProjectionUncertain:
      return;
  }
}

struct ExactBootstrapObservation final {
  ProjectionBootstrapStatusDTO status;
  std::optional<ActiveBundlePublicationReceiptDTO> publication_head;
};

ExactBootstrapObservation ObserveExactBootstrapPhase(
    core::IManagerSceneProjectionBootstrapPort& scene_owner,
    ExternallyProvisionedManagerStores& stores,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target,
    const ActiveBundlePublicationRequestDTO& publication_request) {
  auto status = ReadStatus(scene_owner, intent);
  auto publication_head =
      ReadPublicationHead(stores, publication_request);

  // Publication is monotonic. Once the exact generation-1 head is observed,
  // retain it and reread only status if that first status could predate the
  // publication. A second Accepted/Rebuilding status after the observed head
  // is genuine contradictory phase evidence and fails closed.
  if (publication_head.has_value() &&
      (status.state == ProjectionBootstrapStatusState::kAccepted ||
       status.state == ProjectionBootstrapStatusState::kRebuilding)) {
    status = ReadStatus(scene_owner, intent);
  }

  RequireExactAcceptedContext(status, intent, target);
  RequireExactLaterStatus(
      status, intent, target, publication_request, publication_head);
  return {std::move(status), std::move(publication_head)};
}

PersistedManagerBootstrapAcceptedTarget PersistAcceptedTarget(
    ExternallyProvisionedManagerStores& stores,
    const ManagerBootstrapIntentDTO& intent,
    const ManagerBootstrapAcceptedTargetDTO& target) {
  if (!TargetExactlyMatches(target, intent)) {
    Fail("accepted_target", core::ProblemKind::invalid_value);
  }
  const auto write =
      stores.bootstrap_journal().RecordAcceptedTarget(target);
  if (write.record.accepted_target != target) {
    Fail("journal.accepted_target", core::ProblemKind::mismatch);
  }
  return write.record;
}

}  // namespace

CanonicalEmptyBootstrapCoordinator::CanonicalEmptyBootstrapCoordinator(
    ExternallyProvisionedManagerStores& stores,
    core::IManagerSceneProjectionBootstrapPort& scene_owner) noexcept
    : stores_(stores), scene_owner_(scene_owner) {}

PersistedManagerBootstrapAcceptedTarget
CanonicalEmptyBootstrapCoordinator::BeginOrRecover(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission) {
  VerifyAdmission(stores_.matches_admission(admission), admission);

  // Both stores must remain structurally valid and cell-bound.
  const auto inventory = stores_.StartupInventory();
  if (inventory.bootstrap_journal.cell_id != admission.cell_id() ||
      inventory.active_bundle_publication.cell_id != admission.cell_id()) {
    Fail("stores", core::ProblemKind::mismatch);
  }

  auto snapshot = stores_.bootstrap_journal().ReadSnapshot();
  if (!snapshot.valid() || snapshot.cell_id != admission.cell_id()) {
    Fail("journal", core::ProblemKind::integrity_failed);
  }
  const bool publication_is_empty =
      inventory.active_bundle_publication.receipt_count == 0 &&
      inventory.active_bundle_publication.current_generation.value() == 0U;
  if (!publication_is_empty) {
    Fail("publication_store", core::ProblemKind::not_allowed);
  }

  const auto query = AdmissionQuery(admission);
  ManagerBootstrapIntentDTO intent{
      BootstrapId("invalid"),
      BootstrapGeneration(0U),
      admission.cell_id(),
      admission.retained_bundle_id(),
      admission.graph_revision(),
      {},
  };

  if (snapshot.phase == ManagerBootstrapJournalPhase::kEmpty) {
    if (snapshot.intent.has_value() ||
        snapshot.accepted_target.has_value()) {
      Fail("journal", core::ProblemKind::not_allowed);
    }

    // This first observation must precede identity minting and persistence.
    RequireReadyPrerequisites(scene_owner_, query);
    intent = ManagerIntent(admission, MintBootstrapId());
    const auto write =
        stores_.bootstrap_journal().EnsureIntent(intent);
    if (!write.inserted || write.record.intent != intent) {
      Fail("journal.intent", core::ProblemKind::integrity_failed);
    }
  } else {
    Fail("journal.phase", core::ProblemKind::unsupported);
  }

  auto status = ReadStatus(scene_owner_, intent);
  if (status.state != ProjectionBootstrapStatusState::kAbsent) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::stale);
  }

  // Status absence does not preserve the earlier point observation. Recheck
  // the same owner immediately before its atomic Begin recheck.
  RequireReadyPrerequisites(scene_owner_, query);
  const auto scene_intent = SceneIntent(admission, intent);
  std::optional<ProjectionBootstrapAcceptedDTO> accepted;
  try {
    accepted = scene_owner_.BeginProjectionBootstrap(scene_intent);
  } catch (...) {
    std::optional<core::ErrorDTO> first_cause;
    try {
      std::rethrow_exception(std::current_exception());
    } catch (const std::exception& first) {
      first_cause = StartupCause(first);
    } catch (...) {
    }
    // A lost Begin response is the one ambiguous transport outcome this slice
    // can reconcile. Only an exact accepted status is safe to persist.
    try {
      status = ReadStatus(scene_owner_, intent);
    } catch (const std::exception& second) {
      Fail("scene_owner.bootstrap_status",
           core::ProblemKind::integrity_failed,
           first_cause ? std::move(first_cause)
                       : std::optional<core::ErrorDTO>(StartupCause(second)));
    }
    if (status.state != ProjectionBootstrapStatusState::kAccepted) {
      Fail("scene_owner.begin", core::ProblemKind::incomplete,
           std::move(first_cause));
    }
    return PersistAcceptedTarget(
        stores_, intent, AcceptedTarget(status, intent));
  }
  return PersistAcceptedTarget(
      stores_, intent, AcceptedTarget(*accepted, intent));
}

ProjectionBootstrapStatusDTO
CanonicalEmptyBootstrapCoordinator::AdvanceOrRecover(
    const deployment::CanonicalEmptyRetainedBundleAdmission& admission) {
  VerifyAdmission(stores_.matches_admission(admission), admission);

  const auto inventory = stores_.StartupInventory();
  if (inventory.bootstrap_journal.cell_id != admission.cell_id() ||
      inventory.active_bundle_publication.cell_id != admission.cell_id()) {
    Fail("stores", core::ProblemKind::mismatch);
  }

  const auto snapshot = stores_.bootstrap_journal().ReadSnapshot();
  if (!snapshot.valid() ||
      snapshot.cell_id != admission.cell_id() ||
      snapshot.phase !=
          ManagerBootstrapJournalPhase::kAcceptedTargetPersisted ||
      !snapshot.intent.has_value() ||
      !snapshot.accepted_target.has_value() ||
      !IntentExactlyMatchesAdmission(
          snapshot.intent->intent, admission) ||
      !TargetExactlyMatches(
          snapshot.accepted_target->accepted_target,
          snapshot.intent->intent)) {
    Fail("journal.accepted_target", core::ProblemKind::missing);
  }
  const auto& intent = snapshot.intent->intent;
  const auto& target = snapshot.accepted_target->accepted_target;
  const auto publication_request =
      PublicationRequest(admission, intent, target);
  auto observation = ObserveExactBootstrapPhase(
      scene_owner_, stores_, intent, target, publication_request);
  auto status = std::move(observation.status);
  auto publication_head = std::move(observation.publication_head);

  if (status.state == ProjectionBootstrapStatusState::kAbsent) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::missing);
  }
  if (status.state ==
      ProjectionBootstrapStatusState::kFailedProjectionUncertain) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::stale);
  }
  if (status.state == ProjectionBootstrapStatusState::kFinalized) {
    return status;
  }
  if (status.state == ProjectionBootstrapStatusState::kRebuilding) {
    return status;
  }

  if (status.state == ProjectionBootstrapStatusState::kAccepted) {
    const ProjectionBootstrapRebuildRequestDTO request{
        intent.bootstrap_id,
        intent.bootstrap_generation,
        target.canonical_empty_target,
    };
    if (!request.valid()) {
      Fail("rebuild_request", core::ProblemKind::invalid_value);
    }
    try {
      const ProjectionBootstrapRebuildResultDTO rebuilt =
          scene_owner_.RebuildProjectionBootstrap(request);
      if (!rebuilt.presence_valid() ||
          rebuilt.bootstrap_id != intent.bootstrap_id ||
          rebuilt.bootstrap_generation != intent.bootstrap_generation ||
          rebuilt.canonical_empty_target !=
              target.canonical_empty_target ||
          rebuilt.state !=
              ProjectionBootstrapRebuildResultState::kReadyToPublish ||
          !rebuilt.bootstrap_evidence.has_value()) {
        Fail("scene_owner.rebuild", core::ProblemKind::mismatch);
      }
      RequireExactZeroNativeEvidence(
          *rebuilt.bootstrap_evidence, intent, target);
      ProjectionBootstrapStatusDTO ready{
          intent.bootstrap_id,
          intent.bootstrap_generation,
          ProjectionBootstrapStatusState::kReadyToPublish,
          target.canonical_empty_target,
          {},
          rebuilt.bootstrap_evidence,
          std::nullopt,
          std::nullopt,
          std::nullopt,
      };
      if (!ready.presence_valid()) {
        Fail("scene_owner.rebuild", core::ProblemKind::invalid_value);
      }
      return ready;
    } catch (const CanonicalEmptyBootstrapCoordinatorError&) {
      throw;
    } catch (...) {
      std::optional<core::ErrorDTO> first_cause;
      try {
        std::rethrow_exception(std::current_exception());
      } catch (const std::exception& first) {
        first_cause = StartupCause(first);
      } catch (...) {
      }
      try {
        observation = ObserveExactBootstrapPhase(
            scene_owner_, stores_, intent, target, publication_request);
        status = std::move(observation.status);
        publication_head = std::move(observation.publication_head);
      } catch (const std::exception& second) {
        Fail("scene_owner.bootstrap_status",
             core::ProblemKind::integrity_failed,
             first_cause ? std::move(first_cause)
                         : std::optional<core::ErrorDTO>(StartupCause(second)));
      }
      if (status.state ==
              ProjectionBootstrapStatusState::kRebuilding ||
          status.state ==
              ProjectionBootstrapStatusState::kReadyToPublish ||
          status.state == ProjectionBootstrapStatusState::kPublished ||
          status.state == ProjectionBootstrapStatusState::kFinalized) {
        return status;
      }
      Fail("scene_owner.rebuild", core::ProblemKind::incomplete,
           std::move(first_cause));
    }
  }

  if (status.state == ProjectionBootstrapStatusState::kReadyToPublish) {
    if (!status.bootstrap_evidence.has_value()) {
      Fail("scene_owner.bootstrap_status", core::ProblemKind::incomplete);
    }
    if (!publication_head.has_value()) {
      try {
        const auto published =
            stores_.active_bundle_publication_store().PublishActiveBundle(
                publication_request);
        if (!IsExactGenerationOneReceipt(
                published, publication_request)) {
          Fail("active_publication", core::ProblemKind::mismatch);
        }
        publication_head = published;
      } catch (const CanonicalEmptyBootstrapCoordinatorError&) {
        throw;
      } catch (...) {
        std::optional<core::ErrorDTO> first_cause;
        try {
          std::rethrow_exception(std::current_exception());
        } catch (const std::exception& first) {
          first_cause = StartupCause(first);
        } catch (...) {
        }
        try {
          publication_head =
              ReadPublicationHead(stores_, publication_request);
        } catch (const std::exception& second) {
          Fail("active_publication", core::ProblemKind::integrity_failed,
               first_cause ? std::move(first_cause)
                           : std::optional<core::ErrorDTO>(StartupCause(second)));
        }
        if (!publication_head.has_value()) {
          Fail("active_publication", core::ProblemKind::incomplete,
               std::move(first_cause));
        }
      }
    }
  }

  if (status.state != ProjectionBootstrapStatusState::kReadyToPublish &&
      status.state != ProjectionBootstrapStatusState::kPublished) {
    Fail("scene_owner.bootstrap_status", core::ProblemKind::unsupported);
  }
  if (!status.bootstrap_evidence.has_value() ||
      !publication_head.has_value()) {
    Fail("finalize_request", core::ProblemKind::missing);
  }
  RequireExactZeroNativeEvidence(
      *status.bootstrap_evidence, intent, target);

  const ProjectionBootstrapFinalizeDTO finalize_request{
      intent.bootstrap_id,
      intent.bootstrap_generation,
      target.canonical_empty_target,
      *publication_head,
  };
  if (!finalize_request.valid()) {
    Fail("finalize_request", core::ProblemKind::invalid_value);
  }
  try {
    const ProjectionBootstrapFinalizeResultDTO finalized =
        scene_owner_.FinalizeProjectionBootstrap(finalize_request);
    if (!finalized.presence_valid() ||
        finalized.bootstrap_id != intent.bootstrap_id ||
        finalized.bootstrap_generation != intent.bootstrap_generation ||
        finalized.canonical_empty_target !=
            target.canonical_empty_target ||
        finalized.publication_receipt != *publication_head ||
        finalized.state !=
            ProjectionBootstrapFinalizeResultState::kFinalized ||
        !finalized.bootstrap_evidence.has_value() ||
        !finalized.candidate_aggregate_health.has_value()) {
      Fail("scene_owner.finalize", core::ProblemKind::mismatch);
    }
    RequireExactZeroNativeEvidence(
        *finalized.bootstrap_evidence, intent, target);
    RequireExactZeroNativeFinalHealth(
        *finalized.candidate_aggregate_health,
        intent,
        target,
        *finalized.bootstrap_evidence);
    ProjectionBootstrapStatusDTO complete{
        intent.bootstrap_id,
        intent.bootstrap_generation,
        ProjectionBootstrapStatusState::kFinalized,
        target.canonical_empty_target,
        {},
        finalized.bootstrap_evidence,
        finalized.publication_receipt,
        finalized.candidate_aggregate_health,
        std::nullopt,
    };
    if (!complete.presence_valid()) {
      Fail("scene_owner.finalize", core::ProblemKind::invalid_value);
    }
    return complete;
  } catch (const CanonicalEmptyBootstrapCoordinatorError&) {
    throw;
  } catch (...) {
    std::optional<core::ErrorDTO> first_cause;
    try {
      std::rethrow_exception(std::current_exception());
    } catch (const std::exception& first) {
      first_cause = StartupCause(first);
    } catch (...) {
    }
    try {
      observation = ObserveExactBootstrapPhase(
          scene_owner_, stores_, intent, target, publication_request);
      status = std::move(observation.status);
      publication_head = std::move(observation.publication_head);
    } catch (const std::exception& second) {
      Fail("scene_owner.bootstrap_status",
           core::ProblemKind::integrity_failed,
           first_cause ? std::move(first_cause)
                       : std::optional<core::ErrorDTO>(StartupCause(second)));
    }
    if (status.state == ProjectionBootstrapStatusState::kFinalized) {
      return status;
    }
    Fail("scene_owner.finalize", core::ProblemKind::incomplete,
         std::move(first_cause));
  }
}

}  // namespace manyforge::component_manager
