#include <manyforge_roboplan/ros2_control_component_adapter.hpp>

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <utility>

namespace manyforge::roboplan_backend {
namespace {

// The action's error: `code`, with the error's reason and outside text
// (ActionError carries no details; a cause only where a ruling set one).
[[nodiscard]] core::ActionError action_error(std::string code, const core::ErrorDTO &error) {
  return core::ActionError{
      std::move(code), error.reason ? std::optional<core::ErrorReason>(*error.reason) : std::nullopt,
      std::nullopt,
      error.external_text ? std::optional<core::ExternalText>(*error.external_text) : std::nullopt,
      error.cause ? std::optional<core::ErrorCause>(*error.cause) : std::nullopt};
}

} // namespace


Ros2ControlComponentAdapter::Ros2ControlComponentAdapter(
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle,
    const std::chrono::nanoseconds lifecycle_command_timeout,
    MockResetPositionPhaseCallback reset_phase, StreamsFn streams, const bool simulated,
    const std::optional<std::chrono::nanoseconds> goal_result_bound)
    : handle_(std::move(handle)), lifecycle_command_timeout_(lifecycle_command_timeout),
      reset_phase_(std::move(reset_phase)), streams_(std::move(streams)),
      simulated_(simulated), goal_result_bound_(goal_result_bound) {}

core::ComponentState Ros2ControlComponentAdapter::State(const std::int64_t now_ns) const {
  auto observation = handle_->ReadObservation(now_ns);
  if (observation.owner_stalled)
    return ros2_control_component_state(observation, now_ns);
  if (streams_) observation.streams = streams_(now_ns);
  observation.simulated = simulated_;
  if (goal_result_bound_) observation.goal_result_bound_ns = goal_result_bound_->count();
  // The open goal's result becomes overdue one nanosecond after its bound.
  result_overdue_at_.store(
      observation.goal_running && observation.goal_past_end_ns && goal_result_bound_ &&
              *observation.goal_past_end_ns <= goal_result_bound_->count()
          ? now_ns + (goal_result_bound_->count() - *observation.goal_past_end_ns) + 1
          : kNoChange,
      std::memory_order_relaxed);
  return ros2_control_component_state(observation, now_ns);
}

std::optional<std::int64_t> Ros2ControlComponentAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  const auto at = result_overdue_at_.load(std::memory_order_relaxed);
  if (at == kNoChange || at <= now_ns) return std::nullopt;
  return at;
}

core::ActionResult Ros2ControlComponentAdapter::Run(const core::ComponentAction action,
                                                    const std::stop_token stop) {
  using Action = core::ComponentAction;
  const bool arm = handle_->motion_domain().has_value();
  // A just-launched component's controllers are loaded by its handle from
  // its start (OD-620); Prepare awaits that load, bounded by the load's own
  // deadlines, before its lifecycle command time starts. A Stop ends only
  // this wait.
  if (action == Action::kPrepare)
    if (auto refused = handle_->AwaitControllerLoad(stop))
      return ros2_control_action_result(action, *refused);
  // The component's lifecycle command time bounds the whole action.
  const auto deadline = std::chrono::steady_clock::now() + lifecycle_command_timeout_;
  // OD-619: a robot's re-arm action still running is awaited within it.
  if (!handle_->AwaitRearmAction(stop, deadline))
    return ros2_control_action_result(
        action, {RetainedRos2ControlSwitchOutcome::kNotSent,
                 core::MakeError(core::error_codes::kExecutionRejected,
                                 core::ErrorReason::component_lifecycle_step_in_flight)});
  const auto result = [&]() -> RetainedRos2ControlSwitchResult {
    switch (action) {
    case Action::kPrepare:
      return arm ? handle_->PrepareArmController(stop, deadline)
                 : handle_->PrepareGripperController(stop, deadline);
    case Action::kEnable:
      if (handle_->ControllerLoadEnded()) {
        auto refusal = core::MakeError("component_launch_not_settled");
        if (auto cause = handle_->ControllerLoadEndCause())
          core::SetCause(refusal, std::move(*cause));
        return {RetainedRos2ControlSwitchOutcome::kNotSent, std::move(refusal)};
      }
      return arm ? handle_->ActivateArmController(stop, deadline)
                 : handle_->SwitchGripperController(true, stop, deadline);
    case Action::kDisable:
      return arm ? handle_->DeactivateArmController(stop, deadline)
                 : handle_->SwitchGripperController(false, stop, deadline);
    case Action::kRecover:
      // The guard's reset, then the controller left inactive and prepared;
      // the next Enable binds a new epoch.
      return arm ? handle_->RecoverArmController(stop, deadline)
                 : handle_->SwitchGripperController(false, stop, deadline);
    case Action::kResetPosition:
      if (arm && reset_phase_) return handle_->ResetMockPosition(stop, reset_phase_);
      break;
    case Action::kPowerOff:
    case Action::kReboot:
    case Action::kSimReset:
    case Action::kStartHandEyeCalibration:
    case Action::kEndHandEyeCalibration:
      break;
    }
    return {RetainedRos2ControlSwitchOutcome::kNotSent,
            core::MakeError("component_action_unsupported")};
  }();
  return ros2_control_action_result(action, result);
}

