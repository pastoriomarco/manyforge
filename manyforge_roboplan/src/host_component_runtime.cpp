#include "host_component_runtime.hpp"

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

/// `error` as one component action's failure: its code, reason and outside
/// text, with the whole error as the typed cause (C18).
[[nodiscard]] core::ActionError ActionFailure(const core::ErrorDTO &error) {
  return core::ActionError{
      error.code, error.reason, std::nullopt,
      error.external_text ? std::optional<core::ExternalText>(*error.external_text)
                          : std::nullopt,
      core::AsCause(error)};
}

/// The `StateIncident` bits `state` holds (OD-550 (4)).
[[nodiscard]] std::uint8_t IncidentsOf(const core::ComponentState &state) noexcept {
  using Incident = HostComponentRuntime::StateIncident;
  std::uint8_t held = 0U;
  if (state.stop) held |= static_cast<std::uint8_t>(Incident::kEmergencyStop);
  if (state.fault)
    held |= static_cast<std::uint8_t>(state.fault->code == core::FaultCode::kProtectiveStop ||
                                              state.fault->code == core::FaultCode::kSafeguardStop
                                          ? Incident::kProtectiveStop
                                          : Incident::kControllerFault);
  return held;
}

}  // namespace

/// Opens the component's command routes inside its `enable`, after the adapter
/// succeeded, so `enabled` is never published with closed routes.
class HostComponentRuntime::RouteOpeningAdapter final : public core::IComponentAdapter {
 public:
  RouteOpeningAdapter(std::string component_id, std::shared_ptr<core::IComponentAdapter> adapter,
                      const Hooks &hooks, bool transport_consumer)
      : component_id_(std::move(component_id)), adapter_(std::move(adapter)), hooks_(hooks),
        transport_consumer_(transport_consumer) {}

  [[nodiscard]] core::ComponentState State(const std::int64_t now_ns) const override {
    if (hooks_.shared_transport_fault) {
      auto fault = hooks_.shared_transport_fault(component_id_);
      if (fault && fault->code == core::FaultCode::kOwnerStalled) {
        core::ComponentState state;
        state.lifecycle = core::ComponentLifecycle::kFault;
        state.activity = core::ComponentActivity::kUnknown;
        state.fault = std::make_shared<const core::Fault>(std::move(*fault));
        state.observed_at_ns = now_ns;
        return state;
      }
    }
    auto state = adapter_->State(now_ns);
    if (hooks_.shared_transport_fault) {
      if (auto fault = hooks_.shared_transport_fault(component_id_)) {
        state.lifecycle = core::ComponentLifecycle::kFault;
        state.fault = std::make_shared<const core::Fault>(std::move(*fault));
        state.reason.reset();
        state.activity = core::ComponentActivity::kUnknown;
      }
    }
    return state;
  }

  /// A stall's end is reported (`Ros2TransportResources`); the adapter's
  /// own time-based facts otherwise.
  [[nodiscard]] std::optional<std::int64_t> NextStateChangeAt(const std::int64_t now_ns) const override {
    return adapter_->NextStateChangeAt(now_ns);
  }

  [[nodiscard]] bool CanRecoverSharedOwner() const override {
    if (hooks_.shared_transport_fault) {
      const auto fault = hooks_.shared_transport_fault(component_id_);
      // A stall is not an executor failure and offers no recovery: it clears
      // by itself when the owner's task finishes.
      if (fault && fault->code == core::FaultCode::kOwnerStalled) return false;
      if (fault) return true;
    }
    return adapter_->CanRecoverSharedOwner();
  }

  [[nodiscard]] PreparedRecovery PrepareSharedOwnerRecovery() const override {
    if (hooks_.prepare_shared_transport_recovery) {
      auto prepared = hooks_.prepare_shared_transport_recovery(component_id_);
      if (prepared) return prepared;
    }
    if (hooks_.prepare_adapter_transport_recovery) {
      auto prepared = hooks_.prepare_adapter_transport_recovery(component_id_, adapter_);
      if (prepared) return prepared;
    }
    return adapter_->PrepareSharedOwnerRecovery();
  }

  [[nodiscard]] core::ActionResult Run(const core::ComponentAction action,
                                       const std::stop_token stop) override {
    return RunWithConfirmation(action, stop, {});
  }

  [[nodiscard]] core::ActionResult RunConfirmed(
      const core::ComponentAction action, const std::stop_token stop,
      const std::function<bool()> &current) override {
    if (!current) {
      core::ActionResult refused;
      refused.action = action;
      refused.outcome = core::ActionOutcome::kFailed;
      refused.error = core::ActionError{"stale_generation", std::nullopt, std::nullopt,
                                        std::nullopt, {}};
      return refused;
    }
    return RunWithConfirmation(action, stop, current);
  }

