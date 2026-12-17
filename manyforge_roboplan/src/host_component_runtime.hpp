#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <manyforge_core/component_coordinator.hpp>
#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/cell_graph.hpp>
#include <manyforge_core/types/deployment_applicability.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// The execution host's component runtime. It owns
/// the core component coordinator for the whole cell, installed once with the
/// stable Kernel and kept across Apply. Every component state change goes to
/// the Kernel's cell latch and to the host's publication (event stream state
/// and the `components` read); an `enable` opens the component's command
/// routes in the Kernel before its adapter enables it.
class HostComponentRuntime final {
 public:
  /// A condition a component's published state entered (OD-550 (4)), read
  /// from the vendor-neutral state its adapter reports: an e-stop is its
  /// `stop`, a protective stop its fault `fault_protective_stop` or
  /// `fault_safeguard_stop` (OD-597 D5), a controller fault any other fault.
  enum class StateIncident : std::uint8_t {
    kEmergencyStop = 1U,
    kProtectiveStop = 2U,
    kControllerFault = 4U,
  };

  struct Hooks final {
    /// The Kernel's feed (`observe_component_states`): every component of
    /// the cell, on every change. The Kernel derives the cell latch from it
    /// and starts a newly `prepared` component's `changed_outside` signals
    /// false.
    std::function<void(std::vector<core::ComponentState>)> observe_states;
    /// Runs inside a component's `enable` before its adapter runs:
    /// publishes the component's routes to the Kernel
    /// (`publish_runtime_route_configuration`). Its failure fails the action
    /// with its error and the adapter is not run.
    std::function<core::Result<void>(const std::string &component_id)> open_routes;
    /// The publication changed (wakes the event stream writers).
    std::function<void()> published;
    /// Pure, nonblocking snapshot of an installed shared transport fault.
    std::function<std::optional<core::Fault>(const std::string &component_id)>
        shared_transport_fault;
    /// Pure, nonblocking capture of the exact shared recovery at action
    /// acceptance. An empty callback uses ordinary component recovery.
    std::function<core::IComponentAdapter::PreparedRecovery(const std::string &component_id)>
        prepare_shared_transport_recovery;
    /// Pins the host's ordinary-effect admission for an affected component.
    /// A successful empty pin means the component uses neither shared owner.
    std::function<core::Result<std::shared_ptr<void>>(const std::string &component_id,
                                                       bool known_transport_consumer)>
        enter_transport_effect;
    std::function<std::optional<core::ErrorDTO>(const std::string &component_id,
                                                const core::IComponentAdapter *)>
        transport_effect_fault;
    /// Re-observe a rebuilt shared owner on every host read of the adapters,
    /// before the coordinator publishes component state. No composition lock
    /// held. Returns when it must run again with no report (a recovery whose
    /// evidence can only be sampled, clock time), or none (OD-499 (57) F11).
    std::function<std::optional<std::int64_t>()> refresh_shared_transport;
    /// Pure membership snapshot, published before SetComponents.
    std::function<bool(const std::string &component_id)> uses_shared_transport;
    std::function<core::IComponentAdapter::PreparedRecovery(
        const std::string &, const std::shared_ptr<core::IComponentAdapter> &)>
        prepare_adapter_transport_recovery;
    std::function<bool(const std::string &)> uses_adapter_transport;
    /// A component's state entered `StateIncident` (once per entry, not per
    /// repeated report); `when_ns` is this runtime's clock. Called after the
    /// publication, on the host's read of the adapters (cold).
    std::function<void(StateIncident, const std::string &component_id, std::int64_t when_ns)>
        state_incident;
  };

  /// One publication: every component's state in cell order, with a revision
  /// that grows on every change.
  struct Publication final {
    std::uint64_t revision{};
    std::vector<core::ComponentState> states;
  };

  HostComponentRuntime(core::IClock &clock, Hooks hooks);
  ~HostComponentRuntime();
  HostComponentRuntime(const HostComponentRuntime &) = delete;
  HostComponentRuntime &operator=(const HostComponentRuntime &) = delete;

  /// The components of the cell after an Apply, in cell order. A component
  /// whose adapter is unchanged keeps its action and `last_action`; a removed
  /// component no longer counts for the latch. Returns the removed
  /// components' interrupted action threads: destroy them (join) after
  /// releasing the composition lock, which their actions may take.
  [[nodiscard]] std::vector<std::jthread> SetComponents(
      std::vector<core::CoordinatedComponent> components);

  /// Starts `action`; the result arrives in `last_action`.
  [[nodiscard]] core::Result<core::ComponentActionInProgress> Submit(
      const std::string &component_id, core::ComponentAction action);

