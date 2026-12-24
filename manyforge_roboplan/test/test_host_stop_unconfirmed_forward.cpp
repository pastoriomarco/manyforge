// OD-452: after a Stop that is not confirmed at rest (`stop_unconfirmed`),
// the execution host forwards that robot's next state report even when it is
// unchanged, so an already-idle robot clears the mark (and the latch) on its
// controller's own fresh idle report. The clearing rule is the Kernel's and
// is unchanged: only a report arriving after the failure that says idle; no
// timer, retry or Kernel-side inference.
//
// The host's real component runtime (HostComponentRuntime, its coordinator
// and the Stop listener's forward call) on a real Kernel (the core test
// fixture: fake engines, FakeClock). The robot's adapter reports idle the
// whole time, so without the forward its state never changes and is never
// sent again.

// One unit per executable: the fixture defines the counting operator new.
#include "resource_addressed_kernel_test_fixture.hpp"

#include <manyforge_core/types/typed_error.hpp>

#include "host_component_runtime.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

namespace host = manyforge::roboplan_backend::host_detail;

/// A controller that reports enabled and idle, unchanged.
class IdleRobot final : public IComponentAdapter {
 public:
  ComponentState State(const std::int64_t now_ns) const override {
    ComponentState state;
    state.lifecycle = ComponentLifecycle::kEnabled;
    state.activity = ComponentActivity::kIdle;
    state.observed_at_ns = now_ns;
    return state;
  }
  ActionResult Run(ComponentAction, std::stop_token) override { return ActionResult{}; }
  std::vector<Capability> capabilities() const override { return {}; }
};

/// The host's Stop listener as ros_managed_runtime_host.cpp installs it,
/// counting its forward requests.
struct HostStopListener final : IStopListener {
  host::HostComponentRuntime* runtime{};
  std::atomic<std::size_t> forward_requests{0U};
  void OnStopAccepted(const StopComponentInterrupts& interrupts) noexcept override {
    runtime->InterruptActions(interrupts);
  }
  void OnStopUnconfirmed(const StopComponentInterrupts& components) noexcept override {
    runtime->ForwardNextStates(components);
    forward_requests.fetch_add(1U, std::memory_order_release);
  }
};

/// The participant Stop attempts that ended uncontained, over the resident
/// events (the Stop and the Halts its failures raised). Each ends in its own
/// lane step, whose hand-off calls `OnStopUnconfirmed` once after the lock.
std::size_t FailedStopAttempts(const ResourceAddressedExecutionKernel& kernel) {
  std::size_t failed = 0U;
  for (std::uint64_t id = 1U;; ++id) {
    const auto stop = kernel.read_stop(StopEventId(id));
    if (!stop.ok()) return failed;
    for (const auto& row : stop.value().covered)
      if (row.started && row.done && row.phase == StopPhase::kFailed) ++failed;
  }
}

TEST(HostStopUnconfirmed, AnIdleRobotsUnchangedReportIsForwardedAndClearsTheLatch) {
  FakeClock clock;
  ManualScheduler scheduler;
  FakeParticipantEngine first_engine;
  FakeParticipantEngine second_engine;
  FakeOperationJournal journal;
  const RuntimeParticipantBinding first =
      make_binding("arm", "execution.trajectory.execute", CoordinateKind::kAngular);
  const auto second = coordinated_occurrence(first, "2");
  auto owner = make_claimed_kernel(
      {registration(first, first_engine), registration(second, second_engine)}, clock, scheduler,
      journal, {kTestApplicationStartId, CellId("cell.test"), 8U});
  auto& kernel = *owner;

  std::mutex mutex;
  std::size_t forwarded = 0U;
  host::HostComponentRuntime::Hooks hooks;
  hooks.observe_states = [&](std::vector<ComponentState> states) {
    {
      const std::lock_guard lock(mutex);
      ++forwarded;
    }
    kernel.observe_component_states(std::move(states));
  };
  host::HostComponentRuntime runtime(clock, std::move(hooks));
  HostStopListener listener;
  listener.runtime = &runtime;
  kernel.set_stop_listener(&listener);
  // Uninstalled before the listener and the runtime go, on every exit.
  struct Detach {
    ResourceAddressedExecutionKernel& kernel;
    ~Detach() { kernel.set_stop_listener(nullptr); }
  } detach{kernel};
  const std::string robot(first.value().controllable_component_id.value());
  const std::string other(second.value().controllable_component_id.value());
  static_cast<void>(runtime.SetComponents(
      {{robot, std::make_shared<IdleRobot>()}, {other, std::make_shared<IdleRobot>()}}));
  runtime.Refresh();
  const auto first_forward = [&] {
    const std::lock_guard lock(mutex);
    return forwarded;
  }();
  ASSERT_GE(first_forward, 1U);

  // A motion on the robot, then its Stop ends uncontained (F2).
  const auto operation = kernel.execute(motion_operation("request.od452.motion"));
  ASSERT_TRUE(operation.ok()) << manyforge::core::ErrorJson(operation.error());
  first_engine.next_stop_result = StopResultDTO{false, std::nullopt};
  second_engine.next_stop_result = StopResultDTO{false, std::nullopt};
  const auto state = kernel.get_operation_state(operation.value().operation_id).value();
  static_cast<void>(kernel.stop(
      stop_request("request.od452.stop", operation.value(), state.operation_revision.value())));
  ASSERT_TRUE(wait_until([&] {
    StopControlExecutorTestAccess::WakeAfterClockAdvance(kernel);
    const auto marked = kernel.stop_unconfirmed_components();
    return std::find(marked.begin(), marked.end(), ControllableComponentId(robot)) != marked.end();
  }));

  // The host's ticks: the adapter still reports idle, unchanged. Its next
  // report after the failure is forwarded, and the Kernel clears the mark.
  ASSERT_TRUE(wait_until([&] {
    StopControlExecutorTestAccess::WakeAfterClockAdvance(kernel);
    runtime.Refresh();
    return kernel.stop_unconfirmed_components().empty();
  }));
  {
    const std::lock_guard lock(mutex);
    EXPECT_GT(forwarded, first_forward);
  }
  // Once every participant Stop ended, the latch (armed by the Stop) clears
  // with every component idle and healthy. A failed attempt is counted under
  // the Kernel's lock, its forward request comes after it (the hand-off), so
  // the ticks wait for the request of every failed attempt (the F1 Halts'
  // attempts fail too).
  ASSERT_TRUE(wait_until([&] {
    StopControlExecutorTestAccess::WakeAfterClockAdvance(kernel);
    return StopControlExecutorTestAccess::StoppingCount(kernel) == 0U &&
           listener.forward_requests.load(std::memory_order_acquire) ==
               FailedStopAttempts(kernel);
  }));
  first_engine.next_stop_result = StopResultDTO{true, std::nullopt};
  second_engine.next_stop_result = StopResultDTO{true, std::nullopt};
  runtime.Refresh();
  EXPECT_FALSE(kernel.get_cell_latch().latched);
  // A further unchanged report is not forwarded again (the flag was cleared
  // on the forward).
  const auto settled = [&] {
    const std::lock_guard lock(mutex);
    return forwarded;
  }();
  runtime.Refresh();
  {
    const std::lock_guard lock(mutex);
    EXPECT_EQ(forwarded, settled);
  }
}

}  // namespace
