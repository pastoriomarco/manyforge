#include <future>
#include <gtest/gtest.h>

#include <atomic>
#include <algorithm>
#include <variant>
#include <functional>
#include <chrono>
#include <manyforge_core/time/fake_clock.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <span>
#include <thread>
#include <tuple>
#include <vector>

#include "host_component_runtime.hpp"
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/io_write_model.hpp>
#include "direct_control_target.hpp"

namespace manyforge::roboplan_backend::host_detail {
namespace {

using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentActivity;
using core::ComponentLifecycle;
using core::ComponentState;

/// Completes every action at once with the configured outcome and moves its
/// lifecycle like a device would.
class InstantAdapter final : public core::IComponentAdapter {
 public:
  ComponentState State(std::int64_t now_ns) const override {
    std::lock_guard lock(mutex_);
    ComponentState state;
    state.lifecycle = lifecycle_;
    state.activity = activity_;
    if (lifecycle_ == ComponentLifecycle::kFault) {
      core::Fault fault;
      fault.code = core::FaultCode::kProtectiveStop;
      fault.clearable = true;
      fault.operator_action = core::FaultOperatorAction::kEnable;
      state.fault = std::make_shared<const core::Fault>(std::move(fault));
    }
    state.observed_at_ns = now_ns;
    return state;
  }
  core::ActionResult Run(ComponentAction action, std::stop_token) override {
    std::lock_guard lock(mutex_);
    core::ActionResult result;
    result.outcome = outcome_;
    if (outcome_ == ActionOutcome::kSucceeded)
      lifecycle_ = action == ComponentAction::kEnable ? ComponentLifecycle::kEnabled
                                                      : ComponentLifecycle::kPrepared;
    return result;
  }
  std::vector<core::Capability> capabilities() const override { return {}; }

  void set(ComponentLifecycle lifecycle, ComponentActivity activity) {
    std::lock_guard lock(mutex_);
    lifecycle_ = lifecycle;
    activity_ = activity;
  }

 private:
  mutable std::mutex mutex_;
  ComponentLifecycle lifecycle_{ComponentLifecycle::kNotPrepared};
  ComponentActivity activity_{ComponentActivity::kIdle};
  ActionOutcome outcome_{ActionOutcome::kSucceeded};
};

struct Recorder final {
  std::mutex mutex;
  std::vector<std::vector<ComponentState>> observed;
  std::vector<std::string> opened;
  int published{};
  bool refuse_routes{};
};

HostComponentRuntime::Hooks HooksFor(Recorder &recorder) {
  return {
      [&](std::vector<ComponentState> states) {
        std::lock_guard lock(recorder.mutex);
        recorder.observed.push_back(std::move(states));
      },
      [&](const std::string &component_id) -> core::Result<void> {
        std::lock_guard lock(recorder.mutex);
        recorder.opened.push_back(component_id);
        if (recorder.refuse_routes)
          return core::Result<void>::Err(core::MakeError("route_refused"));
        return core::Result<void>::Ok();
      },
      [&] {
        std::lock_guard lock(recorder.mutex);
        ++recorder.published;
      }, {}, {}, {}, {}, {}, {}, {}, {}, {}};
}

void WaitForLastAction(HostComponentRuntime &runtime, const std::string &component_id) {
  for (int attempt = 0; attempt < 2000; ++attempt) {
    runtime.Refresh();
    for (const auto &state : runtime.Read().states)
      if (state.component_id == component_id && state.last_action && !state.action) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  FAIL() << "action of " << component_id << " never finished";
}

TEST(HostComponentRuntime, FeedsTheLatchWithEveryComponentOnEveryChange) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  auto io = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))

  robot->set(ComponentLifecycle::kFault, ComponentActivity::kIdle);
  runtime.Refresh();
  runtime.Refresh();  // unchanged: no second publication

  std::lock_guard lock(recorder.mutex);
  ASSERT_EQ(recorder.observed.size(), 2U);
  const auto &latest = recorder.observed.back();
  ASSERT_EQ(latest.size(), 2U);
  EXPECT_EQ(latest[0].component_id, "robot");
  EXPECT_EQ(latest[0].lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(latest[1].component_id, "io");
  EXPECT_EQ(recorder.published, 2);
  EXPECT_EQ(runtime.Read().revision, 2U);
}

TEST(HostComponentRuntime, RemovedComponentsLeaveThePublication) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  auto io = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))

  const auto publication = runtime.Read();
  ASSERT_EQ(publication.states.size(), 1U);
  EXPECT_EQ(publication.states.front().component_id, "robot");
  std::lock_guard lock(recorder.mutex);
  EXPECT_EQ(recorder.observed.back().size(), 1U);
}