  [[nodiscard]] core::ActionResult RunWithConfirmation(
      const core::ComponentAction action, const std::stop_token stop,
      const std::function<bool()> &current) {
    std::shared_ptr<void> transport_admission;
    if (hooks_.enter_transport_effect) {
      auto admitted = hooks_.enter_transport_effect(component_id_, transport_consumer_.load());
      if (!admitted.ok()) {
        core::ActionResult refused;
        refused.action = action;
        refused.outcome = core::ActionOutcome::kFailed;
        refused.error = ActionFailure(admitted.error());
        return refused;
      }
      transport_admission = std::move(admitted.value());
    }
    if (current && !current()) {
      core::ActionResult refused;
      refused.action = action;
      refused.outcome = core::ActionOutcome::kFailed;
      refused.error = core::ActionError{"stale_generation", std::nullopt, std::nullopt,
                                        std::nullopt, {}};
      return refused;
    }
    if (action != core::ComponentAction::kDisable && hooks_.transport_effect_fault) {
      if (const auto fault = hooks_.transport_effect_fault(component_id_, adapter_.get())) {
        core::ActionResult refused;
        refused.action = action;
        refused.outcome = core::ActionOutcome::kFailed;
        refused.error = ActionFailure(*fault);
        return refused;
      }
    }
    if (action == core::ComponentAction::kPrepare && hooks_.shared_transport_fault &&
        hooks_.shared_transport_fault(component_id_)) {
      core::ActionResult refused;
      refused.action = action;
      refused.outcome = core::ActionOutcome::kFailed;
      refused.error = core::ActionError{"component_action_in_progress", std::nullopt,
                                       std::nullopt, std::nullopt, {}};
      return refused;
    }
    // The component's routes open before its adapter enables it (as route
    // selection did): a route that can't open leaves the component prepared,
    // and commands stay refused until the component reports enabled anyway.
    if (action == core::ComponentAction::kEnable && hooks_.open_routes) {
      const auto opened = hooks_.open_routes(component_id_);
      if (!opened.ok()) {
        core::ActionResult refused;
        refused.action = action;
        refused.outcome = core::ActionOutcome::kFailed;
        refused.error = ActionFailure(opened.error());
        return refused;
      }
    }
    return adapter_->Run(action, stop);
  }

  [[nodiscard]] std::vector<core::Capability> capabilities() const override {
    return adapter_->capabilities();
  }

  [[nodiscard]] const std::string &component_id() const noexcept { return component_id_; }
  [[nodiscard]] const std::shared_ptr<core::IComponentAdapter> &adapter() const noexcept {
    return adapter_;
  }
  [[nodiscard]] bool transport_consumer() const noexcept { return transport_consumer_.load(); }
  [[nodiscard]] bool adapter_transport_consumer() const noexcept { return adapter_transport_consumer_.load(); }
  void MarkAdapterTransportConsumer(bool value) noexcept {
    if (value) adapter_transport_consumer_.store(true);
  }
  void MarkTransportConsumer(bool value) noexcept {
    if (value) transport_consumer_.store(true);
  }
  /// OD-330 (a): the token of this component's current output-write Stop
  /// epoch; a requested epoch is followed by a new one. Under the runtime's
  /// lock (memory only).
  [[nodiscard]] std::stop_token WriteStopEpoch() {
    if (write_stop_.stop_requested()) write_stop_ = std::stop_source{};
    return write_stop_.get_token();
  }
  /// The current epoch's source, to request outside the runtime's lock.
  [[nodiscard]] std::stop_source WriteStopSource() const noexcept { return write_stop_; }

 private:
  std::string component_id_;
  std::shared_ptr<core::IComponentAdapter> adapter_;
  const Hooks &hooks_;
  std::atomic<bool> transport_consumer_;
  std::atomic<bool> adapter_transport_consumer_{false};
  std::stop_source write_stop_;
};

namespace {

/// Whether the Stop's component set names `component_id` (bit i names
/// `(*table)[i]`, the applied cell's sorted controllable components; no id
/// string is copied).
[[nodiscard]] bool Names(const core::StopComponentInterrupts &components,
                         const std::string_view component_id) {
  if (components.all || components.table == nullptr) return true;
  const auto &table = *components.table;
  const auto row = std::lower_bound(
      table.begin(), table.end(), component_id,
      [](const auto &candidate, const std::string_view id) { return candidate.value() < id; });
  if (row == table.end() || row->value() != component_id) return false;
  const auto index = static_cast<std::size_t>(row - table.begin());
  return index / 64U < components.bits.size() &&
         ((components.bits[index / 64U] >> (index % 64U)) & 1U) != 0U;
}

}  // namespace

