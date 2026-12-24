#include <gtest/gtest.h>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_occupancy_monitor/occupancy_map_adapter.hpp>

#include "occupancy_test_support.hpp"

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

namespace manyforge::occupancy_monitor {

struct OccupancyMapAdapterTestAccess final {
  static OccupancyMonitor &Monitor(OccupancyMapAdapter &adapter) { return *adapter.monitor_; }
};

namespace {

using test::kMillisecond;
using test::kSecond;

class FakeLink final : public IDepthCameraLink {
 public:
  int subscribed = 0;
  int unsubscribed = 0;
  std::shared_ptr<OccupancyInbox> inbox;
  std::uint64_t binding{};
  void Subscribe(std::shared_ptr<OccupancyInbox> target) override {
    ++subscribed;
    inbox = std::move(target);
    binding = inbox->ReserveBinding();
    inbox->ActivateBinding(binding);
  }
  void Unsubscribe() override {
    ++unsubscribed;
    if (inbox) inbox->Retire();
  }
};

/// Real clocks: the adapter runs its owner thread.
MonitorPorts Ports() {
  MonitorPorts ports;
  const auto now = [] {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  ports.stamp_now_ns = now;
  ports.steady_now_ns = now;
  return ports;
}

OccupancyMapSettings TwoCameras() {
  auto settings = test::Settings();
  auto mock = settings.cameras[0];
  mock.component_id = "mock_cam";
  mock.lane = "mock";
  mock.depth_topic.clear();
  mock.camera_info_topic.clear();
  settings.cameras.push_back(mock);
  return settings;
}

core::ActionResult RunAction(OccupancyMapAdapter &adapter, core::ComponentAction action) {
  return adapter.Run(action, {});
}

std::optional<std::string> Detail(const core::ComponentState &state, const std::string &name) {
  const auto found = std::find_if(state.details.begin(), state.details.end(),
                                  [&](const auto &detail) { return detail.name == name; });
  if (found == state.details.end()) return std::nullopt;
  return found->value;
}

template <typename Predicate>
bool Eventually(Predicate predicate) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

TEST(OccupancyMapAdapter, PrepareSubscribesEnableIntegrates) {
  auto link = std::make_shared<FakeLink>();
  OccupancyMapAdapter adapter(TwoCameras(), link, Ports(), test::kReaders);
  EXPECT_EQ(adapter.State(kSecond).lifecycle, core::ComponentLifecycle::kNotPrepared);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(link->subscribed, 1);
  EXPECT_EQ(adapter.State(kSecond).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  const auto state = adapter.State(kSecond);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_FALSE(state.fault);
  EXPECT_EQ(Detail(state, "masked"), "false");
  EXPECT_TRUE(Detail(state, "revision").has_value());
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kDisable).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.State(kSecond).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kPowerOff).outcome,
            core::ActionOutcome::kFailed);
}

TEST(OccupancyMapAdapter, OneStreamPerCameraStaleUntilTheFirstImage) {
  auto link = std::make_shared<FakeLink>();
  OccupancyMapAdapter adapter(TwoCameras(), link, Ports(), test::kReaders);
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  auto state = adapter.State(10 * kSecond);
  ASSERT_EQ(state.streams.size(), 2U);
  EXPECT_EQ(state.streams[0].stream_id, "cam");
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kStale);
  EXPECT_EQ(state.streams[1].stream_id, "mock_cam");
  EXPECT_EQ(state.streams[1].freshness, core::StreamFreshness::kNone);  // no streams
  auto frame = test::Frame(kSecond, test::Transforms());
  frame.received_ns = 10 * kSecond;
  link->inbox->OfferDepth(link->binding, 0, std::move(frame));
  state = adapter.State(10 * kSecond + kSecond / 2);
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kFresh);
  EXPECT_EQ(adapter.NextStateChangeAt(10 * kSecond + kSecond / 2), 11 * kSecond + 1);
  state = adapter.State(12 * kSecond);
  EXPECT_EQ(state.streams[0].freshness, core::StreamFreshness::kStale);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
}