// OD-311: the host's Apply sequence. After its last refusal the host takes
// the leaving components out of the coordinated set, then stops their
// processes; a stopped stream of a leaving component is no longer published
// (and never reaches the latch), the staying ones stay published with their
// `last_action` and Apply reservation, and the candidate's set comes later.
TEST(HostComponentRuntime, LeavingComponentsAreUnpublishedBeforeTheirProcessesStop) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  auto io = std::make_shared<InstantAdapter>();
  auto removed_sensor = std::make_shared<InstantAdapter>();
  static_cast<void>(
      runtime.SetComponents({{"robot", robot}, {"io", io}, {"sensor", removed_sensor}}));
  ASSERT_TRUE(runtime.Submit("robot", ComponentAction::kPrepare).ok());
  WaitForLastAction(runtime, "robot");

  // Apply replaces "io", removes "sensor" and reserves both ("robot" stays).
  std::vector<std::string> reserved;
  ASSERT_FALSE(runtime.ReserveForApply({"io", "sensor"}, reserved).has_value());
  // Leaving components out, before the process stop.
  // Their (finished) workers join at once.
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  // The process stop: the leaving adapters' streams stop.
  io->set(ComponentLifecycle::kFault, ComponentActivity::kUnknown);
  removed_sensor->set(ComponentLifecycle::kFault, ComponentActivity::kUnknown);
  runtime.Refresh();
  {
    const auto publication = runtime.Read();
    ASSERT_EQ(publication.states.size(), 1U);
    EXPECT_EQ(publication.states.front().component_id, "robot");
    ASSERT_TRUE(publication.states.front().last_action.has_value());
    EXPECT_EQ(publication.states.front().last_action->action, ComponentAction::kPrepare);
    std::lock_guard lock(recorder.mutex);
    for (const auto &observed : recorder.observed) {
      if (observed.size() != 1U) continue;  // published before the removal
      for (const auto &state : observed)
        EXPECT_NE(state.lifecycle, ComponentLifecycle::kFault) << state.component_id;
    }
  }
  // A leaving component takes no action meanwhile.
  const auto refused = runtime.Submit("io", ComponentAction::kPrepare);
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, "component_not_found");

  // replace_current: the candidate's set, with the replaced "io".
  auto replacement = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", replacement}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))
  const auto publication = runtime.Read();
  ASSERT_EQ(publication.states.size(), 2U);
  EXPECT_EQ(publication.states[1].component_id, "io");
  EXPECT_EQ(publication.states[1].lifecycle, ComponentLifecycle::kNotPrepared);
  runtime.ReleaseApplyReservation(reserved);
}

// OD-311: an Apply refused after the leaving components left puts the
// installed set back (the host's `coordinate_installed_without({})`): a
// stopped component shows its own state again.
TEST(HostComponentRuntime, RefusedApplyCoordinatesTheInstalledComponentsAgain) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  auto io = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  io->set(ComponentLifecycle::kFault, ComponentActivity::kUnknown);

  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))
  const auto publication = runtime.Read();
  ASSERT_EQ(publication.states.size(), 2U);
  EXPECT_EQ(publication.states[1].component_id, "io");
  EXPECT_EQ(publication.states[1].lifecycle, ComponentLifecycle::kFault);
}

TEST(HostComponentRuntime, EnableOpensRoutesBeforeReportingSuccess) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));

  ASSERT_TRUE(runtime.Submit("robot", ComponentAction::kEnable).ok());
  WaitForLastAction(runtime, "robot");

  const auto state = runtime.Read().states.front();
  EXPECT_EQ(state.last_action->outcome, ActionOutcome::kSucceeded);
  std::lock_guard lock(recorder.mutex);
  EXPECT_EQ(recorder.opened, std::vector<std::string>{"robot"});
}

TEST(HostComponentRuntime, RefusedRoutesFailTheEnable) {
  core::FakeClock clock;
  Recorder recorder;
  recorder.refuse_routes = true;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));

  ASSERT_TRUE(runtime.Submit("robot", ComponentAction::kEnable).ok());
  WaitForLastAction(runtime, "robot");

  const auto state = runtime.Read().states.front();
  EXPECT_EQ(state.last_action->outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(state.last_action->error.has_value());
  EXPECT_EQ(state.last_action->error->code, "route_refused");
}

TEST(HostComponentRuntime, PrepareOpensNoRoutes) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"io", io}}));

  ASSERT_TRUE(runtime.Submit("io", ComponentAction::kPrepare).ok());
  WaitForLastAction(runtime, "io");

  std::lock_guard lock(recorder.mutex);
  EXPECT_TRUE(recorder.opened.empty());
}

TEST(HostComponentRuntime, RetainedAdapterKeepsItsLastAction) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  ASSERT_TRUE(runtime.Submit("robot", ComponentAction::kPrepare).ok());
  WaitForLastAction(runtime, "robot");

  static_cast<void>(
      runtime.SetComponents({{"robot", robot}, {"io", std::make_shared<InstantAdapter>()}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))

  const auto publication = runtime.Read();
  ASSERT_EQ(publication.states.size(), 2U);
  ASSERT_TRUE(publication.states.front().last_action.has_value());
  EXPECT_EQ(publication.states.front().last_action->action, ComponentAction::kPrepare);
}

