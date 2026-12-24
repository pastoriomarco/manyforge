// The I/O bank end to end through the execution host (docs/reference/IO_ARCHITECTURE.md,
// "The I/O model"): the ordinary socket plus concurrent writes to the real bank
// component and its ROS link, and the real `sim_plc` process in bank mode
// (docs/authoring/IO_BANKS.md, "Simulated PLC"), whose test switches are set over its ROS parameters. Each test
// starts its own PLC under a name unique to the process. Needs a ROS graph
// and `manyforge_ros_bringup` on the path; a bound in this file is only a
// regression bound of the test's own waits, the product has none (OD-214).
#include "execution_host_socket_client.hpp"
#include "execution_host_surface.hpp"
#include "host_component_runtime.hpp"
#include "ros_host_composition.hpp"
#include "ros_io_bank_link.hpp"
#include "urgent_link_client.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/testing/request_key_fixture.hpp>
#include <manyforge_io_interfaces/msg/io_bank_state.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/io_bank_component.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <rclcpp/executors/single_threaded_executor.hpp>
#include <rclcpp/rclcpp.hpp>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {
namespace {

using namespace socket_test;
using namespace std::chrono_literals;
using core::ActionOutcome;
using core::ComponentAction;
using core::ComponentLifecycle;
using core::IoSignalDirection;

/// The send period's state rate and factor of one test's bank.
struct BankShape final {
  double rate_hz{200.0};
  int factor{1};
};

[[nodiscard]] bool WaitUntil(const std::function<bool()> &condition,
                             const std::chrono::milliseconds bound = std::chrono::duration_cast<std::chrono::milliseconds>(kTestBound)) {
  const auto until = std::chrono::steady_clock::now() + bound;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > until) return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

/// The `sim_plc` node as its own process (as `ros2 launch` runs it), in its
/// own process group; ended by SIGTERM (exit 0) when the test ends.
class SimPlcProcess final {
public:
  SimPlcProcess(const std::string &device, const std::filesystem::path &config_dir) {
    pid_ = ::fork();
    if (pid_ == 0) {
      ::setpgid(0, 0);
      ::setenv("ROS_AUTOMATIC_DISCOVERY_RANGE", "LOCALHOST", 1);
      ::execlp("ros2", "ros2", "run", "manyforge_ros_bringup", "sim_plc", "--device", device.c_str(),
               "--config-dir", config_dir.c_str(), static_cast<char *>(nullptr));
      ::_exit(127);
    }
    if (pid_ > 0) ::setpgid(pid_, pid_);
  }
  ~SimPlcProcess() {
    if (pid_ <= 0) return;
    ::kill(-pid_, SIGTERM);
    int status = 0;
    for (int tries = 0; tries < 500 && ::waitpid(pid_, &status, WNOHANG) == 0; ++tries)
      std::this_thread::sleep_for(10ms);
    if (::waitpid(pid_, &status, WNOHANG) == 0) {
      ::kill(-pid_, SIGKILL);
      ::waitpid(pid_, &status, 0);
    }
  }
  SimPlcProcess(const SimPlcProcess &) = delete;
  SimPlcProcess &operator=(const SimPlcProcess &) = delete;
  [[nodiscard]] bool started() const noexcept { return pid_ > 0; }

private:
  pid_t pid_{-1};
};

/// What the PLC publishes, as the test sees it on the state topic.
class StateWatch final {
public:
  StateWatch(const rclcpp::Node::SharedPtr &node, const std::string &device) {
    subscription_ = node->create_subscription<manyforge_io_interfaces::msg::IoBankState>(
        "/" + device + "/io_bank/state", 10,
        [this](const manyforge_io_interfaces::msg::IoBankState::SharedPtr message) {
          const std::lock_guard lock(mutex_);
          ++samples_;
          seq_errors_ = message->seq_errors;
          for (std::size_t index = 0U; index < 64U; ++index) {
            const bool now = message->outputs[index];
            if (!seen_ || now != last_[index]) changes_.emplace_back(index, now);
            last_[index] = now;
            codes_[index] = message->device_code[index];
          }
          seen_ = true;
        });
  }
  [[nodiscard]] std::size_t Samples() const {
    const std::lock_guard lock(mutex_);
    return samples_;
  }
  [[nodiscard]] bool Output(const std::size_t index) const {
    const std::lock_guard lock(mutex_);
    return last_[index];
  }
  [[nodiscard]] std::uint16_t SeqErrors() const {
    const std::lock_guard lock(mutex_);
    return seq_errors_;
  }
  /// The values output `index` took after the first sample, in order.
  [[nodiscard]] std::vector<bool> Changes(const std::size_t index) const {
    const std::lock_guard lock(mutex_);
    std::vector<bool> values;
    bool first = true;
    for (const auto &[changed, value] : changes_) {
      if (changed != index) continue;
      if (!first) values.push_back(value);
      first = false;
    }
    return values;
  }

private:
  mutable std::mutex mutex_;
  rclcpp::Subscription<manyforge_io_interfaces::msg::IoBankState>::SharedPtr subscription_;
  std::size_t samples_{};
  bool seen_{};
  std::array<bool, 64> last_{};
  std::array<std::uint16_t, 64> codes_{};
  std::uint16_t seq_errors_{};
  std::vector<std::pair<std::size_t, bool>> changes_;
};

class ExecutionHostSimPlcTest : public ::testing::Test {
protected:
  void SetUp() override {
    ::setenv("ROS_AUTOMATIC_DISCOVERY_RANGE", "LOCALHOST", 1);
    static std::atomic<unsigned> next{0U};
    const auto suffix = std::to_string(::getpid()) + "_" + std::to_string(next.fetch_add(1U));
    device_ = "plc_" + suffix;
    root_ = std::filesystem::temp_directory_path() / ("mf-simplc-" + suffix);
    std::filesystem::create_directories(root_ / "plc");
    context_ = std::make_shared<rclcpp::Context>();
    context_->init(0, nullptr);
    rclcpp::NodeOptions options;
    options.context(context_);
    node_ = std::make_shared<rclcpp::Node>("mf_sim_plc_test_" + suffix, options);
    rclcpp::ExecutorOptions executor_options;
    executor_options.context = context_;
    executor_ = std::make_unique<rclcpp::executors::SingleThreadedExecutor>(executor_options);
    executor_->add_node(node_);
    spinner_ = std::jthread([this] { executor_->spin(); });
    // cancel() before spin() has started is overwritten by spin().
    while (!executor_->is_spinning()) std::this_thread::yield();
  }