TEST(OccupancyMapAdapter, IsTheHostsControl) {
  auto link = std::make_shared<FakeLink>();
  auto adapter = std::make_shared<OccupancyMapAdapter>(TwoCameras(), link, Ports(), test::kReaders);
  std::shared_ptr<roboplan_backend::IOccupancyMapControl> control = adapter;
  ASSERT_TRUE(control->Read().snapshot);
  EXPECT_EQ(control->Read().snapshot->collision, nullptr);  // empty
  EXPECT_EQ(control->Empty()->revision, 0U);
  EXPECT_EQ(control->Frame(), "world");
  EXPECT_TRUE(control->MasksSceneObjects());
  EXPECT_EQ(control->CheckMask(test::Mask()).refusal,
            roboplan_backend::OccupancyMaskRefusal::kNone);
  EXPECT_EQ(control->SetMask(0, test::Checked(test::Mask())), roboplan_backend::OccupancyMaskRefusal::kNone);
  EXPECT_EQ(control->Clear(), 1U);
  EXPECT_EQ(control->Clear(), 2U);
  EXPECT_TRUE(Eventually([&] { return control->AppliedClear() == 2U; }));
  control->Install();
  control->AfterCommit();  // the host, after its locks
  EXPECT_EQ(control->Read().incarnation, 1U);
  // Empty at once (the monitor test pins the exact sequence); then the
  // owner's empty revision.
  EXPECT_EQ(control->Read().snapshot->collision, nullptr);
  EXPECT_TRUE(Eventually([&] { return control->Read().snapshot->revision != 0U; }));
  EXPECT_EQ(control->SetMask(0, test::Checked(test::Mask())), roboplan_backend::OccupancyMaskRefusal::kStale);
  // Recover keeps the map and resubscribes.
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  const auto revision = control->Read().snapshot->revision;
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(link->subscribed, 2);
  EXPECT_EQ(control->Read().snapshot->revision, revision);
}

/// A viewer topic that always has a subscriber and counts publications.
class CountingTopic final : public IViewerTopic {
 public:
  std::atomic<int> publications{0};
  bool Subscribed() const override { return true; }
  void Publish(std::span<const std::uint8_t>, std::size_t, std::int64_t) override {
    ++publications;
  }
};

/// A launcher that records its commands; the process stops on request.
struct FakeBridge final {
  struct Process final : roboplan_backend::IComponentProcess {
    std::shared_ptr<std::atomic<int>> stops;
    std::shared_ptr<std::atomic<bool>> gone;
    std::string tail = "bridge: no display";
    /// Runs once, inside the first exited() (a sample held there).
    std::function<void()> on_exited;
    std::shared_ptr<std::atomic<bool>> fail_stop;
    core::Result<void> stop() override {
      ++*stops;
      if (fail_stop && fail_stop->load())
        return core::Result<void>::Err(core::MakeError("component_process_stop_failed"));
      return core::Result<void>::Ok();
    }
    std::optional<std::string> exited() override {
      // The sample is what the process was when exited() was called: a
      // held sample keeps it even if the process exits during the hold.
      const bool exited_now = gone->load();
      if (auto hook = std::exchange(on_exited, nullptr)) hook();
      if (!exited_now) return std::nullopt;
      return "exit status 1";
    }
    core::ExternalText output_tail() const override {
      core::ExternalText tail;
      tail.text = this->tail;
      return tail;
    }
    void watch_exit(std::weak_ptr<const std::function<void()>>) override {}
  };
  std::shared_ptr<std::atomic<int>> starts = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<int>> stops = std::make_shared<std::atomic<int>>(0);
  /// The latest process has exited.
  std::shared_ptr<std::atomic<bool>> gone = std::make_shared<std::atomic<bool>>(false);
  bool refuse = false;
  /// The next process's output tail and first-exited() hook.
  std::string tail = "bridge: no display";
  std::function<void()> on_exited;
  std::shared_ptr<std::atomic<bool>> fail_stop = std::make_shared<std::atomic<bool>>(false);
  ViewerBridge Bridge() {
    ViewerBridge bridge;
    bridge.command = {"manyforge_ros_bringup", "pointcloud_source.launch.py", {"mode:=voxels"}};
    bridge.start_process = [this](const roboplan_backend::ComponentProcessCommand &command)
        -> std::unique_ptr<roboplan_backend::IComponentProcess> {
      EXPECT_EQ(command.arguments.front(), "mode:=voxels");
      if (refuse) throw std::runtime_error("no launcher");
      ++*starts;
      gone = std::make_shared<std::atomic<bool>>(false);
      auto process = std::make_unique<Process>();
      process->stops = stops;
      process->gone = gone;
      process->tail = tail;
      process->fail_stop = fail_stop;
      process->on_exited = std::exchange(on_exited, nullptr);
      return process;
    };
    return bridge;
  }
};