TEST(HostComponentRuntime, AnOwnerKeepsItsOwnerFlag) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  static_cast<void>(runtime.SetComponents(
      {{"lite6", std::make_shared<InstantAdapter>(), std::nullopt, std::nullopt, true}}));
  EXPECT_EQ(runtime.Submit("lite6", ComponentAction::kEnable).error().code,
            "component_action_unsupported");
}

TEST(HostComponentRuntime, SharedTransportRecoveryUsesTheRecordedMemberAction) {
  core::FakeClock clock;
  Recorder recorder;
  auto owner = std::make_shared<InstantAdapter>();
  auto member = std::make_shared<InstantAdapter>();
  owner->set(ComponentLifecycle::kFault, ComponentActivity::kUnknown);
  member->set(ComponentLifecycle::kPrepared, ComponentActivity::kIdle);
  std::atomic<bool> faulted{true};
  std::atomic<int> calls{0};
  auto hooks = HooksFor(recorder);
  hooks.shared_transport_fault = [&](const std::string &id) -> std::optional<core::Fault> {
    if (id != "io" || !faulted.load()) return std::nullopt;
    core::Fault fault;
    fault.code = core::FaultCode::kRosTransportFailed;
    fault.clearable = true;
    fault.operator_action = core::FaultOperatorAction::kRecover;
    return fault;
  };
  hooks.prepare_shared_transport_recovery = [&](const std::string &id)
      -> core::IComponentAdapter::PreparedRecovery {
    if (id != "io" || !faulted.load()) return {};
    return [&](std::stop_token) {
      ++calls;
      owner->set(ComponentLifecycle::kPrepared, ComponentActivity::kIdle);
      faulted.store(false);
      core::ActionResult result;
      result.outcome = ActionOutcome::kSucceeded;
      return result;
    };
  };
  HostComponentRuntime runtime(clock, std::move(hooks));
  static_cast<void>(runtime.SetComponents({{"robot_controller", owner, std::nullopt, std::nullopt, true},
                                           {"io", member, "robot_controller", "io"}}));
  ASSERT_TRUE(runtime.Submit("io", ComponentAction::kRecover).ok());
  WaitForLastAction(runtime, "io");
  const auto states = runtime.Read().states;
  ASSERT_EQ(states.size(), 2U);
  ASSERT_TRUE(states[1].last_action);
  EXPECT_EQ(states[1].last_action->action, ComponentAction::kRecover);
  EXPECT_EQ(states[1].last_action->outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(states[1].lifecycle, ComponentLifecycle::kPrepared);
  EXPECT_EQ(calls.load(), 1);
}

TEST(HostComponentRuntime, SharedAdapterRecoveryPinsTheAddressedAdapterAtAcceptance) {
  core::FakeClock clock;
  Recorder recorder;
  auto adapter = std::make_shared<InstantAdapter>();
  adapter->set(ComponentLifecycle::kFault, ComponentActivity::kUnknown);
  std::atomic<bool> captured{false};
  auto hooks = HooksFor(recorder);
  hooks.prepare_adapter_transport_recovery =
      [&](const std::string &id, const std::shared_ptr<core::IComponentAdapter> &pinned)
          -> core::IComponentAdapter::PreparedRecovery {
    if (id != "sensor") return {};
    captured.store(pinned == adapter);
    return [pinned](std::stop_token stop) {
      return pinned->Run(ComponentAction::kRecover, stop);
    };
  };
  HostComponentRuntime runtime(clock, std::move(hooks));
  static_cast<void>(runtime.SetComponents({{"sensor", adapter, std::nullopt, std::nullopt, true}}));
  ASSERT_TRUE(runtime.Submit("sensor", ComponentAction::kRecover).ok());
  WaitForLastAction(runtime, "sensor");
  EXPECT_TRUE(captured.load());
}

TEST(HostComponentRuntime, SharedTransportFaultIsPublishedWithUnknownActivity) {
  core::FakeClock clock;
  Recorder recorder;
  auto hooks = HooksFor(recorder);
  hooks.shared_transport_fault = [](const std::string &id) -> std::optional<core::Fault> {
    if (id != "io") return std::nullopt;
    core::Fault fault;
    fault.code = core::FaultCode::kRosTransportFailed;
    fault.clearable = true;
    fault.operator_action = core::FaultOperatorAction::kRecover;
    return fault;
  };
  HostComponentRuntime runtime(clock, std::move(hooks));
  auto io = std::make_shared<InstantAdapter>();
  io->set(ComponentLifecycle::kEnabled, ComponentActivity::kIdle);
  static_cast<void>(runtime.SetComponents({{"io", io}}));
  runtime.Refresh();  // the host lane's next pass (OD-510 (1))
  const auto states = runtime.Read().states;
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(states[0].activity, ComponentActivity::kUnknown);
  ASSERT_TRUE(states[0].fault);
  EXPECT_EQ(states[0].fault->code, core::FaultCode::kRosTransportFailed);
}

TEST(HostComponentRuntime, BusyTransportRefusesBeforeOpeningRoutes) {
  core::FakeClock clock;
  Recorder recorder;
  auto hooks = HooksFor(recorder);
  hooks.enter_transport_effect = [](const std::string &, bool)
      -> core::Result<std::shared_ptr<void>> {
    link::ErrorDetailsComponentActionT details;
    details.effect = "none";
    return core::Result<std::shared_ptr<void>>::Err(
        core::MakeError("component_action_in_progress", std::move(details)));
  };
  HostComponentRuntime runtime(clock, std::move(hooks));
  auto io = std::make_shared<InstantAdapter>();
  io->set(ComponentLifecycle::kPrepared, ComponentActivity::kIdle);
  static_cast<void>(runtime.SetComponents({{"io", io}}));
  ASSERT_TRUE(runtime.Submit("io", ComponentAction::kEnable).ok());
  WaitForLastAction(runtime, "io");
  const auto states = runtime.Read().states;
  ASSERT_EQ(states.size(), 1U);
  ASSERT_TRUE(states[0].last_action);
  EXPECT_EQ(states[0].last_action->outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(states[0].last_action->error);
  EXPECT_EQ(states[0].last_action->error->code, "component_action_in_progress");
  EXPECT_EQ(states[0].lifecycle, ComponentLifecycle::kPrepared);
  std::lock_guard lock(recorder.mutex);
  EXPECT_TRUE(recorder.opened.empty());
}

TEST(HostComponentRuntime, EffectLookupPinsExactAdapterAndItsTransportDependency) {
  core::FakeClock clock;
  Recorder recorder;
  auto hooks = HooksFor(recorder);
  bool uses_transport = true;
  hooks.uses_shared_transport = [&](const std::string &) { return uses_transport; };
  hooks.uses_adapter_transport = [&](const std::string &) { return uses_transport; };
  HostComponentRuntime runtime(clock, std::move(hooks));
  auto first = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"io", first}}));
  auto pinned = runtime.AdapterForEffect("io");
  ASSERT_EQ(pinned.adapter, first);
  EXPECT_TRUE(pinned.uses_shared_transport);
  EXPECT_TRUE(pinned.uses_adapter_transport);
  uses_transport = false;
  auto second = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"io", second}}));
  EXPECT_EQ(pinned.adapter, first);
  EXPECT_TRUE(pinned.uses_shared_transport);
  EXPECT_TRUE(pinned.uses_adapter_transport);
  const auto current = runtime.AdapterForEffect("io");
  EXPECT_EQ(current.adapter, second);
  EXPECT_FALSE(current.uses_shared_transport);
  EXPECT_FALSE(current.uses_adapter_transport);
}

