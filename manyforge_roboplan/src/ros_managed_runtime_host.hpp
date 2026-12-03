#pragma once

#include <manyforge_component_manager/apply_completion.hpp>
#include <manyforge_component_manager/selected_runtime_composition.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/controller_launch_artifacts.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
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

/// `text` cut to at most `bytes` bytes on a UTF-8 character boundary.
[[nodiscard]] inline std::string BoundedUtf8(const std::string_view text,
                                             const std::size_t bytes) {
  if (text.size() <= bytes)
    return std::string(text);
  auto end = bytes;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
    --end;
  return std::string(text.substr(0U, end));
}

/// Whether a replaced or removed component keeps
/// the host Apply from going ahead. An `enabled` one does, unless its latest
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
  return state.lifecycle == manyforge::core::ComponentLifecycle::kEnabled &&
         !(disable_failed && !state.action &&
           state.activity != manyforge::core::ComponentActivity::kBusy);
}

/// OD-370 (B): the typed refusal of an Apply that would re-seal the kept
/// `component_id` while its Kernel refuses the collision resource
/// replacement (`kernel_refusal`, e.g. not Idle after a failed operation).
/// Raised before any effect, so nothing changed.
[[nodiscard]] inline manyforge::core::ErrorDTO
KeptOwnerNotIdleApplyRefusal(const std::string &component_id,
                             const manyforge::core::ErrorDTO &kernel_refusal) {
  const auto reason = kernel_refusal.details.find("reason");
  return {"apply_requires_idle_kept_component",
          "Reset the Program before this Apply: " + component_id +
              " still holds an operation.",
          {{"component_id", component_id},
           {"kernel_reason", reason != kernel_refusal.details.end()
                                 ? reason->second
                                 : kernel_refusal.code},
           {"effect", "none"}}};
}

/// A component's site address that can't be resolved (no site settings file,
/// unknown `device_address_ref`): the resolver's typed error, naming the
/// component in its message and `details.component_id`.
[[nodiscard]] inline manyforge::core::TypedError
SiteAddressRefusal(const manyforge::core::ErrorDTO &error,
                   const std::string &component_id) {
  auto details = error.details;
  details.insert_or_assign("component_id", component_id);
  return {error.code, "component " + component_id + ": " + error.message,
          std::move(details),
          std::string(manyforge::component_manager::kExecutionHostProducer)};
}

/// The typed refusal of a candidate whose composition found a data or setup
/// inconsistency. `details.cause` keeps the original message, `cause_code`
/// a typed cause's code, and `component_id` the component being composed
/// when known (else the typed cause's own); all fit the Manager's retained
/// failure bounds.
[[nodiscard]] inline manyforge::core::TypedError
ScenarioCompositionRefusal(const std::exception &error,
                           const std::string &component_id = {}) {
  namespace component_manager = manyforge::component_manager;
  const std::string cause = error.what();
  std::map<std::string, std::string> details{
      {"cause",
       BoundedUtf8(cause, component_manager::
                              kMaximumManagerApplyFailureCauseDetailValueBytes)}};
  const auto *typed = dynamic_cast<const manyforge::core::TypedError *>(&error);
  std::string component = component_id;
  if (component.empty() && typed != nullptr) {
    const auto named = typed->details().find("component_id");
    if (named != typed->details().end())
      component = named->second;
  }
  if (!component.empty())
    details.emplace("component_id",
                    BoundedUtf8(component,
                                component_manager::
                                    kMaximumManagerApplyFailureCauseDetailValueBytes));
  if (typed != nullptr)
    details.emplace("cause_code", typed->code());
  return {std::string(component_manager::kScenarioCompositionRefusedCode),
          BoundedUtf8("Scenario refused: " + cause,
                      component_manager::kMaximumManagerApplyFailureMessageBytes),
          std::move(details),
          std::string(component_manager::kExecutionHostProducer)};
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
/// keeps its typed code and cause; anything else is the generic failure.
[[nodiscard]] inline manyforge::core::ErrorDTO
SelectedRuntimeCompositionRpcError(const std::exception &error) {
  if (const auto *typed = dynamic_cast<const manyforge::core::TypedError *>(&error)) {
    if (typed->code() == manyforge::component_manager::kScenarioCompositionRefusedCode)
      return typed->error();
    if (typed->code() == "direct_control_primary_target_missing" ||
        typed->code() == "direct_control_primary_target_ambiguous")
      return {"selected_runtime_composition_request_failed", error.what(),
              {{"code", typed->code()}}};
  }
  return {"selected_runtime_composition_request_failed", error.what(), {}};
}

/// The failed host Apply result for a failure caught before the Apply
/// changed anything installed: the RPC error of `failure` with
/// `details.effect = none`, so the Manager releases the Apply's fence and
/// claim (the predecessor is still what is installed).
[[nodiscard]] inline manyforge::core::ErrorDTO
HostApplyFailureBeforeEffect(const std::exception_ptr &failure) {
  manyforge::core::ErrorDTO error;
  try {
    std::rethrow_exception(failure);
  } catch (const std::exception &caught) {
    error = SelectedRuntimeCompositionRpcError(caught);
  } catch (...) {
    error = {"selected_runtime_composition_request_failed",
             "selected runtime-composition request failed", {}};
  }
  error.message = BoundedUtf8(
      error.message, manyforge::component_manager::kMaximumManagerApplyFailureMessageBytes);
  error.details.insert_or_assign("effect", "none");
  return error;
}

} // namespace manyforge::roboplan_backend::host_detail