// The planner's bound for this map's offers is its capacity's serialized
// size: the header, the frame and two bytes per node of the box (or of
// max_nodes when smaller), whatever the reader budget.
TEST(OccupancyMapAdapter, BoundsThePlannersOffersByTheMapsCapacity) {
  const auto settings = TwoCameras();
  auto adapter = std::make_shared<OccupancyMapAdapter>(settings, std::make_shared<FakeLink>(),
                                                       Ports(), test::kReaders);
  const auto capacity = occupancy_map::CapacityOf(MapConfig(settings, 0U));
  ASSERT_TRUE(capacity);
  EXPECT_EQ(capacity->serialized_bytes,
            occupancy_map::SerializedBound(settings.frame.size(), capacity->nodes));
  EXPECT_EQ(capacity->serialized_bytes, 33U + settings.frame.size() + 2U * capacity->nodes);
  EXPECT_EQ(adapter->MaxSerializedBytes(), capacity->serialized_bytes);
}

TEST(OccupancyMapAdapter, TheViewerPublishesOnlyWhileItsMapIsInstalled) {
  auto live_topic = std::make_shared<CountingTopic>();
  OccupancyMapAdapter live(TwoCameras(), std::make_shared<FakeLink>(), Ports(), test::kReaders, live_topic);
  live.Install();
  ASSERT_TRUE(Eventually([&] { return live_topic->publications.load() >= 1; }));
  {
    // A same-cell replacement built while the map is viewed, whose Load
    // fails: it never publishes, and the live map's viewer goes on.
    auto failed_topic = std::make_shared<CountingTopic>();
    OccupancyMapAdapter failed(TwoCameras(), std::make_shared<FakeLink>(), Ports(), test::kReaders,
                               failed_topic);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(failed_topic->publications.load(), 0);
  }
  const auto publications = live_topic->publications.load();
  EXPECT_TRUE(Eventually([&] { return live_topic->publications.load() > publications; }));
  // Another map installed: this one's viewer stops for good (within one
  // period: a pass already past its check may still publish once).
  live.Retire();
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  const auto retired = live_topic->publications.load();
  live.Install();  // a retired map's viewer is never reopened
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_EQ(live_topic->publications.load(), retired);
}