TEST(HostComponentRuntime, RemovedComponentsActionsAreHandedBack) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  ASSERT_TRUE(runtime.Submit("robot", ComponentAction::kPrepare).ok());
  // The caller joins them once it released the composition lock.
  auto removed = runtime.SetComponents({});
  EXPECT_EQ(removed.size(), 1U);
  removed.clear();
  EXPECT_TRUE(runtime.Read().states.empty());
}

TEST(HostComponentRuntime, AdapterLookupReturnsTheComponentsOwnAdapter) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto robot = std::make_shared<InstantAdapter>();
  auto io = std::make_shared<InstantAdapter>();
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));

  // The output write reaches the adapter itself, not the
  // route-opening wrapper the coordinator runs.
  EXPECT_EQ(runtime.Adapter("io"), io);
  EXPECT_EQ(runtime.Adapter("robot"), robot);
  EXPECT_EQ(runtime.Adapter("plc"), nullptr);
  static_cast<void>(runtime.SetComponents({{"robot", robot}}));
  EXPECT_EQ(runtime.Adapter("io"), nullptr);
}

/// One control binding of `component` (only its id and component matter).
core::ControlBindingDTO BindingOf(const std::string &binding, const std::string &component) {
  const std::string digest = "sha256:" + std::string(64U, '0');
  return core::ControlBindingDTO{
      core::ControlBindingId{binding},
      core::ControlBindingRevision{digest},
      core::ControllableComponentId{component},
      core::CommandTargetId{"target"},
      core::CapabilityId{"capability"},
      core::CapabilityDefinitionRevision{digest},
      core::ControlDomainId{"domain." + component},
      {},
      core::ControlInterfaceContractId{"interface"},
      core::ControlInterfaceRevision{digest},
      core::ControllerTopologyId{"topology"},
      core::TopologyRevision{digest},
      {},
      {},
      core::ProviderInstanceId{"provider"},
      core::RuntimeUnitId{"unit"},
      core::ProviderManifestId{"manifest"},
      core::ProviderManifestRevision{digest},
      core::StateAuthorityId{"authority"},
      core::StateAuthorityClass::kMeasured,
      core::StopEvidencePolicyId{"policy"},
      core::StopEvidencePolicyRevision{digest},
      core::ContainmentGranularity::kControllerSet,
      {},
  };
}

