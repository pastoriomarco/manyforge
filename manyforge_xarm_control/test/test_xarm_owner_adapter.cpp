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

// The xArm robot controller owner against a fake driver and lane: its actions, its
// faults with the members they concern, the power actions (the core disables
// the members first), and the I/O stream handed to the I/O members.

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_xarm_control/xarm_owner_adapter.hpp>

#include "xarm_fakes.hpp"

namespace manyforge::xarm_control {
namespace {

using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentLifecycle;
using testing::FakeDriver;
using testing::FakeLane;
using testing::FakeStatus;
using testing::report;

using Ids = std::vector<std::string>;

struct World final {
  World() {
    clock.set(10'000'000'000LL);
    status->Set(report(clock.now()));
    owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
        status, driver, lane,
        [this](const std::stop_token stop) { return restart(stop); },
        [this] {
          // Down for the first probes, then back.
          ++probes;
          return probes > 2;
        },
        [this](const std::chrono::nanoseconds duration) {
          // Time passes; the controller keeps reporting.
          clock.advance(duration.count());
          waited += duration;
          auto next = status->observe();
          next.received_timestamp_ns = clock.now();
          status->Set(next);
          if (on_wait) on_wait();
        },
        &clock, std::chrono::seconds(10), std::chrono::milliseconds(200), std::chrono::seconds(10), {}});
    owner->AddMember({"arm", "lite6_robot", arm, {}, {}});
    owner->AddMember({"controller_io", "lite6_robot_controller_io", controller_io, controller_io, {}});
    owner->AddMember({"tool_io", "lite6_robot_tool_io", tool_io, tool_io, {}});
  }
  [[nodiscard]] core::ActionResult Run(const ComponentAction action) {
    return owner->Run(action, std::stop_token{});
  }
  [[nodiscard]] std::shared_ptr<XArmIoComponent> Io(const std::string &id, const XArmIoBank bank,
                                                    std::vector<XArmIoSignal> signals) {
    XArmIoComponentConfig config{id, bank, std::move(signals), XArmIoSettings{}};
    // Each member's device tick hands its updates to the host (OD-498 (h)).
    config.scheduler = scheduler;
    config.updates = [this](const std::string &member,
                            const std::vector<core::IoSignalUpdateDTO> &updates,
                            std::int64_t) { sunk.emplace_back(member, updates.size()); };
    return std::make_shared<XArmIoComponent>(
        std::move(config), driver,
        [this](const std::int64_t now_ns) { return owner->Usable(now_ns); }, clock);
  }

  core::FakeClock clock;
  std::shared_ptr<core::ManualScheduler> scheduler = std::make_shared<core::ManualScheduler>();
  std::shared_ptr<FakeStatus> status = std::make_shared<FakeStatus>();
  std::shared_ptr<FakeDriver> driver = std::make_shared<FakeDriver>();
  std::shared_ptr<FakeLane> lane = std::make_shared<FakeLane>();
  std::shared_ptr<XArmOwnerAdapter> owner;
  std::shared_ptr<FakeLane> arm = std::make_shared<FakeLane>();
  std::shared_ptr<XArmIoComponent> controller_io =
      Io("lite6_robot_controller_io", XArmIoBank::kController,
         {{"CI0", core::IoSignalDirection::kInput, 0},
          {"CO1", core::IoSignalDirection::kOutput, 1}});
  std::shared_ptr<XArmIoComponent> tool_io =
      Io("lite6_robot_tool_io", XArmIoBank::kTool, {{"TO0", core::IoSignalDirection::kOutput, 0}});
  int restarts{0};
  int probes{0};
  std::chrono::nanoseconds waited{0};
  std::function<core::Result<void>(std::stop_token)> restart = [this](std::stop_token) {
    ++restarts;
    return core::Result<void>::Ok();
  };
  std::vector<std::pair<std::string, std::size_t>> sunk;
  /// Called on each of the owner's waits.
  std::function<void()> on_wait;
};

// 2026-11-08 (maintainer): Prepare (and the Load that runs it) only
// connects; clearing a controller error is the explicit Recover.
TEST(XArmOwnerAdapter, PrepareOnlyConnectsRecoverClearsAndThereIsNoEnable) {
  World world;
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kNotPrepared);
  EXPECT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.restarts, 0);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
  EXPECT_EQ(world.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.driver->Calls(), (Ids{"clean_error", "get_err_warn_code"}));
  EXPECT_TRUE(world.lane->actions.empty());
  EXPECT_EQ(world.Run(ComponentAction::kEnable).error->code, "component_action_unsupported");
  EXPECT_EQ(world.Run(ComponentAction::kDisable).error->code, "component_action_unsupported");
  EXPECT_EQ(world.owner->capabilities(),
            (std::vector<core::Capability>{core::Capability::kPowerOff,
                                           core::Capability::kReboot}));
}

