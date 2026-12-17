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

// The xArm I/O members on the `xarm_io_states` stream, the xArm adapter of
// the I/O write model (docs/reference/IO_ARCHITECTURE.md, "The I/O model"): one call per
// output in group order on each stream sample while writes wait, the end by
// the controller answer with a read-back check, overwrites, refusals
// with the SDK code, a stale stream, controller-owned and declared-only
// outputs and the stream's health while the owner is usable.

#include <manyforge_core/types/typed_error.hpp>
#include <optional>
#include <cstdint>
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_xarm_control/xarm_io_component.hpp>

#include "xarm_fakes.hpp"

namespace {
/// The device's own return code of an unanswered write (on the error itself).
std::optional<std::int64_t> VendorReturn(const manyforge::core::ErrorDTO &error) {
  const auto *arm = error.details.Ascontroller_call();
  return arm == nullptr ? std::nullopt : arm->vendor_return;
}
/// A write the device refused: its typed cause is `io_output_write_failed`, a
/// lean cause (OD-547 phase 1; the device's return comes back with phase 2).
bool RefusedByTheDevice(const manyforge::core::ErrorDTO &error) {
  return error.reason == manyforge::core::ErrorReason::output_refused_by_device && error.cause &&
         error.cause->code == "io_output_write_failed";
}
} // namespace