core::DesiredControlConfigurationDTO CompiledRouteOf(const std::string &binding) {
  const std::string digest = "sha256:" + std::string(64U, '0');
  return core::DesiredControlConfigurationDTO{
      core::ControlDomainId{"domain"},
      core::ControlDomainRevision{digest},
      core::ControllerTopologyId{"topology"},
      core::TopologyRevision{digest},
      core::ActivationSetId{"activation"},
      {{core::ControlBindingId{binding}, core::ControlBindingRevision{digest},
        core::ControlRouteId{"route"}}}};
}

// ---------------------------------------------------------------------------
// OD-330 (a): the output write's Stop epoch

/// An output writer like a device's: a Stop before the send prevents the
/// write; once sent, the write completes with the device's result.
class SendingWriter final : public core::IComponentAdapter, public IIoOutputWriter {
 public:
  ComponentState State(std::int64_t now_ns) const override {
    ComponentState state;
    state.observed_at_ns = now_ns;
    return state;
  }
  core::ActionResult Run(ComponentAction, std::stop_token) override { return {}; }
  std::vector<core::Capability> capabilities() const override { return {}; }
  SetOutputResult SetOutput(std::string_view, std::variant<bool, double>, std::stop_token stop,
                            const IoWriteOptions & = {}) override {
    if (stop.stop_requested())
      return {ActionOutcome::kFailed, core::MakeError("component_action_interrupted_by_stop")};
    ++sent;
    if (on_send) on_send();
    return {ActionOutcome::kSucceeded, std::nullopt};
  }
  int sent{};
  std::function<void()> on_send;
};

/// A Stop naming `named` among the cell's sorted components `cell`.
struct StopOf final {
  std::shared_ptr<const core::StopComponentTable> table;
  std::vector<std::uint64_t> bits;
  StopOf(const std::vector<std::string> &cell, const std::vector<std::string> &named) {
    auto rows = std::make_shared<core::StopComponentTable>();
    bits.assign(1U, 0U);
    for (std::size_t index = 0U; index < cell.size(); ++index) {
      rows->emplace_back(cell[index]);
      if (std::find(named.begin(), named.end(), cell[index]) != named.end()) bits[0] |= 1ULL << index;
    }
    table = std::move(rows);
  }
  [[nodiscard]] core::StopComponentInterrupts operator()() const { return {false, bits, table.get()}; }
};

TEST(IoWriteStopEpoch, ACoveringStopBeforeTheSendPreventsTheWrite) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<SendingWriter>();
  static_cast<void>(runtime.SetComponents({{"io", io}, {"robot", std::make_shared<InstantAdapter>()}}));
  const auto admitted = runtime.AdapterForEffect("io");
  runtime.InterruptActions(StopOf({"io", "robot"}, {"io"})());
  const auto written = io->SetOutput("Q0", true, admitted.stop);
  EXPECT_EQ(written.error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(io->sent, 0);
  // A write admitted after the Stop takes the next epoch.
  EXPECT_FALSE(runtime.AdapterForEffect("io").stop.stop_requested());
  EXPECT_EQ(io->SetOutput("Q0", true, runtime.AdapterForEffect("io").stop).outcome, ActionOutcome::kSucceeded);
}

TEST(IoWriteStopEpoch, AWriteAlreadySentCompletesWithItsResult) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<SendingWriter>();
  static_cast<void>(runtime.SetComponents({{"io", io}}));
  const auto admitted = runtime.AdapterForEffect("io");
  io->on_send = [&] { runtime.InterruptActions(core::StopComponentInterrupts{true, {}, nullptr}); };
  EXPECT_EQ(io->SetOutput("Q0", true, admitted.stop).outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(admitted.stop.stop_requested());
  EXPECT_EQ(io->sent, 1);
}