std::vector<core::Capability> Ros2ControlComponentAdapter::capabilities() const {
  if (reset_phase_ && handle_->mock_reset_position_target().has_value())
    return {core::Capability::kResetPosition};
  return {};
}

Ros2ControlDriverRestartAdapter::Ros2ControlDriverRestartAdapter(
    std::shared_ptr<core::IComponentAdapter> lane,
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle,
    std::function<core::Result<void>(std::stop_token)> restart_driver)
    : lane_(std::move(lane)), handle_(std::move(handle)),
      restart_driver_(std::move(restart_driver)) {}

core::ComponentState Ros2ControlDriverRestartAdapter::State(const std::int64_t now_ns) const {
  return lane_->State(now_ns);
}

std::optional<std::int64_t> Ros2ControlDriverRestartAdapter::NextStateChangeAt(
    const std::int64_t now_ns) const {
  return lane_->NextStateChangeAt(now_ns);
}

core::ActionResult Ros2ControlDriverRestartAdapter::Run(const core::ComponentAction action,
                                                        const std::stop_token stop) {
  using Action = core::ComponentAction;
  if ((action != Action::kPrepare && action != Action::kRecover) || !restart_driver_ || !handle_)
    return lane_->Run(action, stop);
  if (!handle_->ControllerLaunchExited() &&
      !(action == Action::kRecover && handle_->ControllerLoadEnded()))
    return lane_->Run(action, stop);
  if (auto restarted = restart_driver_(stop); !restarted.ok()) {
    core::ActionResult failed;
    failed.action = action;
    failed.outcome = core::ActionOutcome::kFailed;
    failed.error = action_error(restarted.error().code, restarted.error());
    return failed;
  }
  // The new launch: Prepare's wait for its controllers, then Recover's step.
  auto prepared = lane_->Run(Action::kPrepare, stop);
  prepared.action = action;
  if (action == Action::kPrepare || prepared.outcome != core::ActionOutcome::kSucceeded)
    return prepared;
  return lane_->Run(Action::kRecover, stop);
}

std::vector<core::Capability> Ros2ControlDriverRestartAdapter::capabilities() const {
  return lane_->capabilities();
}

core::ActionResult ros2_control_action_result(const core::ComponentAction action,
                                              const RetainedRos2ControlSwitchResult &result) {
  core::ActionResult out;
  out.action = action;
  switch (result.outcome) {
  case RetainedRos2ControlSwitchOutcome::kSucceeded:
    out.outcome = core::ActionOutcome::kSucceeded;
    return out;
  case RetainedRos2ControlSwitchOutcome::kUncertain:
    out.outcome = core::ActionOutcome::kUnknown;
    break;
  case RetainedRos2ControlSwitchOutcome::kNotSent:
  case RetainedRos2ControlSwitchOutcome::kFailed:
  case RetainedRos2ControlSwitchOutcome::kFailedNoEffect:
  case RetainedRos2ControlSwitchOutcome::kFailedEffectObserved:
    out.outcome = core::ActionOutcome::kFailed;
    break;
  }
  // A lifecycle step the handle refused carries the handle's generic motion
  // code; for a component action it is the component's refusal.
  if (result.error) {
    out.error = action_error(result.error->code == "execution_rejected"
                                 ? std::string("component_action_refused")
                                 : result.error->code,
                             *result.error);
  }
  return out;
}

} // namespace manyforge::roboplan_backend
