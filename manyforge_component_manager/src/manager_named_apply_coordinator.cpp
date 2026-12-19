#include "manyforge_component_manager/manager_named_apply_coordinator.hpp"

#include "native_projection_transition_internal.hpp"

#include <manyforge_component_manager/manager_problem.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/apply_affected_scope.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/perception_component.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <set>

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <iterator>
#include <utility>

namespace manyforge::component_manager {
namespace {

namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

constexpr std::size_t kMaximumApplyIdMintAttempts = 4U;

[[nodiscard]] bool SameDeploymentRevision(
    const core::ProjectionRevisionDTO &left,
    const core::ProjectionRevisionDTO &right) noexcept {
  return left.retained_bundle_id == right.retained_bundle_id &&
         left.graph_revision == right.graph_revision;
}

/// Same cell and Scene; the revision is Apply-time evidence only.
[[nodiscard]] bool SameSnapshotScene(
    const core::LogicalSceneSnapshotIdentityDTO &left,
    const core::LogicalSceneSnapshotIdentityDTO &right) noexcept {
  return left.cell_id == right.cell_id &&
         left.revision.scene_id == right.revision.scene_id;
}

// The owner a retained Apply cause names when it carried no other producer.
constexpr std::string_view kApplyProducer = "component_manager";
// The producer of a refusal the Kernel's admission port returned.
constexpr std::string_view kKernelProducer = "kernel";
constexpr std::string_view kInstalledStateUnknown = "actual_installed_state_unknown";

using Error = ManagerNamedApplyCoordinatorError;

[[noreturn]] void Fail(std::string path, const core::ProblemKind kind) {
  throw Error(std::move(path), kind);
}

void Require(const bool condition, std::string path,
             const core::ProblemKind kind) {
  if (!condition) Fail(std::move(path), kind);
}

/// True when `error`'s arm says `effect: none` (the Apply, component-action
/// and request arms carry `effect`; a code without the member does not).
[[nodiscard]] bool EffectIsNone(const core::ErrorDTO &error) {
  switch (error.details.type) {
  case link::ErrorDetails::apply: {
    const auto *details = core::DetailsOf<link::ErrorDetailsApplyT>(error);
    return details != nullptr && details->effect == "none";
  }
  case link::ErrorDetails::component_action: {
    const auto *details =
        core::DetailsOf<link::ErrorDetailsComponentActionT>(error);
    return details != nullptr && details->effect == "none";
  }
  case link::ErrorDetails::invalid_request: {
    const auto *details =
        core::DetailsOf<link::ErrorDetailsInvalidRequestT>(error);
    return details != nullptr && details->effect.has_value() &&
           *details->effect == link::ErrorDetailsControllerCallEffect::none;
  }
  case link::ErrorDetails::peer_transport: {
    const auto *details =
        core::DetailsOf<link::ErrorDetailsPeerTransportT>(error);
    return details != nullptr && details->effect.has_value() &&
          *details->effect == link::ErrorDetailsControllerCallEffect::none;
  }
  default:
    return false;
  }
}

/// Clears the `effect` member of the arms that carry it (a refusal after an
/// earlier release proves no longer "no effect").
void ClearEffect(core::ErrorDTO &error) {
  switch (error.details.type) {
  case link::ErrorDetails::apply:
    if (auto *details = core::DetailsOf<link::ErrorDetailsApplyT>(error))
      details->effect.clear();
    break;
  case link::ErrorDetails::component_action:
    if (auto *details =
            core::DetailsOf<link::ErrorDetailsComponentActionT>(error))
      details->effect.clear();
    break;
  case link::ErrorDetails::invalid_request:
    if (auto *details = core::DetailsOf<link::ErrorDetailsInvalidRequestT>(error))
      details->effect = flatbuffers::nullopt;
    break;
  case link::ErrorDetails::peer_transport:
    if (auto *details = core::DetailsOf<link::ErrorDetailsPeerTransportT>(error))
      details->effect = flatbuffers::nullopt;
    break;
  default:
    break;
  }
}

[[noreturn]] void FailAcknowledgementUncertain(
    const std::exception &error, const std::string_view stage,
    const std::string_view producer) {
  auto cause = ManagerCauseOf<link::ErrorDetailsComponentActionT>(
      error, "manager_command_rejected", producer);
  link::ErrorDetailsApplyT details;
  details.stage = std::string(stage);
  auto out = core::MakeError("apply_acknowledgement_outcome_unknown",
                             std::move(details));
  out.producer = std::string(kApplyProducer);
  core::SetCause(out, std::move(cause));
  throw core::TypedError(std::move(out));
}

/// Throw another owner's typed error, naming the owner that observed it.
[[noreturn]] void FailCause(core::ErrorDTO cause,
                            const std::string_view producer = kApplyProducer) {
  cause.producer = std::string(producer);
  throw core::TypedError(std::move(cause));
}

/// `actual_installed_state_unknown` carrying the fact that is not exact.
[[nodiscard]] core::ErrorDTO InstalledStateProblem(std::string path,
                                                   const core::ProblemKind kind) {
  return core::ProblemError(std::move(path), kind)
      .AsError<link::ErrorDetailsValidationProblemT>(kInstalledStateUnknown,
                                                     std::nullopt,
                                                     kApplyProducer);
}

[[noreturn]] void FailInstalledState(std::string path,
                                     const core::ProblemKind kind) {
  throw core::TypedError(InstalledStateProblem(std::move(path), kind));
}

/// The installed component processes cannot be established exactly.
void RequireInstalledState(const bool condition, std::string path,
                           const core::ProblemKind kind) {
  if (!condition) FailInstalledState(std::move(path), kind);
}

[[nodiscard]] bool IsTerminal(const PersistedManagerApplyStatus &status) {
  return status.terminal_outcome.has_value();
}

/// Marks one Apply lane step (OD-145): set before the step takes
/// operation_mutex_, cleared after it released it.
class StepInProgressScope final {
public:
  explicit StepInProgressScope(std::atomic<bool> &flag) noexcept : flag_(flag) {
    flag_.store(true, std::memory_order_release);
  }
  ~StepInProgressScope() { flag_.store(false, std::memory_order_release); }
  StepInProgressScope(const StepInProgressScope &) = delete;
  StepInProgressScope &operator=(const StepInProgressScope &) = delete;

private:
  std::atomic<bool> &flag_;
};

/// Map one durable terminal outcome to its public result state.
///
/// A terminal failure or unknown-effect operation is never reported as success
/// and never resumes. Published success settles admission; the only failure
/// allowed to settle a transferred parent claim is a known refusal retained at
/// the pre-effect `accepted` phase.
[[nodiscard]] ManagerNamedApplyResultState ResultStateFromTerminal(
    const ManagerApplyTerminalOutcomeDTO &terminal) {
  switch (terminal.state) {
  case ManagerApplyTerminalOutcomeState::kSucceeded:
    return ManagerNamedApplyResultState::kSucceeded;
  case ManagerApplyTerminalOutcomeState::kFailed:
    return ManagerNamedApplyResultState::kFailed;
  case ManagerApplyTerminalOutcomeState::kUnknownEffect:
    return ManagerNamedApplyResultState::kUnknownEffect;
  }
  return ManagerNamedApplyResultState::kUnknownEffect;
}

/// Planned maintenance states its own boundary: only `kFailedBeforeEffect`
/// proves no configuration, runtime, component or Scene change (a claim, the
/// Kernel fence and closed readiness may exist).
[[nodiscard]] ManagerApplyEffectBoundary
MaintenanceBoundary(const ManagerPlannedMaintenanceResult &result) {
  return result.outcome == ManagerPlannedMaintenanceOutcome::kFailedBeforeEffect
             ? ManagerApplyEffectBoundary::kBeforeEffect
             : ManagerApplyEffectBoundary::kUnknown;
}

/// Admission refusals that prove this Apply never had an admission effect: the
/// Kernel refused only after finding no live, released, reconciled or
/// compacted claim for this request, before durable acquisition; or the
/// Manager's channel refused before sending. Refusals that only prove "no NEW
/// claim" (`request_result_expired`, `request_id_conflict`, and the checks made
/// before that lookup: `invalid_request`) are not
/// listed. This is stricter than the `kBeforeEffect` contract (no
/// configuration, runtime, component or Scene change) and so conservative.
[[nodiscard]] bool IsKnownAdmissionRefusal(const std::string_view code) {
  static constexpr std::string_view kCodes[] = {
      "stale_generation", "authoring_not_ready", "request_ledger_full",
      "kernel_owner_unavailable", "installed_process_inspection_pending"};
  return std::find(std::begin(kCodes), std::end(kCodes), code) != std::end(kCodes);
}

/// The effect boundary of one admission failure. No configuration change is
/// ever made on this path, but `kBeforeEffect` is given only for a typed known
/// refusal (this Apply never had an admission effect). A lost or undecodable
/// reply and anything untyped may leave a claim behind and give `kUnknown`.
[[nodiscard]] ManagerApplyEffectBoundary
AdmissionRefusalBoundary(const std::exception &error) {
  const auto *typed = dynamic_cast<const core::TypedError *>(&error);
  if (typed == nullptr) return ManagerApplyEffectBoundary::kUnknown;
  // A call that meets an outstanding exchange is refused before anything is
  // sent (`effect: none`); an exchange that ended without its reply carries
  // no such detail and stays unknown.
  const bool late_host_refusal =
      typed->code() == core::error_codes::kExecutionHostLate &&
      EffectIsNone(typed->error());
  return IsKnownAdmissionRefusal(typed->code()) || late_host_refusal
             ? ManagerApplyEffectBoundary::kBeforeEffect
             : ManagerApplyEffectBoundary::kUnknown;
}

/// The effects of a failed host Apply. Only the host's typed refusals before
/// any effect (an inconsistent candidate, an enabled replaced or removed
/// component) and a host failure the host reports as `effect: none` (caught
/// before it changed anything installed) or as `effect: components_stopped`
/// (it stopped leaving components' processes, whose owners stay installed,
/// OD-610, OD-653 (B)) prove the candidate was never installed or published
/// (a known `failed`); any other failure stays unknown.
[[nodiscard]] ManagerApplyEffectDisposition
PreparationFailureDisposition(const std::exception &error) {
  const auto *typed = dynamic_cast<const core::TypedError *>(&error);
  if (typed == nullptr) return ManagerApplyEffectDisposition::kUnknown;
  const auto *apply = core::DetailsOf<link::ErrorDetailsApplyT>(typed->error());
  return typed->code() == kScenarioCompositionRefusedCode ||
                 typed->code() == "apply_requires_inactive_component" ||
                 EffectIsNone(typed->error()) ||
                 (apply != nullptr && apply->effect == "components_stopped")
             ? ManagerApplyEffectDisposition::kKnown
             : ManagerApplyEffectDisposition::kUnknown;
}

/// The failure's one typed error: the phase code `failure_code`, with `cause`
/// as its typed cause unless the cause is the failure itself (C18).
[[nodiscard]] core::ErrorDTO FailureError(const std::string_view failure_code,
                                          core::ErrorDTO cause) {
  auto error = cause.code == failure_code
                   ? std::move(cause)
                   : [&] {
                       auto outer = core::MakeError(failure_code);
                       core::SetCause(outer, std::move(cause));
                       return outer;
                     }();
  if (error.producer.empty()) error.producer = std::string(kApplyProducer);
  return error;
}

/// Retain one terminal failure whose typed cause another owner returned.
[[nodiscard]] ManagerNamedApplyResult RetainTerminalFailure(
    SqliteManagerApplyJournal &journal,
    const ManagerNamedApplyCoordinator::FailureRecorder &record,
    const PersistedManagerApplyIntent &durable_intent,
    const std::string &failure_code, core::ErrorDTO cause,
    const ManagerApplyEffectDisposition disposition,
    const bool request_replayed,
    const ManagerApplyEffectBoundary boundary = ManagerApplyEffectBoundary::kUnknown) {
  const auto status = journal.ReadStatus(
      durable_intent.intent.apply_id, durable_intent.intent.apply_generation);
  Require(status.has_value(), "journal.status", core::ProblemKind::missing);
  // OD-547 (1): the failure's error recorded whole once, when it is decided;
  // a failure already retained keeps its record's reference (the journal
  // then compares the decision as before).
  auto error = FailureError(failure_code, std::move(cause));
  if (status->terminal_outcome.has_value() &&
      status->terminal_outcome->terminal_outcome.failure.has_value()) {
    const auto &retained = status->terminal_outcome->terminal_outcome.failure->error;
    if (retained.reference != nullptr) core::SetReference(error, *retained.reference);
  } else if (record) {
    error = record(error);
  }
  const ManagerApplyTerminalOutcomeDTO outcome{
      durable_intent.intent.apply_id,
      durable_intent.intent.apply_generation,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      disposition == ManagerApplyEffectDisposition::kKnown
          ? ManagerApplyTerminalOutcomeState::kFailed
          : ManagerApplyTerminalOutcomeState::kUnknownEffect,
      ManagerApplyFailureEvidenceDTO{
          durable_intent.intent_digest,
          DeriveManagerApplyProgress(*status).phase,
          std::move(error),
          disposition,
          boundary},
  };
  Require(outcome.valid(), "journal.terminal_outcome",
          core::ProblemKind::invalid_value);
  const auto retained = journal.EnsureTerminalOutcome(outcome);
  return {durable_intent.intent.apply_id,
          durable_intent.intent.apply_generation,
          ResultStateFromTerminal(retained.record.terminal_outcome),
          request_replayed,
          retained.record.terminal_outcome};
}

/// Retain a failure that is already its own typed error.
[[nodiscard]] ManagerNamedApplyResult RetainTerminalFailure(
    SqliteManagerApplyJournal &journal,
    const ManagerNamedApplyCoordinator::FailureRecorder &record,
    const PersistedManagerApplyIntent &durable_intent, core::ErrorDTO error,
    const ManagerApplyEffectDisposition disposition,
    const bool request_replayed,
    const ManagerApplyEffectBoundary boundary = ManagerApplyEffectBoundary::kUnknown) {
  // The code is copied first: the cause is moved into the by-value parameter
  // before the callee reads its code.
  const std::string failure_code = error.code;
  return RetainTerminalFailure(journal, record, durable_intent, failure_code,
                               std::move(error), disposition, request_replayed,
                               boundary);
}

/// Retain a caught failure: a typed cause keeps its own code and details; any
/// other exception becomes the phase code with its outside text.
[[nodiscard]] ManagerNamedApplyResult RetainTerminalFailure(
    SqliteManagerApplyJournal &journal,
    const ManagerNamedApplyCoordinator::FailureRecorder &record,
    const PersistedManagerApplyIntent &durable_intent,
    const std::string &failure_code, const std::exception &error,
    const ManagerApplyEffectDisposition disposition,
    const bool request_replayed,
    const ManagerApplyEffectBoundary boundary = ManagerApplyEffectBoundary::kUnknown) {
  return RetainTerminalFailure(
      journal, record, durable_intent,
      FailureError(failure_code,
                   ManagerCauseOf<link::ErrorDetailsValidationProblemT>(
                       error, failure_code, kApplyProducer)),
      disposition, request_replayed, boundary);
}

[[nodiscard]] std::shared_ptr<const deployment::RetainedBundle>
LoadBundle(const deployment::IVerifiedRetainedBundleSource &source,
           const core::RetainedBundleId &bundle_id,
           const std::string_view path) {
  auto bundle = source.get_verified(bundle_id);
  Require(bundle != nullptr &&
              deployment::verify_retained_bundle_identity(*bundle) &&
              bundle->retained_bundle_id() == bundle_id,
          std::string(path), core::ProblemKind::integrity_failed);
  return bundle;
}

class ActiveComponentApplyRefusal final : public ManagerProblemError {
public:
  using ManagerProblemError::ManagerProblemError;
};


[[nodiscard]] ManagerApplyFenceExpectationDTO FenceExpectation(
    const ManagerApplyIntentDTO &intent,
    const deployment::RetainedBundle &predecessor,
    const deployment::RetainedBundle &candidate,
    const ManagerActiveRuntimePlanDTO &active_plan,
    SqliteManagerApplyJournal &journal,
    core::IManagerKernelApplyFencePort &kernel_fence,
    IManagerSelectedRuntimeCompositionPort *runtime_composition,
    const deployment::IVerifiedRetainedBundleSource &retained_bundle_source,
    const deployment::SiteFacts &site_facts) {
  if (const auto attempt =
          journal.ReadFenceAttempt(intent.apply_id, intent.apply_generation);
      attempt.has_value()) {
    const auto &fence = attempt->fence_intent;
    return {
        fence.expected_operation_resource_generation,
        fence.expected_fence_generation,
        fence.expected_active_control_configurations,
        fence.scope,
    };
  }

  auto scope = deployment::derive_apply_configuration_fence_scope(predecessor,
                                                                  candidate);
  core::ConfigurationFenceAdmissionQueryDTO query{scope};
  Require(query.valid(), "kernel.admission_query",
          core::ProblemKind::invalid_value);

  auto snapshot = kernel_fence.ObserveAdmission(query);
  Require(snapshot.matches(query), "kernel.admission_evidence",
          core::ProblemKind::mismatch);
  Require(SameDeploymentRevision(snapshot.active_projection_revision,
                                 intent.expected_active_projection_revision) &&
              snapshot.active_public_pointer_digest ==
                  active_plan.active_publication
                      .durable_public_pointer_content_digest &&
              snapshot.execution_host_epoch.publication_generation ==
                  active_plan.active_publication.publication_generation,
          "kernel.admission_evidence", core::ProblemKind::mismatch);
  if (runtime_composition != nullptr) {
    const ManagerComponentProcessInventoryRequestDTO inventory_request{
        active_plan.active_publication.request.candidate_projection_revision,
        active_plan.active_publication.publication_generation,
        active_plan.active_publication.durable_public_pointer_content_digest,
        snapshot.execution_host_epoch.runtime_unit_id,
        snapshot.execution_host_epoch.runtime_epoch,
        true};
    const auto inventory =
        runtime_composition->InspectInstalledComponentProcesses(
            inventory_request);
    if (!inventory.ok()) FailCause(inventory.error());
    RequireInstalledState(inventory.value().valid() &&
                              inventory.value().request == inventory_request,
                          "installed_process_inventory",
                          core::ProblemKind::mismatch);
    if (inventory.value().error) FailCause(*inventory.value().error);
    // This observation runs under the held parent admission and before a
    // fence attempt, runtime convergence or Scene staging. A
    // replaced or removed component that is still Active with a live process
    // is disabled first (the server-side orchestration does that); one whose
    // launch processes are gone, or that is faulted, is removed or replaced
    // without a clean Disable, in any Apply. A simulator is left as it is
    // (OD-427): an enabled one is the simulation playing.
    const auto delta =
        deployment::derive_apply_component_delta(predecessor, candidate, site_facts);
    for (const auto &change : delta.components) {
      if (change.disposition !=
              deployment::ApplyComponentDisposition::kReplace &&
          change.disposition != deployment::ApplyComponentDisposition::kRemove)
        continue;
      const auto fact = std::find_if(
          inventory.value().component_lifecycles.begin(),
          inventory.value().component_lifecycles.end(), [&](const auto &row) {
            return row.controllable_component_id ==
                   change.controllable_component_id;
          });
      RequireInstalledState(fact != inventory.value().component_lifecycles.end(),
                            "installed_component_lifecycle",
                            core::ProblemKind::missing);
      const auto &leaving = predecessor.value().cell_graph.controllable_components;
      const auto row = std::find_if(leaving.begin(), leaving.end(), [&](const auto &component) {
        return component.controllable_component_id == change.controllable_component_id;
      });
      Require(row != leaving.end(), "predecessor.controllable_components",
              core::ProblemKind::missing);
      if (LeavingComponentRefusesApply(*row, fact->state,
                                       inventory.value().process_occurrences))
        throw ActiveComponentApplyRefusal(
            "configuration_apply.component_id[" +
                change.controllable_component_id.value() + "]",
            core::ProblemKind::not_allowed);
    }
    std::set<core::ControllableComponentId> restart;
    for (const auto &row : inventory.value().process_occurrences) {
      const bool no_launch = row.process_owner_kind ==
          ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal;
      if (no_launch) {
        const auto verified = ValidateManagerPneumaticNoneProcessOwner(
            predecessor, site_facts, inventory_request, row);
        if (!verified.ok()) FailCause(verified.error());
      }
      RequireInstalledState(row.process_presence != ProcessPresenceState::kUnknown &&
                                row.installed_runtime_identity,
                            "installed_process_identity",
                            core::ProblemKind::missing);
      const auto wanted = deployment::derive_component_runtime_identity(
          candidate, site_facts, row.controllable_component_id);
      if ((!no_launch && row.process_presence != ProcessPresenceState::kPresent) ||
          wanted != row.installed_runtime_identity)
        restart.insert(row.controllable_component_id);
    }
    for (const auto &component :
         candidate.value().cell_graph.controllable_components) {
      const auto wanted = deployment::derive_component_runtime_identity(
          candidate, site_facts, component.controllable_component_id);
      // One present process, or its local owners (one per gripper target).
      const auto owners = CurrentComponentProcessOwners(
          component.controllable_component_id, wanted, inventory.value().process_occurrences);
      RequireInstalledState(owners.has_value(), "installed_process_owner",
                            core::ProblemKind::duplicate);
      const auto count = *owners;
      if (count == 0)
        restart.insert(component.controllable_component_id);
    }
    std::vector<std::shared_ptr<const deployment::RetainedBundle>>
        terminal_products;
    std::vector<const deployment::RetainedBundle *> source_products;
    const auto old_statuses = journal.ReadStatusInventory();
    for (const auto &row : inventory.value().process_occurrences) {
      if (!restart.contains(row.controllable_component_id))
        continue;
      const auto old_identity = deployment::derive_component_runtime_identity(
          predecessor, site_facts, row.controllable_component_id);
      const auto new_identity = deployment::derive_component_runtime_identity(
          candidate, site_facts, row.controllable_component_id);
      if (old_identity == row.installed_runtime_identity ||
          new_identity == row.installed_runtime_identity)
        continue;
      std::shared_ptr<const deployment::RetainedBundle> source;
      for (const auto &status : old_statuses) {
        if (!status.terminal_outcome ||
            status.terminal_outcome->terminal_outcome.succeeded())
          continue;
        const auto product = retained_bundle_source.get_verified(
            status.intent.intent.candidate_retained_bundle_id);
        if (!product ||
            !deployment::verify_retained_bundle_identity(*product) ||
            product->value().cell_graph.cell_id != intent.cell_id ||
            product->value().cell_graph.graph_revision !=
                status.intent.intent.candidate_graph_revision)
          continue;
        if (deployment::derive_component_runtime_identity(
          *product, site_facts, row.controllable_component_id) ==
            row.installed_runtime_identity) {
          source = product;
          break;
        }
      }
      RequireInstalledState(source != nullptr, "installed_candidate_product",
                            core::ProblemKind::missing);
      if (std::none_of(terminal_products.begin(), terminal_products.end(),
                       [&](const auto &known) {
                         return known->retained_bundle_id() ==
                                source->retained_bundle_id();
                       })) {
        source_products.push_back(source.get());
        terminal_products.push_back(std::move(source));
      }
    }
    const std::vector<core::ControllableComponentId> components(restart.begin(),
                                                                restart.end());
    const auto actual_scope = [&] {
      try {
        return deployment::derive_apply_configuration_fence_scope(
            predecessor, candidate, components, source_products);
      } catch (const deployment::ApplyAffectedScopeError &error) {
        if (error.code().empty()) throw;
        auto refused = core::MakeError(error.code());
        refused.producer = std::string(kApplyProducer);
        throw core::TypedError(std::move(refused));
      }
    }();
    if (actual_scope != scope) {
      query.affected_scope = actual_scope;
      const auto expanded = kernel_fence.ObserveAdmission(query);
      RequireInstalledState(expanded.matches(query) &&
                                expanded.execution_host_epoch ==
                                    snapshot.execution_host_epoch &&
                                expanded.active_projection_revision ==
                                    snapshot.active_projection_revision &&
                                expanded.active_public_pointer_digest ==
                                    snapshot.active_public_pointer_digest,
                            "kernel.admission_evidence",
                            core::ProblemKind::stale);
      snapshot = expanded;
      scope = actual_scope;
    }
  }
  if (snapshot.affected_queued_operation_count != 0U ||
      snapshot.affected_active_operation_count != 0U) {
    throw ManagerNamedApplyBusyError("apply_step",
                                     core::ProblemKind::not_allowed);
  }
  return {
      snapshot.operation_resource_generation,
      snapshot.configuration_fence_generation,
      snapshot.active_control_configurations,
      scope,
  };
}

[[nodiscard]] bool MatchesRequest(const ManagerApplyIntentDTO &intent,
                                  const ManagerNamedApplyRequestDTO &request) {
  // The request attribution is not compared: the same request from another
  // caller or address is the same Apply.
  return intent.scene_initialization == request.scene_initialization &&
         intent.apply_kind == request.apply_kind &&
         intent.request_context == request.request_context &&
         intent.expected_active_projection_revision.retained_bundle_id ==
             request.expected_current_retained_bundle_id &&
         intent.expected_active_projection_revision.graph_revision ==
             request.expected_current_graph_revision &&
         intent.candidate_retained_bundle_id ==
             request.candidate_retained_bundle_id &&
         intent.prepared_activation == request.prepared_activation &&
         intent.expected_admission_generation ==
             request.expected_admission_generation &&
         intent.parent_authoring_claim == request.parent_authoring_claim;
}

[[nodiscard]] core::CellAdmissionClaimIntentDTO
DirectAdmissionIntent(const PersistedManagerApplyIntent &durable) {
  const auto &intent = durable.intent;
  Require(intent.expected_admission_generation.has_value(),
          "intent.expected_admission_generation", core::ProblemKind::missing);
  core::CellAdmissionClaimIntentDTO claim{
      core::CellAdmissionClaimKindDTO::kManagerApply,
      core::ApplicationRole::kManager,
      core::CellAdmissionOwnerTransactionId(intent.apply_id),
      intent.request_context.request_key,
      *intent.expected_admission_generation,
      {},
      std::nullopt,
      std::nullopt,
  };
  Require(core::ValidateCellAdmissionClaimIntent(claim).ok(),
          "intent.admission_claim", core::ProblemKind::invalid_value);
  return claim;
}

[[nodiscard]] core::CellAdmissionClaimDTO RequireHeldAdmission(
    const PersistedManagerApplyIntent &durable,
    core::IKernelCellAdmissionPort &cell_admission) {
  if (durable.intent.parent_authoring_claim.has_value()) {
    const auto &parent = *durable.intent.parent_authoring_claim;
    const auto receipt = cell_admission.GetCellAdmissionRecoveryReceipt(
        {parent.intent, parent, std::nullopt});
    if (!receipt.ok()) {
      FailCause(receipt.error(), kKernelProducer);
    }
    Require(receipt.value().status ==
                    core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact &&
                receipt.value().matched_claim == parent,
            "kernel.recovery_receipt", core::ProblemKind::mismatch);
    return parent;
  }

  const auto intent = DirectAdmissionIntent(durable);
  const core::CellAdmissionRecoveryReceiptQueryDTO query{
      intent, std::nullopt, std::nullopt};
  const auto receipt = cell_admission.GetCellAdmissionRecoveryReceipt(query);
  if (!receipt.ok()) {
    FailCause(receipt.error(), kKernelProducer);
  }
  if (receipt.value().status ==
          core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact &&
      receipt.value().matched_claim.has_value()) {
    return *receipt.value().matched_claim;
  }
  Require(receipt.value().status ==
              core::CellAdmissionRecoveryReceiptStatusDTO::kUnknown,
          "kernel.recovery_receipt", core::ProblemKind::mismatch);
  const auto acquired = cell_admission.AcquireManagerApplyClaim(
      intent, durable.intent.candidate_retained_bundle_id);
  if (!acquired.ok()) FailCause(acquired.error(), kKernelProducer);
  return acquired.value();
}

bool ReleaseAdmission(
    const PersistedManagerApplyIntent &durable,
    const PersistedManagerApplyTerminalOutcome &terminal,
    core::IKernelCellAdmissionPort &cell_admission,
    const std::optional<core::CellAdmissionClaimDTO> &original_parent_claim = {},
    const ManagerNamedApplyCoordinator::SuccessfulSettlementPreparation &prepare = {},
    const ManagerApplySettlementAttempt attempt = ManagerApplySettlementAttempt::kInitial) {
  const auto intent = durable.intent.parent_authoring_claim.has_value()
                          ? durable.intent.parent_authoring_claim->intent
                          : DirectAdmissionIntent(durable);
  const auto receipt = cell_admission.GetCellAdmissionRecoveryReceipt(
      {intent, original_parent_claim, std::nullopt});
  if (!receipt.ok()) {
    FailCause(receipt.error(), kKernelProducer);
  }
  if (receipt.value().status ==
      core::CellAdmissionRecoveryReceiptStatusDTO::kReleasedExact) {
    return true;
  }
  Require(receipt.value().status ==
                  core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact &&
              receipt.value().matched_claim.has_value(),
          "kernel.recovery_receipt", core::ProblemKind::missing);
  const auto &claim = *receipt.value().matched_claim;
  if (terminal.terminal_outcome.succeeded() && prepare &&
      !prepare(durable.intent, attempt))
    return false;
  const auto settlement_kind = durable.intent.parent_authoring_claim.has_value()
                                   ? core::CellAdmissionSettlementKindDTO::kOwnerCommit
                                   : core::CellAdmissionSettlementKindDTO::kTerminalEffectsSettled;
  const core::CellAdmissionClaimReleaseDTO release{
      claim.intent.owner_role,
      claim.intent.owner_transaction_id,
      claim.intent.request_key,
      claim.acquired_admission_generation,
      claim.claim_generation,
      {settlement_kind, terminal.terminal_outcome_digest},
  };
  // The execution host acts on the Apply's outcome; it reads no Manager store.
  const auto released = cell_admission.ReleaseManagerApplyClaim(
      release, {durable.intent.apply_id, durable.intent.apply_generation,
                terminal.terminal_outcome.succeeded()});
  if (!released.ok()) FailCause(released.error(), kKernelProducer);
  return true;
}

} // namespace

bool PneumaticNoneComponentBindingsQualify(
    const std::vector<core::ControlBindingDTO> &bindings,
    const std::vector<deployment::ros2_control_execution_runtime_contract::Configuration::
                          GripperTargetConfiguration> &targets,
    const core::ControlBindingDTO &command) {
  return std::all_of(bindings.begin(), bindings.end(), [&](const core::ControlBindingDTO &entry) {
    if (entry.controllable_component_id != command.controllable_component_id) return true;
    const bool owner_alias = entry.capability_id == core::CapabilityId("tool.gripper.command") ||
                             entry.capability_id == core::CapabilityId("tool.gripper.feedback");
    const auto configured = std::count_if(targets.begin(), targets.end(), [&](const auto &target) {
      return target.command_target_id == entry.command_target_id;
    });
    if (!owner_alias || entry.provider_runtime_unit_id != command.provider_runtime_unit_id ||
        configured != 1)
      return false;
    // One local owner per gripper target (one per jaw pair of a generated
    // tool): another target's bindings are proven by that target's own
    // occurrence.
    if (entry.command_target_id != command.command_target_id) return true;
    // Feedback is the same goal-fenced command-progress owner, never a
    // physical observation. Its own binding/capability identities remain
    // exact verified graph facts sealed by the installed runtime identity.
    // Only those distinct identities may differ from the command route.
    return entry.control_domain_id == command.control_domain_id &&
           entry.resource_bindings == command.resource_bindings &&
           entry.control_interface_contract_id == command.control_interface_contract_id &&
           entry.control_interface_revision == command.control_interface_revision &&
           entry.controller_topology_id == command.controller_topology_id &&
           entry.topology_revision == command.topology_revision &&
           entry.legal_control_route_ids == command.legal_control_route_ids &&
           entry.route_endpoint_projections == command.route_endpoint_projections &&
           entry.provider_instance_id == command.provider_instance_id &&
           entry.provider_manifest_id == command.provider_manifest_id &&
           entry.provider_manifest_revision == command.provider_manifest_revision &&
           entry.state_authority_id == command.state_authority_id &&
           entry.state_authority_class == command.state_authority_class &&
           entry.stop_evidence_policy_id == command.stop_evidence_policy_id &&
           entry.stop_evidence_policy_revision == command.stop_evidence_policy_revision &&
           entry.containment_granularity == command.containment_granularity &&
           entry.runtime_scale_route_qualifications == command.runtime_scale_route_qualifications;
  });
}

core::Result<void> ValidateManagerPneumaticNoneProcessOwner(
    const deployment::RetainedBundle &predecessor, const deployment::SiteFacts &site_facts,
    const ManagerComponentProcessInventoryRequestDTO &request,
    const ManagerComponentProcessOccurrenceDTO &row) {
  try {
    Require(deployment::verify_retained_bundle_identity(predecessor) && request.valid() && row.valid() &&
                request.predecessor_projection_revision.retained_bundle_id == predecessor.retained_bundle_id() &&
                request.predecessor_projection_revision.graph_revision == predecessor.value().cell_graph.graph_revision &&
                row.process_owner_kind == ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal &&
                row.pneumatic_none_owner && row.installed_runtime_identity &&
                row.installed_runtime_identity == deployment::derive_component_runtime_identity(
          predecessor, site_facts, row.controllable_component_id),
            "installed_pneumatic_none_owner", core::ProblemKind::mismatch);
    const auto &graph = predecessor.value().cell_graph;
    const auto component = std::find_if(graph.controllable_components.begin(), graph.controllable_components.end(),
        [&](const auto &entry) { return entry.controllable_component_id == row.controllable_component_id; });
    Require(component != graph.controllable_components.end() &&
                std::find(component->runtime_unit_ids.begin(), component->runtime_unit_ids.end(),
                          request.runtime_unit_id) != component->runtime_unit_ids.end(),
            "installed_pneumatic_none_owner.component_id",
          core::ProblemKind::mismatch);
    const auto &proof = *row.pneumatic_none_owner;
    const auto binding = std::find_if(graph.control_bindings.begin(), graph.control_bindings.end(),
        [&](const auto &entry) { return entry.control_binding_id == proof.control_binding_id; });
    Require(binding != graph.control_bindings.end() &&
                binding->controllable_component_id == row.controllable_component_id &&
                binding->command_target_id == proof.command_target_id &&
                binding->control_binding_revision == proof.control_binding_revision &&
                binding->provider_runtime_unit_id == request.runtime_unit_id &&
                binding->capability_id == core::CapabilityId("tool.gripper.command"),
            "installed_pneumatic_none_owner.control_binding_id",
          core::ProblemKind::mismatch);
    // Decode the immutable selected ROS configuration through its existing
    // strict reader. One local gripper cannot exempt any other physical target
    // hosted by the same component from the unchanged process requirements.
    const auto selected = deployment::ros2_control_execution_runtime_contract::require_component_configuration(
        predecessor, request.runtime_unit_id, row.controllable_component_id);
    Require(selected.motion_target_limits.empty() && !selected.gripper_target_configurations.empty() &&
                std::all_of(selected.gripper_target_configurations.begin(), selected.gripper_target_configurations.end(),
                    [&](const auto &target) {
                      // A lane-free tool (no controller profile) drives its
                      // valve through referenced I/O; it owns no process either.
                      return target.controllable_component_id == row.controllable_component_id &&
                             target.actuation_kind == "pneumatic" &&
                             (target.output_mode == core::GripperOutputMode::kNone ||
                              (target.pneumatic_io && selected.controller_profiles.empty()));
                    }),
            "installed_pneumatic_none_owner.gripper_target_configuration",
          core::ProblemKind::not_allowed);
    Require(PneumaticNoneComponentBindingsQualify(graph.control_bindings,
                                                  selected.gripper_target_configurations, *binding),
            "installed_pneumatic_none_owner.control_bindings",
          core::ProblemKind::not_allowed);
    return core::Result<void>::Ok();
  } catch (const core::TypedError &inner) {
    // The boundary's code stays; the inner typed refusal is its cause (C18).
    auto error = core::MakeError(kInstalledStateUnknown,
                                 core::ErrorReason::pneumatic_none_owner_mismatch);
    error.producer = std::string(kApplyProducer);
    core::SetCause(error, inner.error());
    return core::Result<void>::Err(std::move(error));
  } catch (const std::exception &error) {
    return core::Result<void>::Err(ManagerCauseOf<link::ErrorDetailsValidationProblemT>(
        error, kInstalledStateUnknown, kApplyProducer,
        core::ErrorReason::pneumatic_none_owner_mismatch));
  }
}

bool ManagerNamedApplyRequestDTO::valid() const noexcept {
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
         apply_kind.has_value() && request_attribution.has_value() &&
         request_attribution->locally_valid() &&
         (direct || parent) && !request_context.source_label.empty() &&
         core::IsExactLowercaseSha256Digest(deployment_revision.value()) &&
         !expected_current_retained_bundle_id.empty() &&
         !expected_current_graph_revision.empty() &&
         !candidate_retained_bundle_id.empty() && prepared_activation.valid();
}

ManagerNamedApplyCoordinator::ManagerNamedApplyCoordinator(
    SqliteManagerApplyJournal &apply_journal,
    IManagerActiveRuntimePlanSource &active_plan_source,
    const deployment::IVerifiedRetainedBundleSource &retained_bundle_source,
    const deployment::IVerifiedRetainedProductArtifactSource &artifact_source,
    core::IActiveBundlePublicationStore &publication_store,
    core::IManagerSceneProjectionMaintenancePort &scene_owner,
    core::IManagerKernelApplyFencePort &kernel_fence,
    core::IKernelCellAdmissionPort &cell_admission,
    IManagerSelectedRuntimeCompositionPort &runtime_composition,
    IRuntimeUnitProcessPort &process_port,
    IRuntimeUnitProgressPort &progress_port,
    ManagerPlannedMaintenanceCoordinator &planned_maintenance,
    std::string operating_system,
    std::vector<std::string> launch_environment_contracts,
    RuntimeObservationReducer::Clock clock_ns, ApplyIdFactory apply_id_factory,
    ApplyProgressObserver apply_progress_observer,
    SuccessfulSettlementPreparation successful_settlement_preparation,
    deployment::SiteFacts site_facts, FailureRecorder failure_recorder)
    : apply_journal_(apply_journal), active_plan_source_(active_plan_source),
      retained_bundle_source_(retained_bundle_source),
      artifact_source_(artifact_source), publication_reader_(publication_store),
      scene_owner_(scene_owner), kernel_fence_(kernel_fence),
      cell_admission_(cell_admission),
      runtime_composition_port_(runtime_composition),
      apply_id_factory_(std::move(apply_id_factory)),
      apply_progress_observer_(std::move(apply_progress_observer)),
      successful_settlement_preparation_(std::move(successful_settlement_preparation)),
      site_facts_(std::move(site_facts)),
      failure_recorder_(std::move(failure_recorder)),
      fence_coordinator_(apply_journal_, kernel_fence_, site_facts_),
      planned_maintenance_(planned_maintenance),
      runtime_coordinator_(apply_journal_, publication_store, artifact_source,
                           process_port, progress_port,
                           std::move(operating_system),
                           std::move(launch_environment_contracts),
                           std::move(clock_ns)),
      runtime_composition_coordinator_(apply_journal_, runtime_composition),
      selected_bundle_coordinator_(apply_journal_, publication_store,
                                   scene_owner),
      fence_release_coordinator_(apply_journal_, kernel_fence_, scene_owner) {
  Require(static_cast<bool>(apply_id_factory_), "apply_id_factory",
          core::ProblemKind::missing);
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::PendingSettlementResult(
    const ManagerApplyIntentDTO &intent, const bool replayed) const {
  return {intent.apply_id, intent.apply_generation,
          ManagerNamedApplyResultState::kPending, replayed, std::nullopt, true};
}

bool ManagerNamedApplyCoordinator::SettleSuccessfulAdmission(
    const PersistedManagerApplyIntent &durable,
    const PersistedManagerApplyTerminalOutcome &terminal,
    const ManagerApplySettlementAttempt attempt) {
  const auto &intent = durable.intent;
  const bool settled = ReleaseAdmission(durable, terminal, cell_admission_,
      std::nullopt, successful_settlement_preparation_, attempt);
  if (!settled) {
    pending_settlement_ = core::NamedApplyPublicationTransactionDTO{
        intent.apply_id, intent.apply_generation};
    return false;
  }
  pending_settlement_.reset();
  // The claim is released: the success is now answered `succeeded` (OD-387).
  success_settlement_apply_id_.store(0U, std::memory_order_release);
  return true;
}

void ManagerNamedApplyCoordinator::DeferSettlement(const ManagerApplyIntentDTO &intent,
                                                   const std::exception &error) {
  const auto cause = ManagerCauseOf<link::ErrorDetailsComponentActionT>(
      error, "manager_command_rejected", kApplyProducer);
  last_settlement_retry_error_ = core::ErrorJson(cause);
  core::LogLine(core::LogSeverity::kWarning,
                core::LogText("Manager Apply ", intent.apply_id.value(),
                              ": its admission claim release did not settle "
                              "and is retried on the heartbeat: ",
                              *last_settlement_retry_error_),
                cause.code);
  pending_settlement_ = core::NamedApplyPublicationTransactionDTO{
      intent.apply_id, intent.apply_generation};
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::RetainPreEffectFailure(
    const PersistedManagerApplyIntent &durable, core::ErrorDTO error,
    const ManagerApplyEffectDisposition disposition,
    const ManagerApplyEffectBoundary boundary, const bool request_replayed) {
  const auto &intent = durable.intent;
  auto result = RetainTerminalFailure(apply_journal_, failure_recorder_, durable, std::move(error),
                                      disposition, request_replayed, boundary);
  if (disposition == ManagerApplyEffectDisposition::kKnown) {
    const auto terminal = apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation);
    Require(terminal.has_value(), "journal.terminal_outcome",
            core::ProblemKind::missing);
    try {
      ReleaseAdmission(durable, *terminal, cell_admission_);
    } catch (const std::exception &error) {
      // The failure is written; the heartbeat retries the release (OD-188 P1).
      DeferSettlement(intent, error);
    }
  }
  return result;
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::EndApplyByManager(
    const PersistedManagerApplyIntent &durable, core::ErrorDTO error) {
  const auto &intent = durable.intent;
  // Before the fence attempt only reads and this Apply's own claim happened
  // (preflight, claim lookup/acquire, plan, continuity, inventory reads).
  if (!apply_journal_.ReadFenceAttempt(intent.apply_id, intent.apply_generation))
    return RetainPreEffectFailure(durable, std::move(error),
                                  ManagerApplyEffectDisposition::kKnown,
                                  ManagerApplyEffectBoundary::kBeforeEffect, true);
  return RetainTerminalFailure(apply_journal_, failure_recorder_, durable, std::move(error),
                               ManagerApplyEffectDisposition::kUnknown, true);
}

std::unique_lock<std::mutex> ManagerNamedApplyCoordinator::TryLockUnlessStepInProgress() {
  // One look, no wait: the flag shows a lane step; the single try also
  // refuses when the lane took the lock between that look and this one.
  std::unique_lock lock(operation_mutex_, std::defer_lock);
  if (!step_in_progress_.load(std::memory_order_acquire))
    static_cast<void>(lock.try_lock());
  return lock;
}

namespace {
[[noreturn]] void ThrowApplyBusy() {
  link::ErrorDetailsApplyT details;
  details.effect = "none";
  auto busy = core::MakeError("apply_busy", std::move(details));
  busy.producer = std::string(kApplyProducer);
  throw core::TypedError(std::move(busy));
}
} // namespace

std::unique_lock<std::mutex> ManagerNamedApplyCoordinator::LockUnlessStepInProgress() {
  auto lock = TryLockUnlessStepInProgress();
  if (!lock.owns_lock()) ThrowApplyBusy();
  return lock;
}

bool ManagerNamedApplyCoordinator::SuccessSettlementPending(
    const core::ApplyId &apply_id) const noexcept {
  return success_settlement_apply_id_.load(std::memory_order_acquire) == apply_id.value();
}

std::optional<core::ApplyId>
ManagerNamedApplyCoordinator::SuccessSettlementPendingApply() const noexcept {
  const auto apply_id = success_settlement_apply_id_.load(std::memory_order_acquire);
  if (apply_id == 0U) return std::nullopt;
  return core::ApplyId(apply_id);
}

std::optional<core::NamedApplyPublicationTransactionDTO>
ManagerNamedApplyCoordinator::PendingSettlementForHeartbeat() {
  std::unique_lock lock(operation_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) return std::nullopt;
  return pending_settlement_;
}

std::optional<ManagerNamedApplyResult>
ManagerNamedApplyCoordinator::RetryPendingSettlementOnHeartbeat(
    const core::NamedApplyPublicationTransactionDTO &expected) {
  // The independent heartbeat may not wait behind active Apply/Scene effects.
  // Keep the same pending reference for its next ordinary cadence instead.
  const StepInProgressScope step(step_in_progress_);
  std::unique_lock lock(operation_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) return std::nullopt;
  if (!pending_settlement_ || *pending_settlement_ != expected) return std::nullopt;
  const auto reference = *pending_settlement_;
  const ManagerNamedApplyResult still_pending{reference.apply_id, reference.apply_generation,
      ManagerNamedApplyResultState::kPending, true, std::nullopt, true};
  try {
    const auto durable = apply_journal_.ReadIntent(reference.apply_id, reference.apply_generation);
    const auto terminal = apply_journal_.ReadTerminalOutcome(reference.apply_id, reference.apply_generation);
    Require(durable && terminal, "journal", core::ProblemKind::missing);
    if (terminal->terminal_outcome.succeeded()) {
      if (!SettleSuccessfulAdmission(*durable, *terminal,
                                    ManagerApplySettlementAttempt::kOrdinaryHeartbeat))
        return still_pending;
    } else {
      // A known before-effect failure's release (retain_pre_effect_failure).
      Require(ReleaseAdmission(*durable, *terminal, cell_admission_),
              "kernel.admission_claim", core::ProblemKind::mismatch);
      pending_settlement_.reset();
    }
    if (captured_apply_inputs_ && captured_apply_inputs_->apply_id == reference.apply_id &&
        captured_apply_inputs_->apply_generation == reference.apply_generation)
      captured_apply_inputs_.reset();
    return ManagerNamedApplyResult{reference.apply_id, reference.apply_generation,
        ResultStateFromTerminal(terminal->terminal_outcome), true, terminal->terminal_outcome};
  } catch (const std::exception &error) {
    // OD-188 P1: the terminal outcome is written; only the release is left.
    // It stays pending and the next heartbeat retries it until it settles.
    // Each distinct failure is logged once, with its typed code.
    const auto cause = ManagerCauseOf<link::ErrorDetailsComponentActionT>(
        error, "manager_command_rejected", kApplyProducer);
    auto text = core::ErrorJson(cause);
    if (last_settlement_retry_error_ != text) {
      core::LogLine(core::LogSeverity::kWarning,
                    core::LogText("Manager Apply ", reference.apply_id.value(),
                                  ": admission claim release retry failed: ",
                                  text),
                    cause.code);
      last_settlement_retry_error_ = std::move(text);
    }
    return still_pending;
  }
}

core::ApplyId ManagerNamedApplyCoordinator::MintApplyId() {
  for (std::size_t attempt = 0U; attempt < kMaximumApplyIdMintAttempts;
       ++attempt) {
    auto apply_id = apply_id_factory_();
    if (apply_id.nonzero() &&
        !apply_journal_.ReadApplyGenerationHighWater(apply_id).has_value()) {
      return apply_id;
    }
  }
  Fail("apply_id", core::ProblemKind::invalid_value);
}

bool ManagerNamedApplyCoordinator::HasOriginalConfigurationCapture(
    const ManagerApplyIntentDTO &intent) const {
  if (!captured_apply_inputs_ ||
      !captured_apply_inputs_->original_parent_claim ||
      !captured_apply_inputs_->original_predecessor_publication ||
      captured_apply_inputs_->apply_id != intent.apply_id ||
      captured_apply_inputs_->apply_generation != intent.apply_generation ||
      !captured_apply_inputs_->predecessor || !captured_apply_inputs_->candidate)
    return false;
  const auto stored = apply_journal_.ReadIntent(intent.apply_id, intent.apply_generation);
  const auto &captured = *captured_apply_inputs_;
  Require(stored && stored->intent == intent &&
              captured.predecessor->retained_bundle_id() == intent.expected_active_projection_revision.retained_bundle_id &&
              captured.candidate->retained_bundle_id() == intent.candidate_retained_bundle_id &&
              captured.original_predecessor_publication->valid() &&
              core::SameActiveDeployment(captured.original_predecessor_publication->request.candidate_projection_revision,
                                         intent.expected_active_projection_revision),
          "captured_inputs", core::ProblemKind::mismatch);
  if (intent.parent_authoring_claim) {
    Require(captured.original_parent_claim == intent.parent_authoring_claim,
            "captured_inputs.parent_authoring_claim",
            core::ProblemKind::mismatch);
  } else {
    Require(captured.original_parent_claim->intent == DirectAdmissionIntent(*stored),
            "captured_inputs.parent_authoring_claim",
            core::ProblemKind::mismatch);
  }
  return true;
}

core::QualifiedSceneConfigurationAdoptionRequestDTO
ManagerNamedApplyCoordinator::CaptureOriginalConfigurationAdoption(
    const ManagerApplyIntentDTO &intent,
    const std::optional<core::ApplyFenceAcquireAttemptQueryDTO> &staging_attempt) {
  Require(HasOriginalConfigurationCapture(intent), "captured_inputs",
          core::ProblemKind::missing);
  const auto &captured = *captured_apply_inputs_;
  const auto status = apply_journal_.ReadStatus(intent.apply_id, intent.apply_generation);
  Require(status && status->fence_attempt && status->fence_acceptance &&
              status->latest_runtime_staged_ready && status->affected_scope &&
              status->intent.intent == intent &&
              status->fence_acceptance->fence_attempt_digest == status->fence_attempt->fence_attempt_digest,
          "journal.status", core::ProblemKind::missing);
  const auto &claim = *captured.original_parent_claim;
  const core::CellAdmissionRecoveryReceiptQueryDTO claim_query{claim.intent, claim, std::nullopt};
  const auto claim_receipt = cell_admission_.GetCellAdmissionRecoveryReceipt(claim_query);
  Require(core::ValidateCellAdmissionRecoveryReceiptQuery(claim_query).ok() && claim_receipt.ok() &&
              core::ValidateCellAdmissionRecoveryReceipt(claim_receipt.value()).ok() &&
              claim_receipt.value().status == core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact &&
              claim_receipt.value().matched_claim == claim &&
              !claim_receipt.value().matched_release,
          "kernel.recovery_receipt", core::ProblemKind::mismatch);
  const auto &fence = status->fence_acceptance->accepted_fence;
  const core::ConfigurationFenceStatusQueryDTO query{
      {intent.apply_id, intent.apply_generation}, fence.configuration_fence_id,
      fence.configuration_fence_generation, fence.captured_scope};
  Require(query.valid(), "kernel.fence_status_query",
          core::ProblemKind::invalid_value);
  if (staging_attempt) {
    Require(staging_attempt->valid() &&
                staging_attempt->persisted_intent == status->fence_attempt->fence_intent &&
                staging_attempt->persisted_attempt_digest == status->fence_attempt->fence_attempt_digest &&
                staging_attempt->persisted_intent.owner_request_context == intent.request_context &&
                staging_attempt->persisted_intent.owner_transaction == query.owner_transaction &&
                staging_attempt->persisted_intent.scope == query.expected_scope,
            "journal.fence_attempt", core::ProblemKind::mismatch);
    // Observe the real ledger directly, without Acquire retry/persistence or
    // candidate-installed release reconciliation.
    const auto held = kernel_fence_.ReconcileAcquireAttempt(*staging_attempt);
    Require(held.matches(*staging_attempt) &&
                held.state == core::ApplyFenceAcquireAttemptReconcileState::kAcceptedExact &&
                held.admission_fenced && held.accepted_fence == fence &&
                held.execution_host_epoch.publication_generation ==
                    captured.original_predecessor_publication->publication_generation &&
                std::any_of(status->latest_runtime_staged_ready->staged_ready.runtime_units.begin(),
                            status->latest_runtime_staged_ready->staged_ready.runtime_units.end(),
                            [&](const auto &runtime) {
                              return runtime.valid() && runtime.runtime_unit_id == held.execution_host_epoch.runtime_unit_id;
                            }),
            "kernel.acquire_attempt", core::ProblemKind::mismatch);
  } else {
    const auto held = kernel_fence_.QueryStatus(query);
    Require(held.matches(query) && held.state == core::ConfigurationFenceState::kHeld && held.admission_fenced,
            "kernel.fence_status", core::ProblemKind::mismatch);
  }
  return {{{intent.apply_id, intent.apply_generation}, claim, query},
      *captured.original_predecessor_publication, intent.expected_active_projection_revision,
      {intent.expected_active_projection_revision.scene_revision, intent.cell_id}, captured.candidate->value(),
      detail::DeriveCandidateNativeProjectionBindings(captured.candidate->value(),
          status->latest_runtime_staged_ready->staged_ready),
      captured.original_configuration_adoption
          ? captured.original_configuration_adoption->invalidated_perception_components
          : deployment::perception_observed_set_invalidations(
                *captured.predecessor, *captured.candidate,
                status->affected_scope->affected_scope.component_delta)};
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::ContinueOriginalConfiguration(
    const PersistedManagerApplyIntent &durable, const bool request_replayed) {
  const auto &intent = durable.intent;
  Require(HasOriginalConfigurationCapture(intent), "captured_inputs",
          core::ProblemKind::missing);
  auto &captured = *captured_apply_inputs_;
  const auto pending = [&] { return ManagerNamedApplyResult{intent.apply_id, intent.apply_generation,
      ManagerNamedApplyResultState::kPending, request_replayed, std::nullopt}; };
  try {
    const auto status = apply_journal_.ReadStatus(intent.apply_id, intent.apply_generation);
    Require(status && status->fence_attempt && status->fence_acceptance,
            "journal.fence_acceptance", core::ProblemKind::missing);
    const core::ApplyFenceAcquireAttemptQueryDTO attempt{
        status->fence_attempt->fence_intent, status->fence_attempt->fence_attempt_digest};
    const core::ProjectionRevisionDTO target{intent.candidate_retained_bundle_id,
        intent.candidate_graph_revision, intent.expected_active_projection_revision.scene_revision};
    if (!captured.original_preparation_completed) {
      const auto request = CaptureOriginalConfigurationAdoption(intent, attempt);
      const auto before = publication_reader_.ReadActiveBundlePublication(
          request.expected_predecessor_publication.publication_generation);
      Require(before.ok() && before.value() == request.expected_predecessor_publication,
              "active_publication", core::ProblemKind::stale);
      std::vector<core::ProjectionHealthDTO> health;
      if (!captured.original_scene_stage_consumed) {
        captured.original_configuration_adoption = request;
        captured.original_scene_stage_consumed = true;
        health = scene_owner_.StageOriginalManagerConfigurationAdoption(request, attempt);
        captured.original_scene_stage_completed = true;
      } else {
        Require(captured.original_scene_stage_completed && captured.original_configuration_adoption == request,
                "scene_adoption", core::ProblemKind::stale);
        health = scene_owner_.ReadOriginalManagerConfigurationAdoptionProjectionHealth(request, attempt);
      }
      Require(CaptureOriginalConfigurationAdoption(intent, attempt) == request &&
                  health.size() == request.execution_host_bindings.size(),
              "scene_adoption.execution_host_bindings",
              core::ProblemKind::incomplete);
      const auto after = publication_reader_.ReadActiveBundlePublication(
          request.expected_predecessor_publication.publication_generation);
      Require(after.ok() && after.value() == request.expected_predecessor_publication,
              "active_publication", core::ProblemKind::stale);
      bool ready = true;
      for (std::size_t index = 0; index < health.size(); ++index) {
        const auto &row = health[index];
        Require(row.valid() && row.execution_host_binding == request.execution_host_bindings[index] && !row.error,
                "scene_adoption.projection_health",
                core::ProblemKind::mismatch);
        if (!row.healthy_for_identity(target)) {
          Require(row.state == core::ProjectionHealthState::kRebuilding ||
                      row.state == core::ProjectionHealthState::kUninitialized,
                  "scene_adoption.projection_health",
                  core::ProblemKind::not_allowed);
          ready = false;
        }
      }
      if (!ready) return pending();
      const auto applied = runtime_composition_coordinator_.ApplyOnHost(
          intent.apply_id, intent.apply_generation, *captured.predecessor, *captured.candidate);
      if (captured.original_prepare_acknowledgement && !captured.prepare_acknowledgement_consumed) {
        captured.prepare_acknowledgement_consumed = true;
        captured.original_prepare_acknowledgement(intent, *captured.candidate, applied);
      }
      captured.original_preparation_completed = true;
    }
    if (!captured.original_scene_begin_consumed) {
      const auto request = CaptureOriginalConfigurationAdoption(intent);
      Require(captured.original_scene_stage_completed && captured.original_configuration_adoption == request,
              "scene_adoption", core::ProblemKind::stale);
      captured.original_scene_begin_consumed = true;
      const auto begun = scene_owner_.BeginOriginalManagerConfigurationAdoption(request);
      Require(begun.valid() && begun.apply_id == intent.apply_id && begun.apply_generation == intent.apply_generation &&
                  begun.state == core::ProjectionMaintenanceInitializationState::kInitialized &&
                  begun.ready_for_publication() && !begun.publication_receipt && !begun.effects_unknown && !begun.first_error &&
                  core::SameProjectionIdentity(begun.predecessor_projection_revision,
                                               intent.expected_active_projection_revision) &&
                  core::SameProjectionIdentity(begun.target_projection_revision, target) &&
                  SameSnapshotScene(begun.authoritative_snapshot_identity, request.expected_snapshot_identity) &&
                  begun.execution_host_bindings == request.execution_host_bindings &&
                  CaptureOriginalConfigurationAdoption(intent) == request,
              "scene_initialization", core::ProblemKind::mismatch);
    }
    static_cast<void>(selected_bundle_coordinator_.PublishOriginalConfiguration(
        intent.apply_id, intent.apply_generation, *captured.predecessor, *captured.candidate));
    return FinishOriginalConfigurationPublication(durable, request_replayed);
  } catch (const std::exception &error) {
    if (apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation)) throw;
    // The host's typed refusal of the candidate (nothing installed or
    // published, nothing changed) is a known before-effect failure: like a
    // pre-fence failure it releases its fence and claim at once,
    // so authoring and New work again. Any other failure keeps them.
    const auto disposition = PreparationFailureDisposition(error);
    const bool host_refused = disposition == ManagerApplyEffectDisposition::kKnown &&
                              !captured.original_preparation_completed;
    auto result = RetainTerminalFailure(apply_journal_, failure_recorder_, durable, "configuration_preservation_failed",
        error, disposition, request_replayed,
        host_refused ? ManagerApplyEffectBoundary::kBeforeEffect
                     : ManagerApplyEffectBoundary::kUnknown);
    if (host_refused) {
      try {
        // The release carries the key of the request that causes it: the
        // Apply itself (contract 1.15.2).
        ReleaseFailedApply(intent.apply_id, intent.apply_generation,
            intent.request_context.request_key,
            "manager: execution host refused the candidate before any effect", false);
      } catch (const std::exception &release_error) {
        // The failure stays retained; its fence and claim stay held.
        core::LogLine(core::LogSeverity::kError,
                      core::LogText("Manager Apply ", intent.apply_id.value(),
                                    ": host refusal could not release its "
                                    "fence and claim: ",
                                    release_error.what()));
      }
    }
    return result;
  }
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::FinishOriginalConfigurationPublication(
    const PersistedManagerApplyIntent &durable, const bool request_replayed) {
  const auto &intent = durable.intent;
  Require(HasOriginalConfigurationCapture(intent), "captured_inputs",
          core::ProblemKind::missing);
  try {
    auto &captured = *captured_apply_inputs_;
    Require(captured.original_scene_begin_consumed &&
                captured.original_configuration_adoption,
            "captured_inputs.original_configuration_adoption",
            core::ProblemKind::missing);
    const auto publication = apply_journal_.ReadPublicationReceipt(intent.apply_id, intent.apply_generation);
    Require(publication.has_value(), "journal.publication_receipt",
            core::ProblemKind::missing);
    const auto &receipt = publication->publication.publication_receipt;
    const core::ProjectionRevisionDTO target{intent.candidate_retained_bundle_id,
        intent.candidate_graph_revision, intent.expected_active_projection_revision.scene_revision};
    Require(receipt.matches_named_apply(intent.apply_id, intent.apply_generation, target) &&
                receipt.request.expected_previous_publication_generation ==
                    captured.original_predecessor_publication->publication_generation,
            "journal.publication_receipt", core::ProblemKind::mismatch);
    const auto head = publication_reader_.ReadActiveBundlePublication(receipt.publication_generation);
    Require(head.ok() && head.value() == receipt, "active_publication",
            core::ProblemKind::stale);
    if (!captured.original_scene_complete_consumed) {
      Require(CaptureOriginalConfigurationAdoption(intent) ==
                  *captured.original_configuration_adoption,
              "scene_adoption", core::ProblemKind::stale);
      captured.original_scene_complete_consumed = true;
      const auto completed = scene_owner_.CompleteOriginalManagerConfigurationAdoption(
          *captured.original_configuration_adoption, receipt);
      Require(completed.valid() && completed.apply_id == intent.apply_id && completed.apply_generation == intent.apply_generation &&
                  completed.state == core::ProjectionMaintenanceInitializationState::kCompleted &&
                  core::SamePublicationIdentity(completed.publication_receipt, receipt) &&
                  completed.initial_scene_installed &&
                  !completed.effects_unknown && !completed.first_error &&
                  core::SameProjectionIdentity(completed.predecessor_projection_revision,
                                               intent.expected_active_projection_revision) &&
                  core::SameProjectionIdentity(completed.target_projection_revision, target) &&
                  SameSnapshotScene(completed.authoritative_snapshot_identity,
                                    captured.original_configuration_adoption->expected_snapshot_identity) &&
                  completed.execution_host_bindings == captured.original_configuration_adoption->execution_host_bindings &&
                  CaptureOriginalConfigurationAdoption(intent) == *captured.original_configuration_adoption,
              "scene_initialization", core::ProblemKind::mismatch);
      const auto after = publication_reader_.ReadActiveBundlePublication(receipt.publication_generation);
      Require(after.ok() && after.value() == receipt, "active_publication",
              core::ProblemKind::stale);
      captured.original_scene_completed = completed;
    }
    Require(captured.original_scene_completed.has_value(), "scene_initialization",
            core::ProblemKind::stale);
    // Before the success is journaled (OD-387): status and replay answer
    // `pending` until SettleSuccessfulAdmission released the claim.
    success_settlement_apply_id_.store(intent.apply_id.value(), std::memory_order_release);
    const auto released = fence_release_coordinator_.ReleaseOrRecover(intent.apply_id, intent.apply_generation);
    const auto terminal = apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation);
    Require(terminal.has_value(), "journal.terminal_outcome",
            core::ProblemKind::missing);
    if (!SettleSuccessfulAdmission(durable, *terminal, ManagerApplySettlementAttempt::kInitial))
      return PendingSettlementResult(intent, request_replayed);
    return {intent.apply_id, intent.apply_generation, ManagerNamedApplyResultState::kSucceeded,
        request_replayed, released.durable_terminal_outcome.record.terminal_outcome};
  } catch (const std::exception &error) {
    if (const auto terminal =
            apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation)) {
      // The success is written (it is the last step of the fence release);
      // only the claim release is left: the heartbeat retries it (OD-188 P1).
      if (terminal->terminal_outcome.succeeded()) {
        DeferSettlement(intent, error);
        return PendingSettlementResult(intent, request_replayed);
      }
      success_settlement_apply_id_.store(0U, std::memory_order_release);
      throw;
    }
    success_settlement_apply_id_.store(0U, std::memory_order_release);
    return RetainTerminalFailure(apply_journal_, failure_recorder_, durable, "configuration_settlement_failed",
        error, ManagerApplyEffectDisposition::kUnknown, request_replayed);
  }
}

ManagerNamedApplyResult ManagerNamedApplyCoordinator::AcceptOrReplay(
    const ManagerNamedApplyRequestDTO &request,
    OriginalPrepareAcknowledgement original_prepare_acknowledgement) {
  Require(request.valid(), "request", core::ProblemKind::invalid_value);
  // OD-270: never waits behind an Apply lane step. The journal guards its
  // own reads and the success settlement is a lock-free fact, so a replay is
  // answered without operation_mutex_; any other request is refused
  // `apply_busy` with `effect: none` while a step holds it.
  const auto lock = TryLockUnlessStepInProgress();
  const auto existing =
      apply_journal_.ReadRequest(request.request_context.request_key);
  if (existing.has_value()) {
    Require(MatchesRequest(existing->intent, request),
            "journal.request", core::ProblemKind::mismatch);
    const auto terminal = apply_journal_.ReadTerminalOutcome(
        existing->intent.apply_id, existing->intent.apply_generation);
    // Read after the journal (OD-387): a success whose claim release is
    // still pending replays as pending; a failure whose release is pending
    // replays as the failure it is.
    if (terminal.has_value() && terminal->terminal_outcome.succeeded() &&
        SuccessSettlementPending(existing->intent.apply_id))
      return PendingSettlementResult(existing->intent, true);
    return {existing->intent.apply_id, existing->intent.apply_generation,
            terminal.has_value()
                ? ResultStateFromTerminal(terminal->terminal_outcome)
                : ManagerNamedApplyResultState::kPending,
            true,
            terminal.has_value() ? std::optional(terminal->terminal_outcome)
                                 : std::nullopt};
  }

  if (!lock.owns_lock()) ThrowApplyBusy();
  if (pending_settlement_)
    throw ManagerNamedApplyBusyError("apply_settlement",
                                     core::ProblemKind::not_allowed);

  const auto candidate =
      LoadBundle(retained_bundle_source_, request.candidate_retained_bundle_id,
                 "candidate");
  const auto &candidate_value = candidate->value();
  Require(candidate_value.deployment_revision == request.deployment_revision,
          "candidate_bundle.deployment_revision",
          core::ProblemKind::mismatch);
  Require(candidate_value.cell_graph.cell_id == apply_journal_.cell_id(),
          "candidate_bundle.cell_graph.cell_id", core::ProblemKind::mismatch);
  const auto inventory = apply_journal_.ReadStatusInventory();
  for (const auto &status : inventory) {
    if (!IsTerminal(status)) {
      throw ManagerNamedApplyBusyError("apply_lane",
                                       core::ProblemKind::not_allowed);
    }
  }

  const auto active_plan = active_plan_source_.ReadCurrentPlan();
  Require(active_plan.valid(), "active_plan", core::ProblemKind::invalid_value);
  const auto &active_revision =
      active_plan.active_publication.request.candidate_projection_revision;
  Require(active_revision.retained_bundle_id ==
                  request.expected_current_retained_bundle_id &&
              active_revision.graph_revision ==
                  request.expected_current_graph_revision,
          "active_publication", core::ProblemKind::stale);

  const auto predecessor =
      LoadBundle(retained_bundle_source_, active_revision.retained_bundle_id,
                 "predecessor");
  Require(predecessor->value().cell_graph.cell_id == apply_journal_.cell_id() &&
              predecessor->value().cell_graph.graph_revision ==
                  active_revision.graph_revision,
          "predecessor_bundle", core::ProblemKind::mismatch);

  const auto scene_revision = scene_owner_.CurrentProjectionRevision();
  Require(scene_revision.valid() &&
              SameDeploymentRevision(scene_revision, active_revision),
          "scene_revision", core::ProblemKind::mismatch);

  ManagerApplyIntentDTO intent{
      request.request_context,
      MintApplyId(),
      core::ApplyGeneration(1U),
      apply_journal_.cell_id(),
      scene_revision,
      candidate->retained_bundle_id(),
      candidate_value.cell_graph.graph_revision,
      request.prepared_activation,
      request.expected_admission_generation,
      request.parent_authoring_claim,
      request.scene_initialization,
      request.apply_kind,
      request.request_attribution,
  };
  Require(intent.valid(), "intent", core::ProblemKind::invalid_value);
  const auto durable_intent = apply_journal_.EnsureIntent(intent).record;
  // Claim the exact idle admission before exposing this Apply as pending.
  // Publishing pending closes readiness; doing that first invalidates the
  // admission generation carried by the accepted request itself.
  std::optional<core::CellAdmissionClaimDTO> accepted_claim;
  try {
    accepted_claim = RequireHeldAdmission(durable_intent, cell_admission_);
  } catch (const std::exception &error) {
    // No runtime lifecycle action was issued on this path. Whether an
    // admission claim exists is a separate fact: only a typed known refusal
    // proves no admission effect (AdmissionRefusalBoundary). Any other failure
    // may have left a claim, so its effects are unknown: the Apply is retained
    // as unknown_effect, admission stays closed and nothing releases it.
    const auto boundary = AdmissionRefusalBoundary(error);
    return RetainTerminalFailure(
        apply_journal_, failure_recorder_, durable_intent, "apply_admission_failed", error,
        boundary == ManagerApplyEffectBoundary::kBeforeEffect
            ? ManagerApplyEffectDisposition::kKnown
            : ManagerApplyEffectDisposition::kUnknown,
        false, boundary);
  }
  // Only this fresh call owns these verified inputs; a restarted Manager
  // cannot recreate them.
  captured_apply_inputs_.emplace(CapturedApplyInputs{
      intent.apply_id, intent.apply_generation, predecessor, candidate,
      std::move(original_prepare_acknowledgement)});
  captured_apply_inputs_->original_parent_claim = accepted_claim;
  captured_apply_inputs_->original_predecessor_publication = active_plan.active_publication;
  if (apply_progress_observer_) {
    apply_progress_observer_(durable_intent.intent);
  }
  return {intent.apply_id, intent.apply_generation,
          ManagerNamedApplyResultState::kPending, false, std::nullopt};
}

ManagerNamedApplyResult
ManagerNamedApplyCoordinator::Continue(const ManagerApplyIntentDTO &intent,
                                       const bool request_replayed) {
  Require(intent.valid() && intent.cell_id == apply_journal_.cell_id(),
          "intent", core::ProblemKind::invalid_value);
  const bool original_configuration = HasOriginalConfigurationCapture(intent);
  const auto durable_intent = apply_journal_.EnsureIntent(intent).record;
  if (apply_progress_observer_)
    apply_progress_observer_(durable_intent.intent);

  if (const auto terminal = apply_journal_.ReadTerminalOutcome(
          intent.apply_id, intent.apply_generation);
      terminal.has_value()) {
    if (pending_settlement_ == core::NamedApplyPublicationTransactionDTO{
            intent.apply_id, intent.apply_generation})
      return PendingSettlementResult(intent, request_replayed);
    return {intent.apply_id, intent.apply_generation,
            ResultStateFromTerminal(terminal->terminal_outcome),
            request_replayed, terminal->terminal_outcome};
  }

  if (original_configuration &&
      apply_journal_.ReadPublicationReceipt(intent.apply_id, intent.apply_generation))
    return FinishOriginalConfigurationPublication(durable_intent, request_replayed);

  const auto retain_pre_effect_failure =
      [&](core::ErrorDTO error, const ManagerApplyEffectDisposition disposition,
          const ManagerApplyEffectBoundary boundary) {
        return RetainPreEffectFailure(durable_intent, std::move(error),
                                      disposition, boundary, request_replayed);
      };

  // Reading the current state for the fence changes nothing: before a fence
  // attempt is journaled its failure is known pre-effect and releases the
  // admission claim (core rule 3); after one, its effect stays unknown.
  const auto retain_evidence_failure = [&](const std::exception &error) {
    if (apply_journal_.ReadFenceAttempt(intent.apply_id, intent.apply_generation))
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent, "apply_fence_evidence_failed", error,
          ManagerApplyEffectDisposition::kUnknown, request_replayed);
    return retain_pre_effect_failure(
        FailureError("apply_fence_evidence_failed",
                     ManagerCauseOf<link::ErrorDetailsValidationProblemT>(
                         error, "apply_fence_evidence_failed", kApplyProducer)),
        ManagerApplyEffectDisposition::kKnown,
        ManagerApplyEffectBoundary::kBeforeEffect);
  };

  Require(captured_apply_inputs_.has_value() &&
              captured_apply_inputs_->apply_id == intent.apply_id &&
              captured_apply_inputs_->apply_generation ==
                  intent.apply_generation &&
              captured_apply_inputs_->predecessor != nullptr &&
              captured_apply_inputs_->candidate != nullptr,
          "captured_inputs", core::ProblemKind::missing);
  const auto &predecessor = *captured_apply_inputs_->predecessor;
  const auto &candidate = *captured_apply_inputs_->candidate;

  if (!apply_journal_
           .ReadFenceAttempt(intent.apply_id, intent.apply_generation)
           .has_value()) {
    const auto refusal = planned_maintenance_.Preflight(
        intent, intent.expected_active_projection_revision);
    if (refusal.has_value()) {
      Require(refusal->valid() && refusal->terminal_failure(),
              "planned_maintenance", core::ProblemKind::invalid_value);
      return retain_pre_effect_failure(
          refusal->failure_error, refusal->effect_disposition,
          MaintenanceBoundary(*refusal));
    }
  }

  try {
    static_cast<void>(RequireHeldAdmission(durable_intent, cell_admission_));
  } catch (const std::exception &error) {
    const auto disposition =
        apply_journal_
                .ReadFenceAttempt(intent.apply_id, intent.apply_generation)
                .has_value()
            ? ManagerApplyEffectDisposition::kUnknown
            : ManagerApplyEffectDisposition::kKnown;
    return RetainTerminalFailure(
        apply_journal_, failure_recorder_, durable_intent, "apply_admission_failed", error,
        disposition, request_replayed);
  }

  std::optional<ManagerActiveRuntimePlanDTO> active_plan;
  try {
    active_plan.emplace(active_plan_source_.ReadCurrentPlan());
    Require(active_plan->valid() &&
                SameDeploymentRevision(
                    active_plan->active_publication.request
                        .candidate_projection_revision,
                    intent.expected_active_projection_revision),
            "active_publication", core::ProblemKind::stale);
  } catch (const std::exception &error) {
    return retain_evidence_failure(error);
  }

  const auto host_continuity = VerifyExecutionHostContinuity(
      predecessor, candidate, artifact_source_);
  if (!host_continuity.ok()) {
    return retain_pre_effect_failure(
        host_continuity.error(), ManagerApplyEffectDisposition::kKnown,
        ManagerApplyEffectBoundary::kBeforeEffect);
  }

  std::optional<ManagerApplyFenceExpectationDTO> expectation;
  try {
    expectation.emplace(FenceExpectation(
        intent, predecessor, candidate, *active_plan, apply_journal_,
        kernel_fence_,
        // Component processes and lifecycles live in the execution host.
        // Every Apply whose predecessor runs it inspects them; a predecessor
        // without it has none to inspect.
        std::any_of(active_plan->runtime_units.begin(),
                    active_plan->runtime_units.end(),
                    [](const auto &unit) {
                      return unit.runtime_profile_id.value() ==
                             deployment::
                                 ros2_control_execution_runtime_contract::
                                     kRuntimeProfileId;
                    })
            ? &runtime_composition_port_
            : nullptr,
        retained_bundle_source_, site_facts_));
  } catch (const ActiveComponentApplyRefusal &) {
    auto refused = core::MakeError("apply_requires_inactive_component");
    refused.producer = std::string(kApplyProducer);
    return retain_pre_effect_failure(
        std::move(refused), ManagerApplyEffectDisposition::kKnown,
        ManagerApplyEffectBoundary::kBeforeEffect);
  } catch (const std::exception &error) {
    return retain_evidence_failure(error);
  }

  if (!apply_journal_
           .ReadRuntimeConvergenceIntent(intent.apply_id,
                                         intent.apply_generation)
           .has_value()) {
    // A posted admission close (OD-295 (3)(a)): this incarnation already
    // holds the fence; only the close's result is picked up.
    const bool close_posted = captured_apply_inputs_->maintenance_close_pending;
    std::optional<ManagerApplyFenceAcquireResult> acquired_fence;
    if (!close_posted) try {
      acquired_fence.emplace(fence_coordinator_.AcquireOrRecoverFence(
          intent, predecessor, candidate, *expectation));
    } catch (const ManagerApplyFenceEffectUncertainError &error) {
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent, "apply_fence_effect_unknown",
          error, ManagerApplyEffectDisposition::kUnknown,
          request_replayed);
    } catch (const std::exception &error) {
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent, "apply_fence_acquire_failed",
          error, ManagerApplyEffectDisposition::kKnown,
          request_replayed);
    }
    if (!close_posted &&
        acquired_fence->path !=
            ManagerApplyFenceAcquirePath::kAcquiredFromNewAttempt &&
        acquired_fence->path !=
            ManagerApplyFenceAcquirePath::kRetriedAfterAuthoritativeNotSeen) {
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent, core::MakeError("planned_maintenance_interrupted"),
          ManagerApplyEffectDisposition::kUnknown, request_replayed);
    }

    const auto maintenance = planned_maintenance_.EnterIdleMaintenance(
        intent, intent.expected_active_projection_revision, close_posted);
    captured_apply_inputs_->maintenance_close_pending =
        maintenance.admission_close_pending();
    if (maintenance.valid() && maintenance.admission_close_pending()) {
      // Re-driven when the close's result is in (the host-liveness lane
      // requests the next pass), or at the lane's next pass.
      return {intent.apply_id, intent.apply_generation,
              ManagerNamedApplyResultState::kPending, request_replayed,
              std::nullopt};
    }
    if (!maintenance.valid()) {
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent,
          core::MakeError("planned_maintenance_result_invalid"),
          ManagerApplyEffectDisposition::kUnknown, request_replayed);
    }
    if (maintenance.terminal_failure()) {
      return RetainTerminalFailure(
          apply_journal_, failure_recorder_, durable_intent, maintenance.failure_error,
          maintenance.effect_disposition, request_replayed,
          MaintenanceBoundary(maintenance));
    }
  }

  try {
    const auto runtime = runtime_coordinator_.ConvergeOrRecover(
        intent, predecessor, candidate,
        active_plan->active_publication.publication_generation);
    if (runtime.state == ManagerRuntimeConvergenceResultState::kPending) {
      return {intent.apply_id, intent.apply_generation,
              ManagerNamedApplyResultState::kPending, request_replayed,
              std::nullopt};
    }
  } catch (const std::exception &error) {
    return RetainTerminalFailure(
        apply_journal_, failure_recorder_, durable_intent,
        "planned_maintenance_initialization_failed", error,
        ManagerApplyEffectDisposition::kUnknown, request_replayed);
  }

  Require(original_configuration, "captured_inputs",
          core::ProblemKind::missing);
  return ContinueOriginalConfiguration(durable_intent, request_replayed);
}