  void TearDown() override {
    if (surface_.joinable()) {
      surface_.request_stop();
      surface_.join();
    }
    access_.detach_addressed_owner();
    access_.component_runtime.reset();
    bank_.reset();
    watch_.reset();
    plc_.reset();
    if (executor_) executor_->cancel();
    if (spinner_.joinable()) spinner_.join();
    params_.reset();
    node_.reset();
    if (context_) context_->shutdown("test done");
    cell_.reset();
    std::error_code ignored;
    std::filesystem::remove_all(root_, ignored);
  }

  /// The PLC process (bank mode) and the host around the real bank
  /// component: prepared and enabled, ready for writes `<device>/Q<i>`.
  void StartHost(const BankShape shape = {}) {
    {
      std::ofstream config(root_ / "plc" / (device_ + ".yaml"));
      config << "mode: bank\nrate_hz: " << shape.rate_hz << "\nmirror: false\n";
    }
    plc_ = std::make_unique<SimPlcProcess>(device_, root_ / "plc");
    ASSERT_TRUE(plc_->started());
    watch_ = std::make_unique<StateWatch>(node_, device_);
    params_ = std::make_shared<rclcpp::AsyncParametersClient>(node_, "/manyforge/sim_plc_" + device_);

    IoBankComponentConfig config;
    config.component_id = device_;
    config.signals.push_back({"I0", IoSignalDirection::kInput, 0});
    for (int index = 0; index < 8; ++index)
      config.signals.push_back({"Q" + std::to_string(index), IoSignalDirection::kOutput, index});
    config.rate_hz = shape.rate_hz;
    config.send_period_factor = shape.factor;
    config.action_timeout = kTestBound;
    config.pause = [] { std::this_thread::sleep_for(20ms); };
    config.scheduler = scheduler_;
    config.updates = [](const std::string &, const std::vector<core::IoSignalUpdateDTO> &, std::int64_t) {};
    bank_ = std::make_shared<IoBankComponent>(std::move(config), clock_);
    auto link = std::make_shared<RosIoBankLink>(
        node_, device_, clock_ptr_,
        [weak = std::weak_ptr(bank_)](const IoBankStateSample &sample) {
          if (const auto held = weak.lock()) held->OnState(sample);
        });
    bank_->Attach(link);
    ASSERT_TRUE(WaitUntil([&] { return watch_->Samples() > 3U; })) << "sim_plc did not start publishing";
    ASSERT_EQ(bank_->Run(ComponentAction::kPrepare, {}).outcome, ActionOutcome::kSucceeded);
    // Prepare starts a new numbering epoch. Only the next fresh sample
    // supplies its first command number, even if the old sample is fresh.
    const auto prepared = clock_.now();
    ASSERT_TRUE(WaitUntil([&] {
      const auto status = bank_->model().Status(clock_.now());
      return status.fresh && status.last_fresh_at_ns > prepared;
    }));
    ASSERT_EQ(bank_->Run(ComponentAction::kEnable, {}).outcome, ActionOutcome::kSucceeded);

    // The host's surface around the cell, as the output-lane test builds it.
    const auto graph = core::GraphRevision("graph.sim-plc");
    core::ResourceAddressedExecutionKernelConfig kernel_config{
        core::kTestApplicationStartId, core::CellId("cell.sim-plc"), 32U, {}, nullptr, graph};
    kernel_config.empty_runtime_retained_bundle_id = core::RetainedBundleId("bundle.sim-plc");
    kernel_config.empty_runtime_graph_revision = graph;
    cell_ = std::make_unique<RetainedCellRuntime>(RetainedCellRuntimeInput{
        .clock = std::make_shared<WallClock>(),
        .scheduler = std::make_shared<SimpleScheduler>(),
        .operation_journal_path = root_ / "journal.sqlite",
        .participant_registrations = {},
        .kernel_config = std::move(kernel_config)});
    access_.addressed_kernel.store(&cell_->addressed_kernel(), std::memory_order_release);
    access_.component_runtime = std::make_shared<HostComponentRuntime>(clock_, HostComponentRuntime::Hooks{});
    auto removed = access_.component_runtime->SetComponents({core::CoordinatedComponent{device_, bank_}});
    ASSERT_TRUE(removed.empty());
    control_ = std::make_unique<ManagedExecutionSurfaceControl>(root_, &access_, &admission_,
                                                                core::kTestApplicationStartId,
                                                                &request_keys_);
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

  [[nodiscard]] std::string Signal(const int index) const { return device_ + "/Q" + std::to_string(index); }

  /// One write over the host's socket, answered when the write ended.
  [[nodiscard]] std::string Write(const int index, const bool value, std::optional<Value> reactions = {}) const {
    Client client(root_, SetIoOutput(Signal(index), value, std::move(reactions)));
    return client.Answer();
  }

  // The ordinary socket is FIFO with one write in flight. A competing
  // writer enters the same bank independently, as parallel branches do.
  [[nodiscard]] SetOutputResult ConcurrentWrite(const int index, const bool value) const {
    return bank_->SetOutput("Q" + std::to_string(index), value, {});
  }

  [[nodiscard]] bool WaitForSentWrite() const {
    return WaitUntil([&] {
      const auto status = bank_->model().Status(clock_.now());
      return status.busy && status.waiting == 0U;
    });
  }

  /// A test switch of the PLC (§11.8); true when the PLC took it.
  [[nodiscard]] bool Switch(const rclcpp::Parameter &parameter) {
    if (!params_->wait_for_service(kTestBound)) return false;
    auto future = params_->set_parameters({parameter});
    if (future.wait_for(kTestBound) != std::future_status::ready) return false;
    const auto results = future.get();
    return !results.empty() && results.front().successful;
  }

  [[nodiscard]] std::int64_t Counter(const IoAnomaly anomaly) const {
    const auto counters = bank_->AnomalyCounters();
    if (!counters) return -1;
    switch (anomaly) {
      case IoAnomaly::kOutputOverwritten: return counters->output_overwritten;
      case IoAnomaly::kWrongIoSeqNumber: return counters->wrong_io_seq_number;
      case IoAnomaly::kOutputExternallySet: return counters->output_externally_set;
    }
    return -1;
  }

  [[nodiscard]] std::int64_t NowNs() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  static bool Failed(const std::string &answer, const std::string &code) {
    return answer.find("\"outcome\":\"failed\"") != std::string::npos &&
           answer.find("\"code\":\"" + code + "\"") != std::string::npos;
  }
  static bool Unknown(const std::string &answer) {
    return answer.find("\"outcome\":\"unknown\"") != std::string::npos;
  }
  static bool Superseded(const std::string &answer) { return answer.find("superseded") != std::string::npos; }

  std::string device_;
  std::filesystem::path root_;
  WallClock clock_;
  std::shared_ptr<core::IClock> clock_ptr_ = std::make_shared<WallClock>();
  std::shared_ptr<core::IScheduler> scheduler_ = std::make_shared<SimpleScheduler>();
  std::shared_ptr<rclcpp::Context> context_;
  rclcpp::Node::SharedPtr node_;
  std::unique_ptr<rclcpp::executors::SingleThreadedExecutor> executor_;
  std::jthread spinner_;
  std::unique_ptr<SimPlcProcess> plc_;
  std::unique_ptr<StateWatch> watch_;
  std::shared_ptr<rclcpp::AsyncParametersClient> params_;
  std::shared_ptr<IoBankComponent> bank_;
  std::unique_ptr<RetainedCellRuntime> cell_;
  ExecutionCompositionAccess access_;
  component_manager::detail::ManagerLivenessCommandAdmission admission_;
  RequestKeyMinter request_keys_;
  std::unique_ptr<ManagedExecutionSurfaceControl> control_;
  FileDescriptor urgent_headless_;
  std::jthread surface_;
};

// A sequential tree is exact: ON ends before OFF is sent, so the pulse reaches
// the PLC and nothing is overwritten or rejected.
TEST_F(ExecutionHostSimPlcTest, APulseFromASequentialTreeSurvivesAtTheShortestRoundTrip) {
  StartHost();
  const auto before = NowNs();
  const auto on = Write(0, true);
  EXPECT_TRUE(Succeeded(on)) << on;
  const auto off = Write(0, false);
  ASSERT_TRUE(Succeeded(off)) << off;
  const auto round_trips_ns = NowNs() - before;
  // The independent observer may receive a state after the bank does.
  ASSERT_TRUE(WaitUntil([&] { return watch_->Changes(0).size() >= 2U; }));
  EXPECT_FALSE(watch_->Output(0));
  // The PLC saw ON and then OFF, in order.
  const auto changes = watch_->Changes(0);
  ASSERT_EQ(changes.size(), 2U);
  EXPECT_TRUE(changes[0]);
  EXPECT_FALSE(changes[1]);
  EXPECT_EQ(Counter(IoAnomaly::kOutputOverwritten), 0);
  EXPECT_EQ(Counter(IoAnomaly::kWrongIoSeqNumber), 0);
  EXPECT_EQ(watch_->SeqErrors(), 0U);
  // Two round trips; a regression bound only (the measured one is T-23).
  EXPECT_LT(round_trips_ns, std::chrono::nanoseconds(kTestBound).count());
}

// Writers from parallel branches within one send period: one command, the
// last value wins, the others are overwritten and counted; every write
// succeeds (`superseded`) under the default reaction.
TEST_F(ExecutionHostSimPlcTest, ABurstFromParallelBranchesEndsWithTheLastValueAndTheRightCounters) {
  // A send period of 200 ms (factor 10 at 50 Hz) groups a burst into one command.
  StartHost({50.0, 10});
  constexpr int kWriters = 8;
  std::string socket_answer;
  std::vector<SetOutputResult> answers(kWriters);
  std::latch go(kWriters);
  std::vector<std::jthread> branches;
  for (int writer = 0; writer < kWriters; ++writer)
    branches.emplace_back([&, writer] {
      go.arrive_and_wait();
      if (writer == 0)
        socket_answer = Write(1, true);
      else
        answers[static_cast<std::size_t>(writer)] = ConcurrentWrite(1, writer % 2 == 0);
    });
  branches.clear();
  std::size_t superseded = 0U;
  std::size_t last_wins = 0U;
  bool last_value = false;
  for (int writer = 0; writer < kWriters; ++writer) {
    const auto &answer = answers[static_cast<std::size_t>(writer)];
    if (writer == 0) {
      EXPECT_TRUE(Succeeded(socket_answer)) << socket_answer;
    } else {
      EXPECT_EQ(answer.outcome, ActionOutcome::kSucceeded);
    }
    if (writer == 0 ? Superseded(socket_answer) : answer.detail == IoWriteDetail::kSuperseded) {
      ++superseded;
    } else {
      ++last_wins;
      last_value = writer % 2 == 0;
    }
  }
  ASSERT_EQ(last_wins, 1U);
  EXPECT_EQ(Counter(IoAnomaly::kOutputOverwritten), static_cast<std::int64_t>(superseded));
  EXPECT_EQ(Counter(IoAnomaly::kWrongIoSeqNumber), 0);
  EXPECT_TRUE(WaitUntil([&] { return watch_->Output(1) == last_value; }));
}

// A dropped command: its write is not applied (the PLC's cycles pass without
// `applied_seq` reaching it), and ManyForge's next command takes the number
// the PLC expects, so the write after it is applied (OD-554).
TEST_F(ExecutionHostSimPlcTest, ADroppedCommandFailsItsWriteAndTheNextWriteResynchronises) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.drop_commands", 1)));
  const auto lost = Write(2, true);
  EXPECT_TRUE(Failed(lost, "io_output_not_applied")) << lost;
  EXPECT_FALSE(watch_->Output(2));
  const auto resynchronised = Write(2, true);
  EXPECT_TRUE(Succeeded(resynchronised)) << resynchronised;
  EXPECT_TRUE(watch_->Output(2));
}

// A dropped command makes the PLC reject the one sent after it: both writes
// fail, the rejection is counted, and the next write after the resync is
// applied.
TEST_F(ExecutionHostSimPlcTest, ADroppedCommandFailsTheWritesAfterItUntilResync) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.drop_commands", 1)));
  auto first = std::async(std::launch::async, [&] { return Write(3, true); });
  ASSERT_TRUE(WaitForSentWrite());
  const auto second = ConcurrentWrite(4, true);
  const auto first_answer = first.get();
  EXPECT_TRUE(Failed(first_answer, "io_output_not_applied")) << first_answer;
  EXPECT_EQ(second.outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(second.error);
  EXPECT_EQ(second.error->code, "io_output_not_applied");
  EXPECT_GE(Counter(IoAnomaly::kWrongIoSeqNumber), 1);
  EXPECT_TRUE(WaitUntil([&] { return watch_->SeqErrors() >= 1U; }));
  const auto resynced = Write(3, true);
  ASSERT_TRUE(Succeeded(resynced)) << resynced;
  EXPECT_TRUE(WaitUntil([&] { return watch_->Output(3); }));
}

// `bank.reorder`: the PLC rejects the second command on one cycle, then
// applies the delayed first command on the next cycle.
TEST_F(ExecutionHostSimPlcTest, ReorderedCommandsAreRejectedAndCounted) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.reorder", true)));
  auto first = std::async(std::launch::async, [&] { return Write(5, true); });
  ASSERT_TRUE(WaitForSentWrite());
  const auto second = ConcurrentWrite(6, true);
  const auto first_answer = first.get();
  EXPECT_GE(Counter(IoAnomaly::kWrongIoSeqNumber), 1);
  // The state subscription keeps only the latest sample. The rejection
  // sample fails both writes. A later sample still reports the rejection
  // but confirms the first write before the model processes that rejection.
  EXPECT_TRUE(Succeeded(first_answer) || Failed(first_answer, "io_output_not_applied")) << first_answer;
  EXPECT_EQ(second.outcome, ActionOutcome::kFailed);
  ASSERT_TRUE(second.error);
  EXPECT_EQ(second.error->code, "io_output_not_applied");
  const auto resynced = Write(5, true);
  EXPECT_TRUE(Succeeded(resynced)) << resynced;
}

