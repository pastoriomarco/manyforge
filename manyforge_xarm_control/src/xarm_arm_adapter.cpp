// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <manyforge_xarm_control/xarm_arm_adapter.hpp>
#include <manyforge_xarm_control/xarm_fault.hpp>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <utility>


namespace manyforge::xarm_control {

using core::ActionOutcome;
using core::ActionResult;
using core::ComponentAction;
using core::ComponentLifecycle;

namespace {

/// After `set_tcp_offset` and `set_state(0)`, the robot reports joint-servo
/// mode and the ready state within this bound (5 Hz reports).
constexpr std::int64_t kXArmTcpOffsetReadyNs = 3'000'000'000LL;

[[nodiscard]] ActionResult result(const ComponentAction action, const ActionOutcome outcome,
                                  std::optional<core::ActionError> error = std::nullopt) {
  ActionResult made;
  made.action = action;
  made.outcome = outcome;
  made.error = std::move(error);
  return made;
}

/// The action's error: the typed error's code, reason and outside text
/// (`ActionError` carries no details), with the vendor's code where one names
/// it.
[[nodiscard]] core::ActionError action_error(const core::ErrorDTO &error,
                                             std::optional<std::string> vendor_code) {
  return core::ActionError{
      error.code,
      error.reason ? std::optional<core::ErrorReason>(*error.reason) : std::nullopt,
      std::move(vendor_code),
      error.external_text ? std::optional<core::ExternalText>(*error.external_text) : std::nullopt,
      std::nullopt};
}

[[nodiscard]] ActionResult failed(const ComponentAction action, const core::ErrorDTO &error,
                                  std::optional<std::string> vendor_code = std::nullopt) {
  return result(action, ActionOutcome::kFailed, action_error(error, std::move(vendor_code)));
}

/// The controller's own names for the pair it reported, the vendor code of a
/// not-ready or not-clear refusal: `C<error> mode=<mode> state=<state>`.
[[nodiscard]] std::string reported_pair(const XArmObservedState &observed) {
  return xarm_vendor_code(observed.error_code) + " mode=" + std::to_string(observed.mode) +
         " state=" + std::to_string(observed.state);
}

/// One call's allowed time within a tool-context step: min(the call cap,
/// the step's remaining time); none left: not sent.
[[nodiscard]] std::optional<std::chrono::nanoseconds>
allowed_call_time(const std::optional<std::chrono::steady_clock::time_point> &step_deadline) {
  if (!step_deadline) return kXArmServiceResponseTimeout;
  const auto now = std::chrono::steady_clock::now();
  if (now >= *step_deadline) return std::nullopt;
  return std::min<std::chrono::nanoseconds>(
      kXArmServiceResponseTimeout,
      std::chrono::duration_cast<std::chrono::nanoseconds>(*step_deadline - now));
}

} // namespace

/// Marks an own operation (an action or a tool-context send) for its whole
/// duration: its mode and state changes are never external control.
class XArmArmAdapter::OwnOperation final {
public:
  explicit OwnOperation(XArmArmAdapter &adapter) : adapter_(adapter) {
    std::lock_guard lock(adapter_.mutex_);
    ++adapter_.own_operations_;
  }
  ~OwnOperation() {
    const auto now = adapter_.Now();
    std::lock_guard lock(adapter_.mutex_);
    --adapter_.own_operations_;
    adapter_.own_ended_at_ns_ = now;
    adapter_.own_settled_ = false;
  }
  OwnOperation(const OwnOperation &) = delete;
  OwnOperation &operator=(const OwnOperation &) = delete;

private:
  XArmArmAdapter &adapter_;
};

/// Marks an own arming for its whole duration, on every return path.
class XArmArmAdapter::ArmingScope final {
public:
  explicit ArmingScope(XArmArmAdapter &adapter) : adapter_(adapter) {
    adapter_.arming_.fetch_add(1, std::memory_order_acq_rel);
  }
  ~ArmingScope() { adapter_.arming_.fetch_sub(1, std::memory_order_acq_rel); }
  ArmingScope(const ArmingScope &) = delete;
  ArmingScope &operator=(const ArmingScope &) = delete;

private:
  XArmArmAdapter &adapter_;
};

XArmArmAdapter::XArmArmAdapter(XArmArmAdapterConfig config, XArmArmAdapterPorts ports)
    : config_(config), ports_(std::move(ports)),
      tool_context_(
          [this](const core::Pose3DTO &tcp, const XArmToolContextBound &bound) {
            return SendTcpOffset(tcp, bound);
          },
          [this](const double mass_kg, const std::array<double, 3> &center_of_mass_m,
                 const XArmToolContextBound &bound) {
            const auto allowed = allowed_call_time(bound.step_deadline);
            if (!allowed)
              return XArmServiceCallResult{
                  XArmServiceCallOutcome::kNotSent,
                  XArmServiceCallReason::component_lifecycle_deadline_expired, std::nullopt};
            return ports_.driver->SetTcpLoad(mass_kg, center_of_mass_m, *allowed,
                                             bound.cancellation);
          },
          [this]() -> std::optional<std::array<double, 6>> {
            const auto observed = ports_.status->observe();
            if (!Fresh(observed, Now()) || observed.tcp_offset.size() != 6U)
              return std::nullopt;
            std::array<double, 6> offset{};
            std::copy(observed.tcp_offset.begin(), observed.tcp_offset.end(), offset.begin());
            return offset;
          }) {
  if (!ports_.status || !ports_.driver || !ports_.lane || !ports_.hardware ||
      !ports_.hardware_active || !ports_.pause || !ports_.measured_joints ||
      ports_.clock == nullptr)
    throw std::invalid_argument("the xArm arm adapter needs every port");
  if (config_.axis_count < 1 || config_.axis_count > 7)
    throw std::invalid_argument("an xArm-family robot has 1 to 7 axes");
}

void XArmArmAdapter::ObserveOwnerEstop() const {
  std::lock_guard lock(mutex_);
  if (armed_ && own_operations_ == 0)
    stopped_by_estop_.store(true, std::memory_order_release);
}

void XArmArmAdapter::ForgetOwnerEstop() noexcept {
  std::lock_guard lock(mutex_);
  stopped_by_estop_.store(false, std::memory_order_release);
}

bool XArmArmAdapter::Arming() const {
  // Its own arming, or the host's re-arm action for a motion's TCP offset
  // (OD-619: it holds until that action, rebind included, has ended).
  return arming_.load(std::memory_order_acquire) > 0 ||
         (ports_.rearm_in_flight && ports_.rearm_in_flight());
}

void XArmArmAdapter::OnReport(const XArmObservedState &report) {
  // The plugin's readiness (`_xarm_is_ready_write`): no error, a state up to
  // ready, joint-servo mode. Ready: nothing to do (only Enable switches the
  // controllers on).
  if (report.error_code == 0 && report.state <= kXArmReadyState &&
      report.mode == kXArmJointServoMode)
    return;
  // Its own arming changes mode and state itself; its controllers stay.
  if (Arming() || !ports_.controllers_active || !ports_.deactivate_controllers) return;
  // As the plugin: only with the hardware on (its write loop runs), and only
  // when there is something to switch off.
  if (!ports_.hardware_active() || !ports_.controllers_active()) return;
  // At most one request outstanding; no lock across the send.
  if (deactivation_pending_->exchange(true, std::memory_order_acq_rel)) return;
  if (!ports_.deactivate_controllers(
          [pending = deactivation_pending_] { pending->store(false, std::memory_order_release); }))
    deactivation_pending_->store(false, std::memory_order_release);
}

std::int64_t XArmArmAdapter::Now() const { return ports_.clock->now(); }

bool XArmArmAdapter::Fresh(const XArmObservedState &observed, const std::int64_t now_ns) const {
  return observed.received_timestamp_ns &&
         now_ns - *observed.received_timestamp_ns <= kXArmStatusFreshnessNs;
}

bool XArmArmAdapter::ExternalControl(const XArmObservedState &observed,
                                     const std::int64_t now_ns) const {
  std::lock_guard lock(mutex_);
  // Only while ManyForge has the arm armed, outside its own operations and
  // once the last one settled.
  if (!armed_ || own_operations_ > 0 || !Fresh(observed, now_ns)) return false;
  if (observed.error_code != 0) {
    // A controller error explains the pair it reports (the owner's error
    // fault) and drops the arm out of its armed state (an e-stop
    // leaves it stopped with the motors off); its Enable re-arms it.
    armed_ = false;
    return false;
  }
  const bool changed =
      observed.mode != kXArmJointServoMode ||
      (observed.state != kXArmMovingState && observed.state != kXArmReadyState);
  if (!own_settled_) {
    // Settled by a report after it showing the armed pair, or by time.
    if (*observed.received_timestamp_ns > own_ended_at_ns_ && !changed)
      own_settled_ = true;
    else if (now_ns - own_ended_at_ns_ <= kXArmOwnOperationSettleNs)
      return false;
    else
      own_settled_ = true;
  }
  return changed;
}

std::optional<std::int64_t> XArmArmAdapter::NextStateChangeAt(const std::int64_t now_ns) const {
  auto next = ports_.lane->NextStateChangeAt(now_ns);
  const auto earliest = [&next](const std::int64_t at) { next = next ? std::min(*next, at) : at; };
  const auto observed = ports_.status->observe();
  if (Fresh(observed, now_ns))
    earliest(*observed.received_timestamp_ns + kXArmStatusFreshnessNs + 1);
  std::lock_guard lock(mutex_);
  if (armed_ && own_operations_ == 0 && !own_settled_ &&
      now_ns - own_ended_at_ns_ <= kXArmOwnOperationSettleNs)
    earliest(own_ended_at_ns_ + kXArmOwnOperationSettleNs + 1);
  return next;
}

void XArmArmAdapter::ReleaseExternalControl(const std::int64_t now_ns) {
  if (!ExternalControl(ports_.status->observe(), now_ns)) return;
  std::lock_guard lock(mutex_);
  armed_ = false;
}

core::ComponentState XArmArmAdapter::State(const std::int64_t now_ns) const {
  auto state = ports_.lane->State(now_ns);
  state.observed_at_ns = now_ns;
  // The lane's own process state (offline, process exited) comes first.
  if (state.lifecycle == ComponentLifecycle::kOffline ||
      (state.fault && (state.fault->code == core::FaultCode::kProcessExited ||
                       state.fault->code == core::FaultCode::kRosTransportFailed))) {
    // Its Prepare doesn't survive the process: the next one starts not
    // prepared.
    std::lock_guard lock(mutex_);
    prepared_ = false;
    return state;
  }
  {
    // The hardware off after its own Prepare, Recover or Disable (motors
    // off): prepared, Enable arms it.
    std::lock_guard lock(mutex_);
    if (prepared_ && !state.launch_restart_required && state.lifecycle == ComponentLifecycle::kNotPrepared)
      state.lifecycle = ComponentLifecycle::kPrepared;
  }
  const auto observed = ports_.status->observe();
  if (!state.launch_restart_required && state.fault && state.fault->code == core::FaultCode::kStreamStale) {
    // Read controller activity without the arm mutex. Serialize the final
    // flag/report check with lifecycle and owner-replacement invalidation.
    const bool inactive = ports_.controllers_inactive && ports_.controllers_inactive();
    std::lock_guard lock(mutex_);
    const auto current = ports_.status->observe();
    if (Arming()) {
      // Its own arming: its hardware switch pauses the streams (they still
      // show stale); the action verifies them before it succeeds and fails
      // typed if they never return.
      state.fault.reset();
      state.lifecycle = ComponentLifecycle::kPrepared;
      state.reason = core::ComponentStateReason{"xarm_arming"};
    } else if (stopped_by_estop_.load(std::memory_order_acquire) && Fresh(current, now_ns)) {
      if (current.error_code >= 1 && current.error_code <= 3) {
        state.fault.reset();
        state.lifecycle = ComponentLifecycle::kPrepared;
        state.reason = core::ComponentStateReason{"stopped_by_estop"};
      } else if (current.error_code == 0 && inactive) {
        state.fault.reset();
        state.lifecycle = ComponentLifecycle::kPrepared;
        state.reason = core::ComponentStateReason{"controllers_stopped_after_estop"};
      }
    }
  }
  // All motors off: nothing can be executing.
  if (Fresh(observed, now_ns) && observed.motion_enable_mask >= 0 &&
      (observed.motion_enable_mask & ((1 << config_.axis_count) - 1)) == 0)
    state.activity = core::ComponentActivity::kIdle;
  return state;
}

std::vector<core::Capability> XArmArmAdapter::capabilities() const { return {}; }

ActionResult XArmArmAdapter::Run(const ComponentAction action, const std::stop_token stop) {
  // OD-619: a re-arm action still running is awaited within this action's
  // lifecycle command time; it is never cut.
  if (ports_.await_rearm &&
      !ports_.await_rearm(stop, std::chrono::steady_clock::now() +
                                    config_.action_timeout))
    return failed(action, core::MakeError(core::error_codes::kExecutionRejected,
                                          core::ErrorReason::component_lifecycle_step_in_flight));
  OwnOperation own(*this);
  if (action == ComponentAction::kEnable || action == ComponentAction::kDisable ||
      action == ComponentAction::kRecover)
    ForgetOwnerEstop();
  switch (action) {
  case ComponentAction::kPrepare:
  case ComponentAction::kRecover: return Prepare(action, stop);
  case ComponentAction::kEnable: return Enable(stop);
  case ComponentAction::kDisable: return Disable(stop);
  case ComponentAction::kPowerOff:
  case ComponentAction::kReboot:
  case ComponentAction::kResetPosition:
  case ComponentAction::kSimReset:
  case ComponentAction::kStartHandEyeCalibration:
  case ComponentAction::kEndHandEyeCalibration:
    break;
  }
  return failed(action, core::MakeError("component_action_unsupported"));
}

ActionResult XArmArmAdapter::Lane(const ComponentAction lane_action,
                                  const ComponentAction action, const std::stop_token stop) {
  auto made = ports_.lane->Run(lane_action, stop);
  made.action = action;
  std::lock_guard lock(mutex_);
  if (lane_action == ComponentAction::kEnable)
    armed_ = made.outcome == ActionOutcome::kSucceeded;
  else if (made.outcome != ActionOutcome::kFailed)
    armed_ = false;
  return made;
}

ActionResult XArmArmAdapter::Hardware(
    const bool active, const ComponentAction action,
    const std::optional<std::chrono::steady_clock::time_point> step_deadline,
    const std::stop_token stop) {
  auto made = ports_.hardware(active, step_deadline, stop);
  made.action = action;
  return made;
}

ActionResult XArmArmAdapter::Disable(const std::stop_token stop) {
  // The arm controller off, then the hardware off (the plugin
  // selects position mode).
  auto disabled = Lane(ComponentAction::kDisable, ComponentAction::kDisable, stop);
  if (disabled.outcome != ActionOutcome::kSucceeded) return disabled;
  auto off = Hardware(false, ComponentAction::kDisable, std::nullopt, stop);
  if (off.outcome == ActionOutcome::kSucceeded) {
    std::lock_guard lock(mutex_);
    prepared_ = true;
  }
  return off;
}

ActionResult XArmArmAdapter::Prepare(const ComponentAction action, const std::stop_token stop) {
  // Motors off. The owner, prepared first, connected the driver (its
  // Recover, not its Prepare, also clears a latched error; never
  // `motion_enable`). The lane's prepare or recover leaves the
  // hardware as it is; it is switched off (at once when it already is, as on
  // a fresh process: the launch starts it inactive).
  const auto deadline = Now() + config_.action_timeout.count();
  auto made = Lane(action, action, stop);
  if (made.outcome != ActionOutcome::kSucceeded) return made;
  made = Hardware(false, action, std::nullopt, stop);
  if (made.outcome != ActionOutcome::kSucceeded) return made;
  // The driver's status report (state, mode, errors), within the action's
  // time.
  while (!Fresh(ports_.status->observe(), Now())) {
    if (stop.stop_requested())
      return failed(action, core::MakeError("component_action_interrupted_by_stop"));
    if (Now() >= deadline)
      return failed(action, core::MakeError("xarm_status_unavailable"));
    ports_.pause();
  }
  std::lock_guard lock(mutex_);
  prepared_ = true;
  return made;
}

bool XArmArmAdapter::NeedsArming() const {
  const auto observed = ports_.status->observe();
  const int axes = (1 << config_.axis_count) - 1;
  return Fresh(observed, Now()) &&
         (observed.mode != kXArmJointServoMode ||
          (observed.state != kXArmMovingState && observed.state != kXArmReadyState) ||
          observed.motion_enable_mask < 0 || (observed.motion_enable_mask & axes) != axes);
}

ActionResult XArmArmAdapter::Arm(const std::stop_token stop) {
  // As a Disable then Prepare: the arm controller off, the hardware off
  // (when on, so that its activation runs the arming again), then on: the
  // plugin's `clean_error`, `clean_warn`, `motion_enable`, `set_mode(1)`,
  // `set_state(0)`, with the joint state broadcaster.
  constexpr auto action = ComponentAction::kEnable;
  const ArmingScope arming(*this);
  // A deactivation left unanswered (its controller manager gone with a
  // driver restart) no longer holds back the next one.
  deactivation_pending_->store(false, std::memory_order_release);
  const auto deadline = Now() + config_.action_timeout.count();
  // The same lifecycle command time bounds the hardware switch's
  // controller-manager calls (they wait on the steady clock): one left
  // unanswered ends the Enable `unknown` (the switch's own timeout).
  const auto step_deadline = std::chrono::steady_clock::now() + config_.action_timeout;
  auto made = Lane(ComponentAction::kDisable, action, stop);
  if (made.outcome != ActionOutcome::kSucceeded) return made;
  made = Hardware(false, action, step_deadline, stop);
  if (made.outcome != ActionOutcome::kSucceeded) return made;
  made = Hardware(true, action, step_deadline, stop);
  if (made.outcome != ActionOutcome::kSucceeded) return made;
  {
    std::lock_guard lock(mutex_);
    armed_ = true;
    prepared_ = false;
  }
  const auto armed_at = Now();
  const auto interrupted = [&] {
    return failed(action, core::MakeError("component_action_interrupted_by_stop"));
  };
  // First a report received after the arming that shows the robot ready.
  const int axes = (1 << config_.axis_count) - 1;
  std::int64_t ready_at = 0;
  for (;;) {
    const auto observed = ports_.status->observe();
    if (observed.received_timestamp_ns && *observed.received_timestamp_ns > armed_at &&
        observed.error_code == 0 && observed.mode == kXArmJointServoMode &&
        (observed.state == kXArmMovingState || observed.state == kXArmReadyState) &&
        observed.motion_enable_mask >= 0 && (observed.motion_enable_mask & axes) == axes) {
      ready_at = *observed.received_timestamp_ns;
      break;
    }
    if (stop.stop_requested()) return interrupted();
    if (Now() >= deadline)
      return failed(action, core::MakeError("xarm_not_ready"), reported_pair(observed));
    ports_.pause();
  }
  // Then joint states stamped after that report.
  while (!FlowingSince(ready_at)) {
    if (stop.stop_requested()) return interrupted();
    if (Now() >= deadline)
      return failed(action, core::MakeError("xarm_joint_angles_unavailable"));
    ports_.pause();
  }
  return made;
}

bool XArmArmAdapter::FlowingSince(const std::int64_t ready_at_ns) const {
  // Joint states stamped after `ready_at_ns` (the plugin freezes its joint
  // states while an error is present: older ones may be the pose from
  // before the arming), and the controller manager's activity showing the
  // broadcaster active.
  const auto now = Now();
  const auto streams = ports_.lane->State(now).streams;
  const auto joints = std::find_if(streams.begin(), streams.end(), [](const auto &stream) {
    return stream.stream_id == "measured_joints";
  });
  return joints != streams.end() && joints->freshness == core::StreamFreshness::kFresh &&
         joints->age_ns && *joints->age_ns <= now - ready_at_ns &&
         ports_.measured_joints().has_value() &&
         (!ports_.broadcaster_active || ports_.broadcaster_active());
}

std::optional<ActionResult> XArmArmAdapter::EstopStillActive() const {
  // Enable's activation cleared the controller error; an e-stop error
  // (C1-C3) that stays means the e-stop or the control box's emergency
  // input is still active.
  const auto observed = ports_.status->observe();
  if (!Fresh(observed, Now()) || observed.error_code < 1 || observed.error_code > 3)
    return std::nullopt;
  auto error = core::MakeError("robot_estop_active");
  error.external_text = std::make_unique<core::ExternalText>(xarm_vendor_text(observed.error_code));
  return failed(ComponentAction::kEnable, error, xarm_vendor_code(observed.error_code));
}

ActionResult XArmArmAdapter::Enable(const std::stop_token stop) {
  std::optional<std::int64_t> rearmed_at;
  // The motors are switched on here, never at Prepare.
  if (!ports_.hardware_active() || NeedsArming()) {
    auto armed = Arm(stop);
    if (armed.outcome != ActionOutcome::kSucceeded) {
      if (auto estop = EstopStillActive()) return *estop;
      return armed;
    }
    rearmed_at = Now();
  }
  if (auto refused = CheckEnableGate(rearmed_at, stop)) return *refused;
  return Lane(ComponentAction::kEnable, ComponentAction::kEnable, stop);
}

std::optional<ActionResult>
XArmArmAdapter::CheckEnableGate(const std::optional<std::int64_t> since_ns,
                                const std::stop_token stop) {
  const auto refuse = [](core::ErrorDTO error, std::optional<std::string> vendor = std::nullopt) {
    return std::optional<ActionResult>(
        failed(ComponentAction::kEnable, std::move(error), std::move(vendor)));
  };
  auto observed = ports_.status->observe();
  if (since_ns) {
    // After a re-arm, only a report received after it shows its result.
    const auto started = Now();
    while (!(observed.received_timestamp_ns && *observed.received_timestamp_ns > *since_ns) &&
           !stop.stop_requested() && Now() - started < kXArmStatusFreshnessNs) {
      ports_.pause();
      observed = ports_.status->observe();
    }
    if (!(observed.received_timestamp_ns && *observed.received_timestamp_ns > *since_ns))
      return stop.stop_requested()
                 ? refuse(core::MakeError("component_action_interrupted_by_stop"))
                 : refuse(core::MakeError("xarm_status_unavailable"));
  }
  if (!Fresh(observed, Now())) return refuse(core::MakeError("xarm_status_unavailable"));
  if (auto estop = EstopStillActive()) return *estop;
  const int axes = (1 << config_.axis_count) - 1;
  if (observed.error_code != 0 || observed.mode != kXArmJointServoMode ||
      (observed.state != kXArmMovingState && observed.state != kXArmReadyState) ||
      observed.motion_enable_mask < 0 || (observed.motion_enable_mask & axes) != axes)
    return refuse(core::MakeError("xarm_not_ready"), reported_pair(observed));
  const auto measured = ports_.measured_joints();
  const auto count = static_cast<std::size_t>(config_.axis_count);
  if (!measured || measured->size() != count || observed.joint_angles_rad.size() < count)
    return refuse(core::MakeError("xarm_joint_angles_unavailable"));
  for (std::size_t axis = 0U; axis < count; ++axis) {
    const auto reported = observed.joint_angles_rad[axis];
    const auto actual = (*measured)[axis];
    if (!std::isfinite(reported) || !std::isfinite(actual))
      return refuse(core::MakeError("xarm_joint_angles_unavailable"));
    if (std::abs(actual - reported) > config_.joint_agreement_tolerance_rad)
      return refuse(core::MakeError("xarm_measured_joints_disagree"));
  }
  return std::nullopt;
}

XArmJointSampleUse XArmArmAdapter::JointSampleUse(const std::int64_t now_ns,
                                                  const std::vector<double> &positions) const {
  if (positions.empty() ||
      std::all_of(positions.begin(), positions.end(),
                  [](const double value) { return value == 0.0; }) ||
      !std::all_of(positions.begin(), positions.end(),
                   [](const double value) { return std::isfinite(value); }))
    return XArmJointSampleUse::kIgnore;
  // With the hardware off (prepared, motors off) the driver's own
  // topic carries the true pose, e-stop included; the broadcaster isn't relied on.
  if (!ports_.hardware_active()) return XArmJointSampleUse::kLeads;
  const auto observed = ports_.status->observe();
  std::lock_guard lock(mutex_);
  return rearms_ > 0 && Fresh(observed, now_ns) && observed.error_code == 0
             ? XArmJointSampleUse::kLeads
             : XArmJointSampleUse::kDisplay;
}

core::Result<bool>
XArmArmAdapter::ApplyToolContext(const std::optional<core::Pose3DTO> &offset,
                                 const std::optional<core::ToolContextPointMassDTO> &payload,
                                 const bool at_enable, const XArmToolContextBound &bound) {
  OwnOperation own(*this);
  const ArmingScope arming(*this);
  {
    std::lock_guard lock(mutex_);
    ++rearms_;
  }
  auto applied = tool_context_.Apply(offset, payload, at_enable, bound);
  {
    std::lock_guard lock(mutex_);
    --rearms_;
  }
  return applied;
}

XArmTcpOffsetSent XArmArmAdapter::SendTcpOffset(const core::Pose3DTO &tcp,
                                                const XArmToolContextBound &bound) {
  // From ready, `set_tcp_offset` applies but the controller drops to state 5
  // and stays there; `set_state(0)` restores ready (live 2026-10-28). Each
  // call once; then a fresh ready report, which also shows the offset.
  const auto send = [&](const auto &call) -> XArmServiceCallResult {
    const auto allowed = allowed_call_time(bound.step_deadline);
    if (!allowed)
      return {XArmServiceCallOutcome::kNotSent,
              XArmServiceCallReason::component_lifecycle_deadline_expired, std::nullopt};
    return call(*allowed);
  };
  // A step that did not succeed: the refusal (execution_rejected) with the
  // step's own reason, or the call's own code when it was sent and unanswered
  // (robot_controller_unresponsive) or left unsent for want of time
  // (component_lifecycle_deadline_expired). The call's outcome, vendor return
  // and the step's effect travel in the arm the code names.
  const auto step_failure = [](const std::string_view code,
                               const core::ErrorReason reason,
                               const std::string_view field,
                               const link::ErrorDetailsControllerCallEffect effect,
                               const XArmServiceCallResult *const call = nullptr) {
    if (code == core::error_codes::kExecutionRejected) {
      link::ErrorDetailsKernelRefusalT details;
      details.effect = effect;
      return XArmTcpOffsetSent{false,
                               core::MakeError(code, reason, std::move(details))};
    }
    link::ErrorDetailsControllerCallT details;
    if (!field.empty()) details.tool_context_field = std::string(field);
    details.effect = effect;
    if (call != nullptr) {
      if (call->reason) details.call_reason = *call->reason;
      if (call->vendor_return) details.vendor_return = *call->vendor_return;
    }
    return XArmTcpOffsetSent{false,
                             core::MakeError(code, reason, std::move(details))};
  };
  // A step's code: an unanswered sent call is the robot controller
  // unresponsive, a call left unsent for want of time the expired lifecycle
  // deadline, anything else the typed refusal.
  const auto step_code = [](const XArmServiceCallResult &call) -> std::string_view {
    if (call.outcome != XArmServiceCallOutcome::kNotSent && XArmCallUnanswered(call.reason))
      return kRobotControllerUnresponsiveCode;
    if (call.reason == XArmServiceCallReason::component_lifecycle_deadline_expired)
      return "component_lifecycle_deadline_expired";
    return core::error_codes::kExecutionRejected;
  };
  const auto offset = send([&](const std::chrono::nanoseconds allowed) {
    return ports_.driver->SetTcpOffset(tcp, allowed, bound.cancellation);
  });
  if (offset.outcome != XArmServiceCallOutcome::kSucceeded) {
    const auto code = step_code(offset);
    return step_failure(
        code, core::ErrorReason::tool_context_not_applied, "tcp_offset",
        offset.outcome != XArmServiceCallOutcome::kNotSent
            ? link::ErrorDetailsControllerCallEffect::possible
            : link::ErrorDetailsControllerCallEffect::not_started,
        &offset);
  }
  const auto ready = send([&](const std::chrono::nanoseconds allowed) {
    return ports_.driver->SetState(0, allowed, bound.cancellation);
  });
  if (ready.outcome != XArmServiceCallOutcome::kSucceeded) {
    const auto code = step_code(ready);
    return step_failure(code, core::ErrorReason::xarm_reengage_not_confirmed, "set_state",
                        link::ErrorDetailsControllerCallEffect::possible, &ready);
  }
  const auto since = Now();
  const int axes = (1 << config_.axis_count) - 1;
  for (;;) {
    const auto observed = ports_.status->observe();
    const auto now = Now();
    if (Fresh(observed, now) && *observed.received_timestamp_ns > since &&
        observed.error_code == 0 && observed.mode == kXArmJointServoMode &&
        observed.state == kXArmReadyState && observed.motion_enable_mask >= 0 &&
        (observed.motion_enable_mask & axes) == axes) {
      std::optional<std::array<double, 6>> reported;
      if (observed.tcp_offset.size() == 6U) {
        reported.emplace();
        std::copy(observed.tcp_offset.begin(), observed.tcp_offset.end(), reported->begin());
      }
      return {true, std::nullopt, reported};
    }
    if (bound.step_deadline && std::chrono::steady_clock::now() >= *bound.step_deadline)
      return step_failure("component_lifecycle_deadline_expired",
                          core::ErrorReason::xarm_reengage_not_ready, {},
                          link::ErrorDetailsControllerCallEffect::possible);
    if (bound.cancellation.stop_requested() || now - since >= kXArmTcpOffsetReadyNs) {
      if (bound.cancellation.stop_requested())
        return step_failure("component_action_interrupted_by_stop",
                            core::ErrorReason::xarm_reengage_not_ready, {},
                            link::ErrorDetailsControllerCallEffect::possible);
      if (!(observed.received_timestamp_ns && *observed.received_timestamp_ns > since))
        return step_failure(kRobotControllerUnresponsiveCode,
                            core::ErrorReason::xarm_reengage_not_ready, {},
                            link::ErrorDetailsControllerCallEffect::possible);
      // Reports arrived but never showed the ready pair: the typed refusal.
      link::ErrorDetailsKernelRefusalT refused;
      refused.effect = link::ErrorDetailsControllerCallEffect::possible;
      return XArmTcpOffsetSent{false, core::MakeError(core::error_codes::kExecutionRejected,
                                                     core::ErrorReason::xarm_reengage_not_ready,
                                                     std::move(refused))};
    }
    ports_.pause();
  }
}

} // namespace manyforge::xarm_control