/// A device's output writer on the product's own write model: a write is
/// admitted into the model's table, sent by its paced tick, and ends with the
/// bank's applied-sequence evidence. The model, not this class, decides what a
/// Stop of the write's epoch does.
class ModelWriter final : public core::IComponentAdapter, public IIoOutputWriter, public IIoDeviceAdapter {
 public:
  explicit ModelWriter(core::FakeClock &clock)
      : clock_(clock),
        model_("plc_io", {{"I0", core::IoSignalDirection::kInput, 0}, {"Q1", core::IoSignalDirection::kOutput, 1}},
               Caps(), IoAnomalyReactions{}, clock, [](std::span<const IoAnomalyEvent>) {}) {
    clock_.set(1'000 * kMs);
    model_.Attach(*this);
    model_.SetEnabled(true);
    static_cast<void>(Sample(9U, 0U));
  }
  ComponentState State(std::int64_t now_ns) const override {
    ComponentState state;
    state.observed_at_ns = now_ns;
    return state;
  }
  core::ActionResult Run(ComponentAction, std::stop_token) override { return {}; }
  std::vector<core::Capability> capabilities() const override { return {}; }
  SetOutputResult SetOutput(std::string_view, std::variant<bool, double> value, std::stop_token stop,
                            const IoWriteOptions & = {}) override {
    IoWriteRequest request;
    request.Add(1U, std::get<bool>(value));
    return model_.Write(request, stop);
  }
  void ArmTick() override {}
  bool Send(const IoCommand &command) override {
    ++sends;
    last_seq = command.seq;
    return true;
  }
  /// One fresh bank sample applying `applied_seq`.
  std::vector<core::IoSignalUpdateDTO> Sample(const std::uint16_t applied_seq, const std::uint64_t outputs) {
    cycle_ += 1U;
    clock_.advance(5 * kMs);
    IoObservation sample;
    sample.received_at_ns = clock_.now();
    sample.cycle = cycle_;
    sample.applied_seq = applied_seq;
    sample.outputs = outputs;
    return model_.OnObservation(sample);
  }
  [[nodiscard]] bool Admitted() { return model_.Status(clock_.now()).waiting == 1U; }
  bool Tick() { return model_.Tick(); }
  std::atomic<int> sends{0};
  std::uint16_t last_seq{};

 private:
  static constexpr std::int64_t kMs = 1'000'000;
  static IoDeviceCapabilities Caps() {
    IoDeviceCapabilities caps;
    caps.send_period_ns = 5 * kMs;
    caps.evidence = IoAppliedEvidence::kAppliedSequence;
    caps.command_numbering = true;
    caps.not_applied_cycles = 40U;
    caps.stale_after_ns = 50 * kMs;
    return caps;
  }
  core::FakeClock &clock_;
  IoWriteModel model_;
  std::uint32_t cycle_{100U};
};

bool WaitFor(const std::function<bool()> &condition) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > until) return false;
    std::this_thread::yield();
  }
  return true;
}

// OD-579 (13): the write is admitted with its component's Stop epoch and
// waits for its send; a real Stop (`InterruptActions`, as another owner's
// accepted Stop calls it) ends that epoch, and the product's write model then
// refuses the send: zero sends, the typed interrupt, one settle.
TEST(IoWriteStopEpoch, AStopBetweenAdmissionAndSendIsRefusedByTheWriteModelWithNothingSent) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<ModelWriter>(clock);
  static_cast<void>(runtime.SetComponents({{"io", io}, {"robot", std::make_shared<InstantAdapter>()}}));
  const auto admitted = runtime.AdapterForEffect("io");
  std::atomic<int> settled{0};
  SetOutputResult result;
  std::thread writer([&] {
    result = io->SetOutput("Q1", true, admitted.stop);
    ++settled;
  });
  ASSERT_TRUE(WaitFor([&] { return io->Admitted(); }));
  runtime.InterruptActions(StopOf({"io", "robot"}, {"io"})());
  writer.join();
  EXPECT_EQ(settled.load(), 1);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_EQ(result.error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(result.error->reason, core::ErrorReason::stop_before_output_sent);
  // The paced tick finds nothing of that write to send.
  EXPECT_FALSE(io->Tick());
  EXPECT_EQ(io->sends.load(), 0);
}

// OD-579 (13): a Stop after the send does not change the write's result: the
// bank's evidence settles it as applied, and it settles once.
TEST(IoWriteStopEpoch, AStopAfterTheSendLeavesTheRealResultOfTheWrite) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<ModelWriter>(clock);
  static_cast<void>(runtime.SetComponents({{"io", io}, {"robot", std::make_shared<InstantAdapter>()}}));
  const auto admitted = runtime.AdapterForEffect("io");
  std::atomic<int> settled{0};
  SetOutputResult result;
  std::thread writer([&] {
    result = io->SetOutput("Q1", true, admitted.stop);
    ++settled;
  });
  ASSERT_TRUE(WaitFor([&] { return io->Admitted(); }));
  EXPECT_FALSE(io->Tick());  // The only write was sent, so no further tick is needed.
  ASSERT_EQ(io->sends.load(), 1);
  runtime.InterruptActions(StopOf({"io", "robot"}, {"io"})());
  EXPECT_EQ(settled.load(), 0);  // sent: the Stop does not end it
  // The device applies the command: the write ends with that result.
  static_cast<void>(io->Sample(io->last_seq, 2U));
  writer.join();
  EXPECT_EQ(settled.load(), 1);
  EXPECT_EQ(result.outcome, ActionOutcome::kSucceeded);
  EXPECT_FALSE(result.error.has_value());
  EXPECT_EQ(io->sends.load(), 1);
}