  [[nodiscard]] core::Result<core::ComponentRecoveryPreflight> RecoveryPreflight(
      const std::string &component_id) const;
  [[nodiscard]] core::Result<core::ComponentActionInProgress> SubmitRecoveryEnable(
      const std::string &component_id, std::vector<core::ComponentRecoveryFact> confirmed,
      std::function<bool()> current, std::function<bool()> owner_recovered = {});

  /// A Stop was accepted: the component actions it names are interrupted
  /// (every action for Stop all, Halt, the cell Stop and the Kernel's own
  /// cell-wide Stops; PD-2), and so is each named component's output-write
  /// Stop epoch (OD-330 (a)). Called after the Kernel's locks are released.
  void InterruptActions(const core::StopComponentInterrupts &interrupts);

  /// OD-452: the Stops of these components ended uncontained ("stop
  /// unconfirmed"): each one's next state report goes to the Kernel even when
  /// unchanged, so an already-idle controller's own fresh idle report clears
  /// the mark. Called after the Kernel's locks are released; memory only.
  void ForwardNextStates(const core::StopComponentInterrupts &components);

  /// The host's read of every adapter: publishes on change and returns the
  /// earliest time an adapter's state changes with no report (steady clock),
  /// or none (OD-499 (57) F11).
  std::optional<std::chrono::steady_clock::time_point> Refresh();

  [[nodiscard]] Publication Read() const;
  [[nodiscard]] std::optional<std::string> ReserveForApply(
      const std::vector<std::string> &component_ids, std::vector<std::string> &reserved);
  void ReleaseApplyReservation(const std::vector<std::string> &component_ids) noexcept;

  /// The adapter the component runs on (not its route-opening wrapper), or
  /// null when the component isn't in the cell. Used for the adapter's own
  /// small interfaces, e.g. the output write.
  [[nodiscard]] std::shared_ptr<core::IComponentAdapter> Adapter(
      const std::string &component_id) const;

  struct EffectAdapter final {
    std::shared_ptr<core::IComponentAdapter> adapter;
    bool uses_shared_transport{};
    bool uses_adapter_transport{};
    /// OD-330 (a): the component's current Stop epoch for an output write
    /// admitted now. A later Stop covering the component requests it; a
    /// write not yet sent is then not sent.
    std::stop_token stop;
  };
  [[nodiscard]] EffectAdapter AdapterForEffect(const std::string &component_id) const;

  /// Run start: every I/O device's anomaly counters start at zero. The
  /// adapters are copied under the lock and reset after it (memory only).
  void ResetIoAnomalyCounters() const;
  /// One I/O device's anomaly counters (`io_anomaly.<component_id>.*`); none
  /// for a component that is not an I/O device. Memory only.
  [[nodiscard]] std::optional<IoAnomalyCountersRead> ReadIoAnomalyCounters(const std::string &component_id) const;
  /// Every I/O device's counters, by component id.
  [[nodiscard]] std::vector<std::pair<std::string, IoAnomalyCountersRead>> ReadAllIoAnomalyCounters() const;

  [[nodiscard]] bool CloseAndDrainActions(std::chrono::steady_clock::time_point deadline) {
    return coordinator_.CloseAndDrainActions(deadline);
  }

 private:
  class RouteOpeningAdapter;

  void Publish(const std::vector<core::ComponentState> &states);

  core::IClock &clock_;
  Hooks hooks_;
  mutable std::mutex mutex_;
  Publication publication_;
  /// The `StateIncident` bits each component's last published state held
  /// (components holding none are absent).
  std::map<std::string, std::uint8_t> incidents_;
  /// The route-opening wrapper of each adapter, kept so that an adapter
  /// retained across Apply stays the same coordinated adapter.
  std::map<const core::IComponentAdapter *, std::shared_ptr<RouteOpeningAdapter>> wrappers_;
  /// Declared last: destroyed first, so no action outlives the hooks.
  core::ComponentCoordinator coordinator_;
};

/// `open_routes`: whether the bundle compiles a route
/// for `component`, i.e. any compiled route names one of its control
/// bindings. A component without one (sensor, I/O, passive, simulator,
/// owner) has nothing to open.
[[nodiscard]] bool HasCompiledComponentRoutes(
    const std::vector<core::DesiredControlConfigurationDTO> &compiled_routes,
    const std::vector<core::ControlBindingDTO> &bindings,
    const core::ControllableComponentId &component);

}  // namespace manyforge::roboplan_backend::host_detail