std::optional<ManagerNamedApplyResult>
ManagerNamedApplyCoordinator::RecoverIncompleteApply() {
  const StepInProgressScope step(step_in_progress_);
  std::lock_guard lock(operation_mutex_);
  if (pending_settlement_)
    return ManagerNamedApplyResult{
        pending_settlement_->apply_id, pending_settlement_->apply_generation,
        ManagerNamedApplyResultState::kPending, true, std::nullopt, true};
  const auto inventory = apply_journal_.ReadStatusInventory();
  const PersistedManagerApplyStatus *pending = nullptr;
  for (const auto &status : inventory) {
    if (IsTerminal(status))
      continue;
    Require(pending == nullptr, "journal", core::ProblemKind::duplicate);
    pending = &status;
  }
  if (pending == nullptr) {
    captured_apply_inputs_.reset();
    return std::nullopt;
  }

  if (captured_apply_inputs_.has_value() &&
      captured_apply_inputs_->apply_id == pending->intent.intent.apply_id &&
      captured_apply_inputs_->apply_generation ==
          pending->intent.intent.apply_generation) {
    const auto &intent = pending->intent.intent;
    // OD-188 P1: a step that fails unexpectedly ends this Apply, typed; the
    // lane runs on and New clears it as any failed Apply.
    const auto progression_failed = [&](core::ErrorDTO error) {
      return EndApplyByManager(pending->intent,
                               FailureError("apply_progression_failed",
                                            std::move(error)));
    };
    auto result = [&] {
      try {
        return Continue(intent, true);
      } catch (const std::exception &error) {
        if (apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation))
          throw;
        return progression_failed(ManagerCauseOf<
                                  link::ErrorDetailsValidationProblemT>(
            error, "apply_progression_failed", kApplyProducer));
      } catch (...) {
        if (apply_journal_.ReadTerminalOutcome(intent.apply_id, intent.apply_generation))
          throw;
        auto failed = core::MakeError("apply_progression_failed");
        failed.producer = std::string(kApplyProducer);
        return progression_failed(std::move(failed));
      }
    }();
    if (result.state == ManagerNamedApplyResultState::kFailed ||
        result.state == ManagerNamedApplyResultState::kUnknownEffect) {
      // No Scene adoption outlives its Apply. The Apply's answer is written;
      // if ending the adoption fails, the adoption stays as it is.
      try {
        const auto publication =
            apply_journal_.ReadPublicationReceipt(intent.apply_id, intent.apply_generation);
        scene_owner_.EndOriginalManagerConfigurationAdoption(
            intent.apply_id, intent.apply_generation,
            publication ? std::optional{publication->publication.publication_receipt}
                        : std::nullopt);
      } catch (const std::exception &error) {
        const auto cause = ManagerCauseOf<link::ErrorDetailsValidationProblemT>(
            error, "scene_adoption_end_failed", kApplyProducer);
        core::LogLine(core::LogSeverity::kError,
                      core::LogText("Manager Apply ", intent.apply_id.value(),
                                    ": its Scene adoption could not be ended: ",
                                    core::ErrorJson(cause)),
                      cause.code);
      }
    }
    if (result.state != ManagerNamedApplyResultState::kPending) {
      captured_apply_inputs_.reset();
    }
    return result;
  }

  return RetainTerminalFailure(
      apply_journal_, failure_recorder_, pending->intent,
      core::MakeError("planned_maintenance_interrupted"),
      ManagerApplyEffectDisposition::kUnknown, true);
}