HostComponentRuntime::HostComponentRuntime(core::IClock &clock, Hooks hooks)
    : clock_(clock), hooks_(std::move(hooks)),
      coordinator_(clock, [this](const std::vector<core::ComponentState> &states) {
        Publish(states);
      }) {}

HostComponentRuntime::~HostComponentRuntime() = default;

std::vector<std::jthread> HostComponentRuntime::SetComponents(
    std::vector<core::CoordinatedComponent> components) {
  std::vector<core::CoordinatedComponent> coordinated;
  coordinated.reserve(components.size());
  {
    std::lock_guard lock(mutex_);
    std::map<const core::IComponentAdapter *, std::shared_ptr<RouteOpeningAdapter>> next;
    for (auto &component : components) {
      const auto *key = component.adapter.get();
      const bool transport_consumer = hooks_.uses_shared_transport &&
                                      hooks_.uses_shared_transport(component.component_id);
      const bool adapter_transport_consumer = hooks_.uses_adapter_transport &&
                                              hooks_.uses_adapter_transport(component.component_id);
      auto found = wrappers_.find(key);
      auto wrapper = found != wrappers_.end() && found->second->component_id() ==
                                                     component.component_id
                         ? found->second
                         : std::make_shared<RouteOpeningAdapter>(component.component_id,
                                                                 component.adapter, hooks_,
                                                                 transport_consumer);
      wrapper->MarkTransportConsumer(transport_consumer);
      wrapper->MarkAdapterTransportConsumer(adapter_transport_consumer);
      next.emplace(key, wrapper);
      coordinated.push_back({std::move(component.component_id), std::move(wrapper),
                             std::move(component.owner_id), std::move(component.role),
                             component.owner});
    }
    wrappers_ = std::move(next);
  }
  return coordinator_.SetComponents(std::move(coordinated));
}

core::Result<core::ComponentActionInProgress> HostComponentRuntime::Submit(
    const std::string &component_id, const core::ComponentAction action) {
  return coordinator_.Submit(component_id, action);
}

core::Result<core::ComponentRecoveryPreflight> HostComponentRuntime::RecoveryPreflight(
    const std::string &component_id) const {
  return coordinator_.RecoveryPreflight(component_id);
}

core::Result<core::ComponentActionInProgress> HostComponentRuntime::SubmitRecoveryEnable(
    const std::string &component_id, std::vector<core::ComponentRecoveryFact> confirmed,
    std::function<bool()> current, std::function<bool()> owner_recovered) {
  return coordinator_.SubmitRecoveryEnable(component_id, std::move(confirmed), std::move(current),
                                           std::move(owner_recovered));
}

void HostComponentRuntime::InterruptActions(const core::StopComponentInterrupts &interrupts) {
  // OD-330 (a): each named component's output-write Stop epoch ends. The
  // source is copied under the lock and requested after it (its callbacks
  // run on this thread); the walk resumes after the last key.
  const core::IComponentAdapter *after = nullptr;
  for (bool first = true;; first = false) {
    std::stop_source epoch(std::nostopstate);
    {
      std::lock_guard lock(mutex_);
      auto next = first ? wrappers_.begin() : wrappers_.upper_bound(after);
      while (next != wrappers_.end() && !Names(interrupts, next->second->component_id())) ++next;
      if (next == wrappers_.end()) break;
      after = next->first;
      epoch = next->second->WriteStopSource();
    }
    epoch.request_stop();
  }
  if (interrupts.all) {
    coordinator_.InterruptActions();
    return;
  }
  coordinator_.InterruptActionsOf(
      [&](const std::string_view component_id) { return Names(interrupts, component_id); });
}

void HostComponentRuntime::ForwardNextStates(const core::StopComponentInterrupts &components) {
  coordinator_.ForwardNextStateOf(
      [&](const std::string_view component_id) { return Names(components, component_id); });
}

std::optional<std::chrono::steady_clock::time_point> HostComponentRuntime::Refresh() {
  std::optional<std::int64_t> next;
  if (hooks_.refresh_shared_transport) next = hooks_.refresh_shared_transport();
  if (const auto adapters = coordinator_.Refresh(); adapters && (!next || *adapters < *next))
    next = adapters;
  if (!next) return std::nullopt;
  // The adapters' clock to the steady clock the host waits on.
  return std::chrono::steady_clock::now() +
         std::chrono::nanoseconds(std::max<std::int64_t>(*next - clock_.now(), 0));
}

std::optional<std::string> HostComponentRuntime::ReserveForApply(
    const std::vector<std::string> &component_ids, std::vector<std::string> &reserved) {
  return coordinator_.ReserveForApply(component_ids, reserved);
}