TEST(XArmOwnerAdapter, PrepareRestartsTheProcessWhenNotConnectedThenWaitsForItsReport) {
  World world;
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  EXPECT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.restarts, 1);
  EXPECT_TRUE(world.driver->Calls().empty());
}

// The restarted process's first report is awaited for the robot controller's
// lifecycle command time (not one freshness window), then the prepare fails.
TEST(XArmOwnerAdapter, PrepareWaitsForTheReportWithinTheLifecycleCommandTime) {
  World world;
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  const auto started = world.clock.now();
  int pauses = 0;
  auto silent = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane,
      [](std::stop_token) { return core::Result<void>::Ok(); }, [] { return true; },
      [&](const std::chrono::nanoseconds duration) {
        ++pauses;
        world.clock.advance(duration.count());
      },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(2), {}});
  const auto failed = silent->Run(ComponentAction::kPrepare, {});
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "xarm_status_unavailable");
  EXPECT_GE(world.clock.now() - started, 2'000'000'000LL);
  EXPECT_LT(world.clock.now() - started, 2'000'000'000LL + kXArmReportPeriodNs + 1);
  EXPECT_GT(pauses, 0);
}

// Live 2026-11-02 (Real Lite 6): Prepare right after the Apply's launch,
// before the new driver's first report, restarted the driver. While the
// launch is still starting, the first report is awaited instead; a driver
// whose launch has settled and that still sends no report is restarted.
TEST(XArmOwnerAdapter, PrepareAwaitsAStartingLaunchsFirstReportAndRestartsOnlyAnOfflineDriver) {
  for (const bool starting : {true, false}) {
    World world;
    world.clock.advance(kXArmStatusFreshnessNs + 1);  // no report yet
    int restarts = 0;
    int pauses = 0;
    auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
        world.status, world.driver, world.lane,
        [&](std::stop_token) {
          ++restarts;
          return core::Result<void>::Ok();
        },
        [] { return true; },
        [&](const std::chrono::nanoseconds duration) {
          world.clock.advance(duration.count());
          // The driver's first report arrives on the third pause.
          if (++pauses >= 3) {
            auto next = world.status->observe();
            next.received_timestamp_ns = world.clock.now();
            world.status->Set(next);
          }
        },
        &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
        std::chrono::seconds(10), [&] { return starting; }});
    EXPECT_EQ(owner->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
    EXPECT_EQ(restarts, starting ? 0 : 1) << "starting=" << starting;
    EXPECT_TRUE(world.driver->Calls().empty());
  }
}

// OD-488: a starting launch's controllers are loaded by the host at the
// owner's Prepare (the arm-deactivated robot controller has no other
// Prepare), before its first report is awaited; a refused load is the
// Prepare's result, and the driver is not restarted. A settled launch
// still goes through the host's idempotent load gate.
TEST(XArmOwnerAdapter, PrepareChecksControllerLoadBeforeAcceptingAReport) {
  for (const bool refused : {false, true}) {
    World world;
    int restarts = 0;
    int loads = 0;
    auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
        world.status, world.driver, world.lane,
        [&](std::stop_token) {
          ++restarts;
          return core::Result<void>::Ok();
        },
        [] { return true; },
        [&](const std::chrono::nanoseconds duration) { world.clock.advance(duration.count()); },
        &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
        std::chrono::seconds(10), [] { return true; },
        [&](const ComponentAction action, std::stop_token) -> std::optional<core::ActionResult> {
          ++loads;
          if (!refused) return std::nullopt;
          core::ActionResult failed;
          failed.action = action;
          failed.outcome = ActionOutcome::kFailed;
          failed.error = core::ActionError{"execution_rejected", std::nullopt, std::nullopt,
                                           std::nullopt, std::nullopt};
          return failed;
        }});
    const auto prepared = owner->Run(ComponentAction::kPrepare, {});
    EXPECT_EQ(loads, 1) << "refused=" << refused;
    EXPECT_EQ(restarts, 0);
    if (refused) {
      EXPECT_EQ(prepared.outcome, ActionOutcome::kFailed);
      ASSERT_TRUE(prepared.error.has_value());
      EXPECT_EQ(prepared.error->code, "execution_rejected");
    } else {
      EXPECT_EQ(prepared.outcome, ActionOutcome::kSucceeded);
    }
  }
  World world;
  int loads = 0;
  auto settled = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane,
      [](std::stop_token) { return core::Result<void>::Ok(); }, [] { return true; },
      [&](const std::chrono::nanoseconds duration) { world.clock.advance(duration.count()); },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), [] { return false; },
      [&](ComponentAction, std::stop_token) -> std::optional<core::ActionResult> {
        ++loads;
        return std::nullopt;
      }});
  EXPECT_EQ(settled->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(loads, 1);
}

