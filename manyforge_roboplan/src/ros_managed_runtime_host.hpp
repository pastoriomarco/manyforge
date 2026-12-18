#pragma once

#include <manyforge_component_manager/apply_completion.hpp>
#include <manyforge_component_manager/selected_runtime_composition.hpp>
#include <manyforge_core/component_coordinator.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_roboplan/component_process.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

struct Composition;

int RunExecutionHostMain(int argc, char **argv);

/// OD-456: derives an arm composition's reset-position runtime identity from
/// its retained bundle, once, when the composition is built (Apply).
void DeriveResetPositionRuntimeIdentity(Composition &arm);
/// The static part of an arm's Reset-position capability: its reset target
/// against the identity derived at build (never derived again here), the
/// controller's joints and the target's positions; the typed refusal, or
/// none.
[[nodiscard]] std::optional<core::ErrorDTO> ResetPositionTargetRefusal(
    const Composition &arm, const std::optional<MockResetPositionTarget> &target,
    const std::vector<std::string> &controller_joint_names);

/// Whether a replaced or removed component keeps
/// the host Apply from going ahead. An enabled or partially active one does, unless its latest
/// action is a failed Disable (the Apply's own, `apply_orchestration`), no
/// action runs and it isn't moving: that one is stopped like a dead one. A
/// simulator (`sim_reset`) never does: `enabled` is the simulation playing,
/// which an Apply leaves as it is (OD-427).
[[nodiscard]] inline bool
LeavingComponentRefusesApply(const manyforge::core::ComponentState &state) {
  using manyforge::core::ActionOutcome;
  using manyforge::core::ComponentAction;
  if (std::find(state.capabilities.begin(), state.capabilities.end(),
                manyforge::core::Capability::kSimReset) != state.capabilities.end())
    return false;
  const bool disable_failed = state.last_action &&
                              state.last_action->action == ComponentAction::kDisable &&
                              state.last_action->outcome == ActionOutcome::kFailed;
  return (state.lifecycle == manyforge::core::ComponentLifecycle::kEnabled ||
          (state.reason && state.reason->code == manyforge::core::kPartialActivationReason)) &&
         !(disable_failed && !state.action &&
           state.activity != manyforge::core::ComponentActivity::kBusy);
}

/// OD-370 (B): the typed refusal of an Apply that would re-seal the kept
/// `component_id` while its Kernel refuses the collision resource
/// replacement (`kernel_refusal`, e.g. not Idle after a failed operation).
/// Raised before any effect, so nothing changed; the Kernel's refusal is the
/// typed cause.
[[nodiscard]] inline manyforge::core::ErrorDTO
KeptOwnerNotIdleApplyRefusal(const std::string &component_id,
                             const manyforge::core::ErrorDTO &kernel_refusal) {
  link::ErrorDetailsApplyT details;
  details.component_id = component_id;
  details.effect = "none";
  auto refusal = manyforge::core::MakeError("apply_requires_idle_kept_component",
                                            std::move(details));
  manyforge::core::SetCause(refusal, kernel_refusal);
  return refusal;
}

/// A component's site address that can't be resolved (no site settings file,
/// unknown `device_address_ref`): the resolver's typed error, its problem's
/// path prefixed with the component.
[[nodiscard]] inline manyforge::core::TypedError
SiteAddressRefusal(const manyforge::core::ErrorDTO &error,
                   const std::string &component_id) {
  auto refusal = error;
  if (auto *details =
          manyforge::core::DetailsOf<link::ErrorDetailsValidationProblemT>(refusal);
      details != nullptr && details->problem != nullptr) {
    details->problem = std::make_unique<link::ValidationProblemT>(
        manyforge::core::ProblemError(*details->problem)
            .Within(component_id).problem());
  }
  return manyforge::core::TypedError(std::move(refusal));
}

/// The typed refusal of a candidate whose composition found a data or setup
/// inconsistency: `scenario_composition_refused`, naming the component being
/// composed when known and carrying the caught error whole as its typed
/// cause (a validator's problem stays its typed problem).
[[nodiscard]] inline manyforge::core::TypedError
ScenarioCompositionRefusal(const std::exception &error,
                           const std::string &component_id = {}) {
  namespace component_manager = manyforge::component_manager;
  auto refusal = manyforge::core::MakeError(
      component_manager::kScenarioCompositionRefusedCode);
  auto *const details =
      manyforge::core::DetailsOf<link::ErrorDetailsApplyT>(refusal);
  if (!component_id.empty() && details != nullptr)
    details->component_id = component_id;
  refusal.producer = std::string(component_manager::kExecutionHostProducer);
  if (const auto *problem = dynamic_cast<const manyforge::core::ProblemError *>(&error);
      problem != nullptr) {
    if (details != nullptr)
      details->problem =
          std::make_unique<link::ValidationProblemT>(problem->problem());
    // The problem's one outside text (a parser's or OS's message), as
    // CauseOf's path carries it.
    if (!problem->external_text().empty())
      manyforge::core::SetExternalText(refusal, problem->external_text());
  } else {
    manyforge::core::SetCause(
        refusal, manyforge::core::CauseOf(error, refusal.code, refusal.producer));
  }
  return manyforge::core::TypedError(std::move(refusal));
}

