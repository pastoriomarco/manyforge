#include "manyforge_component_manager/manager_apply_fence_coordinator.hpp"

#include <algorithm>

#include <manyforge_deployment/apply_affected_scope.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>

#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace manyforge::component_manager {
namespace {

namespace core = manyforge::core;

[[noreturn]] void Fail(std::string path, const core::ProblemKind kind) {
  throw ManagerApplyFenceCoordinatorError(std::move(path), kind);
}

[[noreturn]] void FailUncertain(
    std::string path, const core::ProblemKind kind,
    const ManagerApplyFenceUncertaintyPhase phase,
    const bool acquire_invoked_in_this_call,
    const core::ApplyFenceAcquireAttemptQueryDTO &query,
    std::optional<core::ConfigurationFenceAcceptedDTO> observed_acceptance =
        std::nullopt,
    std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO>
        observed_reconciliation = std::nullopt,
    std::optional<core::ErrorDTO> cause = std::nullopt) {
  throw ManagerApplyFenceEffectUncertainError(
      std::move(path), kind, phase, acquire_invoked_in_this_call, query,
      std::move(observed_acceptance), std::move(observed_reconciliation),
      std::move(cause));
}

struct PreparedFence final {
  ManagerApplyAffectedScopeDTO affected_scope;
  core::ApplyConfigurationFenceIntentDTO fence_intent;
};

[[nodiscard]] PreparedFence
PrepareFence(const SqliteManagerApplyJournal &apply_journal,
             const ManagerApplyIntentDTO &apply_intent,
             const manyforge::deployment::RetainedBundle &predecessor,
             const manyforge::deployment::RetainedBundle &candidate,
             const ManagerApplyFenceExpectationDTO &expectation,
             const manyforge::deployment::SiteFacts &site_facts) {
  if (!apply_intent.valid()) {
    Fail("apply_intent", core::ProblemKind::invalid_value);
  }
  if (expectation.expected_fence_generation.value() ==
      std::numeric_limits<std::uint64_t>::max()) {
    Fail("expectation.expected_fence_generation",
         core::ProblemKind::out_of_range);
  }
  if (apply_intent.cell_id != apply_journal.cell_id()) {
    Fail("apply_intent.cell_id", core::ProblemKind::mismatch);
  }
  const auto &old_value = predecessor.value();
  const auto &new_value = candidate.value();
  if (old_value.cell_graph.cell_id != apply_intent.cell_id ||
      new_value.cell_graph.cell_id != apply_intent.cell_id) {
    Fail("retained_bundle.cell_graph.cell_id", core::ProblemKind::mismatch);
  }
  if (predecessor.retained_bundle_id() !=
          apply_intent.expected_active_projection_revision.retained_bundle_id ||
      old_value.cell_graph.graph_revision !=
          apply_intent.expected_active_projection_revision.graph_revision) {
    Fail("predecessor_bundle", core::ProblemKind::mismatch);
  }
  if (candidate.retained_bundle_id() !=
          apply_intent.candidate_retained_bundle_id ||
      new_value.cell_graph.graph_revision !=
          apply_intent.candidate_graph_revision) {
    Fail("candidate_bundle", core::ProblemKind::mismatch);
  }

  const auto authored_scope =
      manyforge::deployment::derive_apply_configuration_fence_scope(predecessor,
                                                                    candidate);
  // An exact persisted attempt is immutable even if the installed owner has
  // since changed. Only a fresh attempt consumes current-owner scope evidence.
  const auto previous_attempt = apply_journal.ReadFenceAttempt(
      apply_intent.apply_id, apply_intent.apply_generation);
  const auto scope = previous_attempt
                         ? previous_attempt->fence_intent.scope
                         : expectation.actual_scope.value_or(authored_scope);
  const auto contains = [](const auto &whole, const auto &part) {
    return std::all_of(part.begin(), part.end(), [&](const auto &row) {
      return std::find(whole.begin(), whole.end(), row) != whole.end();
    });
  };
  if (!scope.valid() ||
      !contains(scope.controllable_component_ids,
                authored_scope.controllable_component_ids) ||
      !contains(scope.domains, authored_scope.domains) ||
      !contains(scope.bindings, authored_scope.bindings) ||
      !contains(scope.resources, authored_scope.resources)) {
    Fail("fence_scope", core::ProblemKind::incomplete);
  }
  // The per-component decision is fixed with the scope, before any fence or
  // runtime effect: later phases execute it, they never re-derive it.
  auto component_delta =
      manyforge::deployment::derive_apply_component_delta(predecessor, candidate,
                                                          site_facts);
  if (!manyforge::deployment::apply_component_delta_is_fenced(component_delta,
                                                              scope)) {
    Fail("component_delta", core::ProblemKind::not_allowed);
  }
  // A child detached from a removed or changed parent must stay placed at a
  // verified candidate pose; this refuses before any fence or effect.
  try {
    static_cast<void>(manyforge::deployment::detached_attachment_children(
        old_value.cell_graph, new_value.cell_graph));
  } catch (const manyforge::deployment::ApplyComponentDeltaError &) {
    Fail("component_delta", core::ProblemKind::graph_shape);
  }
  ManagerApplyAffectedScopeDTO affected_scope{
      apply_intent.apply_id,
      apply_intent.apply_generation,
      scope,
      core::ApplyFenceBusyDispositionDTO::kRejectIfAffectedBusy,
      std::move(component_delta),
  };
  core::ApplyConfigurationFenceIntentDTO fence_intent{
      apply_intent.request_context,
      core::ApplyFenceOwnerDTO{apply_intent.apply_id,
                               apply_intent.apply_generation},
      scope,
      core::ApplyFenceBusyDispositionDTO::kRejectIfAffectedBusy,
      apply_intent.expected_active_projection_revision.retained_bundle_id,
      apply_intent.expected_active_projection_revision.graph_revision,
      expectation.expected_operation_resource_generation,
      expectation.expected_fence_generation,
      expectation.expected_active_control_configurations,
      "component-manager named Apply affected-scope admission",
  };
  if (!affected_scope.valid() || !fence_intent.valid()) {
    Fail("fence_expectation", core::ProblemKind::invalid_value);
  }
  return {std::move(affected_scope), std::move(fence_intent)};
}

[[nodiscard]] core::ApplyFenceAcquireAttemptQueryDTO
RecoveryQuery(const PersistedManagerApplyFenceAttempt &attempt) {
  core::ApplyFenceAcquireAttemptQueryDTO query{
      attempt.fence_intent,
      attempt.fence_attempt_digest,
  };
  if (!query.valid()) {
    Fail("apply_fence_attempt", core::ProblemKind::invalid_value);
  }
  return query;
}

[[nodiscard]] ManagerApplyFenceAcceptanceWriteResult PersistAcceptance(
    SqliteManagerApplyJournal &journal,
    const PersistedManagerApplyFenceAttempt &attempt,
    const core::ConfigurationFenceAcceptedDTO &accepted_fence,
    const core::ApplyFenceAcquireAttemptQueryDTO &query,
    const bool acquire_invoked_in_this_call,
    const std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO>
        &observed_reconciliation) {
  try {
    return journal.EnsureFenceAcceptance(
        attempt.fence_intent.owner_transaction.apply_id,
        attempt.fence_intent.owner_transaction.apply_generation,
        attempt.fence_attempt_digest, accepted_fence);
  } catch (const std::exception &error) {
    FailUncertain("journal.fence_acceptance",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcceptancePersistence,
                  acquire_invoked_in_this_call, query, accepted_fence,
                  observed_reconciliation,
                  ManagerCauseOf(error, "apply_fence_effect_unknown",
                                 "component_manager"));
  } catch (...) {
    FailUncertain("journal.fence_acceptance",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcceptancePersistence,
                  acquire_invoked_in_this_call, query, accepted_fence,
                  observed_reconciliation);
  }
}

[[nodiscard]] ManagerApplyFenceAcceptanceWriteResult AcquireAndPersist(
    SqliteManagerApplyJournal &journal,
    core::IManagerKernelApplyFencePort &kernel_fence,
    const PersistedManagerApplyFenceAttempt &attempt,
    const core::ApplyFenceAcquireAttemptQueryDTO &query,
    const std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO>
        &observed_reconciliation) {
  std::optional<core::ConfigurationFenceAcceptedDTO> accepted_fence;
  try {
    accepted_fence = kernel_fence.Acquire(attempt.fence_intent);
  } catch (const std::exception &error) {
    FailUncertain("kernel.acquire", core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcquireCall, true, query,
                  std::nullopt, observed_reconciliation,
                  ManagerCauseOf(error, "apply_fence_effect_unknown",
                                 "component_manager"));
  } catch (...) {
    FailUncertain("kernel.acquire", core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcquireCall, true, query,
                  std::nullopt, observed_reconciliation);
  }

  if (!accepted_fence->matches(attempt.fence_intent)) {
    FailUncertain("kernel.acquire", core::ProblemKind::mismatch,
                  ManagerApplyFenceUncertaintyPhase::kAcquireResponse, true,
                  query, *accepted_fence, observed_reconciliation);
  }

  return PersistAcceptance(journal, attempt, *accepted_fence, query, true,
                           observed_reconciliation);
}

} // namespace

