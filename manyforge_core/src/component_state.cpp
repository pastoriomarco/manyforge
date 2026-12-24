#include <algorithm>
#include <array>
#include <manyforge_core/types/component_state.hpp>
#include <utility>

namespace manyforge::core {
namespace {

template <typename Enum, std::size_t Size>
using WireNames = std::array<std::pair<Enum, std::string_view>, Size>;

constexpr WireNames<ComponentLifecycle, 5U> kLifecycleNames{{
    {ComponentLifecycle::kOffline, "offline"},
    {ComponentLifecycle::kNotPrepared, "not_prepared"},
    {ComponentLifecycle::kPrepared, "prepared"},
    {ComponentLifecycle::kEnabled, "enabled"},
    {ComponentLifecycle::kFault, "fault"},
}};

constexpr WireNames<ComponentActivity, 3U> kActivityNames{{
    {ComponentActivity::kIdle, "idle"},
    {ComponentActivity::kBusy, "busy"},
    {ComponentActivity::kUnknown, "unknown"},
}};

constexpr WireNames<StreamFreshness, 3U> kFreshnessNames{{
    {StreamFreshness::kFresh, "fresh"},
    {StreamFreshness::kStale, "stale"},
    {StreamFreshness::kNone, "none"},
}};

constexpr WireNames<Capability, 8U> kCapabilityNames{{
    {Capability::kResetPosition, "reset_position"},
    {Capability::kPowerOff, "power_off"},
    {Capability::kReboot, "reboot"},
    {Capability::kIoManualWrite, "io_manual_write"},
    {Capability::kIoOutputReadback, "io_output_readback"},
    {Capability::kSimReset, "sim_reset"},
    {Capability::kStartHandEyeCalibration, "start_handeye_calibration"},
    {Capability::kEndHandEyeCalibration, "end_handeye_calibration"},
}};

constexpr WireNames<ComponentAction, 10U> kActionNames{{
    {ComponentAction::kPrepare, "prepare"},
    {ComponentAction::kEnable, "enable"},
    {ComponentAction::kDisable, "disable"},
    {ComponentAction::kRecover, "recover"},
    {ComponentAction::kResetPosition, "reset_position"},
    {ComponentAction::kPowerOff, "power_off"},
    {ComponentAction::kReboot, "reboot"},
    {ComponentAction::kSimReset, "sim_reset"},
    {ComponentAction::kStartHandEyeCalibration, "start_handeye_calibration"},
    {ComponentAction::kEndHandEyeCalibration, "end_handeye_calibration"},
}};

constexpr WireNames<ActionOutcome, 3U> kOutcomeNames{{
    {ActionOutcome::kSucceeded, "succeeded"},
    {ActionOutcome::kFailed, "failed"},
    {ActionOutcome::kUnknown, "unknown"},
}};

constexpr WireNames<FaultCode, 18U> kFaultCodeNames{{
    {FaultCode::kProtectiveStop, "fault_protective_stop"},
    {FaultCode::kSafeguardStop, "fault_safeguard_stop"},
    {FaultCode::kLimitViolation, "fault_limit_violation"},
    {FaultCode::kSelfCollision, "fault_self_collision"},
    {FaultCode::kMotionInvalid, "fault_motion_invalid"},
    {FaultCode::kDriveFault, "fault_drive"},
    {FaultCode::kCommunication, "fault_communication"},
    {FaultCode::kExternalControl, "fault_external_control"},
    {FaultCode::kStreamStale, "fault_stream_stale"},
    {FaultCode::kProcessExited, "fault_process_exited"},
    {FaultCode::kVendorFault, "fault_vendor"},
    {FaultCode::kOwnerStalled, "component_owner_stalled"},
    {FaultCode::kRosTransportFailed, "fault_ros_transport_failed"},
    {FaultCode::kIoInboxFull, "io_inbox_full"},
    {FaultCode::kProviderNotAnswering, "fault_provider_not_answering"},
    {FaultCode::kConfigurationInvalid, "fault_perception_configuration_invalid"},
    {FaultCode::kProcessStopFailed, "component_process_stop_failed"},
    {FaultCode::kComponentOwnerFailed, "component_owner_failed"},
}};

constexpr WireNames<FaultOperatorAction, 3U> kOperatorActionNames{{
    {FaultOperatorAction::kEnable, "enable"},
    {FaultOperatorAction::kRecover, "recover"},
    {FaultOperatorAction::kNone, "none"},
}};

constexpr WireNames<StopCode, 1U> kStopCodeNames{{
    {StopCode::kEstop, "estop"},
}};

constexpr WireNames<CellLatchCauseKind, 4U> kCauseKindNames{{
    {CellLatchCauseKind::kFault, "fault"},
    {CellLatchCauseKind::kOffline, "offline"},
    {CellLatchCauseKind::kActivityUnknown, "activity_unknown"},
    {CellLatchCauseKind::kStop, "stop"},
}};

template <typename Enum, std::size_t Size>
[[nodiscard]] std::string_view name_of(const WireNames<Enum, Size>& names,
                                       const Enum value) noexcept {
  for (const auto& [candidate, name] : names)
    if (candidate == value) return name;
  return "unknown";
}

template <typename Enum, std::size_t Size>
[[nodiscard]] std::optional<Enum> parse(const WireNames<Enum, Size>& names,
                                        const std::string_view wire) noexcept {
  for (const auto& [value, name] : names)
    if (name == wire) return value;
  return std::nullopt;
}

}  // namespace

bool component_healthy(const ComponentState& state) noexcept {
  return state.lifecycle != ComponentLifecycle::kFault &&
         state.lifecycle != ComponentLifecycle::kOffline && !state.stop;
}

bool owner_usable(const ComponentState& owner) noexcept {
  return !owner.stop && (owner.lifecycle == ComponentLifecycle::kPrepared ||
                         owner.lifecycle == ComponentLifecycle::kEnabled);
}

ComponentState presented_member_state(ComponentState member, const ComponentState& owner) {
  if (owner.stop && (member.lifecycle == ComponentLifecycle::kFault ||
                     member.lifecycle == ComponentLifecycle::kOffline))
    return member;  // Preserve independent member failures alongside the stop.
  if (owner.stop && owner.lifecycle != ComponentLifecycle::kFault &&
      owner.lifecycle != ComponentLifecycle::kOffline) {
    member.lifecycle = ComponentLifecycle::kPrepared;
    member.reason = ComponentStateReason{std::string(kStoppedByEstopReason)};
    return member;
  }
  if (owner_usable(owner)) return member;
  // The owner is the member's `owner_id`; its own state says why.
  member.lifecycle = ComponentLifecycle::kOffline;
  member.fault.reset();
  member.reason = ComponentStateReason{std::string(kOwnerUnavailableReason)};
  return member;
}

namespace {

/// The component state's reason code; empty without one.
[[nodiscard]] std::string_view stated_reason(const ComponentState& state) noexcept {
  return state.reason ? std::string_view(state.reason->code) : std::string_view{};
}

[[nodiscard]] bool offline_by_operator(const ComponentState& state,
                                       const std::string_view reason) noexcept {
  return state.lifecycle == ComponentLifecycle::kOffline &&
         (reason == kShutdownByOperatorReason || reason == kComponentRebootingReason);
}

[[nodiscard]] bool through_owner(const ComponentState& state,
                                 const std::string_view reason) noexcept {
  return state.owner_id && reason == kOwnerUnavailableReason;
}

[[nodiscard]] const ComponentState* owner_of(const ComponentState& member,
                                             const std::vector<ComponentState>& states) {
  const auto owner = std::find_if(states.begin(), states.end(), [&](const auto& row) {
    return row.component_id == *member.owner_id;
  });
  return owner == states.end() ? nullptr : &*owner;
}

/// `reason_of(state)` is the reason code each state counts with.
template <typename ReasonOf>
[[nodiscard]] bool latch_exempt_by(const ComponentState& state,
                                   const std::vector<ComponentState>& states,
                                   const ReasonOf& reason_of) {
  if (std::find(state.capabilities.begin(), state.capabilities.end(), Capability::kSimReset) !=
      state.capabilities.end()) return true;
  if (state.stop) return false;
  const auto reason = reason_of(state);
  if (offline_by_operator(state, reason)) return true;
  if (!through_owner(state, reason)) return false;
  const auto* owner = owner_of(state, states);
  return owner != nullptr && (owner->lifecycle == ComponentLifecycle::kNotPrepared ||
                              offline_by_operator(*owner, reason_of(*owner)));
}

}  // namespace

bool latch_exempt(const ComponentState& state, const std::vector<ComponentState>& states) {
  return latch_exempt_by(state, states, stated_reason);
}

void visit_cell_latch_causes(const std::vector<ComponentState>& states,
                             CellLatchCauseVisitor& visitor) {
  const auto reason_of = [&visitor](const ComponentState& state) noexcept {
    return visitor.stop_unconfirmed(state.component_id) ? kStopUnconfirmedReason
                                                        : stated_reason(state);
  };
  for (const auto& state : states) {
    if (latch_exempt_by(state, states, reason_of)) continue;
    if (state.stop)
      visitor.cause(state.component_id, CellLatchCauseKind::kStop, nullptr, &*state.stop, false);
    const auto reason = reason_of(state);
    if (through_owner(state, reason)) {
      // The owner is the cause, not its members.
      const auto* owner = owner_of(state, states);
      if (owner != nullptr && owner->stop) continue;
      if (owner != nullptr && owner->lifecycle == ComponentLifecycle::kFault)
        visitor.cause(owner->component_id, CellLatchCauseKind::kFault, owner->fault.get(), nullptr,
                      false);
      else
        visitor.cause(*state.owner_id, CellLatchCauseKind::kOffline, nullptr, nullptr, false);
      continue;
    }
    if (state.lifecycle == ComponentLifecycle::kFault) {
      visitor.cause(state.component_id, CellLatchCauseKind::kFault, state.fault.get(), nullptr,
                    false);
    } else if (state.lifecycle == ComponentLifecycle::kOffline) {
      visitor.cause(state.component_id, CellLatchCauseKind::kOffline, nullptr, nullptr, false);
    } else if (state.activity == ComponentActivity::kUnknown ||
               visitor.stop_unconfirmed(state.component_id)) {
      // A failed Stop's "stop unconfirmed" (§3.6 F2) names its reason.
      visitor.cause(state.component_id, CellLatchCauseKind::kActivityUnknown, nullptr, nullptr,
                    reason == kStopUnconfirmedReason);
    }
  }
}

std::vector<CellLatchCause> cell_latch_causes(const std::vector<ComponentState>& states) {
  struct List final : CellLatchCauseVisitor {
    void cause(const std::string& component_id, const CellLatchCauseKind kind, const Fault* fault,
               const ComponentStop* stop, const bool unconfirmed) override {
      // One entry per component for its stop, and one for anything else.
      const bool is_stop = kind == CellLatchCauseKind::kStop;
      if (std::any_of(causes.begin(), causes.end(), [&](const auto& listed) {
            return listed.component_id == component_id &&
                   (listed.kind == CellLatchCauseKind::kStop) == is_stop;
          }))
        return;
      CellLatchCause row;
      row.component_id = component_id;
      row.kind = kind;
      if (fault != nullptr) row.fault = *fault;
      if (stop != nullptr) row.stop = *stop;
      if (unconfirmed) row.reason = ComponentStateReason{std::string(kStopUnconfirmedReason)};
      causes.push_back(std::move(row));
    }
    std::vector<CellLatchCause> causes;
  } list;
  visit_cell_latch_causes(states, list);
  return std::move(list.causes);
}

std::string_view to_string(const ComponentLifecycle value) noexcept {
  return name_of(kLifecycleNames, value);
}
std::string_view to_string(const ComponentActivity value) noexcept {
  return name_of(kActivityNames, value);
}
std::string_view to_string(const StreamFreshness value) noexcept {
  return name_of(kFreshnessNames, value);
}
std::string_view to_string(const Capability value) noexcept {
  return name_of(kCapabilityNames, value);
}
std::string_view to_string(const ComponentAction value) noexcept {
  return name_of(kActionNames, value);
}
std::string_view to_string(const ActionOutcome value) noexcept {
  return name_of(kOutcomeNames, value);
}
std::string_view to_string(const FaultCode value) noexcept {
  return name_of(kFaultCodeNames, value);
}
std::string_view to_string(const StopCode value) noexcept {
  return name_of(kStopCodeNames, value);
}
std::string_view to_string(const FaultOperatorAction value) noexcept {
  return name_of(kOperatorActionNames, value);
}
std::string_view to_string(const CellLatchCauseKind value) noexcept {
  return name_of(kCauseKindNames, value);
}

std::optional<ComponentLifecycle> parse_component_lifecycle(const std::string_view wire) noexcept {
  return parse(kLifecycleNames, wire);
}
std::optional<ComponentAction> parse_component_action(const std::string_view wire) noexcept {
  return parse(kActionNames, wire);
}
std::optional<FaultCode> parse_fault_code(const std::string_view wire) noexcept {
  return parse(kFaultCodeNames, wire);
}
std::optional<FaultOperatorAction> parse_fault_operator_action(
    const std::string_view wire) noexcept {
  return parse(kOperatorActionNames, wire);
}
std::optional<CellLatchCauseKind> parse_cell_latch_cause_kind(
    const std::string_view wire) noexcept {
  return parse(kCauseKindNames, wire);
}

}  // namespace manyforge::core