/// OD-311, OD-610 (2). The caller has reserved the leaving components.
/// Keep the installed adapters pinned while their workers leave and their
/// processes stop. Coordination and retirement both run outside host locks.
template <class Coordinate>
[[nodiscard]] inline std::optional<core::ErrorDTO> RetireLeavingProcesses(
    const std::vector<core::CoordinatedComponent> &installed,
    const std::vector<std::string> &leaving, Coordinate coordinate) {
  const auto leaves = [&](const auto &row) {
    return std::find(leaving.begin(), leaving.end(), row.component_id) != leaving.end();
  };
  auto staying = installed;
  std::erase_if(staying, leaves);
  coordinate(std::move(staying));
  for (const auto &row : installed) {
    if (!leaves(row)) continue;
    auto *owner = dynamic_cast<IComponentProcessOwner *>(row.adapter.get());
    if (!owner) continue;
    const auto stopped = [&] {
      try {
        return owner->RetireProcess();
      } catch (...) {
        coordinate(installed);
        throw;
      }
    }();
    if (stopped.ok()) continue;
    // The candidate was never installed. Re-publish the same owners: their
    // State now reports NotPrepared, the failed stop, or the untouched state.
    coordinate(installed);
    return ScenarioCompositionRefusal(core::TypedError(stopped.error()), row.component_id).error();
  }
  return std::nullopt;
}

/// Shutdown has no candidate to refuse. Finish independent stops even if
/// one fails. A retained adapter can appear in more than one composition.
template <class Report>
inline void RetireShutdownProcesses(const std::vector<core::CoordinatedComponent> &components,
                                    std::set<IComponentProcessOwner *> &seen, Report report) {
  for (const auto &row : components) {
    auto *owner = dynamic_cast<IComponentProcessOwner *>(row.adapter.get());
    if (!owner || !seen.insert(owner).second) continue;
    const auto stopped = owner->RetireProcess();
    if (!stopped.ok()) report(row.component_id, stopped.error());
  }
}

/// Whether a stored composition failure is that refusal. It refuses only its
/// own Apply; the runtime process keeps running.
[[nodiscard]] inline bool
IsScenarioCompositionRefusal(const std::exception_ptr &failure) {
  if (failure == nullptr)
    return false;
  try {
    std::rethrow_exception(failure);
  } catch (const manyforge::core::TypedError &error) {
    return error.code() ==
           manyforge::component_manager::kScenarioCompositionRefusedCode;
  } catch (...) {
    return false;
  }
}

/// The selected-composition RPC error for one caught exception: the refusal
/// keeps its typed code and cause; a direct-control target code is the
/// generic failure's typed cause; anything else is the generic failure.
[[nodiscard]] inline manyforge::core::ErrorDTO
SelectedRuntimeCompositionRpcError(const std::exception &error) {
  if (const auto *typed = dynamic_cast<const manyforge::core::TypedError *>(&error)) {
    if (typed->code() == manyforge::component_manager::kScenarioCompositionRefusedCode)
      return typed->error();
    if (typed->code() == "direct_control_primary_target_missing" ||
        typed->code() == "direct_control_primary_target_ambiguous") {
      auto failure =
          manyforge::core::MakeError("selected_runtime_composition_request_failed");
      manyforge::core::SetCause(failure, typed->error());
      return failure;
    }
  }
  if (const auto *problem = dynamic_cast<const manyforge::core::ProblemError *>(&error);
      problem != nullptr) {
    return problem->AsError<link::ErrorDetailsApplyT>(
        "selected_runtime_composition_request_failed", std::nullopt,
        manyforge::component_manager::kExecutionHostProducer);
  }
  auto failure =
      manyforge::core::MakeError("selected_runtime_composition_request_failed");
  manyforge::core::SetCause(failure,
                            manyforge::core::CauseOf(
                                error, failure.code,
                                manyforge::component_manager::kExecutionHostProducer));
  return failure;
}

/// The failed host Apply result for a failure caught before the Apply
/// changed anything installed: the RPC error of `failure` with
/// `effect = none`, so the Manager releases the Apply's fence and claim (the
/// predecessor is still what is installed).
[[nodiscard]] inline manyforge::core::ErrorDTO
HostApplyFailureBeforeEffect(const std::exception_ptr &failure) {
  manyforge::core::ErrorDTO error;
  try {
    std::rethrow_exception(failure);
  } catch (const std::exception &caught) {
    error = SelectedRuntimeCompositionRpcError(caught);
  } catch (...) {
    error = manyforge::core::MakeError("selected_runtime_composition_request_failed");
  }
  if (auto *details = manyforge::core::DetailsOf<link::ErrorDetailsApplyT>(error))
    details->effect = "none";
  return error;
}

} // namespace manyforge::roboplan_backend::host_detail