ManagerApplyFenceEffectUncertainError::ManagerApplyFenceEffectUncertainError(
    std::string path, const core::ProblemKind kind,
    const ManagerApplyFenceUncertaintyPhase phase,
    const bool acquire_invoked_in_this_call,
    core::ApplyFenceAcquireAttemptQueryDTO recovery_query,
    std::optional<core::ConfigurationFenceAcceptedDTO> observed_acceptance,
    std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO>
        observed_reconciliation,
    std::optional<core::ErrorDTO> cause)
    : ManagerApplyFenceCoordinatorError(std::move(path), kind, std::nullopt, {},
                                        std::move(cause)),
      phase_(phase),
      acquire_invoked_in_this_call_(acquire_invoked_in_this_call),
      recovery_query_(std::move(recovery_query)),
      observed_acceptance_(std::move(observed_acceptance)),
      observed_reconciliation_(std::move(observed_reconciliation)) {}

ManagerApplyFenceUncertaintyPhase
ManagerApplyFenceEffectUncertainError::phase() const noexcept {
  return phase_;
}

bool ManagerApplyFenceEffectUncertainError::acquire_invoked_in_this_call()
    const noexcept {
  return acquire_invoked_in_this_call_;
}

const core::ApplyFenceAcquireAttemptQueryDTO &
ManagerApplyFenceEffectUncertainError::recovery_query() const noexcept {
  return recovery_query_;
}