TEST(XArmOwnerAdapter, AnEndedBroadcasterLoadRefusesPrepareAndRecoverReplacesTheLaunch) {
  World world;
  bool ended = false;
  int loads = 0;
  int restarts = 0;
  int report_waits = 0;
  auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane,
      [&](std::stop_token) {
        ++restarts;
        ended = false;
        return core::Result<void>::Ok();
      }, [] { return true; },
      [](std::chrono::nanoseconds wait) { EXPECT_EQ(wait.count(), 0); },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), [] { return false; },
      [&](const ComponentAction action, std::stop_token) -> std::optional<core::ActionResult> {
        ++loads;
        if (restarts != 0) return std::nullopt;
        ended = true;
        core::ActionResult refused;
        refused.action = action;
        refused.outcome = ActionOutcome::kFailed;
        refused.error = core::ActionError{"component_launch_not_settled", {}, {}, {}, {}};
        return refused;
      },
      [&] { return ended; },
      [&](std::optional<std::int64_t> seen, std::chrono::nanoseconds bound, std::stop_token) {
        EXPECT_EQ(seen, world.status->observe().received_timestamp_ns);
        EXPECT_EQ(bound, std::chrono::seconds(10));
        ++report_waits;
        world.clock.advance(1);
        world.status->Set(report(world.clock.now()));
      }});
  const auto prepared = owner->Run(ComponentAction::kPrepare, {});
  ASSERT_EQ(prepared.outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_EQ(prepared.error->code, "component_launch_not_settled");
  // OD-620: a Prepare on the ended load awaits the host handle's load again
  // and refuses with its stored cause.
  const auto second = owner->Run(ComponentAction::kPrepare, {});
  ASSERT_EQ(second.outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(second.error.has_value());
  EXPECT_EQ(second.error->code, "component_launch_not_settled");
  EXPECT_EQ(loads, 2);
  const auto state = owner->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kNotPrepared);
  EXPECT_TRUE(state.launch_restart_required);
  EXPECT_FALSE(owner->Usable(world.clock.now()));

  std::stop_source cancelled;
  cancelled.request_stop();
  const auto interrupted = owner->Run(ComponentAction::kRecover, cancelled.get_token());
  ASSERT_TRUE(interrupted.error.has_value());
  EXPECT_EQ(interrupted.error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(restarts, 0);
  EXPECT_EQ(loads, 2);
  EXPECT_EQ(report_waits, 0);
  EXPECT_TRUE(world.driver->Calls().empty());

  const auto recovered = owner->Run(ComponentAction::kRecover, {});
  EXPECT_EQ(recovered.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(restarts, 1);
  EXPECT_EQ(loads, 3);
  EXPECT_EQ(report_waits, 1);
  EXPECT_EQ(world.driver->Calls(), (Ids{"clean_error", "get_err_warn_code"}));
  EXPECT_FALSE(owner->State(world.clock.now()).launch_restart_required);
  EXPECT_TRUE(owner->Usable(world.clock.now()));
}

TEST(XArmOwnerAdapter, PrepareStillRestartsAnExitedDriverWhoseLoadEnded) {
  World world;
  auto fault = std::make_shared<core::Fault>();
  fault->code = core::FaultCode::kProcessExited;
  world.lane->state.fault = fault;
  world.lane->state.lifecycle = ComponentLifecycle::kFault;
  bool ended = true;
  int loads = 0;
  int restarts = 0;
  auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane,
      [&](std::stop_token) {
        ++restarts;
        ended = false;
        world.lane->state.fault.reset();
        world.lane->state.lifecycle = ComponentLifecycle::kPrepared;
        return core::Result<void>::Ok();
      }, [] { return true; }, [](std::chrono::nanoseconds) { ADD_FAILURE() << "Report wake was bypassed"; },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), {},
      [&](ComponentAction, std::stop_token) -> std::optional<core::ActionResult> {
        ++loads;
        EXPECT_FALSE(ended);
        return std::nullopt;
      }, [&] { return ended; },
      [&](std::optional<std::int64_t>, std::chrono::nanoseconds, std::stop_token) {
        world.clock.advance(1);
        world.status->Set(report(world.clock.now()));
      }});
  EXPECT_EQ(owner->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(restarts, 1);
  EXPECT_EQ(loads, 1);
  EXPECT_TRUE(world.driver->Calls().empty());
}