namespace manyforge::xarm_control {
namespace {

using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentLifecycle;
using core::IoSignalDirection;
using roboplan_backend::IoWriteDetail;
using roboplan_backend::SetOutputResult;
using Source = core::IoSignalSampleSource;
using testing::FakeDriver;

constexpr std::int64_t kMs = 1'000'000;

/// Polls a condition in real time (the writer runs on its own thread).
template <class Condition> [[nodiscard]] bool eventually(Condition condition) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

struct World final {
  explicit World(const XArmIoBank bank = XArmIoBank::kController) {
    clock.set(1'000 * kMs);
    std::vector<XArmIoSignal> signals =
        bank == XArmIoBank::kController
            ? std::vector<XArmIoSignal>{{"CI0", IoSignalDirection::kInput, 0},
                                        {"CO1", IoSignalDirection::kOutput, 1},
                                        {"DO0", IoSignalDirection::kOutput, 8}}
            : std::vector<XArmIoSignal>{{"TO0", IoSignalDirection::kOutput, 0},
                                        {"TO1", IoSignalDirection::kOutput, 1}};
    XArmIoComponentConfig config{
        bank == XArmIoBank::kTool ? "lite6_tool_io" : "lite6_controller_io", bank, signals,
        XArmIoSettings{}};
    config.scheduler = scheduler;
    config.updates = [this](const std::string &, const std::vector<core::IoSignalUpdateDTO> &updates,
                            const std::int64_t at_ns) {
      EXPECT_EQ(at_ns, clock.now());
      last = updates;
    };
    io = std::make_shared<XArmIoComponent>(
        std::move(config), driver, [this](std::int64_t) { return owner_usable; }, clock,
        [this] { return owner_arming; });
  }

  /// The device tick drains what the callbacks posted (OD-498 (h)).
  void Drain() { scheduler->advance_to(clock.now(), core::SchedulerPriority::ControllerCommand); }

  /// One stream sample now, with the controller words (tool words for tool),
  /// through the device tick.
  std::vector<core::IoSignalUpdateDTO> Sample(const std::uint16_t inputs,
                                              const std::uint16_t outputs) {
    last.clear();
    io->OnIoStates({inputs, outputs, inputs, outputs, clock.now()});
    Drain();
    return last;
  }

  /// The driver answers the oldest call; the device tick applies it.
  [[nodiscard]] bool Answer(const std::int32_t vendor_return) {
    const bool answered = driver->Answer(vendor_return);
    Drain();
    return answered;
  }

  /// The stream's next sample, one period (10 ms) later.
  void Next(const std::uint16_t outputs) {
    clock.advance(10 * kMs);
    static_cast<void>(Sample(0, outputs));
  }

  /// The signal's update in the latest sample (the host's view).
  [[nodiscard]] core::IoSignalUpdateDTO Read(const std::string &name) const {
    for (const auto &update : last)
      if (update.signal_id.name == name) return update;
    throw std::runtime_error("no update " + name);
  }

  void Enable() {
    static_cast<void>(Sample(0, 0));
    ASSERT_EQ(io->Run(ComponentAction::kEnable, {}).outcome, ActionOutcome::kSucceeded);
  }

  /// A write on its own thread; returns once it entered the grouping table.
  [[nodiscard]] std::future<SetOutputResult> Write(const std::string &name, const bool value,
                                                   std::stop_token stop = {}) {
    const auto before = io->model().Status(clock.now()).waiting;
    const auto overwritten = io->model().Counters().output_overwritten;
    auto result = std::async(std::launch::async, [this, name, value, stop] {
      return io->SetOutput(name, value, stop);
    });
    EXPECT_TRUE(eventually([&] {
      return io->model().Status(clock.now()).waiting > before ||
             io->model().Counters().output_overwritten > overwritten ||
             result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }));
    return result;
  }

  [[nodiscard]] static bool Ready(std::future<SetOutputResult> &result) {
    return eventually(
        [&] { return result.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
  }

  core::FakeClock clock;
  std::shared_ptr<core::ManualScheduler> scheduler = std::make_shared<core::ManualScheduler>();
  bool owner_usable{true};
  bool owner_arming{false};
  std::shared_ptr<FakeDriver> driver = std::make_shared<FakeDriver>();
  std::shared_ptr<XArmIoComponent> io;
  std::vector<core::IoSignalUpdateDTO> last;
};

TEST(XArmIoComponent, CapabilitiesComeFromTheSettings) {
  EXPECT_EQ(xarm_io_confirmation_bound_ns({100.0, 100.0}), 50 * kMs);
  EXPECT_EQ(xarm_io_confirmation_bound_ns({250.0, 50.0}), 2 * (4 + 20) * kMs + 4 * kMs);
  const auto caps = xarm_io_capabilities({100.0, 100.0});
  EXPECT_EQ(caps.send_period_ns, 10 * kMs);
  EXPECT_EQ(caps.evidence, roboplan_backend::IoAppliedEvidence::kCallAnswers);
  EXPECT_FALSE(caps.command_numbering);
  EXPECT_EQ(caps.exchange_time_ns, 50 * kMs);
  EXPECT_EQ(caps.stale_after_ns, 100 * kMs);
  EXPECT_THROW(static_cast<void>(xarm_io_capabilities({0.0, 100.0})), manyforge::core::ProblemError);
}

TEST(XArmIoComponent, StreamSamplesGiveInputsAndOutputsFromTheDevice) {
  World world;
  const auto updates = world.Sample(0b1, 0b10);
  ASSERT_EQ(updates.size(), 3U);
  EXPECT_EQ(updates[0].signal_id.name, "CI0");
  EXPECT_EQ(updates[0].value, true);
  EXPECT_EQ(updates[1].value, true);  // CO1 is bit 1
  EXPECT_EQ(updates[2].value, false); // DO0 is bit 8
  EXPECT_EQ(updates[1].source, Source::kDevice);
  const auto sample = world.Read("CO1");
  EXPECT_EQ(world.io->State(world.clock.now()).streams[0].freshness,
            core::StreamFreshness::kFresh);
  EXPECT_EQ(sample.source, Source::kDevice);
  EXPECT_EQ(sample.value, true);
  EXPECT_EQ(world.io->capabilities(),
            (std::vector<core::Capability>{core::Capability::kIoManualWrite,
                                           core::Capability::kIoOutputReadback}));
}

// The next sample sends the call; the answer, then the read-back, ends the
// write; samples still showing the old value meanwhile end nothing. A later
// change in the stream is an outside change.
TEST(XArmIoComponent, AWriteSucceedsOnItsAnswerThenTheReadBack) {
  World world;
  world.Enable();
  auto result = world.Write("CO1", true);
  EXPECT_TRUE(world.driver->Calls().empty());
  world.Next(0);
  EXPECT_EQ(world.driver->Calls(), std::vector<std::string>{"set_cgpio_digital(1,1)"});
  world.Next(0b10); // shown before the answer: not yet
  EXPECT_EQ(result.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  ASSERT_TRUE(world.Answer(0));
  world.Next(0); // the old value after the answer: waits
  EXPECT_EQ(result.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  world.Next(0b10);
  ASSERT_TRUE(World::Ready(result));
  const auto made = result.get();
  EXPECT_EQ(made.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(made.detail, IoWriteDetail::kNone);
  EXPECT_EQ(world.io->State(world.clock.now()).activity, core::ComponentActivity::kIdle);
  // Nothing waits: no further call; the next sample reports our write.
  world.Next(0b10);
  EXPECT_EQ(world.driver->Calls().size(), 1U);
  EXPECT_EQ(world.Read("CO1").source, Source::kManyforgeWrite);
  EXPECT_EQ(world.Read("CO1").value, true);
  // A later change in the stream: `output_externally_set` (OD-489).
  world.Next(0);
  EXPECT_EQ(world.Read("CO1").source, Source::kOutside);
  EXPECT_EQ(world.io->model().Counters().output_externally_set, 1);
}

// `ret=1`: a controller error is present and the write takes effect; a
// refusal carries the SDK code.
TEST(XArmIoComponent, RetOneAppliesAndARefusalCarriesTheSdkCode) {
  World world;
  world.Enable();
  auto applied = world.Write("CO1", true);
  world.Next(0);
  ASSERT_TRUE(world.Answer(1));
  world.Next(0b10);
  ASSERT_TRUE(World::Ready(applied));
  EXPECT_EQ(applied.get().outcome, ActionOutcome::kSucceeded);

  auto refused = world.Write("DO0", true);
  world.Next(0b10);
  ASSERT_TRUE(world.Answer(9));
  ASSERT_TRUE(World::Ready(refused));
  const auto made = refused.get();
  EXPECT_EQ(made.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(made.error->code, "io_output_source_rejected");
  EXPECT_TRUE(RefusedByTheDevice(*made.error));
  world.Next(0b10);
  EXPECT_EQ(world.Read("DO0").source, Source::kDevice);
}

TEST(XArmIoComponent, TransportFailuresLeaveTheOutcomeUnknown) {
  for (const int code : {3, 8}) {
    World world;
    world.Enable();
    auto write = world.Write("CO1", true);
    world.Next(0);
    ASSERT_TRUE(world.Answer(code));
    ASSERT_TRUE(World::Ready(write));
    const auto result = write.get();
    EXPECT_EQ(result.outcome, ActionOutcome::kUnknown);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(result.error->code, "io_output_acceptance_unknown");
    EXPECT_EQ(VendorReturn(*result.error), code);
    world.Next(0b10);
    EXPECT_EQ(world.Read("CO1").source, Source::kDevice);
    EXPECT_EQ(world.io->model().Counters().output_externally_set, 1);
    EXPECT_EQ(world.driver->Calls().size(), 1U);
  }
}

TEST(XArmIoComponent, MissingReadBackAfterTheAnswerIsAnAnomaly) {
  World world;
  world.Enable();
  auto answered = world.Write("CO1", true);
  world.Next(0);
  ASSERT_TRUE(world.Answer(0));
  for (int period = 0; period < 5; ++period) world.Next(0);
  EXPECT_EQ(answered.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  world.Next(0);
  ASSERT_TRUE(World::Ready(answered));
  EXPECT_EQ(answered.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.io->model().Counters().output_externally_set, 1);
}

// OD-554 (2), maintainer 2026-12-13: an unanswered call waits for the SDK's
// answer, however late (the SDK call always returns); the answer decides.
TEST(XArmIoComponent, AnAnswerAfterTheOldExchangeTimeSucceeds) {
  World world;
  world.Enable();
  auto result = world.Write("CO1", true);
  world.Next(0);
  EXPECT_EQ(world.driver->Pending(), 1U);
  for (int period = 0; period < 9; ++period) world.Next(0b10);
  EXPECT_EQ(result.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  EXPECT_EQ(world.driver->Pending(), 1U);
  ASSERT_TRUE(world.Answer(0));
  world.Next(0b10);
  ASSERT_TRUE(World::Ready(result));
  EXPECT_EQ(result.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.io->model().Counters().output_externally_set, 0);
  // Never replayed: one write, one call.
  EXPECT_EQ(world.driver->Calls().size(), 1U);
}

// The report-lag window starts at the answer: a late answer followed by one
// sample still showing the old value is no outside change.
TEST(XArmIoComponent, ALateAnswerThenOneOldSampleIsNoOutsideChange) {
  World world;
  world.Enable();
  auto result = world.Write("DO0", true);
  world.Next(0);
  for (int period = 0; period < 9; ++period) world.Next(0);
  ASSERT_TRUE(world.Answer(0));
  world.Next(0);
  EXPECT_EQ(result.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  world.Next(0x100);
  ASSERT_TRUE(World::Ready(result));
  EXPECT_EQ(result.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.io->model().Counters().output_externally_set, 0);
}

// A stopped stream ends a sent write unknown: whether it applied can't be
// known; the output stays unknown until the stream reports it.
TEST(XArmIoComponent, AStoppedStreamEndsTheWriteUnknown) {
  World world;
  world.Enable();
  auto result = world.Write("CO1", true);
  world.Next(0);
  world.clock.advance(101 * kMs);
  ASSERT_TRUE(World::Ready(result));
  const auto made = result.get();
  EXPECT_EQ(made.outcome, ActionOutcome::kUnknown);
  EXPECT_EQ(made.error->code, "io_output_acceptance_unknown");
  EXPECT_EQ(world.io->State(world.clock.now()).activity, core::ComponentActivity::kUnknown);
  world.Next(0b10);
  EXPECT_EQ(world.io->State(world.clock.now()).activity, core::ComponentActivity::kIdle);
  EXPECT_EQ(world.Read("CO1").source, Source::kDevice);
  EXPECT_EQ(world.io->model().Counters().output_externally_set, 1);
}

// Concurrent writes to one output within one stream period: the last one
// wins, the earlier one is overwritten (`superseded` with reaction
// `record`), and the group's calls go out in group order.
TEST(XArmIoComponent, ConcurrentWritesWithinOnePeriodGroupAndOverwrite) {
  World world;
  world.Enable();
  auto first = world.Write("DO0", true);
  auto second = world.Write("CO1", true);
  auto third = world.Write("CO1", false);
  ASSERT_TRUE(World::Ready(second));
  const auto overwritten = second.get();
  EXPECT_EQ(overwritten.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(overwritten.detail, IoWriteDetail::kSuperseded);
  EXPECT_EQ(world.io->model().Counters().output_overwritten, 1);
  world.Next(0);
  EXPECT_EQ(world.driver->Calls(),
            (std::vector<std::string>{"set_cgpio_digital(8,1)", "set_cgpio_digital(1,0)"}));
  ASSERT_TRUE(world.Answer(0));
  ASSERT_TRUE(world.Answer(0));
  world.Next(0b1'0000'0000);
  ASSERT_TRUE(World::Ready(first));
  ASSERT_TRUE(World::Ready(third));
  EXPECT_EQ(first.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(third.get().outcome, ActionOutcome::kSucceeded);
}

// OD-330 (a): a Stop before the send removes the write; nothing is sent.
// A service that isn't discovered sends nothing either.
TEST(XArmIoComponent, AStopBeforeTheSendAndAMissingServiceSendNothing) {
  World world;
  world.Enable();
  std::stop_source stop;
  auto stopped = world.Write("CO1", true, stop.get_token());
  stop.request_stop();
  ASSERT_TRUE(World::Ready(stopped));
  EXPECT_EQ(stopped.get().error->code, "component_action_interrupted_by_stop");
  world.Next(0);
  EXPECT_TRUE(world.driver->Calls().empty());

  world.driver->send_digital = false;
  auto unsent = world.Write("CO1", true);
  world.Next(0);
  ASSERT_TRUE(World::Ready(unsent));
  EXPECT_EQ(unsent.get().error->code, "io_output_not_submitted");
}

TEST(XArmIoComponent, ControllerOwnedUndeclaredAndDisabledOutputsAreRefusedBeforeSending) {
  World world;
  world.Enable();
  XArmGpioModuleStatus gpio;
  gpio.output_functions[1] = 2; // CO1 reports "in motion"
  world.io->OnGpioModuleStatus(gpio);
  EXPECT_TRUE(world.io->ControllerOwned("CO1"));
  EXPECT_FALSE(world.io->ControllerOwned("DO0"));
  EXPECT_EQ(world.io->SetOutput("CO1", true, {}).error->code, "io_output_controller_owned");
  EXPECT_EQ(world.io->SetOutput("CO5", true, {}).error->code, "io_signal_unknown");
  EXPECT_EQ(world.io->SetOutput("CI0", true, {}).error->code, "io_signal_unknown");
  // Digital outputs only: a number is refused (the output-writer interface).
  EXPECT_EQ(world.io->SetOutput("DO0", 1.0, {}).error->code, "io_signal_type_mismatch");
  // Several outputs can't be one atomic command (OD-432).
  const roboplan_backend::OutputWrite writes[] = {{"DO0", true}};
  EXPECT_EQ(world.io->SetOutputs(writes, {}).error->code,
            "execution_component_command_unsupported");
  ASSERT_EQ(world.io->Run(ComponentAction::kDisable, {}).outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.io->SetOutput("DO0", true, {}).error->code, "io_output_not_submitted");
  EXPECT_TRUE(world.driver->Calls().empty());

  // Tool outputs have no function; only the declared TO0/TO1 are offered.
  World tool(XArmIoBank::kTool);
  tool.Enable();
  tool.io->OnGpioModuleStatus(gpio);
  EXPECT_FALSE(tool.io->ControllerOwned("TO1"));
  EXPECT_EQ(tool.io->SetOutput("TO2", true, {}).error->code, "io_signal_unknown");
  auto written = tool.Write("TO1", true);
  tool.Next(0);
  ASSERT_TRUE(tool.Answer(0));
  tool.Next(0b10);
  ASSERT_TRUE(World::Ready(written));
  EXPECT_EQ(written.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(tool.driver->Calls(), std::vector<std::string>{"set_tgpio_digital(1,1)"});
}

// Review 2026-11-02: right after the owner's driver started, the I/O
// stream may not have arrived yet: Prepare, Recover and Enable wait for its
// first fresh sample within the lifecycle command time, then fail typed.
TEST(XArmIoComponent, PrepareWaitsForAFreshSampleWithinTheLifecycleTime) {
  for (const bool arrives : {true, false}) {
    core::FakeClock clock;
    clock.set(1'000 * kMs);
    auto driver = std::make_shared<FakeDriver>();
    std::shared_ptr<XArmIoComponent> io;
    auto scheduler = std::make_shared<core::ManualScheduler>();
    int pauses = 0;
    io = std::make_shared<XArmIoComponent>(
        XArmIoComponentConfig{"lite6_controller_io",
                              XArmIoBank::kController,
                              {{"CI0", IoSignalDirection::kInput, 0}},
                              XArmIoSettings{},
                              std::chrono::seconds(2),
                              [&] {
                                clock.advance(20 * kMs);
                                if (arrives && ++pauses == 5) {
                                  io->OnIoStates({0, 0, 0, 0, clock.now()});
                                  scheduler->advance_to(clock.now());
                                }
                              },
                              {},
                              {},
                              scheduler},
        driver, [](std::int64_t) { return true; }, clock);
    const auto started = clock.now();
    const auto made = io->Run(ComponentAction::kPrepare, {});
    if (arrives) {
      EXPECT_EQ(made.outcome, ActionOutcome::kSucceeded);
      EXPECT_EQ(pauses, 5);
      EXPECT_EQ(io->State(clock.now()).lifecycle, ComponentLifecycle::kPrepared);
      // OD-499 (51) (c): once it reported, a stale stream is refused at
      // once (no wait).
      clock.advance(101 * kMs);
      const auto stale = io->Run(ComponentAction::kRecover, {});
      EXPECT_EQ(stale.outcome, ActionOutcome::kFailed);
      EXPECT_EQ(stale.error->code, "fault_stream_stale");
      EXPECT_EQ(pauses, 5);
    } else {
      EXPECT_EQ(made.outcome, ActionOutcome::kFailed);
      EXPECT_EQ(made.error->code, "fault_stream_stale");
      EXPECT_GE(clock.now() - started, 2'000 * kMs);
    }
  }
}

TEST(XArmIoComponent, AStaleStreamFaultsTheMemberOnlyWhileItsOwnerIsUsable) {
  World world;
  EXPECT_EQ(world.io->Run(ComponentAction::kPrepare, {}).error->code, "fault_stream_stale");
  world.Enable();
  EXPECT_EQ(world.io->State(world.clock.now()).lifecycle, ComponentLifecycle::kEnabled);
  // Controller errors and the GPIO module's are the owner's faults.
  world.io->OnGpioModuleStatus({6, 33, {}});
  EXPECT_EQ(world.io->State(world.clock.now()).lifecycle, ComponentLifecycle::kEnabled);
  world.clock.advance(101 * kMs);
  auto state = world.io->State(world.clock.now());
  ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kStreamStale);
  EXPECT_EQ(state.fault->since_ns, world.clock.now());
  EXPECT_EQ(state.streams[0].stream_id, "io_states");
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kStale);
  // The owner isn't usable (shut down, rebooting, lost): the core shows the
  // member offline through it.
  world.owner_usable = false;
  state = world.io->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kEnabled);
  EXPECT_FALSE(state.fault != nullptr);
}

// OD-310: the owner's arming (its Recover's clear, the arm's Enable or TCP
// offset re-arm) pauses `xarm_io_states`: no fault meanwhile (the stream
// still shows stale); once it ended without a fresh sample, the fault, with
// its stale time from then.
TEST(XArmIoComponent, TheOwnersArmingPausesTheStreamWithoutAFault) {
  World world;
  world.Enable();
  world.owner_arming = true;
  world.clock.advance(101 * kMs);
  auto state = world.io->State(world.clock.now());
  EXPECT_EQ(state.lifecycle, ComponentLifecycle::kEnabled);
  EXPECT_FALSE(state.fault != nullptr);
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kStale);

  world.clock.advance(2'000 * kMs);
  world.owner_arming = false;
  state = world.io->State(world.clock.now());
  ASSERT_EQ(state.lifecycle, ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kStreamStale);
  EXPECT_EQ(state.fault->since_ns, world.clock.now());

  // A fresh sample after the arming: no fault.
  static_cast<void>(world.Sample(0, 0));
  EXPECT_FALSE(world.io->State(world.clock.now()).fault != nullptr);
}

} // namespace
} // namespace manyforge::xarm_control
