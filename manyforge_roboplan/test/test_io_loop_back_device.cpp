// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

// The loop-back I/O device (Mock and Isaac lanes, OD-490, OD-494 (9)): the
// real device's send period paces the writes on the host scheduler; writes
// within one period go out together, last wins; a write not taken is not
// submitted; a Stop before the send withdraws it; another writer's value is
// read back as an outside change; its anomalies reach the host's record sink
// and counters hand-off.

#include <manyforge_core/types/typed_error.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/io_loop_back_device.hpp>

namespace manyforge::roboplan_backend {
namespace {

using core::ActionOutcome;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kPeriod = 5 * kMs;

/// The host's Mock outputs: one value per name, a gate per name.
struct Outputs final {
  std::mutex mutex;
  std::map<std::string, std::optional<bool>> values;
  std::map<std::string, bool> open;
  std::vector<std::string> writes;

  IoLoopBackOutput Output(const std::string &name) {
    values[name] = std::nullopt;
    open[name] = true;
    return {name,
            [this, name](const bool value) {
              const std::lock_guard lock(mutex);
              if (!open[name]) return false;
              values[name] = value;
              writes.push_back(name + "=" + (value ? "1" : "0"));
              return true;
            },
            [this, name] {
              const std::lock_guard lock(mutex);
              return values[name];
            }};
  }
};

struct World final {
  core::FakeClock clock;
  std::shared_ptr<core::ManualScheduler> scheduler = std::make_shared<core::ManualScheduler>();
  Outputs outputs;
  std::shared_ptr<IoLoopBackDevice> device;

