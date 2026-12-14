#include "manyforge_component_manager/manager_planned_maintenance_coordinator.hpp"

#include <manyforge_component_manager/manager_problem.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <string_view>
#include <utility>

namespace manyforge::component_manager {
namespace {

// The owner a planned-maintenance failure names when it carries no other.
constexpr std::string_view kPlannedMaintenanceProducer = "component_manager";

[[nodiscard]] ManagerPlannedMaintenanceResult RefusedBeforeEffect(
    core::ErrorDTO error) {
  ManagerPlannedMaintenanceResult result;
  result.outcome = ManagerPlannedMaintenanceOutcome::kFailedBeforeEffect;
  result.failure_error = std::move(error);
  // No runtime lifecycle effect was issued, so this attempt is known.
  result.effect_disposition = ManagerApplyEffectDisposition::kKnown;
  return result;
}

[[nodiscard]] ManagerPlannedMaintenanceResult RefusedBeforeEffect(
    const std::string_view code) {
  return RefusedBeforeEffect(core::MakeError(code));
}

} // namespace

const char *ToString(const ManagementIdleState state) noexcept {
  switch (state) {
  case ManagementIdleState::kIdle:
    return "idle";
  case ManagementIdleState::kStarting:
    return "starting";
  case ManagementIdleState::kActive:
    return "active";
  case ManagementIdleState::kStopping:
    return "stopping";
  case ManagementIdleState::kTerminalAwaitingReset:
    return "terminal_awaiting_reset";
  case ManagementIdleState::kInterventionOrRecovery:
    return "intervention_or_recovery";
  case ManagementIdleState::kResetting:
    return "resetting";
  case ManagementIdleState::kRecoveryRequired:
    return "recovery_required";
  case ManagementIdleState::kUnavailable:
    return "unavailable";
  }
  return "unknown";
}

bool ManagerPlannedMaintenanceResult::valid() const noexcept {
  if (entered_idle_maintenance() || admission_close_pending()) {
    return failure_error.code.empty() &&
           effect_disposition == ManagerApplyEffectDisposition::kKnown;
  }
  return !failure_error.code.empty() &&
         effect_disposition ==
             (outcome == ManagerPlannedMaintenanceOutcome::kFailedBeforeEffect
                  ? ManagerApplyEffectDisposition::kKnown
                  : ManagerApplyEffectDisposition::kUnknown);
}

ManagerPlannedMaintenanceCoordinator::ManagerPlannedMaintenanceCoordinator(
    const IManagerActiveRuntimePlanSource &plan_source,
    IPlannedMaintenanceGate &gate)
    : plan_source_(plan_source), gate_(gate) {}

std::optional<ManagerPlannedMaintenanceResult>
ManagerPlannedMaintenanceCoordinator::Preflight(
    const ManagerApplyIntentDTO &intent,
    const manyforge::core::ProjectionRevisionDTO &expected_predecessor) const {
  if (!intent.valid()) {
    return RefusedBeforeEffect("planned_maintenance_intent_invalid");
  }
  if (!(intent.expected_active_projection_revision == expected_predecessor)) {
    return RefusedBeforeEffect("planned_maintenance_predecessor_mismatch");
  }

  // Refuse before any Apply effect unless the affected surface is
  // exactly idle. A planned configuration transition must not overlap motion,
  // a held or failure-paused run, an in-progress stop or a reset.
  switch (gate_.ReadIdleState()) {
  case ManagementIdleState::kIdle:
    break;
  case ManagementIdleState::kStarting:
    return RefusedBeforeEffect("apply_refused_starting_execution");
  case ManagementIdleState::kActive:
    return RefusedBeforeEffect("apply_refused_active_execution");
  case ManagementIdleState::kStopping:
    return RefusedBeforeEffect("apply_refused_stopping_execution");
  case ManagementIdleState::kTerminalAwaitingReset:
    return RefusedBeforeEffect("apply_refused_terminal_awaiting_reset");
  case ManagementIdleState::kInterventionOrRecovery:
    return RefusedBeforeEffect("apply_refused_intervention_or_recovery");
  case ManagementIdleState::kResetting:
    return RefusedBeforeEffect("apply_refused_resetting_execution");
  case ManagementIdleState::kRecoveryRequired:
    return RefusedBeforeEffect("apply_refused_recovery_required");
  case ManagementIdleState::kUnavailable:
    return RefusedBeforeEffect("apply_refused_cycle_status_unavailable");
  }

  // Recheck that the original inputs and revisions are still current.
  // A stale predecessor must not be used to select the transition.
  try {
    const auto plan = plan_source_.ReadCurrentPlan();
    if (!plan.valid() ||
        !manyforge::core::SameActiveDeployment(
            plan.active_publication.request.candidate_projection_revision,
            expected_predecessor)) {
      return RefusedBeforeEffect("planned_maintenance_predecessor_stale");
    }
  } catch (const std::exception &error) {
    // The plan read's own failure stays the typed cause.
    return RefusedBeforeEffect(
        ManagerCauseOf<link::ErrorDetailsValidationProblemT>(
            error, "planned_maintenance_plan_unavailable",
            kPlannedMaintenanceProducer));
  } catch (...) {
    return RefusedBeforeEffect("planned_maintenance_plan_unavailable");
  }
  return std::nullopt;
}

ManagerPlannedMaintenanceResult
ManagerPlannedMaintenanceCoordinator::EnterIdleMaintenance(
    const ManagerApplyIntentDTO &intent,
    const manyforge::core::ProjectionRevisionDTO &expected_predecessor,
    const bool continue_posted) {
  // Repeat the observation-only check after the outer owner acquired its
  // exact admission. This closes the race between early refusal and teardown.
  if (auto refusal = Preflight(intent, expected_predecessor);
      refusal.has_value()) {
    return *refusal;
  }

  // Close admission and prove it is closed before runtime convergence. The
  // close is posted and its result observed on a later drive (OD-295 (3)(a)).
  switch (gate_.CloseAdmissionAndProveClosed(continue_posted)) {
  case AdmissionCloseState::kClosed:
    break;
  case AdmissionCloseState::kPending: {
    ManagerPlannedMaintenanceResult pending;
    pending.outcome = ManagerPlannedMaintenanceOutcome::kAdmissionClosePending;
    return pending;
  }
  case AdmissionCloseState::kNotClosed:
    return RefusedBeforeEffect("planned_maintenance_admission_not_closed");
  }

  // Keep the Manager-owned host process and all unaffected component owners
  // alive. The accepted component delta is applied by the runtime convergence
  // owner under this still-held Manager Apply admission.
  ManagerPlannedMaintenanceResult result;
  result.outcome =
      ManagerPlannedMaintenanceOutcome::kEnteredIdleMaintenance;
  return result;
}

} // namespace manyforge::component_manager