// Live 2026-11-08 (Real Lite 6): the driver reported before its controller
// manager answered, and Load failed "result not observed". Prepare waits for
// the lane within the lifecycle command time, and fails typed after it.
TEST(XArmOwnerAdapter, PrepareEndsOnceTheControllerManagerAnswers) {
  World world;
  world.lane->state.lifecycle = ComponentLifecycle::kOffline;
  int pauses = 0;
  auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane, world.restart, [] { return true; },
      [&](const std::chrono::nanoseconds duration) {
        world.clock.advance(duration.count());
        auto next = world.status->observe();
        next.received_timestamp_ns = world.clock.now();
        world.status->Set(next);
        if (++pauses == 3) world.lane->state.lifecycle = ComponentLifecycle::kPrepared;
      },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), {}});
  EXPECT_EQ(owner->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(pauses, 3);
  EXPECT_EQ(owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);

  World silent;
  silent.lane->state.lifecycle = ComponentLifecycle::kOffline;
  const auto failed = silent.Run(ComponentAction::kPrepare);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "controller_manager_unavailable");
}

TEST(XArmOwnerAdapter, AnEstopStillPressedOrNoAnswerOrAServoErrorFailsTyped) {
  World world;
  world.driver->clean_error = {XArmServiceCallOutcome::kUnknown,
                               XArmServiceCallReason::xarm_service_returned_nonzero, 1};
  world.driver->err_warn = {FakeDriver::ok, 2, 0};
  auto failed = world.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "robot_error_not_cleared");
  EXPECT_EQ(failed.error->vendor_code, "C2");
  // Three reads, 150 ms apart.
  EXPECT_EQ(world.driver->Calls(), (Ids{"clean_error", "get_err_warn_code", "get_err_warn_code",
                                        "get_err_warn_code"}));
  EXPECT_EQ(world.waited, std::chrono::milliseconds(300));

  World unanswered;
  unanswered.driver->clean_error = {XArmServiceCallOutcome::kUnknown,
                                    XArmServiceCallReason::xarm_service_timeout, {}};
  failed = unanswered.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(failed.error->code, "robot_controller_unresponsive");
  EXPECT_EQ(unanswered.owner->State(unanswered.clock.now()).lifecycle,
            ComponentLifecycle::kNotPrepared);

  // A clear the controller refused carries its return as the vendor code.
  World refused;
  refused.driver->clean_error = {XArmServiceCallOutcome::kUnknown,
                                 XArmServiceCallReason::xarm_service_returned_nonzero, 9};
  failed = refused.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "robot_controller_call_failed");
  EXPECT_EQ(failed.error->vendor_code, "ret=9");

  World servo;
  servo.status->Set(report(servo.clock.now(), 12));
  failed = servo.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.error->code, "fault_drive");
  EXPECT_EQ(failed.error->vendor_code, "C12");
  EXPECT_TRUE(servo.driver->Calls().empty());
}

// 2026-11-08 (maintainer): an e-stop is a normal event: Load (Prepare)
// works with it pressed and never clears. The C2 stays a stop (gating
// motion), never a fault, and the owner is prepared.
TEST(XArmOwnerAdapter, PrepareSucceedsWithTheEstopPressedAndLeavesTheErrorLatched) {
  World world;
  world.status->Set(report(world.clock.now(), 2));
  EXPECT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(world.driver->Calls().empty());
  const auto state = world.owner->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kPrepared);
  ASSERT_TRUE(state.stop);
  EXPECT_EQ(state.stop->code, core::StopCode::kEstop);
  EXPECT_FALSE(state.fault);
}

// Live 2026-11-02 (Real Lite 6): the read showed C2 cleared while
// `robot_states` (5 Hz) still carried it, so the members' Prepare right
// after was refused `owner_not_prepared`. Recover ends once the report
// shows the error gone; a report that keeps it until the lifecycle time
// fails typed.
TEST(XArmOwnerAdapter, RecoverEndsOnceTheReportShowsTheErrorGone) {
  for (const auto action : {ComponentAction::kRecover}) {
    World world;
    world.status->Set(report(world.clock.now(), 2));
    ASSERT_TRUE(world.owner->State(world.clock.now()).stop);
    int pauses = 0;
    auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
        world.status, world.driver, world.lane, world.restart, [] { return true; },
        [&](const std::chrono::nanoseconds duration) {
          world.clock.advance(duration.count());
          // The controller's next report (after the clear) has no error.
          if (duration.count() > 0 && ++pauses >= 2)
            world.status->Set(report(world.clock.now()));
        },
        &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
        std::chrono::seconds(10), {}});
    EXPECT_EQ(owner->Run(action, {}).outcome, ActionOutcome::kSucceeded);
    EXPECT_EQ(pauses, 2);
    EXPECT_EQ(owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
    EXPECT_EQ(world.driver->Calls(), (Ids{"clean_error", "get_err_warn_code"}));
  }

  // The report keeps the error (the read said cleared) for the whole bound.
  World stays;
  stays.status->Set(report(stays.clock.now(), 2));
  const auto started = stays.clock.now();
  const auto failed = stays.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "robot_error_not_cleared");
  EXPECT_EQ(failed.error->vendor_code, "C2");
  EXPECT_GE(stays.clock.now() - started, 10'000'000'000LL);
  EXPECT_TRUE(stays.owner->State(stays.clock.now()).stop);
}

