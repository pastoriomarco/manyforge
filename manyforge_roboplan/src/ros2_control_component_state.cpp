#include <manyforge_roboplan/ros2_control_component_state.hpp>

#include <algorithm>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

[[nodiscard]] std::shared_ptr<const core::Fault> fault(const core::FaultCode code,
                                                       Ros2ControlFault observed,
                                                       const core::FaultOperatorAction action,
                                                       const std::int64_t now_ns) {
  core::Fault out;
  out.code = code;
  out.reason = observed.reason;
  out.clearable = action != core::FaultOperatorAction::kNone;
  out.operator_action = action;
  out.external_text = std::move(observed.external_text);
  out.cause = std::move(observed.cause);
  out.since_ns = now_ns;
  if (observed.process_exit) {
    // The exited launch's own values (S4 ruling, C19): pid, core dump and the
    // digests of the description and controllers it ran.
    link::ErrorDetailsComponentFaultT details;
    details.pid = observed.process_exit->pid;
    details.core_dumped = observed.process_exit->core_dumped;
    details.exit_status = observed.process_exit->exit_status;
    details.signal = observed.process_exit->signal;
    details.robot_description_sha256 = observed.process_exit->robot_description_sha256;
    details.controllers_sha256 = observed.process_exit->controllers_sha256;
    out.details.Set(std::move(details));
  }
  return std::make_shared<const core::Fault>(std::move(out));
}

} // namespace

core::ComponentState ros2_control_component_state(const Ros2ControlObservation &observation,
                                                  const std::int64_t now_ns) {
  using Lifecycle = core::ComponentLifecycle;
  using Action = core::FaultOperatorAction;
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.launch_restart_required =
      observation.controller_load_ended ||
      (observation.process_fault && observation.process_fault->process_exit.has_value());
  state.streams = observation.streams;
  const bool reachable = observation.local_owner_ready.has_value() ||
                         (observation.controller_manager_present && observation.observed);
  const auto stale = std::find_if(
      observation.streams.begin(), observation.streams.end(),
      [](const auto &stream) { return stream.freshness == core::StreamFreshness::kStale; });

  // An owner stall offers no action: it clears by itself when the owner's
  // task finishes.
  if (observation.owner_stalled) {
    state.fault = fault(core::FaultCode::kOwnerStalled, {}, Action::kNone, now_ns);
    state.lifecycle = Lifecycle::kFault;
    state.activity = core::ComponentActivity::kUnknown;
    return state;
  }
  if (observation.transport_fault) {
    state.fault = fault(core::FaultCode::kRosTransportFailed, *observation.transport_fault,
                        Action::kRecover, now_ns);
  } else if (observation.process_fault) {
    state.fault = fault(core::FaultCode::kProcessExited, *observation.process_fault,
                        Action::kRecover, now_ns);
  } else if (observation.guard_fault) {
    state.fault = fault(core::FaultCode::kCommunication, *observation.guard_fault,
                        Action::kRecover, now_ns);
  } else if (observation.tool_context_fault) {
    state.fault = fault(core::FaultCode::kVendorFault, *observation.tool_context_fault,
                        Action::kRecover, now_ns);
  } else if (reachable && stale != observation.streams.end() && !observation.simulated) {
    // The stale stream is the one its `streams` entry marks stale.
    state.fault = fault(core::FaultCode::kStreamStale, {}, Action::kRecover, now_ns);
  }

  // Keep the independent fault and its lifecycle. Load still needs to
  // disable a reachable tool whose controllers are only partly active.
  if (reachable && observation.partially_active)
    state.reason = core::ComponentStateReason{std::string(core::kPartialActivationReason)};
  if (state.fault) {
    state.lifecycle = Lifecycle::kFault;
  } else if (!reachable) {
    state.lifecycle = Lifecycle::kOffline;
    state.reason = core::ComponentStateReason{"controller_manager_unavailable"};
  } else if (observation.local_owner_ready.has_value()) {
    state.lifecycle = !*observation.local_owner_ready ? Lifecycle::kNotPrepared
                      : observation.local_owner_enabled ? Lifecycle::kEnabled
                                                        : Lifecycle::kPrepared;
  } else if (observation.partially_active) {
    state.lifecycle = Lifecycle::kNotPrepared;
  } else if (observation.controller_loaded && observation.hardware_active) {
    state.lifecycle =
        observation.controller_active ? Lifecycle::kEnabled : Lifecycle::kPrepared;
  } else {
    state.lifecycle = Lifecycle::kNotPrepared;
  }
  // A simulator that is not playing stops the
  // streams; the component keeps its controller's lifecycle and shows why.
  if (!state.fault && !state.reason && reachable && observation.simulated && stale != observation.streams.end())
    state.reason = core::ComponentStateReason{"simulation_not_playing"};

  // An open goal whose result cannot come back (the manager or the launch
  // is gone), or hasn't come back by its expected end plus the lane's bound,
  // is unknown; otherwise the controller's own report decides.
  const bool result_overdue = observation.goal_past_end_ns &&
                              observation.goal_result_bound_ns &&
                              *observation.goal_past_end_ns > *observation.goal_result_bound_ns;
  if (observation.goal_outcome_unknown || (observation.goal_running &&
      (!reachable || observation.process_fault || observation.transport_fault ||
       result_overdue))) {
    state.activity = core::ComponentActivity::kUnknown;
  } else if (observation.goal_running || observation.decelerating ||
             observation.reset_in_progress) {
    state.activity = core::ComponentActivity::kBusy;
  } else {
    state.activity = core::ComponentActivity::kIdle;
  }
  return state;
}

} // namespace manyforge::roboplan_backend