// `bank.external_set`: the site's logic forces an output; the confirmed value
// differs from the write, counted as `output_externally_set`. The default
// reaction records it; a node's `fail_node` fails the write.
TEST_F(ExecutionHostSimPlcTest, AnExternallySetOutputIsCountedAndTheNodesReactionDecides) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.external_set", std::string("0=1"))));
  // The unsolicited edge and the subsequent write mismatch are separate.
  ASSERT_TRUE(WaitUntil([&] { return Counter(IoAnomaly::kOutputExternallySet) == 1; }));
  const auto recorded = Write(0, false);
  EXPECT_TRUE(Succeeded(recorded)) << recorded;
  EXPECT_EQ(Counter(IoAnomaly::kOutputExternallySet), 2);
  const auto failed = Write(0, false, Value(Value::Object{{"output_externally_set", Value("fail_node")}}));
  EXPECT_TRUE(Failed(failed, "io_output_externally_set")) << failed;
  EXPECT_EQ(Counter(IoAnomaly::kOutputExternallySet), 3);
  // No forcing any more: the output follows the write.
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.external_set", std::string())));
  EXPECT_TRUE(Succeeded(Write(0, true)));
}

// `bank.refused` and `bank.device_code`: the PLC refuses an output with its
// own reason; the write fails naming it, and a write to another output still
// succeeds.
TEST_F(ExecutionHostSimPlcTest, ARefusedOutputFailsWithTheDevicesOwnCode) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.device_code", 7)));
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.refused", std::string("5"))));
  const auto refused = Write(5, true);
  EXPECT_TRUE(Failed(refused, "io_output_source_rejected")) << refused;
  const auto reply = content_identity::parse_canonical_json(refused);
  const auto *field = &reply;
  for (const auto *name : {"result", "error", "details", "vendor_code"}) {
    field = field->find_object_member(name);
    ASSERT_NE(field, nullptr) << refused;
  }
  EXPECT_EQ(*field, Value("7"));
  EXPECT_FALSE(watch_->Output(5));
  EXPECT_TRUE(Succeeded(Write(1, true)));
  // The refusal lasts until a command writes the output and it is no longer refused.
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.refused", std::string())));
  EXPECT_TRUE(Succeeded(Write(5, true)));
}

// `bank.response: no_answer`: the PLC never applies; the write is not applied
// and fails after the device's cycles, never reported as done.
TEST_F(ExecutionHostSimPlcTest, ADeviceThatNeverAnswersEndsTheWriteNotApplied) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.response", std::string("no_answer"))));
  const auto answer = Write(2, true);
  EXPECT_TRUE(Failed(answer, "io_output_not_applied")) << answer;
  EXPECT_FALSE(watch_->Output(2));
}

// `bank.apply_delay_cycles`: a late effect still ends `succeeded` once applied,
// and the write waited for it (a lower bound only; no upper bound exists).
TEST_F(ExecutionHostSimPlcTest, ALateEffectEndsSucceededWhenTheDeviceAppliesIt) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.apply_delay_cycles", 10)));
  const auto before = NowNs();
  const auto answer = Write(7, true);
  EXPECT_TRUE(Succeeded(answer)) << answer;
  // Ten cycles at 200 Hz are 50 ms.
  EXPECT_GE(NowNs() - before, std::chrono::nanoseconds(40ms).count());
  EXPECT_TRUE(watch_->Output(7));
}

// `bank.restart`: the PLC restarts while a write waits; its effect is unknown
// and is never repeated.
TEST_F(ExecutionHostSimPlcTest, ARestartEndsAWaitingWriteUnknown) {
  StartHost();
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.apply_delay_cycles", 100000)));
  auto waiting = std::async(std::launch::async, [&] { return Write(4, true); });
  std::this_thread::sleep_for(150ms);
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.restart", true)));
  const auto answer = waiting.get();
  EXPECT_TRUE(Unknown(answer)) << answer;
  EXPECT_NE(answer.find("io_output_acceptance_unknown"), std::string::npos) << answer;
}