const std::optional<core::ConfigurationFenceAcceptedDTO> &
ManagerApplyFenceEffectUncertainError::observed_acceptance() const noexcept {
  return observed_acceptance_;
}

const std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO> &
ManagerApplyFenceEffectUncertainError::observed_reconciliation()
    const noexcept {
  return observed_reconciliation_;
}

ManagerApplyFenceCoordinator::ManagerApplyFenceCoordinator(
    SqliteManagerApplyJournal &apply_journal,
    core::IManagerKernelApplyFencePort &kernel_fence,
    manyforge::deployment::SiteFacts site_facts)
    : apply_journal_(apply_journal), kernel_fence_(kernel_fence),
      site_facts_(std::move(site_facts)) {}

ManagerApplyFenceAcquireResult
ManagerApplyFenceCoordinator::AcquireOrRecoverFence(
    const ManagerApplyIntentDTO &apply_intent,
    const manyforge::deployment::RetainedBundle &predecessor,
    const manyforge::deployment::RetainedBundle &candidate,
    const ManagerApplyFenceExpectationDTO &expectation) {
  std::lock_guard lock(operation_mutex_);
  auto prepared = PrepareFence(apply_journal_, apply_intent, predecessor,
                               candidate, expectation, site_facts_);

  // All three immutable commits complete before this coordinator can invoke
  // Acquire: public intent, derived whole-Apply scope/fixed disposition, and
  // the byte-exact request.
  auto durable_intent = apply_journal_.EnsureIntent(apply_intent);
  auto durable_affected_scope = apply_journal_.EnsureAffectedScope(
      durable_intent.record.intent_digest, prepared.affected_scope);
  auto durable_attempt = apply_journal_.EnsureFenceAttempt(
      durable_intent.record.intent_digest,
      durable_affected_scope.record.affected_scope_digest,
      prepared.fence_intent);
  const auto query = RecoveryQuery(durable_attempt.record);

  std::optional<PersistedManagerApplyFenceAcceptance> existing_acceptance;
  try {
    existing_acceptance = apply_journal_.ReadFenceAcceptance(
        apply_intent.apply_id, apply_intent.apply_generation);
  } catch (const std::exception &error) {
    if (durable_attempt.inserted) {
      throw;
    }
    FailUncertain("journal.fence_acceptance",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcceptancePersistence,
                  false, query, std::nullopt, std::nullopt,
                  ManagerCauseOf(error, "apply_fence_effect_unknown",
                                 "component_manager"));
  } catch (...) {
    if (durable_attempt.inserted) {
      throw;
    }
    FailUncertain("journal.fence_acceptance",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAcceptancePersistence,
                  false, query);
  }

  if (existing_acceptance.has_value()) {
    if (existing_acceptance->fence_attempt_digest !=
            durable_attempt.record.fence_attempt_digest ||
        !existing_acceptance->accepted_fence.matches(
            durable_attempt.record.fence_intent)) {
      FailUncertain("journal.fence_acceptance", core::ProblemKind::mismatch,
                    ManagerApplyFenceUncertaintyPhase::kAcceptancePersistence,
                    false, query, existing_acceptance->accepted_fence);
    }
    return {std::move(durable_intent), std::move(durable_affected_scope),
            std::move(durable_attempt),
            ManagerApplyFenceAcceptanceWriteResult{
                std::move(*existing_acceptance), false},
            ManagerApplyFenceAcquirePath::kDurableAcceptanceReplay};
  }

  if (durable_attempt.inserted) {
    auto durable_acceptance =
        AcquireAndPersist(apply_journal_, kernel_fence_, durable_attempt.record,
                          query, std::nullopt);
    return {std::move(durable_intent), std::move(durable_affected_scope),
            std::move(durable_attempt), std::move(durable_acceptance),
            ManagerApplyFenceAcquirePath::kAcquiredFromNewAttempt};
  }

  std::optional<core::ApplyFenceAcquireAttemptReconcileResultDTO>
      reconciliation;
  try {
    reconciliation = kernel_fence_.ReconcileAcquireAttempt(query);
  } catch (const std::exception &error) {
    FailUncertain("kernel.reconcile_acquire_attempt",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationCall,
                  false, query, std::nullopt, std::nullopt,
                  ManagerCauseOf(error, "apply_fence_effect_unknown",
                                 "component_manager"));
  } catch (...) {
    FailUncertain("kernel.reconcile_acquire_attempt",
                  core::ProblemKind::integrity_failed,
                  ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationCall,
                  false, query);
  }

  if (!reconciliation->matches(query)) {
    FailUncertain("kernel.reconcile_acquire_attempt",
                  core::ProblemKind::mismatch,
                  ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationResponse,
                  false, query, std::nullopt, *reconciliation);
  }

  switch (reconciliation->state) {
  case core::ApplyFenceAcquireAttemptReconcileState::kAcceptedExact: {
    auto durable_acceptance = PersistAcceptance(
        apply_journal_, durable_attempt.record, *reconciliation->accepted_fence,
        query, false, reconciliation);
    return {std::move(durable_intent), std::move(durable_affected_scope),
            std::move(durable_attempt), std::move(durable_acceptance),
            ManagerApplyFenceAcquirePath::kRecoveredAcceptedExact};
  }
  case core::ApplyFenceAcquireAttemptReconcileState::kNotSeen: {
    auto durable_acceptance =
        AcquireAndPersist(apply_journal_, kernel_fence_, durable_attempt.record,
                          query, reconciliation);
    return {std::move(durable_intent), std::move(durable_affected_scope),
            std::move(durable_attempt), std::move(durable_acceptance),
            ManagerApplyFenceAcquirePath::kRetriedAfterAuthoritativeNotSeen};
  }
  case core::ApplyFenceAcquireAttemptReconcileState::kConflicting:
    FailUncertain("kernel.reconcile_acquire_attempt",
                  core::ProblemKind::mismatch,
                  ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationResponse,
                  false, query, std::nullopt, *reconciliation);
  case core::ApplyFenceAcquireAttemptReconcileState::kUncertain:
    FailUncertain("kernel.reconcile_acquire_attempt",
                  core::ProblemKind::incomplete,
                  ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationResponse,
                  false, query, std::nullopt, *reconciliation);
  }

  FailUncertain("kernel.reconcile_acquire_attempt",
                core::ProblemKind::invalid_value,
                ManagerApplyFenceUncertaintyPhase::kAttemptReconciliationResponse,
                false, query, std::nullopt, *reconciliation);
}

} // namespace manyforge::component_manager
