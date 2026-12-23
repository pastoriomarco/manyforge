#pragma once

#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/error_code.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {

/// The Manager daemon produces the contact-loss facts of its own readiness.
inline constexpr std::string_view kContactLossProducer = "component_manager";

struct ManagerCellAdmissionReadinessFacts final {
  bool program_cycle_status_current{};
  manyforge::core::ProgramCycleStatusDTO program_cycle_status;
  bool required_component_status_current{};
  std::uint32_t required_component_total{};
  std::uint32_t required_component_ready{};
  bool deployment_status_current{};
  bool deployment_converged{};
  std::uint32_t blocking_fault_count{};
  std::uint32_t unresolved_owner_count{};
  std::uint32_t unsettled_effect_count{};
};

/// The cycle a Runner loss is attributed to. `established`: the last cycle a
/// healthy heartbeat published. `last_active`: the claimed run's last active
/// cycle from the Runner's own status. A run no heartbeat has seen yet (the
/// Runner failed right after its start) is `last_active`'s; for a run a
/// heartbeat has seen, `established` stays, also once it shows the run's end.
[[nodiscard]] inline std::optional<manyforge::core::ProgramCycleStatusDTO>
RunnerLossCycle(
    const std::optional<manyforge::core::ProgramCycleStatusDTO> &established,
    const std::optional<manyforge::core::ProgramCycleStatusDTO> &last_active) {
  if (!last_active || (established &&
                       established->program_run_id == last_active->program_run_id &&
                       established->cycle_claim_generation ==
                           last_active->cycle_claim_generation))
    return established;
  return last_active;
}

/// Attribute one failed contact to a previously qualified active cycle.
/// Does not classify readiness, liveness expiry, or physical settlement.
/// `fault` is the Runner's own typed error for `program_runner_fault` (its
/// code, reason, details and external text); every other predicate is a lost
/// contact and carries `program_runner_contact_lost` (OD-296 (a)).
[[nodiscard]] inline std::optional<manyforge::core::ProgramRunnerContactLossDTO>
MakeProgramRunnerContactLoss(
    const std::optional<manyforge::core::ProgramCycleStatusDTO>
        &established_cycle,
    const std::string_view predicate,
    std::optional<manyforge::core::ErrorDTO> fault = std::nullopt) {
  if (!established_cycle)
    return std::nullopt;
  auto error = fault.has_value()
                   ? std::move(*fault)
                   : manyforge::core::MakeError(
                         manyforge::core::kProgramRunnerContactLostCode);
  error.producer = std::string(kContactLossProducer);
  manyforge::core::ProgramRunnerContactLossDTO loss{
      *established_cycle, std::string(predicate), std::move(error)};
  if (!manyforge::core::ValidateProgramRunnerContactLoss(loss).ok()) {
    if (loss.error.code == manyforge::core::kProgramRunnerContactLostCode)
      return std::nullopt;
    loss.error = manyforge::core::MakeError(
        manyforge::core::kProgramRunnerContactLostCode);
    loss.error.producer = std::string(kContactLossProducer);
    if (!manyforge::core::ValidateProgramRunnerContactLoss(loss).ok())
      return std::nullopt;
  }
  return loss;
}

[[nodiscard]] inline manyforge::core::CellAdmissionReadinessSnapshotDTO
ReduceManagerCellAdmissionReadiness(
    const ManagerCellAdmissionReadinessFacts &facts) {
  return {
      facts.program_cycle_status_current,
      facts.program_cycle_status,
      facts.required_component_status_current,
      facts.required_component_total,
      facts.required_component_ready,
      facts.deployment_status_current,
      facts.deployment_converged,
      facts.blocking_fault_count,
      facts.unresolved_owner_count,
      facts.unsettled_effect_count,
  };
}

// Idle, Starting and Running may be observed at different publication points.
// Forward progress does not revoke an already-held Program parent. Keep the
// previous current facts during this renewal; Kernel still checks the exact
// parent/capture and current node Stop fence before admitting each child.
[[nodiscard]] inline bool IsSameProgramAdmissionProgress(
    const manyforge::core::CellAdmissionReadinessSnapshotDTO &before,
    const manyforge::core::CellAdmissionReadinessSnapshotDTO &after) {
  using manyforge::core::ProgramCycleStateDTO;
  if (!before.program_cycle_status_current ||
      !after.program_cycle_status_current || !before.program_cycle_status ||
      !after.program_cycle_status) {
    return false;
  }
  const auto &old_cycle = *before.program_cycle_status;
  const auto &new_cycle = *after.program_cycle_status;
  if ((new_cycle.state != ProgramCycleStateDTO::kStarting &&
       new_cycle.state != ProgramCycleStateDTO::kRunning) ||
      old_cycle.cycle_generation != new_cycle.cycle_generation ||
      // K-6: an unannounced Start (no run, no claim) is forward progress too.
      (!new_cycle.program_run_id &&
       (new_cycle.state != ProgramCycleStateDTO::kStarting ||
        new_cycle.cycle_claim_generation)) ||
      old_cycle.terminal_or_settlement_reference ||
      new_cycle.terminal_or_settlement_reference) {
    return false;
  }
  if (old_cycle.state == ProgramCycleStateDTO::kIdleAfterReset) {
    if (old_cycle.program_run_id || old_cycle.cycle_claim_generation ||
        (new_cycle.state == ProgramCycleStateDTO::kRunning &&
         !new_cycle.cycle_claim_generation)) {
      return false;
    }
  } else if (old_cycle.state != ProgramCycleStateDTO::kStarting ||
             (old_cycle.program_run_id &&
              old_cycle.program_run_id != new_cycle.program_run_id) ||
             !new_cycle.cycle_claim_generation ||
             (new_cycle.state == ProgramCycleStateDTO::kStarting &&
              old_cycle.cycle_claim_generation) ||
             (old_cycle.cycle_claim_generation &&
              old_cycle.cycle_claim_generation !=
                  new_cycle.cycle_claim_generation)) {
    return false;
  }
  auto comparable = before;
  comparable.program_cycle_status = after.program_cycle_status;
  return comparable == after;
}

} // namespace manyforge::headless