const char *ToString(const FailedApplyAcknowledgementState state) noexcept {
  switch (state) {
  case FailedApplyAcknowledgementState::kAvailable: return "available";
  case FailedApplyAcknowledgementState::kAcknowledged: return "acknowledged";
  case FailedApplyAcknowledgementState::kUnavailable: return "unavailable";
  }
  return "unavailable";
}

FailedApplyAcknowledgementState ManagerNamedApplyCoordinator::FailedApplyAcknowledgementStatus(
    const core::ApplyId &apply_id, const core::ApplyGeneration apply_generation) {
  // This is advisory status, not a release decision. The journal serializes
  // its own reads; the acknowledgement rechecks under operation_mutex_.
  try {
    const auto status = apply_journal_.ReadStatus(apply_id, apply_generation);
    if (!status || !FailedApplyAcknowledgementEligible(*status))
      return FailedApplyAcknowledgementState::kUnavailable;
    const auto release = apply_journal_.ReadFailedApplyRelease(apply_id, apply_generation);
    if (!release) return FailedApplyAcknowledgementState::kAvailable;
    return release->acknowledged ? FailedApplyAcknowledgementState::kAcknowledged
                                 : FailedApplyAcknowledgementState::kUnavailable;
  } catch (...) {
    // An unreadable failure or affected scope is not permission.
    return FailedApplyAcknowledgementState::kUnavailable;
  }
}