  World() {
    clock.set(1'000 * kMs);
    device = IoLoopBackDevice::Create(
        "station_io", {outputs.Output("clamp"), outputs.Output("vacuum")}, kPeriod, {}, clock,
        scheduler);
  }
  std::future<SetOutputResult> Write(std::vector<std::pair<std::string, bool>> values,
                                     std::stop_token stop = {}) {
    return std::async(std::launch::async, [this, values, stop] {
      IoWriteRequest request;
      for (const auto &[name, value] : values) request.Add(*device->model().Find(name), value);
      return device->model().Write(request, stop);
    });
  }
  /// Waits until `count` outputs wait in the grouping table and their tick
  /// is scheduled (the writer arms it just after entering the table).
  void AwaitWaiting(const std::size_t count) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (device->model().Status(clock.now()).waiting < count ||
           scheduler->pending_count(core::SchedulerPriority::ControllerCommand) == 0U) {
      ASSERT_LT(std::chrono::steady_clock::now(), until);
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  }
  /// One send period passes.
  void Period() {
    clock.advance(kPeriod);
    scheduler->advance_to(clock.now());
  }
};

bool Ready(std::future<SetOutputResult> &result) {
  return result.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
}

TEST(IoLoopBackDevice, DeclaresTheRealDevicesPeriodAndTheReadBack) {
  const auto caps = io_loop_back_capabilities(kPeriod);
  EXPECT_EQ(caps.send_period_ns, kPeriod);
  EXPECT_EQ(caps.evidence, IoAppliedEvidence::kCallAnswers);
  EXPECT_FALSE(caps.command_numbering);
  EXPECT_EQ(caps.stale_after_ns, 0);
}

TEST(IoLoopBackDevice, AWriteGoesOutAtTheNextTickAndIsReadBack) {
  World world;
  auto result = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  // Nothing is written before the send period passes.
  EXPECT_TRUE(world.outputs.writes.empty());
  EXPECT_EQ(world.scheduler->last_priority(), core::SchedulerPriority::ControllerCommand);
  world.Period();
  ASSERT_TRUE(Ready(result));
  EXPECT_EQ(result.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.outputs.writes, std::vector<std::string>{"clamp=1"});
  // Nothing waits: the tick stops (no repeats).
  EXPECT_EQ(world.scheduler->pending_count(core::SchedulerPriority::ControllerCommand), 0U);
}

TEST(IoLoopBackDevice, WritesWithinOnePeriodGoTogetherAndTheLastWins) {
  World world;
  auto first = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  auto second = world.Write({{"clamp", false}});
  ASSERT_TRUE(Ready(first));
  const auto overwritten = first.get();
  EXPECT_EQ(overwritten.outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(overwritten.detail, IoWriteDetail::kSuperseded);
  auto third = world.Write({{"vacuum", true}});
  world.AwaitWaiting(2U);
  world.Period();
  ASSERT_TRUE(Ready(second));
  ASSERT_TRUE(Ready(third));
  EXPECT_EQ(second.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(third.get().outcome, ActionOutcome::kSucceeded);
  // Group order: the order of the latest write to each output.
  EXPECT_EQ(world.outputs.writes, (std::vector<std::string>{"clamp=0", "vacuum=1"}));
  EXPECT_EQ(world.device->model().Counters().output_overwritten, 1);
}

TEST(IoLoopBackDevice, AMultiOutputWriteIsOneCommandWithOneResult) {
  World world;
  auto result = world.Write({{"clamp", true}, {"vacuum", true}});
  world.AwaitWaiting(2U);
  world.Period();
  ASSERT_TRUE(Ready(result));
  EXPECT_EQ(result.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.outputs.writes, (std::vector<std::string>{"clamp=1", "vacuum=1"}));
}

TEST(IoLoopBackDevice, AWriteNotTakenIsNotSubmitted) {
  World world;
  world.outputs.open["clamp"] = false;
  auto result = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  world.Period();
  ASSERT_TRUE(Ready(result));
  const auto made = result.get();
  EXPECT_EQ(made.outcome, ActionOutcome::kFailed);
  EXPECT_EQ(made.error->code, "io_output_not_submitted");
}

TEST(IoLoopBackDevice, AStopBeforeTheSendWithdrawsTheWrite) {
  World world;
  std::stop_source stop;
  auto result = world.Write({{"clamp", true}}, stop.get_token());
  world.AwaitWaiting(1U);
  stop.request_stop();
  ASSERT_TRUE(Ready(result));
  EXPECT_EQ(result.get().error->code, "component_action_interrupted_by_stop");
  world.Period();
  EXPECT_TRUE(world.outputs.writes.empty());
}

TEST(IoLoopBackDevice, AnotherWritersValueIsAnOutsideChange) {
  World world;
  auto result = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  world.Period();
  ASSERT_TRUE(Ready(result));
  // Another alias of the same Mock channel sets vacuum; our next send reads
  // it back.
  world.outputs.values["vacuum"] = true;
  auto next = world.Write({{"clamp", false}});
  world.AwaitWaiting(1U);
  world.Period();
  ASSERT_TRUE(Ready(next));
  EXPECT_EQ(next.get().outcome, ActionOutcome::kSucceeded);
  EXPECT_EQ(world.device->model().Counters().output_externally_set, 1);
}

TEST(IoLoopBackDevice, AfterShutdownTheTickSendsNothing) {
  World world;
  auto result = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  world.device->Shutdown();
  // The writer is not left waiting.
  ASSERT_TRUE(Ready(result));
  world.Period();
  EXPECT_TRUE(world.outputs.writes.empty());
  EXPECT_EQ(result.get().error->code, "io_output_not_submitted");
}

TEST(IoLoopBackDevice, ChecksItsConfiguration) {
  core::FakeClock clock;
  auto scheduler = std::make_shared<core::ManualScheduler>();
  Outputs outputs;
  EXPECT_THROW(IoLoopBackDevice::Create("x", {}, kPeriod, {}, clock, scheduler),
               manyforge::core::ProblemError);
  EXPECT_THROW(IoLoopBackDevice::Create("x", {outputs.Output("a")}, 0, {}, clock, scheduler),
               manyforge::core::ProblemError);
  EXPECT_THROW(IoLoopBackDevice::Create("x", {outputs.Output("a"), outputs.Output("a")}, kPeriod,
                                        {}, clock, scheduler),
               manyforge::core::ProblemError);
}

/// The host's anomaly hand-offs of a loop-back device: what they received.
struct Reported final {
  std::mutex mutex;
  std::vector<std::string> records;
  std::vector<std::string> changed;

  IoAnomalyReporting Reporting() {
    return {[this](const IoAnomalyRecord &record) {
              const std::lock_guard lock(mutex);
              records.push_back(std::string(record.device) + "/" +
                                std::string(to_string(record.anomaly)) + "/" +
                                std::string(record.signal.value_or("")) + "/" +
                                std::to_string(record.count));
            },
            [this](const std::string &component_id) {
              const std::lock_guard lock(mutex);
              changed.push_back(component_id);
            }};
  }
  std::vector<std::string> Records() {
    const std::lock_guard lock(mutex);
    return records;
  }
  std::vector<std::string> Changed() {
    const std::lock_guard lock(mutex);
    return changed;
  }
};

/// Overwrites `clamp` once on `world`'s device: the first write is superseded.
void OverwriteClamp(World &world) {
  auto first = world.Write({{"clamp", true}});
  world.AwaitWaiting(1U);
  auto second = world.Write({{"clamp", false}});
  ASSERT_TRUE(Ready(first));
  EXPECT_EQ(first.get().detail, IoWriteDetail::kSuperseded);
  world.Period();
  ASSERT_TRUE(Ready(second));
  EXPECT_EQ(second.get().outcome, ActionOutcome::kSucceeded);
}

TEST(IoLoopBackDevice, AnAnomalyAnnouncesTheCountersAndEndsAsOneRecordAtShutdown) {
  World world;
  Reported reported;
  world.device = IoLoopBackDevice::Create("station_io", {world.outputs.Output("clamp")}, kPeriod,
                                          {}, world.clock, world.scheduler, {},
                                          reported.Reporting());
  OverwriteClamp(world);
  const auto changed = reported.Changed();
  ASSERT_FALSE(changed.empty());
  for (const auto &component_id : changed) EXPECT_EQ(component_id, "station_io");
  // The record's window (1 s) is still open: nothing is posted yet.
  EXPECT_TRUE(reported.Records().empty());
  world.device->Shutdown();
  EXPECT_EQ(reported.Records(),
            std::vector<std::string>{"station_io/output_overwritten/clamp/1"});
}

TEST(IoLoopBackDevice, DetachingPostsTheOpenRecordOnceAndNothingAfter) {
  World world;
  Reported reported;
  world.device = IoLoopBackDevice::Create("station_io", {world.outputs.Output("clamp")}, kPeriod,
                                          {}, world.clock, world.scheduler, {},
                                          reported.Reporting());
  OverwriteClamp(world);
  world.device->DetachAnomalyRecords();
  EXPECT_EQ(reported.Records().size(), 1U);
  world.device->Shutdown();
  EXPECT_EQ(reported.Records().size(), 1U);
}

} // namespace
} // namespace manyforge::roboplan_backend