TEST(IoWriteStopEpoch, AStopNotCoveringTheComponentDoesNotCancel) {
  core::FakeClock clock;
  Recorder recorder;
  HostComponentRuntime runtime(clock, HooksFor(recorder));
  auto io = std::make_shared<SendingWriter>();
  auto other = std::make_shared<SendingWriter>();
  static_cast<void>(runtime.SetComponents({{"io", io}, {"io2", other}, {"robot", std::make_shared<InstantAdapter>()}}));
  const auto admitted = runtime.AdapterForEffect("io");
  const auto stopped = runtime.AdapterForEffect("io2");
  runtime.InterruptActions(StopOf({"io", "io2", "robot"}, {"io2", "robot"})());
  EXPECT_FALSE(admitted.stop.stop_requested());
  EXPECT_TRUE(stopped.stop.stop_requested());
  EXPECT_EQ(io->SetOutput("Q0", true, admitted.stop).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(io->sent, 1);
}

TEST(HostComponentRuntime, OnlyComponentsWithCompiledRoutesHaveRoutesToOpen) {
  // `open_routes` of a component without compiled routes
  // (a gripper-only cell's I/O, a sensor, an owner) has nothing to open; a
  // component with one opens it whether or not the cell has an arm.
  const std::vector bindings{BindingOf("binding.gripper", "gripper"),
                             BindingOf("binding.io", "io")};
  const std::vector routes{CompiledRouteOf("binding.gripper")};
  EXPECT_TRUE(HasCompiledComponentRoutes(routes, bindings, core::ControllableComponentId{"gripper"}));
  EXPECT_FALSE(HasCompiledComponentRoutes(routes, bindings, core::ControllableComponentId{"io"}));
  EXPECT_FALSE(HasCompiledComponentRoutes(routes, bindings, core::ControllableComponentId{"sensor"}));
  EXPECT_FALSE(HasCompiledComponentRoutes({}, bindings, core::ControllableComponentId{"gripper"}));
}

TEST(DirectControlTarget, RetainsMountedToolAndSelectsExactRobot) {
  const core::ProgramTargetReferenceDTO robot{core::ControllableComponentId{"robot"}, core::CommandTargetId{"arm"}};
  const core::ProgramTargetReferenceDTO tool{core::ControllableComponentId{"tool"}, core::CommandTargetId{"gripper"}};
  const core::ProgramCapabilityBindingDTO motion{core::CapabilityId{"execution.trajectory.execute"}, core::CapabilityDefinitionRevision{"r1"}, {}, {}, {}};
  const core::ProgramCapabilityBindingDTO gripper{core::CapabilityId{"tool.gripper.command"}, core::CapabilityDefinitionRevision{"r2"}, {}, {}, {}};
  std::vector<core::ProgramTargetBindingDTO> rows{
      {tool, {}, {}, {}, {}, {gripper}, {}, {}, {}, {}},
      {robot, {}, {}, {}, {}, {motion}, {}, {}, {}, {}}};
  const auto selected = SelectDirectControlTarget(rows, robot, "execution.trajectory.execute");
  ASSERT_EQ(selected.status, DirectControlTargetStatus::kFound);
  EXPECT_EQ(selected.target->target, robot);
  EXPECT_EQ(rows.front().target, tool);
  const auto selected_tool = SelectDirectControlTarget(rows, tool, "tool.gripper.command");
  ASSERT_EQ(selected_tool.status, DirectControlTargetStatus::kFound);
  EXPECT_EQ(selected_tool.target->target, tool);
}

TEST(DirectControlTarget, RefusesMissingOrWrongCapability) {
  const core::ProgramTargetReferenceDTO robot{core::ControllableComponentId{"robot"}, core::CommandTargetId{"arm"}};
  std::vector<core::ProgramTargetBindingDTO> rows{{robot, {}, {}, {}, {}, {}, {}, {}, {}, {}}};
  const core::ProgramTargetReferenceDTO absent{core::ControllableComponentId{"other"}, core::CommandTargetId{"arm"}};
  EXPECT_EQ(SelectDirectControlTarget(rows, absent, "execution.trajectory.execute").status,
            DirectControlTargetStatus::kMissing);
  EXPECT_EQ(SelectDirectControlTarget(rows, robot, "execution.trajectory.execute").status,
            DirectControlTargetStatus::kCapabilityMissing);
}

TEST(DirectControlTarget, RefusesDuplicateExactTarget) {
  const core::ProgramTargetReferenceDTO robot{core::ControllableComponentId{"robot"}, core::CommandTargetId{"arm"}};
  std::vector<core::ProgramTargetBindingDTO> rows{
      {robot, {}, {}, {}, {}, {}, {}, {}, {}, {}},
      {robot, {}, {}, {}, {}, {}, {}, {}, {}, {}}};
  EXPECT_EQ(SelectDirectControlTarget(rows, robot, "execution.trajectory.execute").status,
            DirectControlTargetStatus::kAmbiguous);
}

/// Reports whatever state the test sets.
class ScriptedAdapter final : public core::IComponentAdapter {
 public:
  ComponentState State(std::int64_t now_ns) const override {
    std::lock_guard lock(mutex_);
    auto state = state_;
    state.observed_at_ns = now_ns;
    return state;
  }
  core::ActionResult Run(ComponentAction, std::stop_token) override { return {}; }
  std::vector<core::Capability> capabilities() const override { return {}; }

  void set(ComponentState state) {
    std::lock_guard lock(mutex_);
    state_ = std::move(state);
  }

 private:
  mutable std::mutex mutex_;
  ComponentState state_{};
};

ComponentState Prepared() {
  ComponentState state;
  state.lifecycle = ComponentLifecycle::kPrepared;
  state.activity = ComponentActivity::kIdle;
  return state;
}
ComponentState EStopped() {
  auto state = Prepared();
  state.stop = core::ComponentStop{core::StopCode::kEstop, "C2", std::nullopt, 0, 0};
  return state;
}
ComponentState Faulted(core::FaultCode code) {
  auto state = Prepared();
  state.lifecycle = ComponentLifecycle::kFault;
  core::Fault fault;
  fault.code = code;
  state.fault = std::make_shared<const core::Fault>(std::move(fault));
  return state;
}

// OD-550 (4): a component entering an e-stop, a protective stop or a fault is
// reported once per entry, stamped with the runtime's clock; a repeated or
// otherwise changed report of the same condition is not.
TEST(HostComponentRuntime, ReportsEachEntryIntoAStopOrFaultOnce) {
  using Incident = HostComponentRuntime::StateIncident;
  core::FakeClock clock;
  clock.set(1000);
  Recorder recorder;
  auto hooks = HooksFor(recorder);
  std::vector<std::tuple<Incident, std::string, std::int64_t>> incidents;
  hooks.state_incident = [&](Incident incident, const std::string &id, std::int64_t when_ns) {
    incidents.emplace_back(incident, id, when_ns);
  };
  HostComponentRuntime runtime(clock, std::move(hooks));
  auto robot = std::make_shared<ScriptedAdapter>();
  auto io = std::make_shared<ScriptedAdapter>();
  robot->set(Prepared());
  io->set(Prepared());
  static_cast<void>(runtime.SetComponents({{"robot", robot}, {"io", io}}));
  runtime.Refresh();
  EXPECT_TRUE(incidents.empty());

  robot->set(EStopped());
  clock.set(2000);
  runtime.Refresh();
  ASSERT_EQ(incidents.size(), 1U);
  EXPECT_EQ(incidents[0], std::make_tuple(Incident::kEmergencyStop, std::string("robot"),
                                          std::int64_t{2000}));

  // Still in the e-stop, with another change published: no second entry.
  auto busy = EStopped();
  busy.activity = ComponentActivity::kBusy;
  robot->set(busy);
  clock.set(3000);
  runtime.Refresh();
  EXPECT_EQ(incidents.size(), 1U);

  // The e-stop ends with a protective stop; then that fault turns into
  // another fault (a controller fault); the io component faults too.
  robot->set(Faulted(core::FaultCode::kProtectiveStop));
  runtime.Refresh();
  robot->set(Faulted(core::FaultCode::kVendorFault));
  io->set(Faulted(core::FaultCode::kStreamStale));
  clock.set(4000);
  runtime.Refresh();
  robot->set(Faulted(core::FaultCode::kDriveFault));
  runtime.Refresh();
  ASSERT_EQ(incidents.size(), 4U);
  EXPECT_EQ(incidents[1], std::make_tuple(Incident::kProtectiveStop, std::string("robot"),
                                          std::int64_t{3000}));
  EXPECT_EQ(incidents[2], std::make_tuple(Incident::kControllerFault, std::string("robot"),
                                          std::int64_t{4000}));
  EXPECT_EQ(incidents[3], std::make_tuple(Incident::kControllerFault, std::string("io"),
                                          std::int64_t{4000}));

  // Cleared, then the e-stop again: a new entry.
  robot->set(Prepared());
  runtime.Refresh();
  robot->set(EStopped());
  runtime.Refresh();
  ASSERT_EQ(incidents.size(), 5U);
  EXPECT_EQ(std::get<0>(incidents[4]), Incident::kEmergencyStop);

  // A safeguard stop is a protective stop (OD-597 D5).
  robot->set(Prepared());
  runtime.Refresh();
  robot->set(Faulted(core::FaultCode::kSafeguardStop));
  runtime.Refresh();
  ASSERT_EQ(incidents.size(), 6U);
  EXPECT_EQ(std::get<0>(incidents[5]), Incident::kProtectiveStop);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail
