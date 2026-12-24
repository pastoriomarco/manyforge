// The execution host's output lane: `set_io_output` on a deferred lane of its
// own, served by the real command surface over its ordinary socket. Also the
// speed-scaling lane: a speed change never waits behind the composition lock
// (OD-414). The sockets carry typed ExecutionCommand / ExecutionReply frames
// (OD-470 (b), (s)): each request is its frame, built from its JSON through
// the schema's view, and each answer is read back as the verified reply's
// JSON view.
#include "execution_command_frames.hpp"
#include "execution_host_commands.hpp"
#include "execution_host_config.hpp"
#include "execution_host_socket_client.hpp"
#include "execution_host_surface.hpp"
#include "host_component_runtime.hpp"
#include "ros_host_composition.hpp"
#include "urgent_link_client.hpp"

#include <gtest/gtest.h>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/testing/request_key_fixture.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using namespace socket_test;

/// An I/O component whose writes block until the test releases them, in
/// order; it records the signal of every write that reached it.
class HeldOutputAdapter final : public core::IComponentAdapter,
                                public IIoOutputWriter {
public:
  [[nodiscard]] core::ComponentState State(std::int64_t) const override {
    core::ComponentState state;
    state.component_id = "plc";
    state.lifecycle = core::ComponentLifecycle::kEnabled;
    state.activity = core::ComponentActivity::kIdle;
    return state;
  }
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action,
                                       std::stop_token) override {
    core::ActionResult result;
    result.action = action;
    result.outcome = core::ActionOutcome::kSucceeded;
    return result;
  }
  [[nodiscard]] std::vector<core::Capability> capabilities() const override {
    return {core::Capability::kIoManualWrite};
  }
  [[nodiscard]] SetOutputResult SetOutput(std::string_view signal_name,
                                          std::variant<bool, double>,
                                          std::stop_token, const IoWriteOptions &options) override {
    std::unique_lock lock(mutex_);
    const auto index = started_.size();
    started_.emplace_back(signal_name);
    options_.push_back(options);
    changed_.notify_all();
    changed_.wait(lock, [&] { return released_ > index; });
    return {core::ActionOutcome::kSucceeded, std::nullopt, detail_};
  }
  /// OD-432: one start for the whole multi-output write ("DO0+DO1").
  [[nodiscard]] SetOutputResult SetOutputs(std::span<const OutputWrite> writes,
                                           std::stop_token stop, const IoWriteOptions &options) override {
    std::string names;
    for (const auto &write : writes) names += (names.empty() ? "" : "+") + write.signal_name;
    return SetOutput(names, true, stop, options);
  }
  /// Waits until `count` writes reached the device.
  [[nodiscard]] bool WaitStarted(std::size_t count) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kTestBound,
                             [&] { return started_.size() >= count; });
  }
  void ReleaseAll() {
    {
      std::lock_guard lock(mutex_);
      released_ = static_cast<std::size_t>(-1);
    }
    changed_.notify_all();
  }
  [[nodiscard]] std::vector<std::string> Started() const {
    std::lock_guard lock(mutex_);
    return started_;
  }
  /// The detail every later write ends with.
  void SetDetail(const IoWriteDetail detail) {
    std::lock_guard lock(mutex_);
    detail_ = detail;
  }
  /// The options of every write that reached the device, in order.
  [[nodiscard]] std::vector<IoWriteOptions> Options() const {
    std::lock_guard lock(mutex_);
    return options_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::string> started_;
  std::vector<IoWriteOptions> options_;
  IoWriteDetail detail_{IoWriteDetail::kNone};
  std::size_t released_{};
};

// An ordinary request the ordinary thread answers itself.
std::string ResetRuleActivation() {
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"command", Value("reset_rule_activation")}}));
}

std::string SetRuntimeScale(const double scale) {
  return content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value(std::string(kCommandApiVersion))},
      {"attribution", Value(Value::Object{{"assurance", Value("unverified")},
                                          {"principal_id", Value(nullptr)},
                                          {"transport", Value("http")}})},
      {"command", Value("set_runtime_scale_control")},
      {"request",
       Value(Value::Object{
           {"expected_control_generation", Value(0.0)},
           {"request_context",
            Value(Value::Object{{"request_key", Value("c0000000000000000000000000000b01")},
                                {"source_label", Value("test")}})},
           {"scale", Value(scale)},
           {"selector", Value(Value::Object{{"command_target_id", Value("arm")},
                                            {"component_id", Value("robot")},
                                            {"program_binding_id", Value("binding")}})}})}}));
}