// `bank.publishing` and `bank.frozen`: a stopped stream is a stale-stream
// fault; a stream whose `cycle` is frozen names the cause (`cycle_stopped`);
// both end by themselves when the PLC is fresh again.
TEST_F(ExecutionHostSimPlcTest, AStoppedOrFrozenStreamIsAFaultThatEndsWithTheStream) {
  StartHost();
  const auto fault = [&] { return bank_->State(NowNs()); };
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.publishing", false)));
  ASSERT_TRUE(WaitUntil([&] { return fault().lifecycle == ComponentLifecycle::kFault; }));
  ASSERT_NE(fault().fault, nullptr);
  EXPECT_EQ(fault().fault->code, core::FaultCode::kStreamStale);
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.publishing", true)));
  ASSERT_TRUE(WaitUntil([&] { return fault().lifecycle != ComponentLifecycle::kFault; }));
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.frozen", true)));
  ASSERT_TRUE(WaitUntil([&] {
    const auto state = fault();
    return state.fault != nullptr && state.fault->reason == core::ErrorReason::cycle_stopped;
  }));
  ASSERT_TRUE(Switch(rclcpp::Parameter("bank.frozen", false)));
  ASSERT_TRUE(WaitUntil([&] { return fault().lifecycle != ComponentLifecycle::kFault; }));
}

} // namespace
} // namespace manyforge::roboplan_backend::host_detail