TEST(OccupancyMapAdapter, PrepareStartsTheViewerBridgeAndTheHostRetiresIt) {
  FakeBridge bridge;
  OccupancyMapAdapter adapter(TwoCameras(), std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  EXPECT_FALSE(Detail(adapter.State(kSecond), "viewer_bridge").has_value());
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(bridge.starts->load(), 1);
  EXPECT_EQ(Detail(adapter.State(kSecond), "viewer_bridge"), "running");
  // Recover replaces it: the old one is stopped first.
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(bridge.starts->load(), 2);
  EXPECT_EQ(bridge.stops->load(), 1);
  ASSERT_TRUE(adapter.RetireProcess().ok());
  EXPECT_EQ(bridge.stops->load(), 2);
  EXPECT_FALSE(Detail(adapter.State(kSecond), "viewer_bridge").has_value());
}

TEST(OccupancyMapAdapter, ARefusedViewerBridgeIsADetailNotAFailure) {
  FakeBridge bridge;
  bridge.refuse = true;
  OccupancyMapAdapter adapter(TwoCameras(), std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  const auto state = adapter.State(kSecond);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_FALSE(state.fault);
  EXPECT_EQ(Detail(state, "viewer_bridge"), "start_failed");
}

TEST(OccupancyMapAdapter, ReportOnlyKeepsAnExitedBridgeADetail) {
  // viewer_failure: report_only (the default).
  FakeBridge bridge;
  OccupancyMapAdapter adapter(TwoCameras(), std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  bridge.gone->store(true);
  const auto state = adapter.State(kSecond);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_FALSE(state.fault);
  EXPECT_EQ(Detail(state, "viewer_bridge"), "exited");
}

TEST(OccupancyMapAdapter, ComponentFaultMakesAFailedBridgeTheComponentsFault) {
  auto settings = TwoCameras();
  settings.viewer_failure = ViewerFailure::kComponentFault;
  FakeBridge bridge;
  OccupancyMapAdapter adapter(settings, std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(adapter.State(kSecond).fault);
  bridge.gone->store(true);
  const auto state = adapter.State(2 * kSecond);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessExited);
  EXPECT_TRUE(state.fault->clearable);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_EQ(state.fault->since_ns, 2 * kSecond);
  // The onset is latched: a later State keeps it (and the same fault).
  const auto later = adapter.State(5 * kSecond);
  ASSERT_TRUE(later.fault);
  EXPECT_EQ(later.fault->since_ns, 2 * kSecond);
  EXPECT_EQ(later.fault, state.fault);
  ASSERT_TRUE(state.fault->external_text);
  EXPECT_EQ(state.fault->external_text->text, "bridge: no display");
  EXPECT_EQ(Detail(state, "viewer_bridge"), "exited");
  // Recover restarts the bridge: the fault clears.
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(adapter.State(3 * kSecond).fault);
  EXPECT_EQ(Detail(adapter.State(3 * kSecond), "viewer_bridge"), "running");
  // The new bridge's exit is a new fault with its own onset.
  bridge.gone->store(true);
  const auto again = adapter.State(6 * kSecond);
  ASSERT_TRUE(again.fault);
  EXPECT_EQ(again.fault->since_ns, 6 * kSecond);
  // A failed stop is the other bridge fault.
  const auto stop_failed = ViewerBridgeFault(ViewerBridgeStatus::kStopFailed, {}, kSecond);
  ASSERT_TRUE(stop_failed);
  EXPECT_EQ(stop_failed->code, core::FaultCode::kProcessStopFailed);
  EXPECT_EQ(stop_failed->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_FALSE(ViewerBridgeFault(ViewerBridgeStatus::kRunning, {}, kSecond));
  EXPECT_FALSE(ViewerBridgeFault(ViewerBridgeStatus::kStartFailed, {}, kSecond));
}

TEST(OccupancyMapAdapter, AnObsoleteBridgeSampleNeverTakesTheNewBridgesLatch) {
  // A State samples bridge X's exit outside the lock; Recover replaces X by
  // Y meanwhile and Y exits at once. X's sample answers for X only; Y's
  // exit gets its own onset and tail.
  auto settings = TwoCameras();
  settings.viewer_failure = ViewerFailure::kComponentFault;
  FakeBridge bridge;
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  bridge.tail = "old bridge";
  bridge.on_exited = [&entered, released] {
    entered.set_value();
    released.wait();
  };
  OccupancyMapAdapter adapter(settings, std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  bridge.gone->store(true);  // X exited
  auto held = std::async(std::launch::async, [&] { return adapter.State(2 * kSecond); });
  entered.get_future().wait();  // the sample is inside X's exited()
  bridge.tail = "new bridge";
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  bridge.gone->store(true);  // Y exits at once
  release.set_value();
  const auto old = held.get();
  ASSERT_TRUE(old.fault);
  EXPECT_EQ(old.fault->since_ns, 2 * kSecond);
  ASSERT_TRUE(old.fault->external_text);
  EXPECT_EQ(old.fault->external_text->text, "old bridge");
  const auto current = adapter.State(3 * kSecond);
  ASSERT_TRUE(current.fault);
  EXPECT_NE(current.fault, old.fault);
  EXPECT_EQ(current.fault->since_ns, 3 * kSecond);
  ASSERT_TRUE(current.fault->external_text);
  EXPECT_EQ(current.fault->external_text->text, "new bridge");
  EXPECT_EQ(adapter.State(4 * kSecond).fault, current.fault);  // latched
}

/// A bridge in `component_fault` mode whose first exited() is held until
/// `Release` (a State sampling outside the lock).
struct HeldSample final {
  FakeBridge bridge;
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  std::unique_ptr<OccupancyMapAdapter> adapter;
  std::future<core::ComponentState> held;
  HeldSample() {
    auto settings = TwoCameras();
    settings.viewer_failure = ViewerFailure::kComponentFault;
    bridge.on_exited = [this, released = released] {
      entered.set_value();
      released.wait();
    };
    adapter = std::make_unique<OccupancyMapAdapter>(settings, std::make_shared<FakeLink>(), Ports(),
                                                    test::kReaders,
                                                    std::make_shared<CountingTopic>(),
                                                    bridge.Bridge());
    EXPECT_EQ(RunAction(*adapter, core::ComponentAction::kPrepare).outcome,
              core::ActionOutcome::kSucceeded);
  }
  ~HeldSample() {
    // A failed assertion before Release must not leave the sample held.
    if (held.valid()) {
      release.set_value();
      held.wait();
    }
  }
  void Hold(std::int64_t now_ns) {
    held = std::async(std::launch::async, [this, now_ns] { return adapter->State(now_ns); });
    entered.get_future().wait();
  }
  core::ComponentState Release() {
    release.set_value();
    return held.get();
  }
};

TEST(OccupancyMapAdapter, ALateRunningSampleKeepsTheLatchedExit) {
  HeldSample rig;
  rig.Hold(kSecond);  // samples X running
  rig.bridge.gone->store(true);
  const auto exited = rig.adapter->State(2 * kSecond);
  ASSERT_TRUE(exited.fault);
  EXPECT_EQ(exited.fault->since_ns, 2 * kSecond);
  EXPECT_FALSE(rig.Release().fault);  // the late Running: no fault, latch kept
  EXPECT_EQ(rig.adapter->State(3 * kSecond).fault, exited.fault);
}

TEST(OccupancyMapAdapter, AnExitSampledBeforeAFailedStopNeverOverwritesIt) {
  HeldSample rig;
  rig.bridge.gone->store(true);
  rig.Hold(kSecond);  // samples X exited
  rig.bridge.fail_stop->store(true);
  EXPECT_EQ(RunAction(*rig.adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kFailed);  // X's stop failed: X stays
  const auto stop_failed = rig.adapter->State(2 * kSecond);
  ASSERT_TRUE(stop_failed.fault);
  EXPECT_EQ(stop_failed.fault->code, core::FaultCode::kProcessStopFailed);
  const auto late = rig.Release();
  ASSERT_TRUE(late.fault);
  EXPECT_EQ(late.fault->code, core::FaultCode::kProcessExited);  // answers for itself
  const auto after = rig.adapter->State(3 * kSecond);
  EXPECT_EQ(after.fault, stop_failed.fault);
  EXPECT_EQ(after.fault->since_ns, 2 * kSecond);
}

TEST(OccupancyMapAdapter, ComponentFaultFailsPrepareOnABridgeThatDoesNotStart) {
  auto settings = TwoCameras();
  settings.viewer_failure = ViewerFailure::kComponentFault;
  FakeBridge bridge;
  bridge.refuse = true;
  OccupancyMapAdapter adapter(settings, std::make_shared<FakeLink>(), Ports(), test::kReaders,
                              std::make_shared<CountingTopic>(), bridge.Bridge());
  const auto result = RunAction(adapter, core::ComponentAction::kPrepare);
  EXPECT_EQ(result.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "component_process_start_failed");
  ASSERT_TRUE(result.error->external_text);
  EXPECT_EQ(result.error->external_text->text, "no launcher");
  EXPECT_EQ(adapter.State(kSecond).lifecycle, core::ComponentLifecycle::kNotPrepared);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kFailed);
}

TEST(OccupancyMapAdapter, AnEndedOwnerIsATypedFaultWithOneOnsetClearedByRecover) {
  MonitorStatus status;
  status.cameras.resize(1);
  status.wake_error = EINVAL;
  status.wake_failed_at_ns = 7 * kSecond;
  OwnerFaultLatch latch;
  const auto first =
      OccupancyMapState(test::Settings(), true, status, std::nullopt, {}, latch.Get(status), 9 * kSecond);
  // A later State (another observation time, a later status) keeps the onset.
  status.wake_failed_at_ns = 8 * kSecond;
  const auto second =
      OccupancyMapState(test::Settings(), true, status, std::nullopt, {}, latch.Get(status), 12 * kSecond);
  ASSERT_TRUE(first.fault);
  ASSERT_TRUE(second.fault);
  EXPECT_EQ(first.fault->since_ns, 7 * kSecond);
  EXPECT_EQ(second.fault->since_ns, first.fault->since_ns);
  EXPECT_EQ(second.fault, first.fault);  // the same latched fault
  const auto &state = second;
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kComponentOwnerFailed);
  EXPECT_EQ(state.fault->reason, core::ErrorReason::occupancy_owner_wait_failed);
  EXPECT_TRUE(state.fault->clearable);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  // The restarted owner's own failure is a new fault with its own onset.
  status.owner_restarts = 1;
  status.wake_failed_at_ns = 20 * kSecond;
  const auto again = latch.Get(status);
  ASSERT_TRUE(again);
  EXPECT_NE(again, first.fault);
  EXPECT_EQ(again->since_ns, 20 * kSecond);
  status.wake_error = 0;
  EXPECT_FALSE(latch.Get(status));
}

std::int64_t SteadyNow() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

TEST(OccupancyMapAdapter, RecoverOfAFailedIntegratingOwnerIntegratesNothingUntilEnable) {
  // SX r14: integration is switched off before the new owner starts, so an
  // image of the old subscriptions (queued while no owner ran) or of the
  // new ones is never integrated before Enable.
  auto link = std::make_shared<FakeLink>();
  auto adapter = std::make_shared<OccupancyMapAdapter>(test::Settings(), link, Ports(), test::kReaders);
  std::shared_ptr<roboplan_backend::IOccupancyMapControl> control = adapter;
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  auto &monitor = OccupancyMapAdapterTestAccess::Monitor(*adapter);
  OccupancyMonitorTestAccess::FailOwner(monitor, EINVAL, 7 * kSecond);
  ASSERT_TRUE(monitor.Status().integrating);  // a failed enabled owner
  const auto offer = [&] {
    link->inbox->OfferCameraInfo(link->binding, 0, test::Info());
    link->inbox->OfferDepth(link->binding, 0, test::Frame(SteadyNow(), test::Transforms()));
  };
  offer();  // queued on the old subscriptions while no owner runs
  const auto old_binding = link->binding;
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(monitor.Status().integrating);
  ASSERT_EQ(control->SetMask(control->Incarnation(), test::Checked(test::Mask())),
            roboplan_backend::OccupancyMaskRefusal::kNone);
  control->AfterCommit();
  // The old subscriptions are retired: refused at once.
  EXPECT_FALSE(link->inbox
                   ->OfferDepth(old_binding, 0, test::Frame(SteadyNow(), test::Transforms()))
                   .accepted);
  // The new ones, before Enable: accepted for freshness but never handed
  // to the owner (no slot, no wake), so nothing can integrate.
  link->inbox->OfferCameraInfo(link->binding, 0, test::Info());
  const auto armed = monitor.WakeSequence();
  EXPECT_TRUE(
      link->inbox->OfferDepth(link->binding, 0, test::Frame(SteadyNow(), test::Transforms()))
          .accepted);
  EXPECT_EQ(monitor.WakeSequence(), armed);
  EXPECT_EQ(monitor.Status().cameras[0].integrated, 0U);
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(Eventually([&] {
    offer();
    return monitor.Status().cameras[0].integrated != 0U;
  }));
}

TEST(OccupancyMapAdapter, RecoverRebuildsAFailedOwnerWithAnEmptyMap) {
  // OD-649 D7, D8: the owner fails (the component's fault); Recover starts
  // a new owner with an empty map in the same incarnation and asks for the
  // mask again; nothing was handed to the ended owner meanwhile.
  auto link = std::make_shared<FakeLink>();
  auto adapter = std::make_shared<OccupancyMapAdapter>(TwoCameras(), link, Ports(), test::kReaders);
  std::shared_ptr<roboplan_backend::IOccupancyMapControl> control = adapter;
  std::atomic<int> requests{0};
  control->SetMaskRequest([&] { ++requests; });
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_EQ(control->Clear(), 1U);
  ASSERT_TRUE(Eventually([&] { return control->AppliedClear() == 1U; }));
  const auto before = control->Read();
  const auto incarnation = before.incarnation;
  const auto revision = before.snapshot->revision;
  OccupancyMonitorTestAccess::FailOwner(OccupancyMapAdapterTestAccess::Monitor(*adapter), EINVAL,
                                        7 * kSecond);
  auto state = adapter->State(8 * kSecond);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kComponentOwnerFailed);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  // A Clear meanwhile waits for the new owner.
  EXPECT_EQ(control->Clear(), 2U);
  EXPECT_EQ(control->AppliedClear(), 1U);
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(link->subscribed, 2);
  ASSERT_TRUE(Eventually([&] { return control->AppliedClear() == 3U && requests.load() == 1; }));
  state = adapter->State(9 * kSecond);
  EXPECT_FALSE(state.fault);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(Detail(state, "owner_restarts"), "1");
  EXPECT_EQ(Detail(state, "masked"), "false");
  const auto after = control->Read();
  EXPECT_EQ(after.incarnation, incarnation);
  EXPECT_GT(after.snapshot->revision, revision);
  EXPECT_EQ(after.snapshot->collision, nullptr);
  // The reissued mask is taken for the same incarnation.
  EXPECT_EQ(control->SetMask(incarnation, test::Checked(test::Mask())),
            roboplan_backend::OccupancyMaskRefusal::kNone);
  control->AfterCommit();
  EXPECT_TRUE(Eventually([&] { return Detail(adapter->State(kSecond), "masked") == "true"; }));
  EXPECT_EQ(RunAction(*adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  // A second Recover while the owner runs keeps the map.
  const auto kept = control->Read().snapshot->revision;
  ASSERT_EQ(RunAction(*adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(control->Read().snapshot->revision, kept);
  EXPECT_EQ(Detail(adapter->State(kSecond), "owner_restarts"), "1");
}

TEST(OccupancyMapAdapter, ReportsTheLastMaskRefusal) {
  MonitorStatus status;
  status.cameras.resize(1);
  status.mask_refusals = 2;
  status.last_mask_refusal = roboplan_backend::OccupancyMaskRefusal::kIncomplete;
  const auto state = OccupancyMapState(test::Settings(), true, status, std::nullopt, {}, nullptr, kSecond);
  EXPECT_EQ(Detail(state, "mask_refusals"), "2");
  EXPECT_EQ(Detail(state, "last_mask_refusal"), "incomplete");
}

TEST(OccupancyMapAdapter, ReportsTheMissFractionOfEachLookupStage) {
  OccupancyMapSettings settings = test::Settings();
  MonitorStatus status;
  status.integrating = true;
  status.cameras.resize(1);
  status.cameras[0].pose_attempts = 10;
  status.cameras[0].pose_misses = 1;
  status.cameras[0].motion_attempts = 9;
  const auto state = OccupancyMapState(settings, true, status, std::nullopt, {}, nullptr, kSecond);
  EXPECT_EQ(Detail(state, "cam.pose_miss_percent"), std::to_string(10.0));
  EXPECT_EQ(Detail(state, "cam.motion_pose_miss_percent"), std::to_string(0.0));
  EXPECT_FALSE(Detail(state, "cam.mask_miss_percent").has_value());
}

TEST(OccupancyMapAdapter, ARefusedConfigurationIsATypedProblem) {
  auto settings = test::Settings();
  settings.max_m = {2000.0, 2.0, 2.0};  // beyond the core's key range
  try {
    OccupancyMapAdapter adapter(settings, std::make_shared<FakeLink>(), Ports(), test::kReaders);
    ADD_FAILURE() << "accepted";
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "map");
  }
}

TEST(OccupancyMapAdapter, TeardownRetiresTheCamerasAndJoinsTheOwner) {
  auto link = std::make_shared<FakeLink>();
  std::shared_ptr<OccupancyInbox> inbox;
  {
    OccupancyMapAdapter adapter(TwoCameras(), link, Ports(), test::kReaders);
    ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
              core::ActionOutcome::kSucceeded);
    inbox = link->inbox;
  }
  EXPECT_EQ(link->unsubscribed, 1);
  // A callback still past its gate holds only the inbox: it is refused.
  EXPECT_FALSE(
      inbox->OfferDepth(link->binding, 0, test::Frame(kSecond, test::Transforms())).accepted);
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