void ManagerNamedApplyCoordinator::AcknowledgeFailedApply(
    const core::ApplyId &apply_id, const core::ApplyGeneration apply_generation,
    const core::RequestKey &request_key, const std::string &source_label) {
  const auto lock = LockUnlessStepInProgress();
  ReleaseFailedApply(apply_id, apply_generation, request_key, source_label, false);
}

std::optional<core::NamedApplyPublicationTransactionDTO>
ManagerNamedApplyCoordinator::ReleaseFailedApplyForNew(const core::RequestKey &request_key,
                                                       const std::string &source_label) {
  const auto lock = LockUnlessStepInProgress();
  std::optional<core::NamedApplyPublicationTransactionDTO> released;
  // Every ended failure: the Kernel answers what each one still holds.
  for (const auto &status : apply_journal_.ReadStatusInventory()) {
    if (!FailedApplyNewReleaseEligible(status)) continue;
    const core::NamedApplyPublicationTransactionDTO apply{status.intent.intent.apply_id,
                                                          status.intent.intent.apply_generation};
    try {
      if (!ReleaseFailedApply(apply.apply_id, apply.apply_generation, request_key, source_label, true))
        continue;
    } catch (const core::TypedError &error) {
      // An earlier Apply was released by this New: the refusal is no longer
      // "no effect", so its typed `effect` member is cleared.
      if (!released) throw;
      auto cause = error.error();
      ClearEffect(cause);
      throw core::TypedError(std::move(cause));
    }
    // New performed the claim release the heartbeat was retrying.
    if (pending_settlement_ == apply) pending_settlement_.reset();
    released = apply;
  }
  return released;
}