void HostComponentRuntime::ReleaseApplyReservation(
    const std::vector<std::string> &component_ids) noexcept {
  coordinator_.ReleaseApplyReservation(component_ids);
}

HostComponentRuntime::Publication HostComponentRuntime::Read() const {
  std::lock_guard lock(mutex_);
  return publication_;
}

std::shared_ptr<core::IComponentAdapter> HostComponentRuntime::Adapter(
    const std::string &component_id) const {
  std::lock_guard lock(mutex_);
  for (const auto &[key, wrapper] : wrappers_)
    if (wrapper->component_id() == component_id) return wrapper->adapter();
  return nullptr;
}

HostComponentRuntime::EffectAdapter HostComponentRuntime::AdapterForEffect(
    const std::string &component_id) const {
  std::lock_guard lock(mutex_);
  for (const auto &[key, wrapper] : wrappers_)
    if (wrapper->component_id() == component_id)
      return {wrapper->adapter(), wrapper->transport_consumer(), wrapper->adapter_transport_consumer(),
              wrapper->WriteStopEpoch()};
  return {};
}

void HostComponentRuntime::ResetIoAnomalyCounters() const {
  std::vector<std::shared_ptr<core::IComponentAdapter>> adapters;
  {
    std::lock_guard lock(mutex_);
    adapters.reserve(wrappers_.size());
    for (const auto &[key, wrapper] : wrappers_) adapters.push_back(wrapper->adapter());
  }
  for (const auto &adapter : adapters)
    if (auto *writer = dynamic_cast<IIoOutputWriter *>(adapter.get())) writer->ResetAnomalyCounters();
}

std::optional<IoAnomalyCountersRead> HostComponentRuntime::ReadIoAnomalyCounters(
    const std::string &component_id) const {
  const auto adapter = Adapter(component_id);
  const auto *writer = dynamic_cast<const IIoOutputWriter *>(adapter.get());
  return writer != nullptr ? writer->AnomalyCounters() : std::nullopt;
}

std::vector<std::pair<std::string, IoAnomalyCountersRead>> HostComponentRuntime::ReadAllIoAnomalyCounters() const {
  std::vector<std::pair<std::string, std::shared_ptr<core::IComponentAdapter>>> adapters;
  {
    std::lock_guard lock(mutex_);
    adapters.reserve(wrappers_.size());
    for (const auto &[key, wrapper] : wrappers_) adapters.emplace_back(wrapper->component_id(), wrapper->adapter());
  }
  std::vector<std::pair<std::string, IoAnomalyCountersRead>> reads;
  for (const auto &[id, adapter] : adapters)
    if (const auto *writer = dynamic_cast<const IIoOutputWriter *>(adapter.get()))
      if (auto read = writer->AnomalyCounters()) reads.emplace_back(id, std::move(*read));
  return reads;
}

void HostComponentRuntime::Publish(const std::vector<core::ComponentState> &states) {
  const auto now = clock_.now();
  std::vector<std::pair<StateIncident, const std::string *>> entered;
  {
    std::lock_guard lock(mutex_);
    ++publication_.revision;
    publication_.states = states;
    std::map<std::string, std::uint8_t> incidents;
    for (const auto &state : states) {
      const std::uint8_t held = IncidentsOf(state);
      if (held == 0U) continue;
      const auto before = incidents_.find(state.component_id);
      const std::uint8_t was = before == incidents_.end() ? 0U : before->second;
      for (const auto incident : {StateIncident::kEmergencyStop, StateIncident::kProtectiveStop,
                                  StateIncident::kControllerFault})
        if ((held & ~was & static_cast<std::uint8_t>(incident)) != 0)
          entered.emplace_back(incident, &state.component_id);
      incidents.emplace(state.component_id, held);
    }
    incidents_ = std::move(incidents);
  }
  if (hooks_.observe_states) hooks_.observe_states(states);
  if (hooks_.published) hooks_.published();
  if (hooks_.state_incident)
    for (const auto &[incident, component_id] : entered)
      hooks_.state_incident(incident, *component_id, now);
}

bool HasCompiledComponentRoutes(
    const std::vector<core::DesiredControlConfigurationDTO> &compiled_routes,
    const std::vector<core::ControlBindingDTO> &bindings,
    const core::ControllableComponentId &component) {
  return std::any_of(compiled_routes.begin(), compiled_routes.end(), [&](const auto &desired) {
    return std::any_of(desired.binding_routes.begin(), desired.binding_routes.end(),
                       [&](const auto &route) {
                         return std::any_of(bindings.begin(), bindings.end(), [&](const auto &row) {
                           return row.control_binding_id == route.control_binding_id &&
                                  row.controllable_component_id == component;
                         });
                       });
  });
}

}  // namespace manyforge::roboplan_backend::host_detail
