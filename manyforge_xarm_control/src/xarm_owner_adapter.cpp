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

#include <manyforge_xarm_control/xarm_owner_adapter.hpp>

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <utility>

namespace manyforge::xarm_control {

using core::ActionOutcome;
using core::ActionResult;
using core::ComponentAction;
using core::ComponentLifecycle;

namespace {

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

[[nodiscard]] ActionResult unanswered(const ComponentAction action, const core::ErrorDTO &error) {
  return result(action, ActionOutcome::kUnknown, action_error(error, std::nullopt));
}

/// `code` carrying the controller's own text for `vendor_error_code`: outside
/// text, cut at the controller-text ceiling.
[[nodiscard]] core::ErrorDTO vendor_error(const std::string_view code,
                                          const int vendor_error_code) {
  auto error = core::MakeError(code);
  error.external_text = std::make_unique<core::ExternalText>(xarm_vendor_text(vendor_error_code));
  return error;
}

/// One sent vendor call that wasn't answered `ret=0`, typed: no answer or a
/// Stop during it is `unknown` (never resent); refused before sending or
/// answered otherwise is `failed`. The call's outcome is its `call_reason`.
[[nodiscard]] ActionResult call_failure(const ComponentAction action,
                                        const XArmServiceCallResult &call) {
  const auto details = [&call] {
    link::ErrorDetailsControllerCallT made;
    if (call.reason) made.call_reason = *call.reason;
    if (call.vendor_return) made.vendor_return = *call.vendor_return;
    return made;
  };
  if (call.outcome == XArmServiceCallOutcome::kNotSent) {
    if (call.reason == XArmServiceCallReason::xarm_service_cancelled)
      return failed(action, core::MakeError("component_action_interrupted_by_stop", details()));
    return failed(action, core::MakeError("robot_controller_call_failed", details()));
  }
  if (XArmCallUnanswered(call.reason))
    return unanswered(action, core::MakeError(kRobotControllerUnresponsiveCode, details()));
  if (call.reason == XArmServiceCallReason::xarm_service_cancelled)
    return unanswered(action, core::MakeError("component_action_interrupted_by_stop", details()));
  // Answered otherwise: the controller's return as the vendor code, as before.
  return failed(action, core::MakeError("robot_controller_call_failed", details()),
                call.vendor_return
                    ? std::optional<std::string>("ret=" + std::to_string(*call.vendor_return))
                    : std::nullopt);
}

} // namespace

XArmOwnerAdapter::XArmOwnerAdapter(XArmOwnerAdapterPorts ports) : ports_(std::move(ports)) {
  if (!ports_.status || !ports_.driver || !ports_.lane || !ports_.restart_driver ||
      !ports_.controller_reachable || !ports_.wait || ports_.clock == nullptr)
    throw std::invalid_argument("the xArm owner adapter needs every port");
}

std::int64_t XArmOwnerAdapter::Now() const { return ports_.clock->now(); }

bool XArmOwnerAdapter::Fresh(const XArmObservedState &observed, const std::int64_t now_ns) const {
  return observed.received_timestamp_ns &&
         now_ns - *observed.received_timestamp_ns <= kXArmStatusFreshnessNs;
}

void XArmOwnerAdapter::AddMember(XArmMember member) {
  std::lock_guard lock(mutex_);
  // A member rebuilt by a later Apply replaces its earlier registration.
  const auto current = std::find_if(members_.begin(), members_.end(), [&](const auto &row) {
    return row.component_id == member.component_id;
  });
  if (current != members_.end())
    *current = std::move(member);
  else
    members_.push_back(std::move(member));
  // The stream callbacks' copy, replaced whole (read without the lock).
  std::vector<std::weak_ptr<XArmIoComponent>> io;
  for (const auto &row : members_)
    if (!row.io.expired()) io.push_back(row.io);
  io_members_.store(std::make_shared<const std::vector<std::weak_ptr<XArmIoComponent>>>(std::move(io)),
                    std::memory_order_release);
}

void XArmOwnerAdapter::ForgetMemberEstops() noexcept {
  std::lock_guard lock(mutex_);
  for (const auto &member : members_)
    if (const auto arm = member.arm.lock()) arm->ForgetOwnerEstop();
}

std::vector<XArmMember> XArmOwnerAdapter::Members() const {
  std::lock_guard lock(mutex_);
  return members_;
}

std::vector<std::string> XArmOwnerAdapter::Concerns(const XArmFaultScope scope) const {
  const auto role = scope == XArmFaultScope::kArm            ? kXArmArmRole
                    : scope == XArmFaultScope::kControllerIo ? kXArmControllerIoRole
                    : scope == XArmFaultScope::kToolIo       ? kXArmToolIoRole
                                                             : std::string_view{};
  std::vector<std::string> ids;
  for (const auto &member : Members())
    if (!member.adapter.expired() && (scope == XArmFaultScope::kRobotController || member.role == role))
      ids.push_back(member.component_id);
  return ids;
}

std::optional<std::int64_t> XArmOwnerAdapter::NextStateChangeAt(const std::int64_t now_ns) const {
  auto next = ports_.lane->NextStateChangeAt(now_ns);
  const auto observed = ports_.status->observe();
  if (Fresh(observed, now_ns)) {
    const auto stale_at = *observed.received_timestamp_ns + kXArmStatusFreshnessNs + 1;
    next = next ? std::min(*next, stale_at) : stale_at;
  }
  return next;
}

bool XArmOwnerAdapter::Usable(const std::int64_t now_ns) const {
  if (ControllerLoadEnded()) return false;
  const auto observed = ports_.status->observe();
  std::lock_guard lock(mutex_);
  return prepared_ && !reason_ && Fresh(observed, now_ns);
}

bool XArmOwnerAdapter::Arming() const {
  {
    std::lock_guard lock(mutex_);
    if (clearing_ > 0) return true;
  }
  for (const auto &member : Members())
    if (const auto arm = member.arm.lock(); arm && arm->Arming()) return true;
  return false;
}

void XArmOwnerAdapter::OnIoStates(const XArmIoStatesSample &sample) {
  // The stream's callback: no lock; each member's device tick applies it and
  // hands its updates to the host (OD-498 (h)).
  if (const auto members = io_members_.load(std::memory_order_acquire))
    for (const auto &member : *members)
      if (const auto io = member.lock()) io->OnIoStates(sample);
}

void XArmOwnerAdapter::OnGpioModuleStatus(const XArmGpioModuleStatus &status) {
  // The rich report's callback: no lock (OD-111, OD-499 (51) (g)).
  gpio_.store({status.state, status.code}, std::memory_order_release);
  if (const auto members = io_members_.load(std::memory_order_acquire))
    for (const auto &member : *members)
      if (const auto io = member.lock()) io->OnGpioModuleStatus(status);
}

core::ComponentState XArmOwnerAdapter::State(const std::int64_t now_ns) const {
  core::ComponentState state;
  state.observed_at_ns = now_ns;
  state.activity = core::ComponentActivity::kIdle;
  // Serialize status capture and stop projection so an older concurrent State
  // call cannot reintroduce a stop after a newer report cleared it.
  std::unique_lock observation_lock(mutex_);
  const auto observed = ports_.status->observe();
  const bool fresh = Fresh(observed, now_ns);
  core::ComponentStream stream{"robot_states", core::StreamFreshness::kNone, std::nullopt};
  if (observed.received_timestamp_ns) {
    stream.freshness = fresh ? core::StreamFreshness::kFresh : core::StreamFreshness::kStale;
    stream.age_ns = now_ns - *observed.received_timestamp_ns;
  }
  state.streams.push_back(std::move(stream));

  std::optional<core::ComponentStateReason> reason;
  const auto gpio = gpio_.load(std::memory_order_acquire);
  bool prepared = false;
  {
    reason = reason_;
    prepared = prepared_;
    if (fresh) {
      if (observed.error_code >= 1 && observed.error_code <= 3) {
        const auto since = stop_ ? stop_->since_ns : now_ns;
        stop_ = core::ComponentStop{
            core::StopCode::kEstop, xarm_vendor_code(observed.error_code),
            core::ExternalText{xarm_vendor_text(observed.error_code)}, since, 0};
      } else if (observed.error_code >= 0) {
        stop_.reset();
      }
    }
    state.stop = stop_;
    if (fresh && observed.error_code >= 1 && observed.error_code <= 3)
      for (const auto &member : members_)
        if (const auto arm = member.arm.lock()) arm->ObserveOwnerEstop();
  }
  observation_lock.unlock();
  if (fresh) {
    // The controller's report as the vendor status, display only.
    const auto motors = observed.motion_enable_mask < 0
                            ? std::string("unknown")
                            : std::to_string(std::popcount(
                                  static_cast<unsigned>(observed.motion_enable_mask)));
    state.details = {
        {"mode", std::to_string(observed.mode)},
        {"state", std::to_string(observed.state)},
        {"error", observed.error_code > 0 ? xarm_vendor_code(observed.error_code) + ": " +
                                                std::string(xarm_error_text(observed.error_code))
                                          : "none"},
        {"warning", observed.warning_code > 0 ? std::to_string(observed.warning_code) : "none"},
        {"motors_enabled", motors}};
  }
  const auto lane = ports_.lane->State(now_ns);
  state.launch_restart_required = lane.launch_restart_required || ControllerLoadEnded();
  if (reason || lane.lifecycle == ComponentLifecycle::kOffline) {
    // Shut down or rebooting by the operator, or the process isn't running:
    // offline, not a fault.
    state.lifecycle = ComponentLifecycle::kOffline;
    state.reason = reason ? reason : lane.reason;
    std::lock_guard lock(mutex_);
    fault_since_.reset();
    return state;
  }

  std::optional<core::Fault> fault;
  if (lane.fault && (lane.fault->code == core::FaultCode::kProcessExited ||
                     lane.fault->code == core::FaultCode::kRosTransportFailed)) {
    fault = *lane.fault;
    fault->concerns = Concerns(XArmFaultScope::kRobotController);
  } else if (!fresh) {
    fault = core::Fault{core::FaultCode::kCommunication,
                        std::nullopt,
                        true,
                        core::FaultOperatorAction::kRecover,
                        std::nullopt,
                        std::nullopt,
                        Concerns(XArmFaultScope::kRobotController),
                        0};
  } else if (observed.error_code > 0 &&
             !(observed.error_code >= 1 && observed.error_code <= 3)) {
    fault = xarm_fault(observed.error_code, 0);
    fault->concerns = Concerns(xarm_fault_scope(observed.error_code));
  } else if (gpio.state != 0 || gpio.code != 0) {
    // The controller I/O's own error, not the robot controller's connection.
    const auto vendor =
        "gpio state=" + std::to_string(gpio.state) + " code=" + std::to_string(gpio.code);
    fault = core::Fault{core::FaultCode::kCommunication,
                        std::nullopt,
                        true,
                        core::FaultOperatorAction::kRecover,
                        vendor,
                        std::nullopt,
                        Concerns(XArmFaultScope::kControllerIo),
                        0};
  } else if (!state.stop) {
    for (const auto &member : Members()) {
      const auto arm = member.arm.lock();
      if (!arm || !arm->ExternalControl(observed, now_ns)) continue;
      fault = xarm_external_control_fault(observed.mode, observed.state, 0);
      fault->concerns = {member.component_id};
      break;
    }
  }
  std::lock_guard lock(mutex_);
  if (!fault) {
    fault_since_.reset();
    state.lifecycle = prepared && !state.launch_restart_required ? ComponentLifecycle::kPrepared
                                                                 : ComponentLifecycle::kNotPrepared;
    return state;
  }
  // `since` is when this fault first appeared, not the latest report.
  const auto key =
      std::string(core::to_string(fault->code)) + "/" + fault->vendor_code.value_or("");
  if (!fault_since_ || fault_since_->first != key) fault_since_.emplace(key, now_ns);
  fault->since_ns = fault_since_->second;
  state.lifecycle = ComponentLifecycle::kFault;
  state.fault = std::make_shared<const core::Fault>(std::move(*fault));
  return state;
}

std::vector<core::Capability> XArmOwnerAdapter::capabilities() const {
  return {core::Capability::kPowerOff, core::Capability::kReboot};
}

ActionResult XArmOwnerAdapter::Run(const ComponentAction action, const std::stop_token stop) {
  switch (action) {
  case ComponentAction::kPrepare:
  case ComponentAction::kRecover: return Clear(action, stop);
  case ComponentAction::kPowerOff:
  case ComponentAction::kReboot: return PowerAction(action, stop);
  case ComponentAction::kEnable:
  case ComponentAction::kDisable:
  case ComponentAction::kResetPosition:
  case ComponentAction::kSimReset:
  case ComponentAction::kStartHandEyeCalibration:
  case ComponentAction::kEndHandEyeCalibration:
    break;
  }
  return failed(action, core::MakeError("component_action_unsupported"));
}

std::optional<ActionResult> XArmOwnerAdapter::ClearError(const ComponentAction action,
                                                         const std::stop_token stop,
                                                         int &warning) {
  // A servo error needs a power cycle before its error is cleared.
  const auto observed = ports_.status->observe();
  if (Fresh(observed, Now()) && xarm_drive_error(observed.error_code))
    return failed(action, vendor_error("fault_drive", observed.error_code),
                  xarm_vendor_code(observed.error_code));
  const auto call = ports_.driver->CleanError(kXArmServiceResponseTimeout, stop);
  // `ret` 1 or 2: answered, an error or warning was still flagged in the
  // reply; the controller's error code says whether it remains.
  const bool answered =
      call.outcome == XArmServiceCallOutcome::kSucceeded ||
      (call.vendor_return && (*call.vendor_return == 1 || *call.vendor_return == 2));
  if (!answered) return call_failure(action, call);
  // Read back at 0, 150 and 300 ms after the answer; the controller
  // may take a moment to process the clear.
  int error = 0;
  auto at = std::chrono::nanoseconds::zero();
  for (const auto read_at : kXArmClearReadsAt) {
    ports_.wait(read_at - at);
    at = read_at;
    const auto read = ports_.driver->GetErrWarnCode(kXArmServiceResponseTimeout, stop);
    if (!read.error) return call_failure(action, read.call);
    error = *read.error;
    warning = read.warning.value_or(0);
    if (error == 0) return std::nullopt;
  }
  return failed(action, vendor_error("robot_error_not_cleared", error), xarm_vendor_code(error));
}

std::optional<ActionResult> XArmOwnerAdapter::AwaitClearedReport(const ComponentAction action,
                                                                 const std::stop_token stop,
                                                                 const std::int64_t deadline_ns) {
  // Live 2026-11-02 (Real Lite 6): the read showed the error cleared while
  // `robot_states` (5 Hz) still carried C2, so the owner's state was still
  // still stopped when its members' Prepare followed. The action ends once
  // the owner's state shows neither a stop nor a fault (including report
  // freshness, GPIO module error and external control).
  const auto cleared = [&] {
    const auto state = State(Now());
    return state.lifecycle != ComponentLifecycle::kFault && !state.stop;
  };
  while (!cleared() && !stop.stop_requested() && Now() < deadline_ns)
    ports_.wait(std::chrono::nanoseconds(kXArmClearedReportPollNs));
  if (cleared()) return std::nullopt;
  if (stop.stop_requested())
    return failed(action, core::MakeError("component_action_interrupted_by_stop"));
  const auto observed = ports_.status->observe();
  if (!Fresh(observed, Now()))
    return failed(action, core::MakeError("xarm_status_unavailable"));
  if (observed.error_code > 0)
    return failed(action, vendor_error("robot_error_not_cleared", observed.error_code),
                  xarm_vendor_code(observed.error_code));
  const auto state = State(Now());
  if (state.stop)
    return failed(action, core::MakeError("xarm_status_unavailable"));
  if (!state.fault) return std::nullopt;
  core::ActionError error;
  error.code = std::string(core::to_string(state.fault->code));
  error.reason = state.fault->reason;
  error.vendor_code = state.fault->vendor_code;
  error.external_text = state.fault->external_text;
  return result(action, ActionOutcome::kFailed, std::move(error));
}

bool XArmOwnerAdapter::ControllerLoadEnded() const {
  return ports_.controller_load_ended && ports_.controller_load_ended();
}

void XArmOwnerAdapter::WaitForReport(const XArmObservedState &observed,
                                    const std::stop_token stop, const std::int64_t deadline_ns) const {
  const auto remaining = deadline_ns - Now();
  if (remaining <= 0) return;
  if (ports_.wait_for_report)
    ports_.wait_for_report(observed.received_timestamp_ns, std::chrono::nanoseconds(remaining), stop);
  else
    ports_.wait(std::chrono::nanoseconds(std::min(kXArmReportPeriodNs, remaining)));
}

std::optional<ActionResult> XArmOwnerAdapter::Connect(const ComponentAction action,
                                                      const std::stop_token stop,
                                                      const std::int64_t deadline_ns) {
  bool offline = false;
  {
    std::lock_guard lock(mutex_);
    offline = reason_.has_value();
  }
  const auto interrupted = [&] { return failed(action, core::MakeError("component_action_interrupted_by_stop")); };
  const auto unavailable = [&] { return failed(action, core::MakeError("xarm_status_unavailable")); };
  if (stop.stop_requested()) return interrupted();
  const auto lane = ports_.lane->State(Now());
  const bool exited = lane.fault && lane.fault->code == core::FaultCode::kProcessExited;
  const bool load_ended = ControllerLoadEnded();
  // OD-620: the host's handle loads the launch from its start; this only
  // awaits that load (an ended one refuses with its stored cause, C18).
  const auto load = [&]() -> std::optional<ActionResult> {
    return ports_.load_controllers ? ports_.load_controllers(action, stop) : std::nullopt;
  };
  if (load_ended && !exited && action == ComponentAction::kPrepare) {
    if (auto refused = load()) return refused;
    return failed(action, core::MakeError("component_launch_not_settled"));
  }
  if (!offline && !load_ended && !exited) {
    // Awaiting a loaded launch returns at once. A report, even a fresh one,
    // cannot stand in for the host's controller load and broadcaster.
    if (auto refused = load()) return refused;
    while (!stop.stop_requested()) {
      const auto observed = ports_.status->observe();
      if (Fresh(observed, Now())) return std::nullopt;
      if (!ports_.launch_settling || !ports_.launch_settling() || Now() >= deadline_ns) break;
      // Exit and expiry of the launch's own settle bound need not deliver a
      // report, so retain their existing interval for checking the launch.
      WaitForReport(observed, stop, std::min(deadline_ns, Now() + kXArmReportPeriodNs));
    }
  }
  if (stop.stop_requested()) return interrupted();
  const auto since = Now();
  if (since >= deadline_ns) return unavailable();
  // A settled launch without a connection, an explicit Recover of an ended
  // load, or a reconnect after power action gets one fresh driver launch.
  if (auto restarted = ports_.restart_driver(stop); !restarted.ok())
    return failed(action, restarted.error());
  {
    std::lock_guard lock(mutex_);
    reason_.reset();
    prepared_ = false;
  }
  if (stop.stop_requested()) return interrupted();
  if (Now() >= deadline_ns) return unavailable();
  if (auto refused = load()) return refused;
  while (!stop.stop_requested()) {
    const auto observed = ports_.status->observe();
    if (observed.received_timestamp_ns && *observed.received_timestamp_ns > since && Fresh(observed, Now()))
      return std::nullopt;
    if (Now() >= deadline_ns) break;
    WaitForReport(observed, stop, deadline_ns);
  }
  return stop.stop_requested() ? interrupted() : unavailable();
}

ActionResult XArmOwnerAdapter::Clear(const ComponentAction action, const std::stop_token stop) {
  const auto deadline = Now() + ports_.lifecycle_command_timeout.count();
  if (auto refused = Connect(action, stop, deadline)) return *refused;
  // Prepare only connects: an e-stop and the error it latches (C1-C3) are
  // normal and stay as reported (a stop, not a fault). Clearing a controller
  // error is the operator's explicit Recover, or the arm's Enable (its
  // activation clears).
  if (action != ComponentAction::kRecover) {
    for (const auto &member : Members())
      if (const auto arm = member.arm.lock()) arm->ReleaseExternalControl(Now());
    {
      std::lock_guard lock(mutex_);
      prepared_ = true;
    }
    // Live 2026-11-08 (Real Lite 6): the driver's first report came about a
    // second before its controller manager answered, so the owner was still
    // offline when Prepare ended. Prepare ends once the lane is reachable.
    while (ports_.lane->State(Now()).lifecycle == ComponentLifecycle::kOffline &&
           !stop.stop_requested() && Now() < deadline)
      ports_.wait(std::chrono::nanoseconds(kXArmReportPeriodNs));
    const auto lane = ports_.lane->State(Now());
    if (lane.lifecycle != ComponentLifecycle::kOffline)
      return result(action, ActionOutcome::kSucceeded);
    if (stop.stop_requested())
      return failed(action, core::MakeError("component_action_interrupted_by_stop"));
    return failed(action, core::MakeError("controller_manager_unavailable"));
  }
  // The clear pauses the controller's streams: its I/O members' stale
  // stream is no fault meanwhile (`Arming`), on every return path.
  struct Clearing final {
    XArmOwnerAdapter &owner;
    explicit Clearing(XArmOwnerAdapter &cleared) : owner(cleared) {
      std::lock_guard lock(owner.mutex_);
      ++owner.clearing_;
    }
    ~Clearing() {
      std::lock_guard lock(owner.mutex_);
      --owner.clearing_;
    }
    Clearing(const Clearing &) = delete;
    Clearing &operator=(const Clearing &) = delete;
  };
  const Clearing clearing(*this);
  int warning = 0;
  if (auto refused = ClearError(action, stop, warning)) return *refused;
  // A warning left after the clear is cleared too (the arm's
  // hardware, whose activation also clears it, stays off until Enable).
  if (warning > 0) {
    const auto call = ports_.driver->CleanWarn(kXArmServiceResponseTimeout, stop);
    if (call.outcome != XArmServiceCallOutcome::kSucceeded) return call_failure(action, call);
  }
  // An arm taken over from outside is released: its Enable re-arms it.
  for (const auto &member : Members())
    if (const auto arm = member.arm.lock()) arm->ReleaseExternalControl(Now());
  if (auto refused = AwaitClearedReport(action, stop, deadline)) return *refused;
  // Recovered: connected and cleared, so prepared too (its members can
  // prepare after it).
  std::lock_guard lock(mutex_);
  prepared_ = true;
  return result(action, ActionOutcome::kSucceeded);
}

ActionResult XArmOwnerAdapter::PowerAction(const ComponentAction action,
                                           const std::stop_token stop) {
  // The core disabled the members first.
  const bool reboot = action == ComponentAction::kReboot;
  const auto call = ports_.driver->SystemControl(reboot ? kXArmSystemReboot : kXArmSystemShutdown,
                                                 kXArmServiceResponseTimeout, stop);
  if (call.outcome != XArmServiceCallOutcome::kSucceeded) return call_failure(action, call);
  {
    std::lock_guard lock(mutex_);
    prepared_ = false;
    reason_ = reboot ? core::ComponentStateReason{std::string(kRebootingReason)}
                     : core::ComponentStateReason{std::string(kShutdownByOperatorReason)};
  }
  if (!reboot) return result(action, ActionOutcome::kSucceeded);
  // The controller goes down, then answers again.
  const auto deadline = Now() + ports_.reboot_wait.count();
  for (const bool want_reachable : {false, true}) {
    while (ports_.controller_reachable() != want_reachable) {
      if (stop.stop_requested())
        return failed(action, core::MakeError("component_action_interrupted_by_stop"));
      if (Now() >= deadline)
        return failed(action, core::MakeError("component_reboot_timeout"));
      ports_.wait(ports_.reboot_probe_interval);
    }
  }
  return Clear(action, stop);
}

} // namespace manyforge::xarm_control