bool ManagerNamedApplyCoordinator::ReleaseFailedApply(
    const core::ApplyId &apply_id, const core::ApplyGeneration apply_generation,
    const core::RequestKey &request_key, const std::string &source_label, const bool for_new) {
  std::optional<PersistedManagerApplyStatus> status;
  std::optional<PersistedFailedApplyRelease> previous;
  std::optional<core::ConfigurationFenceReleaseDTO> release_request;
  bool claim_held = false;
  // This block makes only read-only checks. Only a refusal from here is
  // explicitly known not to have started the acknowledgement attempt.
  try {
    if (source_label.empty() || source_label.size() > kMaximumManagerApplySourceLabelBytes ||
        std::any_of(source_label.begin(), source_label.end(), [](char c) {
          const auto byte = static_cast<unsigned char>(c);
          return byte < 0x20U || byte == 0x7fU;
        }))
      throw core::RequestInvalid("request_context.source_label",
                                 core::ProblemKind::invalid_value,
                                 kApplyProducer);
    status = apply_journal_.ReadStatus(apply_id, apply_generation);
    Require(status && (for_new ? FailedApplyNewReleaseEligible(*status)
                               : FailedApplyAcknowledgementEligible(*status)),
            "journal.status", core::ProblemKind::not_allowed);
    previous = apply_journal_.ReadFailedApplyRelease(apply_id, apply_generation);
    // For New an incomplete earlier attempt is evidence: it asks the Kernel again.
    Require(for_new || !previous, "journal.failed_apply_release",
            core::ProblemKind::duplicate);
    if (previous && previous->acknowledged) return false;

    const auto &intent = status->intent.intent;
    const auto &parent = intent.parent_authoring_claim;
    const auto claim_intent = parent ? parent->intent : DirectAdmissionIntent(status->intent);
    const core::CellAdmissionRecoveryReceiptQueryDTO claim_query{claim_intent, parent, std::nullopt};
    const auto claim = cell_admission_.GetCellAdmissionRecoveryReceipt(claim_query);
    if (!claim.ok()) FailCause(claim.error(), kKernelProducer);
    claim_held = core::ValidateCellAdmissionRecoveryReceiptQuery(claim_query).ok() &&
                 core::ValidateCellAdmissionRecoveryReceipt(claim.value()).ok() &&
                 claim.value().status == core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact &&
                 claim.value().matched_claim && claim.value().matched_claim->intent == claim_intent &&
                 (!parent || claim.value().matched_claim == parent);
    // New releases the claim only when the Kernel still holds it.
    Require(for_new || claim_held, "kernel.recovery_receipt",
            core::ProblemKind::mismatch);

    const auto &predecessor = intent.expected_active_projection_revision;
    std::optional<ManagerActiveRuntimePlanDTO> active;
    std::optional<core::ConfigurationFenceAcceptedDTO> accepted;
    if (!for_new) {
      active = active_plan_source_.ReadCurrentPlan();
      const auto scene = scene_owner_.CurrentProjectionRevision();
      Require(active->valid() && SameDeploymentRevision(
                  active->active_publication.request.candidate_projection_revision, predecessor) &&
                  scene.valid() && SameDeploymentRevision(scene, predecessor) &&
                  scene.scene_revision.scene_id == predecessor.scene_revision.scene_id,
              "active_publication", core::ProblemKind::stale);
      accepted = status->fence_acceptance->accepted_fence;
    } else if (status->fence_attempt && !(previous && previous->released)) {
      // The Kernel's fence for this attempt: none when released or never committed.
      const core::ApplyFenceAcquireAttemptQueryDTO attempt{
          status->fence_attempt->fence_intent, status->fence_attempt->fence_attempt_digest};
      const auto found = kernel_fence_.ReconcileAcquireAttempt(attempt);
      Require(found.matches(attempt) &&
                  found.state != core::ApplyFenceAcquireAttemptReconcileState::kUncertain,
              "kernel.reconcile_acquire_attempt",
              core::ProblemKind::incomplete);
      if (found.state == core::ApplyFenceAcquireAttemptReconcileState::kAcceptedExact)
        accepted = found.accepted_fence;
    }
    if (accepted) {
      const core::ConfigurationFenceStatusQueryDTO query{
          {apply_id, apply_generation}, accepted->configuration_fence_id,
          accepted->configuration_fence_generation, accepted->captured_scope};
      const auto held = kernel_fence_.QueryStatus(query);
      const auto &evidence = held.reconciliation_evidence;
      // New releases what the Kernel holds and then empties the cell.
      Require(held.matches(query) && held.state == core::ConfigurationFenceState::kHeld &&
                  held.admission_fenced &&
                  (for_new ||
                   (SameDeploymentRevision(evidence.active_projection_revision, predecessor) &&
                    evidence.active_projection_revision.scene_revision.scene_id ==
                        predecessor.scene_revision.scene_id &&
                    evidence.active_publication_generation == active->active_publication.publication_generation &&
                    evidence.active_public_pointer_digest ==
                        active->active_publication.durable_public_pointer_content_digest &&
                    evidence.active_control_configurations ==
                        status->fence_attempt->fence_intent.expected_active_control_configurations)),
              "kernel.fence_status", core::ProblemKind::mismatch);
      release_request = core::ConfigurationFenceReleaseDTO{evidence};
      Require(release_request->valid(), "fence_release_request",
              core::ProblemKind::not_allowed);
    }
    // Nothing held and nothing recorded: no effect.
    if (!release_request && !claim_held && !previous) return false;
  } catch (const std::exception &error) {
    auto cause = ManagerCauseOf<link::ErrorDetailsComponentActionT>(
        error, "manager_command_rejected", kApplyProducer);
    // Nothing outside the Manager's records changed on this path: every
    // call in the try block above is a read (verified, OD-556).
    core::SetEffectNone(cause);
    throw core::TypedError(std::move(cause));
  }
  const auto &parent = status->intent.intent.parent_authoring_claim;
  // The exact held claim and fence are release conditions. Readiness is not:
  // ordinary liveness renewal recomputes it separately; a still-closed gate
  // remains closed until its own evidence permits admission.
  // Persist the attempt before sending. If the call's outcome is unknown the
  // row remains incomplete; only New asks the Kernel again.
  if (!(previous && previous->released)) {
    try {
      apply_journal_.BeginFailedApplyRelease(apply_id, apply_generation, request_key, source_label,
                                             release_request, for_new);
    } catch (const std::exception &error) {
      FailAcknowledgementUncertain(error, "record_attempt", kApplyProducer);
    }
  }
  if (release_request) {
    const auto &request = *release_request;
    std::optional<core::ConfigurationFenceReleasedDTO> released;
    try {
      released = kernel_fence_.Release(request);
      Require(released->valid() && released->request == request,
              "kernel.release", core::ProblemKind::mismatch);
    } catch (const std::exception &error) {
      FailAcknowledgementUncertain(error, "fence_release", kKernelProducer);
    }
    try {
      apply_journal_.CompleteFailedApplyRelease(apply_id, apply_generation, *released);
    } catch (const std::exception &error) {
      FailAcknowledgementUncertain(error, "record_release", kApplyProducer);
    }
  }
  if (claim_held) {
    try {
      Require(ReleaseAdmission(status->intent, *status->terminal_outcome,
                               cell_admission_, parent),
              "kernel.admission_claim", core::ProblemKind::mismatch);
    } catch (const std::exception &error) {
      FailAcknowledgementUncertain(error, "claim_release", kKernelProducer);
    }
  }
  try {
    apply_journal_.CompleteFailedApplyAcknowledgement(apply_id, apply_generation);
  } catch (const std::exception &error) {
    FailAcknowledgementUncertain(error, "record_acknowledgement", kApplyProducer);
  }
  return true;
}

} // namespace manyforge::component_manager