class ExecutionHostIoOutputLaneTest : public ::testing::Test {
protected:
  void SetUp() override {
    static std::atomic<unsigned> next{0U};
    // POSIX socket paths are bounded: keep the run root short.
    root_ = std::filesystem::temp_directory_path() /
            ("mf-io-lane-" + std::to_string(::getpid()) + "-" +
             std::to_string(next.fetch_add(1U)));
    std::filesystem::create_directory(root_);
    const auto graph = core::GraphRevision("graph.io-output-lane");
    core::ResourceAddressedExecutionKernelConfig config{
        core::kTestApplicationStartId, core::CellId("cell.io-output-lane"), 32U, {},
        nullptr, graph};
    config.empty_runtime_retained_bundle_id =
        core::RetainedBundleId("bundle.io-output-lane");
    config.empty_runtime_graph_revision = graph;
    cell_ = std::make_unique<RetainedCellRuntime>(RetainedCellRuntimeInput{
        .clock = std::make_shared<WallClock>(),
        .scheduler = std::make_shared<SimpleScheduler>(),
        .operation_journal_path = root_ / "journal.sqlite",
        .participant_registrations = {},
        .kernel_config = std::move(config)});
    access_.addressed_kernel.store(&cell_->addressed_kernel(),
                                   std::memory_order_release);
    // The cell's component runtime, as the host installs it once; the test
    // feeds component states to the Kernel itself.
    access_.component_runtime =
        std::make_shared<HostComponentRuntime>(clock_, HostComponentRuntime::Hooks{});
    auto removed = access_.component_runtime->SetComponents(
        {core::CoordinatedComponent{"plc", adapter_}});
    ASSERT_TRUE(removed.empty());
    control_ = std::make_unique<ManagedExecutionSurfaceControl>(
        root_, &access_, &admission_, core::kTestApplicationStartId, &request_keys_);
    // OD-541: Headless's urgent link; the surface owns the host's end.
    int pair[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    urgent_headless_ = FileDescriptor(pair[0]);
    control_->urgent_links.headless = pair[1];
    surface_ = std::jthread([this](std::stop_token stop_token) {
      RunManagedExecutionCommandSurface(*control_, stop_token);
    });
    std::unique_lock lock(control_->state_mutex);
    ASSERT_TRUE(control_->state_changed.wait_for(lock, kTestBound, [&] {
      return control_->ready || control_->failure != nullptr;
    }));
    ASSERT_TRUE(control_->ready);
  }
  void TearDown() override {
    adapter_->ReleaseAll();
    if (surface_.joinable()) {
      surface_.request_stop();
      surface_.join();
    }
    access_.detach_addressed_owner();
    access_.component_runtime.reset();
    cell_.reset();
    std::error_code ignored;
    std::filesystem::remove_all(root_, ignored);
  }

  std::filesystem::path root_;
  WallClock clock_;
  std::unique_ptr<RetainedCellRuntime> cell_;
  std::shared_ptr<HeldOutputAdapter> adapter_ = std::make_shared<HeldOutputAdapter>();
  ExecutionCompositionAccess access_;
  component_manager::detail::ManagerLivenessCommandAdmission admission_;
  RequestKeyMinter request_keys_;
  std::unique_ptr<ManagedExecutionSurfaceControl> control_;
  FileDescriptor urgent_headless_;
  std::jthread surface_;
};

TEST_F(ExecutionHostIoOutputLaneTest, AHeldWriteDoesNotHoldUpOtherOrdinaryRequests) {
  Client held(root_, SetOutput("DO0"));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  // The ordinary thread accepts and answers the next request meanwhile.
  Client other(root_, ResetRuleActivation());
  EXPECT_FALSE(other.Answer().empty());
  adapter_->ReleaseAll();
  EXPECT_TRUE(Succeeded(held.Answer()));
}

TEST_F(ExecutionHostIoOutputLaneTest, AProgramWritesRetriesAndReactionsReachTheDevice) {
  // A write with none carries the defaults: no retry, the device's reactions.
  Client plain(root_, SetOutput("DO0"));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  adapter_->ReleaseAll();
  EXPECT_TRUE(Succeeded(plain.Answer()));
  Client with(root_, SetOutputWithOptions(
                         "DO1", 3.0,
                         Value(Value::Object{{"output_overwritten", Value("fail_node")},
                                             {"wrong_io_seq_number", Value("alarm")}})));
  EXPECT_TRUE(Succeeded(with.Answer()));
  const auto options = adapter_->Options();
  ASSERT_EQ(options.size(), 2U);
  EXPECT_EQ(options[0].automatic_retries, 0U);
  EXPECT_EQ(options[0].reactions, IoAnomalyOverrides{});
  EXPECT_EQ(options[1].automatic_retries, 3U);
  EXPECT_EQ(options[1].reactions.output_overwritten, IoAnomalyReaction::kFailNode);
  EXPECT_EQ(options[1].reactions.wrong_io_seq_number, IoAnomalyReaction::kAlarm);
  // An anomaly the node leaves out stays unset: the device's setting applies.
  EXPECT_FALSE(options[1].reactions.output_externally_set.has_value());
}

TEST_F(ExecutionHostIoOutputLaneTest, ASucceededWritesDetailReachesTheAnswer) {
  adapter_->ReleaseAll();
  Client plain(root_, SetOutput("DO0"));
  const auto none = plain.Answer();
  EXPECT_TRUE(Succeeded(none));
  EXPECT_EQ(none.find("\"details\""), std::string::npos);
  adapter_->SetDetail(IoWriteDetail::kSuperseded);
  Client replaced(root_, SetOutput("DO1"));
  const auto superseded = replaced.Answer();
  EXPECT_TRUE(Succeeded(superseded));
  EXPECT_NE(superseded.find("\"details\":[\"superseded\"]"), std::string::npos);
  adapter_->SetDetail(IoWriteDetail::kEffectNotObserved);
  Client sent(root_, SetOutput("DO2"));
  EXPECT_NE(sent.Answer().find("\"details\":[\"effect_not_observed\"]"), std::string::npos);
  adapter_->SetDetail(IoWriteDetail::kSuperseded | IoWriteDetail::kEffectNotObserved);
  Client mixed(root_, SetOutputs({"plc/DO0", "plc/DO1"}));
  const auto both = mixed.Answer();
  EXPECT_TRUE(Succeeded(both));
  EXPECT_NE(both.find("\"details\":[\"superseded\",\"effect_not_observed\"]"), std::string::npos);
}

TEST_F(ExecutionHostIoOutputLaneTest, MoreThanTenRetriesAreRefusedBeforeTheDevice) {
  Client refused(root_, SetOutputWithOptions("DO0", 11.0, Value(Value::Object{})));
  EXPECT_NE(refused.Answer().find("\"ok\":false"), std::string::npos);
  EXPECT_TRUE(adapter_->Started().empty());
}

TEST_F(ExecutionHostIoOutputLaneTest, WritesReachTheDeviceInArrivalOrder) {
  Client first(root_, SetOutput("DO0"));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  Client second(root_, SetOutput("DO1"));
  Client third(root_, SetOutput("DO2"));
  // Answered after the ordinary thread took both writes (one accept order).
  Client marker(root_, ResetRuleActivation());
  ASSERT_FALSE(marker.Answer().empty());
  // Queued writes are not sent while one is in flight.
  EXPECT_EQ(adapter_->Started(), (std::vector<std::string>{"DO0"}));
  adapter_->ReleaseAll();
  EXPECT_TRUE(Succeeded(first.Answer()));
  EXPECT_TRUE(Succeeded(second.Answer()));
  EXPECT_TRUE(Succeeded(third.Answer()));
  EXPECT_EQ(adapter_->Started(), (std::vector<std::string>{"DO0", "DO1", "DO2"}));
}

// OD-432: a multi-output write reaches the device as one write, on the same lane.
TEST_F(ExecutionHostIoOutputLaneTest, AMultiOutputWriteReachesTheDeviceAsOneWrite) {
  Client first(root_, SetOutputs({"plc/DO0", "plc/DO1"}));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  adapter_->ReleaseAll();
  EXPECT_TRUE(Succeeded(first.Answer()));
  EXPECT_EQ(adapter_->Started(), (std::vector<std::string>{"DO0+DO1"}));
}

TEST_F(ExecutionHostIoOutputLaneTest, AMultiOutputWriteAcrossDevicesIsRefusedWhole) {
  Client mixed(root_, SetOutputs({"plc/DO0", "other/DO1"}));
  EXPECT_FALSE(Succeeded(mixed.Answer()));
  Client twice(root_, SetOutputs({"plc/DO0", "plc/DO0"}));
  EXPECT_FALSE(Succeeded(twice.Answer()));
  EXPECT_TRUE(adapter_->Started().empty());
}

TEST_F(ExecutionHostIoOutputLaneTest, AFullLaneRefusesTheNextWriteWithItsBusyCode) {
  // One in flight and seven queued: the lane's bound of pending requests.
  std::vector<std::unique_ptr<Client>> pending;
  pending.push_back(std::make_unique<Client>(root_, SetOutput("DO0")));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  for (std::size_t index = 1U; index < kMaximumPendingDeferredCommands; ++index)
    pending.push_back(
        std::make_unique<Client>(root_, SetOutput("DO" + std::to_string(index))));
  Client refused(root_, SetOutput("DO9"));
  EXPECT_TRUE(RefusedWith(refused.Answer(), "execution_io_output_lane_busy"));
  adapter_->ReleaseAll();
  for (const auto &client : pending)
    EXPECT_TRUE(Succeeded(client->Answer()));
  const auto started = adapter_->Started();
  EXPECT_EQ(started.size(), kMaximumPendingDeferredCommands);
  EXPECT_EQ(std::count(started.begin(), started.end(), "DO9"), 0);
}

TEST_F(ExecutionHostIoOutputLaneTest,
       AWriteQueuedBeforeAHaltIsAdmittedWhenItStartsAndTheSentOneCompletes) {
  auto &kernel = cell_->addressed_kernel();
  Client sent(root_, SetOutput("DO0"));
  ASSERT_TRUE(adapter_->WaitStarted(1U));
  Client queued(root_, SetOutput("DO1"));
  Client marker(root_, ResetRuleActivation());
  ASSERT_FALSE(marker.Answer().empty());
  // A faulted component does not latch the idle cell; the Halt arms the
  // latch, so the Kernel now refuses output writes.
  core::ComponentState faulted;
  faulted.component_id = "plc";
  faulted.lifecycle = core::ComponentLifecycle::kFault;
  faulted.activity = core::ComponentActivity::kIdle;
  core::Fault protective_stop;
  protective_stop.code = core::FaultCode::kProtectiveStop;
  protective_stop.clearable = true;
  protective_stop.operator_action = core::FaultOperatorAction::kRecover;
  faulted.fault = std::make_shared<const core::Fault>(std::move(protective_stop));
  kernel.observe_component_states({faulted});
  ASSERT_FALSE(kernel.get_cell_latch().latched);
  static_cast<void>(kernel.halt(core::FullStopIntentDTO{
      core::PublicRequestContextDTO{core::TestRequestKey("io-output-lane.halt"), "test"},
      {}}));
  ASSERT_TRUE(kernel.get_cell_latch().latched);
  adapter_->ReleaseAll();
  // The write already sent completes with its real outcome.
  EXPECT_TRUE(Succeeded(sent.Answer()));
  // The queued one was not sent: the Kernel refused it when it started.
  EXPECT_TRUE(RefusedWith(queued.Answer(), "cell_latched"));
  EXPECT_EQ(adapter_->Started(), (std::vector<std::string>{"DO0"}));
}

// OD-414: the speed-scaling lane serves a change from the stable Kernel
// without the composition lock. Each answer below arrives while the test holds
// that lock exclusively, as an Apply or a transport recovery does. OD-541 (3):
// the change arrives on Headless's urgent link and the lane answers it there
// (the deferred reply handle).
TEST_F(ExecutionHostIoOutputLaneTest,
       ASpeedChangeIsAnsweredWhileTheCompositionLockIsHeldExclusively) {
  std::unique_lock held(access_.mutex);
  UrgentClient headless(urgent_headless_.get());
  // No physical cell is installed in this fixture.
  EXPECT_TRUE(RefusedWith(headless.Exchange(1U, SetRuntimeScale(0.5)), "execution_owner_not_ready"));
}

TEST_F(ExecutionHostIoOutputLaneTest, AnApplyRefusesASpeedChangeAtOnce) {
  access_.apply_in_progress.store(true);
  std::unique_lock held(access_.mutex);
  UrgentClient headless(urgent_headless_.get());
  EXPECT_TRUE(RefusedWith(headless.Exchange(7U, SetRuntimeScale(0.5)), "apply_in_progress"));
  held.unlock();
  access_.apply_in_progress.store(false);
}

TEST_F(ExecutionHostIoOutputLaneTest,
       TheOrdinarySocketRefusesASpeedChangeWithoutTheCompositionLock) {
  std::unique_lock held(access_.mutex);
  Client change(root_, SetRuntimeScale(0.5));
  EXPECT_TRUE(RefusedWith(change.Answer(), "execution_ordinary_command_unsupported"));
}

} // namespace
} // namespace manyforge::roboplan_backend::host_detail