// Review 2026-11-02: Recover ends on the owner's own state, not the
// report's error alone: a GPIO module error left after the clear keeps it
// waiting, and fails it typed at the lifecycle time. Prepare only connects:
// the module's error stays the owner's fault.
TEST(XArmOwnerAdapter, RecoverEndsOnlyOnceTheOwnersStateShowsNoFault) {
  World connected;
  connected.owner->OnGpioModuleStatus({6, 0, {}});
  EXPECT_EQ(connected.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(connected.owner->State(connected.clock.now()).lifecycle, ComponentLifecycle::kFault);

  World world;
  world.owner->OnGpioModuleStatus({6, 0, {}});
  const auto started = world.clock.now();
  const auto failed = world.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "fault_communication");
  EXPECT_EQ(failed.error->vendor_code, "gpio state=6 code=0");
  EXPECT_GE(world.clock.now() - started, 10'000'000'000LL);

  // The module recovers during the wait: the Recover succeeds.
  World recovers;
  recovers.owner->OnGpioModuleStatus({6, 0, {}});
  int pauses = 0;
  std::shared_ptr<XArmOwnerAdapter> owner;
  owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      recovers.status, recovers.driver, recovers.lane, recovers.restart, [] { return true; },
      [&](const std::chrono::nanoseconds duration) {
        recovers.clock.advance(duration.count());
        auto next = recovers.status->observe();
        next.received_timestamp_ns = recovers.clock.now();
        recovers.status->Set(next);
        if (duration.count() > 0 && ++pauses == 3) owner->OnGpioModuleStatus({0, 0, {}});
      },
      &recovers.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), {}});
  owner->OnGpioModuleStatus({6, 0, {}});
  EXPECT_EQ(owner->Run(ComponentAction::kRecover, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(pauses, 3);
  EXPECT_EQ(owner->State(recovers.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
}

// Review 2026-11-02: 5 Hz best-effort reports keep-last-1: a report is
// fresh for five periods (1 s).
TEST(XArmOwnerAdapter, EmergencyStopRemainsUntilFreshControllerReportClearsIt) {
  World world;
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  const auto first_seen = world.clock.now();
  for (int code : {1, 2, 3}) {
    world.status->Set(report(world.clock.now(), code));
    const auto state = world.owner->State(world.clock.now());
    ASSERT_TRUE(state.stop);
    EXPECT_EQ(state.stop->code, core::StopCode::kEstop);
    EXPECT_EQ(state.stop->vendor_code, "C" + std::to_string(code));
    EXPECT_EQ(state.stop->since_ns, first_seen);
    EXPECT_FALSE(state.fault);
    world.clock.advance(100'000'000);
  }
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  const auto stale = world.owner->State(world.clock.now());
  ASSERT_TRUE(stale.stop);
  ASSERT_TRUE(stale.fault);
  EXPECT_EQ(stale.fault->code, core::FaultCode::kCommunication);
  world.status->Set(report(world.clock.now()));
  const auto cleared = world.owner->State(world.clock.now());
  EXPECT_FALSE(cleared.stop);
  EXPECT_EQ(cleared.lifecycle, ComponentLifecycle::kPrepared);
}

TEST(XArmOwnerAdapter, AReportIsFreshForFivePeriods) {
  EXPECT_EQ(kXArmStatusFreshnessNs, 5 * kXArmReportPeriodNs);
  World world;
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  world.status->Set(report(world.clock.now()));
  world.clock.advance(900'000'000);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
  world.clock.advance(200'000'000);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kFault);
}

TEST(XArmOwnerAdapter, ControllerFaultsAreTheOwnersAndNameTheMembersTheyConcern) {
  World world;
  const auto fault_of = [&world](const int error) {
    world.status->Set(report(world.clock.now(), error));
    const auto state = world.owner->State(world.clock.now());
    EXPECT_EQ(state.lifecycle, ComponentLifecycle::kFault) << error;
    return *state.fault;
  };
  EXPECT_EQ(fault_of(33).concerns, Ids{"lite6_robot_controller_io"});
  EXPECT_EQ(fault_of(19).concerns, Ids{"lite6_robot_tool_io"});
  EXPECT_EQ(fault_of(22).concerns, Ids{"lite6_robot"});
  EXPECT_EQ(fault_of(22).code, core::FaultCode::kSelfCollision);
  EXPECT_EQ(fault_of(31).code, core::FaultCode::kProtectiveStop);
  const Ids all{"lite6_robot", "lite6_robot_controller_io", "lite6_robot_tool_io"};
  EXPECT_EQ(fault_of(26).concerns, all);
  world.clock.advance(100'000'000);
  EXPECT_EQ(fault_of(26).since_ns, world.clock.now() - 100'000'000);

  // The GPIO module's error concerns the controller I/O.
  world.status->Set(report(world.clock.now()));
  for (const XArmGpioModuleStatus &gpio : {XArmGpioModuleStatus{6, 0, {}},
                                         XArmGpioModuleStatus{1, 0, {}},
                                         XArmGpioModuleStatus{0, 4, {}}}) {
    world.owner->OnGpioModuleStatus(gpio);
    const auto state = world.owner->State(world.clock.now());
    ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
    EXPECT_EQ(state.fault->code, core::FaultCode::kCommunication);
    EXPECT_EQ(state.fault->concerns, Ids{"lite6_robot_controller_io"});
  }
  world.owner->OnGpioModuleStatus({0, 0, {}});
  auto state = world.owner->State(world.clock.now());

  // A stale report is a lost connection of the whole robot controller.
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  state = world.owner->State(world.clock.now());
  EXPECT_EQ(state.fault->code, core::FaultCode::kCommunication);
  EXPECT_EQ(state.fault->concerns, all);
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kStale);
}

TEST(XArmOwnerAdapter, ARebuiltMemberReplacesItsRegistrationAndARemovedOneIsNoConcern) {
  World world;
  auto rebuilt = std::make_shared<FakeLane>();
  world.owner->AddMember({"arm", "lite6_robot", rebuilt, {}, {}});
  world.status->Set(report(world.clock.now(), 26));
  const Ids all{"lite6_robot", "lite6_robot_controller_io", "lite6_robot_tool_io"};
  EXPECT_EQ(world.owner->State(world.clock.now()).fault->concerns, all);
  // The tool I/O left the cell (its adapter is gone): not concerned.
  world.tool_io.reset();
  EXPECT_EQ(world.owner->State(world.clock.now()).fault->concerns,
            (Ids{"lite6_robot", "lite6_robot_controller_io"}));
}

TEST(XArmOwnerAdapter, TheClearReadsBackUntilTheErrorIsGoneAndClearsAWarning) {
  World world;
  world.driver->err_warn_reads = {{FakeDriver::ok, 2, 0}, {FakeDriver::ok, 0, 7}};
  EXPECT_EQ(world.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.driver->Calls(),
            (Ids{"clean_error", "get_err_warn_code", "get_err_warn_code", "clean_warn"}));
  EXPECT_EQ(world.waited, std::chrono::milliseconds(150));

  // Recover clears a warning too (the arm's hardware, whose activation
  // also clears it, stays off until Enable); never motion_enable.
  World recovered;
  recovered.driver->err_warn = {FakeDriver::ok, 0, 7};
  EXPECT_EQ(recovered.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(recovered.driver->Calls(), (Ids{"clean_error", "get_err_warn_code", "clean_warn"}));
  // Without a warning left, none; Prepare clears nothing.
  World clean;
  EXPECT_EQ(clean.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(clean.driver->Calls(), (Ids{"clean_error", "get_err_warn_code"}));
  World prepared;
  prepared.driver->err_warn = {FakeDriver::ok, 0, 7};
  EXPECT_EQ(prepared.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(prepared.driver->Calls().empty());

  // A clean_warn without an answer is unknown, never resent.
  World unanswered;
  unanswered.driver->err_warn = {FakeDriver::ok, 0, 7};
  unanswered.driver->clean_warn = {XArmServiceCallOutcome::kUnknown,
                                   XArmServiceCallReason::xarm_service_timeout, {}};
  const auto failed = unanswered.Run(ComponentAction::kRecover);
  EXPECT_EQ(failed.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(failed.error->code, "robot_controller_unresponsive");
}

TEST(XArmOwnerAdapter, RecoverReconnectsALostDriverLikePrepare) {
  World world;
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  EXPECT_EQ(world.owner->State(world.clock.now()).fault->code, core::FaultCode::kCommunication);
  EXPECT_EQ(world.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.restarts, 1);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);

  // No first report within the component's lifecycle timeout: typed.
  World silent;
  silent.clock.advance(kXArmStatusFreshnessNs + 1);
  silent.restart = [&silent](std::stop_token) {
    silent.status->Set({});
    return core::Result<void>::Ok();
  };
  auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      silent.status, silent.driver, silent.lane, silent.restart, [] { return true; },
      [&silent](const std::chrono::nanoseconds duration) { silent.clock.advance(duration.count()); },
      &silent.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(2), {}});
  const auto started = silent.clock.now();
  const auto failed = owner->Run(ComponentAction::kRecover, {});
  EXPECT_EQ(failed.error->code, "xarm_status_unavailable");
  EXPECT_GE(silent.clock.now() - started, 2'000'000'000LL);
  EXPECT_LT(silent.clock.now() - started, 2'000'000'000LL + kXArmReportPeriodNs + 1);
}

TEST(XArmOwnerAdapter, ExternalControlOfTheArmIsTheOwnersFaultAndRecoverReleasesIt) {
  World world;
  auto arm_lane = std::make_shared<FakeLane>();
  auto arm = std::make_shared<XArmArmAdapter>(
      XArmArmAdapterConfig{6, kXArmJointAgreementToleranceRad, std::chrono::seconds(10)},
      XArmArmAdapterPorts{world.status, world.driver, arm_lane,
                          [](bool, std::optional<std::chrono::steady_clock::time_point>,
                             std::stop_token) {
                            core::ActionResult made;
                            made.outcome = ActionOutcome::kSucceeded;
                            return made;
                          },
                          [] { return true; }, [] {},
                          [] {
                            return std::optional<std::vector<double>>(
                                std::vector<double>{0.1, -0.2, 0.3, 0.0, 0.5, 0.6});
                          },
                          &world.clock});
  world.owner->AddMember({"arm", "lite6_robot_arm", arm, {}, arm});
  // Only an Enabled arm (motors on) is armed.
  ASSERT_EQ(arm->Run(ComponentAction::kEnable, {}).outcome, ActionOutcome::kSucceeded);
  world.clock.advance(kXArmOwnOperationSettleNs + 1);
  // A Studio pause in joint-servo mode.
  world.status->Set(report(world.clock.now(), 0, kXArmJointServoMode, 3));
  auto state = world.owner->State(world.clock.now());
  ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kExternalControl);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_EQ(state.fault->concerns, Ids{"lite6_robot_arm"});
  EXPECT_NE(arm->State(world.clock.now()).lifecycle, ComponentLifecycle::kFault);

  EXPECT_EQ(world.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_NE(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kFault);
}

// OD-310: its arming (its Recover's clear, its arm member's own arming)
// pauses the controller's streams; its I/O members read it (`Arming`).
TEST(XArmOwnerAdapter, ItsArmingIsItsRecoversClearOrItsArmsOwnArming) {
  World world;
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_FALSE(world.owner->Arming());
  bool during_clear = false;
  world.on_wait = [&world, &during_clear] {
    during_clear = during_clear || world.owner->Arming();
  };
  ASSERT_EQ(world.Run(ComponentAction::kRecover).outcome, ActionOutcome::kSucceeded);
  EXPECT_TRUE(during_clear);
  world.on_wait = nullptr;
  EXPECT_FALSE(world.owner->Arming());

  // The arm member's Enable arms (hardware off): its activation runs inside.
  auto arm_lane = std::make_shared<FakeLane>();
  bool during_arm = false;
  auto arm = std::make_shared<XArmArmAdapter>(
      XArmArmAdapterConfig{6, kXArmJointAgreementToleranceRad, std::chrono::seconds(10)},
      XArmArmAdapterPorts{world.status, world.driver, arm_lane,
                          [&world, &during_arm](const bool active,
                                                std::optional<std::chrono::steady_clock::time_point>,
                                                std::stop_token) {
                            if (active) during_arm = world.owner->Arming();
                            core::ActionResult made;
                            made.outcome = ActionOutcome::kSucceeded;
                            return made;
                          },
                          [] { return false; },
                          [&world] {
                            world.clock.advance(kXArmReportPeriodNs);
                            world.status->Set(report(world.clock.now()));
                          },
                          [] {
                            return std::optional<std::vector<double>>(
                                std::vector<double>{0.1, -0.2, 0.3, 0.0, 0.5, 0.6});
                          },
                          &world.clock});
  world.owner->AddMember({"arm", "lite6_robot_arm", arm, {}, arm});
  static_cast<void>(arm->Run(ComponentAction::kEnable, {}));
  EXPECT_TRUE(during_arm);
  EXPECT_FALSE(world.owner->Arming());
}

TEST(XArmOwnerAdapter, DetailsShowTheControllersReportForDisplay) {
  World world;
  world.status->Set(report(world.clock.now(), 2, 0, 4, 0x3F));
  auto observed = world.status->observe();
  observed.warning_code = 11;
  world.status->Set(observed);
  const auto state = world.owner->State(world.clock.now());
  EXPECT_EQ(state.details,
            (std::vector<core::ComponentDetail>{
                {"mode", "0"},
                {"state", "4"},
                {"error", "C2: Emergency IO of Control Box is triggered"},
                {"warning", "11"},
                {"motors_enabled", "6"}}));
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  EXPECT_TRUE(world.owner->State(world.clock.now()).details.empty());
}

TEST(XArmOwnerAdapter, PowerOffIsOfflineNotAFault) {
  World world;
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  const auto off = world.Run(ComponentAction::kPowerOff);
  EXPECT_EQ(off.outcome, ActionOutcome::kSucceeded);
  // The core disables the members before the owner's power action.
  EXPECT_TRUE(world.arm->actions.empty());
  EXPECT_EQ(world.driver->Calls(), (Ids{"system_control(1)"}));
  // The driver loses the controller: still offline with the reason.
  world.clock.advance(kXArmStatusFreshnessNs * 4);
  const auto state = world.owner->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kOffline);
  EXPECT_FALSE(state.fault != nullptr);
  EXPECT_EQ(state.reason->code, "shutdown_by_operator");
  EXPECT_FALSE(world.owner->Usable(world.clock.now()));

  // Back on the power switch, Prepare restarts the process first.
  EXPECT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.restarts, 1);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
}

TEST(XArmOwnerAdapter, RebootWaitsThenRestartsAndPrepares) {
  World world;
  const auto rebooted = world.Run(ComponentAction::kReboot);
  EXPECT_EQ(rebooted.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(rebooted.action, ComponentAction::kReboot);
  EXPECT_TRUE(world.arm->actions.empty());
  // After the reboot it reconnects (a Prepare: no clear).
  EXPECT_EQ(world.driver->Calls(), (Ids{"system_control(2)"}));
  EXPECT_EQ(world.restarts, 1);
  EXPECT_GE(world.probes, 3);
  EXPECT_EQ(world.owner->State(world.clock.now()).lifecycle, ComponentLifecycle::kPrepared);
}

TEST(XArmOwnerAdapter, RebootLoadsANewLaunchAndDoesNotUseTheCachedReport) {
  World world;
  bool ended = true;
  int probes = 0;
  std::vector<std::string> steps;
  const auto cached = world.status->observe().received_timestamp_ns;
  auto owner = std::make_shared<XArmOwnerAdapter>(XArmOwnerAdapterPorts{
      world.status, world.driver, world.lane,
      [&](std::stop_token) {
        steps.emplace_back("restart");
        ended = false;
        return core::Result<void>::Ok();
      }, [&] { return ++probes > 1; },
      [](std::chrono::nanoseconds) { ADD_FAILURE() << "Report wake was bypassed"; },
      &world.clock, std::chrono::seconds(10), std::chrono::milliseconds(200),
      std::chrono::seconds(10), {},
      [&](ComponentAction, std::stop_token) -> std::optional<core::ActionResult> {
        EXPECT_FALSE(ended);
        steps.emplace_back("load");
        return std::nullopt;
      }, [&] { return ended; },
      [&](std::optional<std::int64_t> seen, std::chrono::nanoseconds, std::stop_token) {
        EXPECT_EQ(seen, cached);
        steps.emplace_back("report");
        world.clock.advance(1);
        world.status->Set(report(world.clock.now()));
      }});
  const auto rebooted = owner->Run(ComponentAction::kReboot, {});
  EXPECT_EQ(rebooted.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(rebooted.action, ComponentAction::kReboot);
  EXPECT_EQ(steps, (Ids{"restart", "load", "report"}));
  EXPECT_EQ(world.driver->Calls(), (Ids{"system_control(2)"}));
}

TEST(XArmOwnerAdapter, ARebootThatNeverComesBackFailsAndStaysRebooting) {
  World world;
  world.probes = -1'000'000;
  const auto failed = world.Run(ComponentAction::kReboot);
  EXPECT_EQ(failed.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(failed.error->code, "component_reboot_timeout");
  EXPECT_EQ(world.owner->State(world.clock.now()).reason->code, "component_rebooting");
}

TEST(XArmOwnerAdapter, TheStreamGoesToEachIoMemberAndItsStaleFaultOnlyWhileTheOwnerIsUsable) {
  World world;
  world.owner->OnIoStates({0b1, 0b10, 0, 0b1, world.clock.now()});
  world.scheduler->advance_to(world.clock.now());
  EXPECT_EQ(world.sunk, (std::vector<std::pair<std::string, std::size_t>>{
                            {"lite6_robot_controller_io", 2U}, {"lite6_robot_tool_io", 1U}}));
  ASSERT_EQ(world.tool_io->Run(ComponentAction::kEnable, {}).outcome, ActionOutcome::kSucceeded);
  // Stream stopped while the owner isn't prepared: no fault of its own.
  world.clock.advance(150'000'000);
  world.status->Set(report(world.clock.now()));
  EXPECT_EQ(world.tool_io->State(world.clock.now()).lifecycle, ComponentLifecycle::kEnabled);
  // Owner prepared and connected: the stale stream is the member's fault.
  ASSERT_EQ(world.Run(ComponentAction::kPrepare).outcome, ActionOutcome::kSucceeded);
  const auto state = world.tool_io->State(world.clock.now());
  ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kStreamStale);
  // The owner loses its report: the owner's fault, not the member's.
  world.clock.advance(kXArmStatusFreshnessNs + 1);
  EXPECT_EQ(world.tool_io->State(world.clock.now()).lifecycle, ComponentLifecycle::kEnabled);
}

} // namespace
} // namespace manyforge::xarm_control
