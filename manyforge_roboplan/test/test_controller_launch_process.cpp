#ifdef MANYFORGE_TEST_RETIRED_COMPOSITION
#include "retired_composition_release.hpp"
#include <manyforge_core/testing/heap_resource_addressed_kernel.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#endif
#include "fake_host_error_history.hpp"
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/simulated_plc_launch.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace manyforge::roboplan_backend;
using namespace std::chrono_literals;

class TemporaryRoot final {
public:
  TemporaryRoot() {
    static std::atomic<int> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("manyforge-controller-launch-" + std::to_string(::getpid()) +
             "-" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TemporaryRoot() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] const std::filesystem::path &path() const { return path_; }

private:
  std::filesystem::path path_;
};

[[nodiscard]] std::string read_file(const std::filesystem::path &path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

[[nodiscard]] ControllerLaunchArtifacts
mock_artifacts(const std::filesystem::path &directory,
               const std::string &description_sha = "sha256:aa",
               const std::string &component = "dual_lite6") {
  ControllerLaunchArtifacts value;
  value.lane = ControllerLaunchLane::kRos2Control;
  value.controllable_component_id = component;
  value.controller_profile = "lite6_lite_gripper";
  value.directory = directory / component;
  value.robot_description_file = value.directory / "robot_description.urdf";
  value.controllers_file = value.directory / "controllers.yaml";
  value.started_controllers_file = value.directory / "started_controllers.yaml";
  value.robot_description_sha256 = description_sha;
  value.controllers_sha256 = "sha256:bb";
  value.runtime_namespace = "/manyforge/" + component;
  value.controllers_yaml = value.runtime_namespace +
                           "/controller_manager:\n  ros__parameters:\n    update_rate: 100\n";
  value.arm_controller_name = "lite6_traj_controller";
  value.gripper_controller_names = {"lite_gripper_controller"};
  value.frame_prefix = component + "/";
  value.launch_arguments = {
      "robot_description_file:=" + value.robot_description_file.string(),
      "controllers_file:=" + value.started_controllers_file.string(),
      "runtime_namespace:=" + value.runtime_namespace,
      "frame_prefix:=" + value.frame_prefix,
  };
  // Each start writes its started controllers file here.
  if (directory.is_absolute()) std::filesystem::create_directories(value.directory);
  return value;
}

[[nodiscard]] ControllerLaunchArtifacts
isaac_artifacts(const std::filesystem::path &directory,
                const std::string &frame_prefix = "") {
  ControllerLaunchArtifacts value;
  value.lane = ControllerLaunchLane::kIsaac;
  value.controllable_component_id = "isaac_ur10e_light_robot";
  value.controller_profile = "ur10e";
  value.directory = directory / value.controllable_component_id;
  value.robot_description_file = value.directory / "robot_description.urdf";
  value.controllers_file = value.directory / "controllers.yaml";
  value.robot_description_sha256 = "sha256:cc";
  value.controllers_sha256 = "sha256:dd";
  value.controllers_yaml = "isaac_controller:\n  update_rate: 100\n";
  value.runtime_namespace = "/manyforge/isaac_ur10e_light_robot";
  value.arm_controller_name = "isaac_arm_controller";
  value.frame_prefix = frame_prefix;
  return value;
}

[[nodiscard]] ModelLaneRow isaac_tool_row() {
  ModelLaneRow row;
  row.adapter = "isaac";
  row.controller = "robotiq_gripper_controller";
  return row;
}

using LoadCall = ControllerLoadCall;
using LoadKind = ControllerLoadCallKind;

// OD-488: per controller its load, then its configure, in entry order; then
// one switch activating the entries to activate.
TEST(ControllerLoadSequence, LoadsAndConfiguresEachInOrderThenActivatesInOneSwitch) {
  ControllerLoadSequence sequence({{"joint_state_broadcaster", true},
                                   {"arm_controller", false},
                                   {"reset_writer", false}});
  const std::vector<LoadCall> expected{
      {LoadKind::kLoad, {"joint_state_broadcaster"}},
      {LoadKind::kConfigure, {"joint_state_broadcaster"}},
      {LoadKind::kLoad, {"arm_controller"}},
      {LoadKind::kConfigure, {"arm_controller"}},
      {LoadKind::kLoad, {"reset_writer"}},
      {LoadKind::kConfigure, {"reset_writer"}},
      {LoadKind::kActivate, {"joint_state_broadcaster"}},
  };
  std::vector<LoadCall> sent;
  while (const auto next = sequence.Next()) {
    sent.push_back(*next);
    EXPECT_FALSE(sequence.complete());
    sequence.Answered(true);
  }
  EXPECT_EQ(sent, expected);
  EXPECT_TRUE(sequence.complete());
  EXPECT_FALSE(sequence.refused());
  sequence.Answered(true);  // nothing left to answer: no effect
  EXPECT_TRUE(sequence.complete());
}

TEST(ControllerLoadSequence, NothingToActivateSendsNoSwitch) {
  ControllerLoadSequence sequence({{"gripper_controller", false}});
  ASSERT_EQ(sequence.Next(), (LoadCall{LoadKind::kLoad, {"gripper_controller"}}));
  sequence.Answered(true);
  ASSERT_EQ(sequence.Next(), (LoadCall{LoadKind::kConfigure, {"gripper_controller"}}));
  sequence.Answered(true);
  EXPECT_FALSE(sequence.Next().has_value());
  EXPECT_TRUE(sequence.complete());
}

// A refusal ends the sequence: nothing after it is sent, nothing re-sent.
TEST(ControllerLoadSequence, ARefusalEndsTheSequence) {
  ControllerLoadSequence sequence({{"joint_state_broadcaster", true}, {"arm_controller", false}});
  sequence.Answered(true);  // load broadcaster
  sequence.Answered(true);  // configure broadcaster
  ASSERT_EQ(sequence.Next(), (LoadCall{LoadKind::kLoad, {"arm_controller"}}));
  sequence.Answered(false);
  EXPECT_TRUE(sequence.refused());
  EXPECT_FALSE(sequence.complete());
  EXPECT_FALSE(sequence.Next().has_value());
  sequence.Answered(true);
  EXPECT_FALSE(sequence.Next().has_value());
  EXPECT_FALSE(sequence.complete());
}

TEST(ControllerLoadSequence, AnEmptyLoadIsComplete) {
  ControllerLoadSequence sequence({});
  EXPECT_FALSE(sequence.Next().has_value());
  EXPECT_TRUE(sequence.complete());
}

// OD-620: one writer (the loading handle); its end is final and once, with
// its typed cause; every change raises the wake awaiting callers read.
TEST(ControllerLoadState, ItsEndIsFinalOnceWithItsCauseAndWakesAwaitingCallers) {
  ControllerLoadState state;
  EXPECT_EQ(state.load(), ControllerLoad::kPending);
  EXPECT_EQ(state.cause(), nullptr);
  auto seen = state.wake().Generation();
  EXPECT_TRUE(state.Begin());
  EXPECT_EQ(state.load(), ControllerLoad::kLoading);
  EXPECT_NE(state.wake().Generation(), seen);
  seen = state.wake().Generation();
  state.Finish(false, manyforge::core::MakeError("fault_process_exited"));
  EXPECT_EQ(state.load(), ControllerLoad::kEnded);
  EXPECT_NE(state.wake().Generation(), seen);
  ASSERT_NE(state.cause(), nullptr);
  EXPECT_EQ(state.cause()->code, "fault_process_exited");
  state.Finish(true);  // a second end changes nothing
  EXPECT_FALSE(state.Begin());
  EXPECT_EQ(state.load(), ControllerLoad::kEnded);
  EXPECT_EQ(state.cause()->code, "fault_process_exited");
  ControllerLoadState loaded;
  loaded.Finish(true);
  EXPECT_EQ(loaded.load(), ControllerLoad::kLoaded);
  EXPECT_EQ(loaded.cause(), nullptr);
}

// The host loads what the launch's spawners loaded before OD-488: the
// broadcaster active; the arm (else a tool's gripper) and the writer inactive.
TEST(ControllerLaunchCommand, ItsControllersAreWhatTheHostLoads) {
  TemporaryRoot root;
  auto arm = mock_artifacts(root.path());
  arm.mock_reset_position = MockResetPositionTarget{};
  arm.mock_reset_position->controller_name = "reset_writer";
  EXPECT_EQ(ros2_control_launch_command(arm).controllers,
            (std::vector<ControllerLoadEntry>{{"joint_state_broadcaster", true},
                                              {"lite6_traj_controller", false},
                                              {"reset_writer", false}}));
  auto tool = mock_artifacts(root.path(), "sha256:aa", "lite_gripper");
  tool.arm_controller_name.clear();
  EXPECT_EQ(ros2_control_launch_command(tool).controllers,
            (std::vector<ControllerLoadEntry>{{"joint_state_broadcaster", true},
                                              {"lite_gripper_controller", false}}));
  auto process_only = mock_artifacts(root.path(), "sha256:aa", "owner");
  process_only.arm_controller_name.clear();
  process_only.gripper_controller_names.clear();
  EXPECT_EQ(ros2_control_launch_command(process_only).controllers,
            (std::vector<ControllerLoadEntry>{{"joint_state_broadcaster", true}}));
}

TEST(ControllerLaunchCommand, AllToolControllersLoadOnceAndContributeToTheIdentity) {
  TemporaryRoot root;
  auto tool = mock_artifacts(root.path(), "sha256:aa", "tool");
  tool.arm_controller_name.clear();
  tool.gripper_controller_names = {"jaw_1", "jaw_2"};
  const auto command = ros2_control_launch_command(tool);
  EXPECT_EQ(command.controllers,
            (std::vector<ControllerLoadEntry>{{"joint_state_broadcaster", true},
                                              {"jaw_1", false}, {"jaw_2", false}}));
  EXPECT_EQ(command.gripper_controller_names, tool.gripper_controller_names);
  tool.gripper_controller_names.back() = "jaw_3";
  EXPECT_NE(command.identity, ros2_control_launch_command(tool).identity);
  tool.gripper_controller_names = {"jaw_1"};
  EXPECT_NE(command.identity, ros2_control_launch_command(tool).identity);
}

TEST(ControllerLaunchCommand, MockCommandIsTheTrack2LaunchWithTheArtifactArguments) {
  TemporaryRoot root;
  const auto artifacts = mock_artifacts(root.path());
  const auto command = ros2_control_launch_command(artifacts);
  std::vector<std::string> expected{"ros2", "launch", "manyforge_ros_bringup",
                                    "ros2_control.launch.py"};
  expected.insert(expected.end(), artifacts.launch_arguments.begin(),
                  artifacts.launch_arguments.end());
  EXPECT_EQ(command.argv, expected);
  EXPECT_EQ(command.controllable_component_id, "dual_lite6");
  EXPECT_EQ(command.lane, ControllerLaunchLane::kRos2Control);
  EXPECT_EQ(command.controller_profile, artifacts.controller_profile);
  EXPECT_EQ(command.runtime_namespace, artifacts.runtime_namespace);
  EXPECT_EQ(command.arm_controller_name, artifacts.arm_controller_name);
  EXPECT_EQ(command.gripper_controller_names, artifacts.gripper_controller_names);
  EXPECT_EQ(command.frame_prefix, artifacts.frame_prefix);
  EXPECT_EQ(command.controllers_yaml, artifacts.controllers_yaml);
  EXPECT_TRUE(command.keep_across_apply);
}

TEST(ControllerLaunchCommand, MockIdentityFollowsContentNotTheActivationPaths) {
  TemporaryRoot first;
  TemporaryRoot second;
  const auto a = ros2_control_launch_command(mock_artifacts(first.path()));
  const auto b = ros2_control_launch_command(mock_artifacts(second.path()));
  EXPECT_NE(a.argv, b.argv);
  EXPECT_EQ(a.identity, b.identity);
  const auto changed = ros2_control_launch_command(
      mock_artifacts(second.path(), "sha256:other"));
  EXPECT_NE(a.identity, changed.identity);
  auto prefixed = mock_artifacts(second.path());
  prefixed.frame_prefix.clear();
  EXPECT_NE(a.identity, ros2_control_launch_command(prefixed).identity);
}

// Characterization: the exact Mock argv and launch identity,
// pinned before Mock and Real share this builder.
TEST(ControllerLaunchCommand, MockArgvAndIdentityArePinned) {
  TemporaryRoot root;
  const auto artifacts = mock_artifacts(root.path());
  const auto command = ros2_control_launch_command(artifacts);
  const auto directory = (root.path() / "dual_lite6").string();
  EXPECT_EQ(command.argv,
            (std::vector<std::string>{
                "ros2", "launch", "manyforge_ros_bringup", "ros2_control.launch.py",
                "robot_description_file:=" + directory + "/robot_description.urdf",
                "controllers_file:=" + directory + "/started_controllers.yaml",
                "runtime_namespace:=/manyforge/dual_lite6",
                "frame_prefix:=dual_lite6/"}));
  EXPECT_EQ(command.started_controllers_file,
            std::filesystem::path(directory) / "started_controllers.yaml");
  EXPECT_EQ(command.identity,
            "ros2_control\ndual_lite6\nlite6_lite_gripper\n/manyforge/dual_lite6\n"
            "lite6_traj_controller\nlite_gripper_controller\ndual_lite6/\n"
            "sha256:aa\nsha256:bb\n");
}

[[nodiscard]] ControllerLaunchArtifacts
real_artifacts(const std::filesystem::path &directory,
               const std::string &driver_sha = "sha256:ee") {
  ControllerLaunchArtifacts value;
  value.lane = ControllerLaunchLane::kRos2Control;
  value.controllable_component_id = "real_lite6";
  value.controller_profile = "lite6_real";
  value.directory = directory / value.controllable_component_id;
  value.robot_description_file = value.directory / "robot_description.urdf";
  value.controllers_file = value.directory / "controllers.yaml";
  value.started_controllers_file = value.directory / "started_controllers.yaml";
  value.driver_parameters_file = value.directory / "driver_parameters.yaml";
  value.robot_description_sha256 = "sha256:aa";
  value.controllers_sha256 = "sha256:bb";
  value.driver_parameters_sha256 = driver_sha;
  value.runtime_namespace = "/manyforge/real_lite6";
  value.controllers_yaml = value.runtime_namespace + "/controller_manager:\n";
  value.arm_controller_name = "lite6_traj_controller";
  value.launch_arguments = {
      "robot_description_file:=" + value.robot_description_file.string(),
      "controllers_file:=" + value.started_controllers_file.string(),
      "runtime_namespace:=" + value.runtime_namespace,
      "hardware_plugin:=uf_robot_hardware/UFRobotSystemHardware",
      "driver_parameters_file:=" + value.driver_parameters_file.string(),
      "hardware_remappings:=/controller_manager/list_controllers="
      "/manyforge/real_lite6/controller_manager/list_controllers",
  };
  return value;
}

// Real uses Mock's builder and launch file; its hardware data
// joins the launch identity, never its per-activation paths.
TEST(ControllerLaunchCommand, RealUsesTheSharedBuilderAndItsHardwareJoinsTheIdentity) {
  TemporaryRoot first;
  TemporaryRoot second;
  const auto artifacts = real_artifacts(first.path());
  const auto command = ros2_control_launch_command(artifacts);
  std::vector<std::string> expected{"ros2", "launch", "manyforge_ros_bringup",
                                    "ros2_control.launch.py"};
  expected.insert(expected.end(), artifacts.launch_arguments.begin(),
                  artifacts.launch_arguments.end());
  EXPECT_EQ(command.argv, expected);
  EXPECT_EQ(command.lane, ControllerLaunchLane::kRos2Control);
  EXPECT_TRUE(command.keep_across_apply);
  EXPECT_EQ(command.identity,
            "ros2_control\nreal_lite6\nlite6_real\n/manyforge/real_lite6\n"
            "lite6_traj_controller\n\n\nsha256:aa\nsha256:bb\n"
            "hardware_plugin:=uf_robot_hardware/UFRobotSystemHardware\n"
            "hardware_remappings:=/controller_manager/list_controllers="
            "/manyforge/real_lite6/controller_manager/list_controllers\n"
            "sha256:ee\n");
  EXPECT_EQ(command.identity,
            ros2_control_launch_command(real_artifacts(second.path())).identity);
  EXPECT_NE(command.identity,
            ros2_control_launch_command(real_artifacts(first.path(), "sha256:ff"))
                .identity);
}

TEST(ControllerLaunchCommand, MockCommandFailsClosed) {
  TemporaryRoot root;
  auto isaac = isaac_artifacts(root.path());
  EXPECT_THROW(static_cast<void>(ros2_control_launch_command(isaac)),
               manyforge::core::ProblemError);
  auto empty = mock_artifacts(root.path());
  empty.launch_arguments.clear();
  EXPECT_THROW(static_cast<void>(ros2_control_launch_command(empty)),
               manyforge::core::ProblemError);
  auto repeated = mock_artifacts(root.path());
  repeated.launch_arguments.push_back("frame_prefix:=x/");
  EXPECT_THROW(static_cast<void>(ros2_control_launch_command(repeated)),
               manyforge::core::ProblemError);
  // An empty value (e.g. an unprefixed component's `frame_prefix:=`)
  // is never passed: ros2 launch rejects it before the controller starts.
  auto empty_value = mock_artifacts(root.path());
  empty_value.launch_arguments.back() = "frame_prefix:=";
  EXPECT_THROW(static_cast<void>(ros2_control_launch_command(empty_value)),
               manyforge::core::ProblemError);
  auto unhashed = mock_artifacts(root.path());
  unhashed.controllers_sha256.clear();
  EXPECT_THROW(static_cast<void>(ros2_control_launch_command(unhashed)),
               manyforge::core::ProblemError);
}


// An Isaac tool (gripper-only) component runs its own launch: its
// description in its own namespace and, for an action transport, the bridge
// with its gripper_feedback budget. The description path never joins the
// identity; the bridge facts and the budget do.
TEST(ControllerLaunchCommand, IsaacToolCommandCarriesItsDescriptionAndBridge) {
  TemporaryRoot first;
  TemporaryRoot second;
  const auto artifacts = write_isaac_gripper_launch_artifacts(
      first.path(), "ur10e_gripper", isaac_tool_row(), "<robot name=\"tool\"/>", "tool/");
  EXPECT_EQ(artifacts.lane, ControllerLaunchLane::kIsaac);
  EXPECT_EQ(artifacts.runtime_namespace, "/manyforge/ur10e_gripper");
  EXPECT_TRUE(artifacts.controllers_file.empty());
  const IsaacGripperBridgeLane bridge{"robotiq_gripper_controller/gripper_cmd",
                                      "/isaac_gripper_state", "/isaac_joint_states",
                                      "isaac_robotiq_2f_140_gripper_bridge.yaml"};
  const auto command = isaac_gripper_launch_command(artifacts, bridge, 0.75);
  const std::vector<std::string> expected{
      "ros2", "launch", "manyforge_ros_bringup", "isaac_gripper.launch.py",
      "robot_description_file:=" + artifacts.robot_description_file.string(),
      "runtime_namespace:=/manyforge/ur10e_gripper",
      "frame_prefix:=tool/",
      "gripper_bridge_parameters:=isaac_robotiq_2f_140_gripper_bridge.yaml",
      "gripper_action_name:=robotiq_gripper_controller/gripper_cmd",
      "gripper_command_topic:=/isaac_gripper_state",
      "gripper_state_topic:=/isaac_joint_states",
      "gripper_state_freshness_timeout_s:=0.75"};
  EXPECT_EQ(command.argv, expected);
  EXPECT_EQ(command.lane, ControllerLaunchLane::kIsaac);
  EXPECT_EQ(command.controllable_component_id, "ur10e_gripper");
  EXPECT_TRUE(command.keep_across_apply);
  const auto same = isaac_gripper_launch_command(
      write_isaac_gripper_launch_artifacts(second.path(), "ur10e_gripper", isaac_tool_row(),
                                           "<robot name=\"tool\"/>", "tool/"),
      bridge, 0.75);
  EXPECT_NE(same.argv, command.argv);
  EXPECT_EQ(same.identity, command.identity);
  EXPECT_NE(isaac_gripper_launch_command(artifacts, bridge, 1.0).identity,
            command.identity);
  // A direct-effort transport (Lite6) starts no bridge and needs no budget.
  const auto direct = isaac_gripper_launch_command(artifacts, std::nullopt, std::nullopt);
  for (const auto &argument : direct.argv) {
    EXPECT_EQ(argument.rfind("gripper_", 0), std::string::npos) << argument;
  }
  EXPECT_NE(direct.identity, command.identity);
  EXPECT_THROW(static_cast<void>(isaac_gripper_launch_command(artifacts, bridge, std::nullopt)),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(isaac_gripper_launch_command(
                   mock_artifacts(first.path()), std::nullopt, std::nullopt)),
               manyforge::core::ProblemError);
}


/// A fake `ros2` on PATH: records its argv and descriptors, then runs until
/// interrupted (or exits at once when FAKE_LAUNCH_EXIT is set).
class FakeLaunch final {
public:
  FakeLaunch() {
    const auto bin = root_.path() / "bin";
    std::filesystem::create_directories(bin);
    const auto script = bin / "ros2";
    {
      std::ofstream out(script);
      out << "#!/bin/sh\n"
          << "out=\"" << (root_.path() / "out").string() << "\"\n"
          << "mkdir -p \"$out\"\n"
          << "printf '%s\\n' \"$@\" > \"$out/$$.args\"\n"
          << "ls /proc/$$/fd > \"$out/$$.fds\"\n"
          << "printf '%s' \"$ROS_LOG_DIR\" > \"$out/$$.roslog\"\n"
          << "printf '%s' \"$ROS_HOME\" > \"$out/$$.roshome\"\n"
          << "if [ -n \"$FAKE_LAUNCH_EXIT\" ]; then exit "
             "\"$FAKE_LAUNCH_EXIT\"; fi\n"
          << "trap 'exit 0' INT TERM\n"
          << "while :; do sleep 0.05; done\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    const char *path = std::getenv("PATH");
    previous_path_ = path == nullptr ? "" : path;
    ::setenv("PATH", (bin.string() + ":" + previous_path_).c_str(), 1);
  }
  ~FakeLaunch() {
    ::setenv("PATH", previous_path_.c_str(), 1);
    ::unsetenv("FAKE_LAUNCH_EXIT");
  }
  [[nodiscard]] const std::filesystem::path &root() const { return root_.path(); }
  [[nodiscard]] std::filesystem::path out(const int pid,
                                          const std::string &suffix) const {
    return root_.path() / "out" / (std::to_string(pid) + suffix);
  }
  [[nodiscard]] bool wait_for(const std::filesystem::path &path) const {
    for (int attempt = 0; attempt < 200; ++attempt) {
      if (std::filesystem::exists(path) &&
          std::filesystem::file_size(path) > 0U) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

private:
  TemporaryRoot root_;
  std::string previous_path_;
};

[[nodiscard]] bool alive(const int pid) { return ::kill(pid, 0) == 0; }

// Exec a fresh fixture host so it owns the real spawner thread. The test is a
// subreaper only while this isolated tree runs, allowing exact child reaping
// without depending on the container's PID 1. No ROS node or simulator starts.
class AbruptLaunchHost final {
public:
  AbruptLaunchHost(const std::filesystem::path &root, const std::string &role,
                  const std::string &selector)
      : root_(root) {
    if (::prctl(PR_GET_CHILD_SUBREAPER, &previous_subreaper_) != 0 ||
        ::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
      throw std::runtime_error("cannot prepare fixture subreaper");
    std::vector<std::string> environment;
    for (auto entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
      if (!std::string_view(*entry).starts_with("MANYFORGE_ABRUPT_LAUNCH_HOST_") &&
          !std::string_view(*entry).starts_with("GTEST_OUTPUT="))
        environment.emplace_back(*entry);
    }
    environment.push_back("MANYFORGE_ABRUPT_LAUNCH_HOST_ROOT=" + root.string());
    environment.push_back("MANYFORGE_ABRUPT_LAUNCH_HOST_ROLE=" + role);
    std::vector<char *> env;
    for (auto &entry : environment)
      env.push_back(entry.data());
    env.push_back(nullptr);
    std::string filter = "--gtest_filter=" + selector;
    char executable[] = "/proc/self/exe";
    char *args[]{executable, filter.data(), nullptr};
    host_pid_ = ::fork();
    if (host_pid_ == 0) {
      ::execve(executable, args, env.data());
      ::_exit(127);
    }
    if (host_pid_ < 0) {
      ::prctl(PR_SET_CHILD_SUBREAPER, previous_subreaper_);
      throw std::runtime_error("cannot start fixture host");
    }
  }
  ~AbruptLaunchHost() {
    cleanup(host_pid_);
    // After host/leader exit, surviving descendants belong to this subreaper.
    // waitpid checks actual parenthood before signalling any recorded PID.
    cleanup(read_pid("launch_pid"));
    cleanup(read_pid("child_pid"));
    ::prctl(PR_SET_CHILD_SUBREAPER, previous_subreaper_);
  }
  [[nodiscard]] int read_pid(const char *name) const {
    int pid = -1;
    std::istringstream(read_file(root_ / name)) >> pid;
    return pid;
  }
  [[nodiscard]] bool kill_host() {
    if (::kill(host_pid_, SIGKILL) != 0)
      return false;
    int status = 0;
    const auto pid = host_pid_;
    while (::waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR)
        return false;
    }
    host_pid_ = -1;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
  }
  [[nodiscard]] bool reap_launch() {
    const auto pid = read_pid("launch_pid");
    for (int attempt = 0; attempt < 200; ++attempt) {
      int status = 0;
      const auto result = ::waitpid(pid, &status, WNOHANG);
      const auto wait_errno = errno;
      if (result == pid || (result < 0 && wait_errno != EINTR)) {
        const auto wait_error = result < 0 ? wait_errno : 0;
        const char *evidence = ::getenv("MANYFORGE_ABRUPT_LAUNCH_EVIDENCE_ROOT");
        const auto directory = evidence == nullptr
                                   ? root_
                                   : std::filesystem::path(evidence) / root_.filename();
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        std::ofstream record(directory / "launch_wait_status.json");
        record << "{\"waitpid_result\":" << result
               << ",\"waitpid_errno\":" << wait_error
               << ",\"raw_status\":"
               << (result == pid ? std::to_string(status) : "null")
               << ",\"exited\":" << (result == pid && WIFEXITED(status) ? "true" : "false")
               << ",\"exit_code\":"
               << (result == pid && WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "null")
               << ",\"signaled\":" << (result == pid && WIFSIGNALED(status) ? "true" : "false")
               << ",\"signal\":"
               << (result == pid && WIFSIGNALED(status) ? std::to_string(WTERMSIG(status)) : "null")
               << "}\n";
        record.flush();
        if (error || !record)
          std::fprintf(stderr, "raw waitpid status capture failed\n");
      }
      // Diagnostic IO must not change the existing waitpid error predicate.
      errno = wait_errno;
      if (result == pid)
        return true; // Exact leader reaped; raw terminal status is reported above.
      if (result < 0 && errno != EINTR)
        return false;
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

private:
  static void cleanup(const int pid) {
    if (pid <= 0)
      return;
    int status = 0;
    if (::waitpid(pid, &status, WNOHANG) == 0) {
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
    }
  }
  std::filesystem::path root_;
  int previous_subreaper_{0};
  int host_pid_{-1};
};

void check_parent_death(const std::string &role, const std::string &selector,
                        const bool managed_shutdown,
                        const int extra_launch_sigints = 0) {
  if (const char *root_value = ::getenv("MANYFORGE_ABRUPT_LAUNCH_HOST_ROOT")) {
    const std::filesystem::path root(root_value);
    const std::string host_role(::getenv("MANYFORGE_ABRUPT_LAUNCH_HOST_ROLE"));
    ControllerLaunchSupervisor supervisor;
    int pid = -1;
    if (host_role == "sim_plc") {
      const auto plan = plan_simulated_plc(
          true, "plc_io",
          {{"ros_bool", "/plc_io/ready", std::nullopt}}, root / "sim_plc");
      pid = supervisor.ensure(simulated_plc_launch_command(*plan),
                              root / "artifacts")
                .process->pid();
    } else {
      auto command =
          host_role == "isaac"
              ? isaac_gripper_launch_command(isaac_artifacts(root), std::nullopt,
                                             std::nullopt)
              : ros2_control_launch_command(mock_artifacts(root));
      if (host_role == "other")
        command.argv[3] = "other_control.launch.py";
      if (host_role == "foreign_package")
        command.argv[2] = "other_bringup";
      if (host_role == "mismatched_lane")
        command.lane = ControllerLaunchLane::kIsaac;
      pid = supervisor.ensure(command, root / "artifacts").process->pid();
    }
    std::ofstream(root / "launch_pid") << pid;
    for (;;)
      ::pause();
  }
  FakeLaunch fake;
  const auto root = fake.root();
  struct EvidenceCapture final {
    std::filesystem::path root;
    ~EvidenceCapture() {
      const char *evidence = ::getenv("MANYFORGE_ABRUPT_LAUNCH_EVIDENCE_ROOT");
      if (evidence == nullptr)
        return;
      std::error_code error;
      const auto target = std::filesystem::path(evidence) / root.filename();
      std::filesystem::create_directories(target, error);
      if (!error)
        std::filesystem::copy(root, target,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_symlinks,
                              error);
      if (error)
        std::fprintf(stderr, "shutdown artifacts unavailable: %s\n",
                     error.message().c_str());
    }
  } evidence_capture{root};
  // Replace only this fixture's PATH entry. The installed launch SDK owns a
  // genuine ExecuteProcess child; the canonical robot launch files are unused.
  // Their first OpaqueFunction step (manyforge_ros_bringup/launch_signals.py,
  // keep_sigint_out_of_tasks) is mirrored here so the fixture launch handles a
  // repeated SIGINT like the product launches.
  std::ofstream(root / "bin/ros2") << R"PY(#!/usr/bin/python3
import ctypes
import os
from pathlib import Path
import sys
from launch import LaunchDescription, LaunchService
from launch.actions import ExecuteProcess, OpaqueFunction, RegisterEventHandler
from launch.event_handlers import OnProcessExit
root = Path(__file__).resolve().parent.parent
value = ctypes.c_int()
if ctypes.CDLL(None, use_errno=True).prctl(2, ctypes.byref(value), 0, 0, 0):
    raise OSError(ctypes.get_errno(), 'PR_GET_PDEATHSIG')
(root / 'parent_death_signal').write_text(str(value.value))
service = LaunchService(noninteractive=not sys.stdin.isatty())
(root / 'launch_pgid').write_text(str(os.getpgrp()))
child = ExecuteProcess(cmd=[sys.executable, str(root / 'child.py'), str(root)])
def child_exited(event, context):
    (root / 'child_exit_pid').write_text(str(event.pid))
    (root / 'child_exit_code').write_text(str(event.returncode))
def keep_sigint_out_of_tasks(context):
    import signal
    import threading
    if (context.asyncio_loop is not None
            and threading.current_thread() is threading.main_thread()
            and signal.getsignal(signal.SIGINT) is signal.default_int_handler):
        signal.signal(signal.SIGINT, lambda signum, frame: None)
service.include_launch_description(LaunchDescription([
    OpaqueFunction(function=keep_sigint_out_of_tasks),
    RegisterEventHandler(OnProcessExit(target_action=child, on_exit=child_exited)),
    child,
]))
result = service.run()
(root / 'launch_service_return').write_text(str(result))
sys.exit(result)
)PY";
  std::ofstream(root / "child.py") << R"PY(import os
from pathlib import Path
import signal
import sys
root = Path(sys.argv[1])
def interrupted(signum, frame):
    (root / 'child_signal').write_text(str(signum))
    sys.exit(0)
signal.signal(signal.SIGINT, interrupted)
(root / 'child_pgid').write_text(str(os.getpgrp()))
(root / 'child_pid').write_text(str(os.getpid()))
while True:
    signal.pause()
)PY";
  AbruptLaunchHost host(root, role, selector);
  ASSERT_TRUE(fake.wait_for(root / "launch_pid"));
  ASSERT_TRUE(fake.wait_for(root / "child_pid"));
  ASSERT_TRUE(fake.wait_for(root / "parent_death_signal"));
  ASSERT_TRUE(fake.wait_for(root / "launch_pgid"));
  ASSERT_TRUE(fake.wait_for(root / "child_pgid"));
  const auto launch_group = host.read_pid("launch_pgid");
  const auto child_group = host.read_pid("child_pgid");
  ASSERT_GT(launch_group, 0);
  ASSERT_GT(child_group, 0);
  ASSERT_NE(launch_group, ::getpgrp());
  ASSERT_NE(child_group, ::getpgrp());
  const auto expected = managed_shutdown ? SIGINT : SIGTERM;
  EXPECT_EQ(read_file(root / "parent_death_signal"), std::to_string(expected));
  ::testing::Test::RecordProperty("parent_death_signal", expected);
  ASSERT_TRUE(host.kill_host());
  // The kernel repeats PR_SET_PDEATHSIG when the launch is reparented while a
  // multi-threaded host exits; the regression case adds that burst explicitly,
  // spaced so each lands while launch may still be handling the previous one.
  for (int extra = 0; extra < extra_launch_sigints; ++extra) {
    std::this_thread::sleep_for(300us);
    ASSERT_EQ(::kill(host.read_pid("launch_pid"), SIGINT), 0);
  }
  ::testing::Test::RecordProperty("host_exit_signal", SIGKILL);
  if (managed_shutdown) {
    ASSERT_TRUE(fake.wait_for(root / "child_signal"));
    EXPECT_EQ(read_file(root / "child_signal"), std::to_string(SIGINT));
    ASSERT_TRUE(host.reap_launch());
    ASSERT_TRUE(fake.wait_for(root / "child_exit_code"));
    EXPECT_EQ(host.read_pid("child_exit_pid"), host.read_pid("child_pid"));
    EXPECT_EQ(read_file(root / "child_exit_code"), "0");
    // The service return is separate from interpreter finalization/stdio exit.
    ASSERT_TRUE(fake.wait_for(root / "launch_service_return"));
    ::testing::Test::RecordProperty("launch_service_return",
                                   read_file(root / "launch_service_return"));
    for (const auto group : {launch_group, child_group}) {
      errno = 0;
      const auto result = ::kill(-group, 0);
      const auto group_error = errno;
      EXPECT_EQ(result, -1) << "surviving process group " << group;
      EXPECT_EQ(group_error, ESRCH) << "process group " << group;
      std::ofstream(root / ("group_" + std::to_string(group) + "_status"))
          << result << " " << group_error;
    }
    // The launch SDK must have reaped its managed child before exiting.
    EXPECT_FALSE(alive(host.read_pid("child_pid")));
    ::testing::Test::RecordProperty("managed_child_signal", SIGINT);
  }
}

TEST(ControllerLaunchSupervisor, MockParentDeathInterruptsManagedLaunchChild) {
  check_parent_death("mock", "ControllerLaunchSupervisor."
                             "MockParentDeathInterruptsManagedLaunchChild",
                     true);
}

TEST(ControllerLaunchSupervisor, IsaacParentDeathInterruptsManagedLaunchChild) {
  check_parent_death("isaac", "ControllerLaunchSupervisor."
                              "IsaacParentDeathInterruptsManagedLaunchChild",
                     true);
}

TEST(ControllerLaunchSupervisor,
     SimulatedPlcParentDeathInterruptsManagedLaunchChild) {
  check_parent_death("sim_plc",
                     "ControllerLaunchSupervisor."
                     "SimulatedPlcParentDeathInterruptsManagedLaunchChild",
                     true);
}

TEST(ControllerLaunchSupervisor, OtherLaunchRolesKeepParentDeathSigterm) {
  for (const auto *role : {"other", "foreign_package", "mismatched_lane"}) {
    SCOPED_TRACE(role);
    check_parent_death(role, "ControllerLaunchSupervisor."
                             "OtherLaunchRolesKeepParentDeathSigterm",
                       false);
  }
}

TEST(ControllerLaunchSupervisor,
     RepeatedParentDeathSigintStillInterruptsManagedLaunchChild) {
  // sim-plc-flake-01: a second SIGINT while launch handles the first must not
  // drop its Shutdown (child never interrupted) or keep the launch alive.
  check_parent_death("mock",
                     "ControllerLaunchSupervisor."
                     "RepeatedParentDeathSigintStillInterruptsManagedLaunchChild",
                     true, 2);
}

// A node in the fake launch's process group. The test keeps parenthood so it
// can reap the probe and assert actual termination even under container PID 1.
class GroupChild final {
public:
  explicit GroupChild(const int group_id, const bool ignore_interrupt = true) {
    int ready[2];
    if (::pipe(ready) != 0)
      throw std::runtime_error("cannot create group child pipe");
    pid_ = ::fork();
    if (pid_ == 0) {
      ::close(ready[0]);
      const char joined = ::setpgid(0, group_id) == 0 ? '1' : '0';
      ::signal(SIGINT, ignore_interrupt ? SIG_IGN : SIG_DFL);
      ::signal(SIGTERM, SIG_IGN);
      const auto ignored = ::write(ready[1], &joined, 1U);
      static_cast<void>(ignored);
      ::close(ready[1]);
      if (joined != '1')
        ::_exit(1);
      while (true)
        ::pause();
    }
    ::close(ready[1]);
    char joined = '0';
    const auto received = ::read(ready[0], &joined, 1U);
    ::close(ready[0]);
    if (pid_ < 0 || received != 1 || joined != '1') {
      if (pid_ > 0) {
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
      }
      throw std::runtime_error("cannot join fake launch process group");
    }
  }
  ~GroupChild() {
    if (pid_ > 0 && !reaped_) {
      ::kill(pid_, SIGKILL);
      while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
    }
  }
  [[nodiscard]] bool running() const { return ::kill(pid_, 0) == 0; }
  // SIGSTOP and wait until the child is stopped (`T`), as a hung node.
  [[nodiscard]] bool stop() const {
    if (::kill(pid_, SIGSTOP) != 0)
      return false;
    for (int attempt = 0; attempt < 200; ++attempt) {
      std::ifstream stat("/proc/" + std::to_string(pid_) + "/stat");
      std::string line;
      std::getline(stat, line);
      const auto end = line.rfind(')');
      if (end != std::string::npos && end + 2U < line.size() && line[end + 2U] == 'T')
        return true;
      std::this_thread::sleep_for(5ms);
    }
    return false;
  }
  [[nodiscard]] bool reap_killed() { return reap_signal(SIGKILL); }
  [[nodiscard]] bool reap_signal(const int expected_signal) {
    int status = 0;
    for (int attempt = 0; attempt < 200; ++attempt) {
      const auto result = ::waitpid(pid_, &status, WNOHANG);
      if (result == pid_) {
        reaped_ = true;
        return WIFSIGNALED(status) && WTERMSIG(status) == expected_signal;
      }
      if (result < 0)
        return false;
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

private:
  int pid_{-1};
  bool reaped_{false};
};

// An invalid artifacts root is refused before the predecessor is stopped: a
// replacement that cannot be spawned never ends the running launch.
TEST(ControllerLaunchSupervisor, AnInvalidArtifactsRootIsRefusedBeforeThePredecessorStops) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  const auto first = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root() / "epoch-1")), log);
  ASSERT_EQ(first.decision, ControllerLaunchDecision::kStart);
  const auto changed = ros2_control_launch_command(
      mock_artifacts(fake.root() / "epoch-2", "sha256:changed"));
  try {
    static_cast<void>(supervisor.ensure(changed, "relative/artifacts"));
    FAIL() << "a relative artifacts root was accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "artifacts_root");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::invalid_value);
  }
  EXPECT_FALSE(first.process->exited().has_value());
  EXPECT_TRUE(alive(first.process->pid()));
  EXPECT_THROW(static_cast<void>(ControllerLaunchSupervisor::fault_source(nullptr)),
               manyforge::core::ProblemError);
  supervisor.stop_all();
}

TEST(ControllerLaunchSupervisor, StartsKeepsAndRestartsOneLaunchPerComponent) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  const auto first_command =
      ros2_control_launch_command(mock_artifacts(fake.root() / "epoch-1"));
  const auto first = supervisor.ensure(first_command, log);
  EXPECT_EQ(first.decision, ControllerLaunchDecision::kStart);
  ASSERT_TRUE(fake.wait_for(fake.out(first.process->pid(), ".args")));
  std::vector<std::string> recorded;
  {
    std::istringstream lines(read_file(fake.out(first.process->pid(), ".args")));
    for (std::string line; std::getline(lines, line);) recorded.push_back(line);
  }
  // The started occurrence's manager name is the launch's one added argument.
  auto expected_argv = std::vector<std::string>(first_command.argv.begin() + 1,
                                                first_command.argv.end());
  expected_argv.push_back("controller_manager_name:=controller_manager_g1");
  EXPECT_EQ(recorded, expected_argv);
  EXPECT_EQ(first.process->controller_manager(), "/manyforge/dual_lite6/controller_manager_g1");
  EXPECT_EQ(read_file(first_command.started_controllers_file),
            "/manyforge/dual_lite6/controller_manager_g1:\n  ros__parameters:\n"
            "    update_rate: 100\n");
  // The configured command, its identity without the started name.
  EXPECT_EQ(first.process->command().argv, first_command.argv);
  EXPECT_EQ(first_command.identity.find("controller_manager"), std::string::npos);

  // Same robot and description at the next activation keeps the process
  // even though the artifacts were written below another epoch.
  const auto kept = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root() / "epoch-2")),
      log);
  EXPECT_EQ(kept.decision, ControllerLaunchDecision::kKeep);
  EXPECT_EQ(kept.process, first.process);
  EXPECT_TRUE(alive(first.process->pid()));
  // A kept launch keeps its manager's name.
  EXPECT_EQ(kept.process->controller_manager(), "/manyforge/dual_lite6/controller_manager_g1");

  // A changed description replaces it: the predecessor ends first.
  const auto changed = supervisor.ensure(
      ros2_control_launch_command(
          mock_artifacts(fake.root() / "epoch-3", "sha256:changed")),
      log);
  EXPECT_EQ(changed.decision, ControllerLaunchDecision::kRestart);
  EXPECT_NE(changed.process->pid(), first.process->pid());
  EXPECT_TRUE(first.process->exited().has_value());
  // Each start has its own manager name, never a predecessor's.
  EXPECT_EQ(changed.process->controller_manager(), "/manyforge/dual_lite6/controller_manager_g2");
  // An ordered stop is not a component failure.
  EXPECT_FALSE(ControllerLaunchSupervisor::fault_source(first.process)()
                   .has_value());
  ASSERT_TRUE(supervisor.observe("dual_lite6").has_value());
  EXPECT_TRUE(supervisor.observe("dual_lite6")->running);
  EXPECT_FALSE(supervisor.observe("dual_lite6")->load_ended);
  EXPECT_TRUE(owned_launch_live(changed.process.get(), true, false));

  // Its controller load refused (or unknown): the unchanged command at the
  // next Apply restarts it (OD-597 (12)).
  ASSERT_TRUE(changed.process->controller_load()->Begin());
  changed.process->controller_load()->Finish(false);
  EXPECT_TRUE(supervisor.observe("dual_lite6")->load_ended);
  // Not an Apply keeper: the next Apply rebuilds its component.
  EXPECT_FALSE(owned_launch_live(changed.process.get(), true, false));
  const auto relaunched = supervisor.ensure(
      ros2_control_launch_command(
          mock_artifacts(fake.root() / "epoch-4", "sha256:changed")),
      log);
  EXPECT_EQ(relaunched.decision, ControllerLaunchDecision::kRestart);
  EXPECT_TRUE(changed.process->exited().has_value());
  EXPECT_EQ(relaunched.process->controller_load()->load(), ControllerLoad::kPending);
  EXPECT_EQ(relaunched.process->controller_manager(),
            "/manyforge/dual_lite6/controller_manager_g3");

  // A driver restart is a start too: the next generation.
  const auto restarted = supervisor.restart(relaunched.process, "Driver restart");
  EXPECT_EQ(restarted.process->controller_manager(),
            "/manyforge/dual_lite6/controller_manager_g4");
  EXPECT_EQ(restarted.process->command().identity, relaunched.process->command().identity);

  supervisor.stop_all();
  EXPECT_TRUE(restarted.process->exited().has_value());
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());

  // Removed and started again within this host: the generation goes on.
  const auto readded = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root() / "epoch-5")), log);
  EXPECT_EQ(readded.decision, ControllerLaunchDecision::kStart);
  EXPECT_EQ(readded.process->controller_manager(),
            "/manyforge/dual_lite6/controller_manager_g5");
  // Another component counts its own starts.
  const auto other = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root() / "epoch-5", "sha256:aa", "tool")),
      log);
  EXPECT_EQ(other.process->controller_manager(), "/manyforge/tool/controller_manager_g1");
  supervisor.stop_all();
}


TEST(ControllerLaunchSupervisor,
     PrivateRosLogEnvironmentFollowsActualOccurrenceAndRosHomeIsTheHosts) {
  FakeLaunch fake;
  const auto inherited_home = std::getenv("ROS_HOME");
  struct RestoreRosHome final {
    std::optional<std::string> previous;
    ~RestoreRosHome() {
      if (previous)
        ::setenv("ROS_HOME", previous->c_str(), 1);
      else
        ::unsetenv("ROS_HOME");
    }
  } restore_home{inherited_home == nullptr
                     ? std::optional<std::string>()
                     : std::optional<std::string>(inherited_home)};
  const auto shared_home = fake.root() / "execution-run" / "ros-home";
  std::filesystem::create_directories(shared_home);
  ASSERT_EQ(::setenv("ROS_HOME", shared_home.c_str(), 1), 0);
  ControllerLaunchSupervisor supervisor(100ms);
  const auto inherited = std::getenv("ROS_LOG_DIR");
  const auto host_value = inherited == nullptr
                              ? std::optional<std::string>()
                              : std::optional<std::string>(inherited);
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto first_root = fake.root() / "first-artifacts";
  const auto second_root = fake.root() / "second-artifacts";
  const auto first = supervisor.ensure(command, first_root);
  ASSERT_TRUE(fake.wait_for(fake.out(first.process->pid(), ".roslog")));
  ASSERT_TRUE(fake.wait_for(fake.out(first.process->pid(), ".roshome")));
  EXPECT_EQ(read_file(fake.out(first.process->pid(), ".roslog")),
            (first_root / "ros").string());
  // The host's ROS home (OD-488 (6): no per-launch home without spawners).
  EXPECT_EQ(read_file(fake.out(first.process->pid(), ".roshome")), shared_home.string());
  EXPECT_FALSE(std::filesystem::exists(first_root / "ros-home"));
  // A new occurrence's controllers are not loaded yet; the host loads them.
  EXPECT_EQ(first.process->controller_load()->load(), ControllerLoad::kPending);
  ASSERT_TRUE(first.process->controller_load()->Begin());
  first.process->controller_load()->Finish(true);
  const auto kept = supervisor.ensure(command, second_root);
  EXPECT_EQ(kept.process, first.process);
  // A kept launch stays loaded across Apply.
  EXPECT_EQ(kept.process->controller_load()->load(), ControllerLoad::kLoaded);
  EXPECT_FALSE(std::filesystem::exists(second_root));
  EXPECT_TRUE(std::filesystem::is_directory(first_root / "ros"));
  const auto after = std::getenv("ROS_LOG_DIR");
  EXPECT_EQ(after == nullptr ? std::optional<std::string>()
                             : std::optional<std::string>(after),
            host_value);
  auto replacement_command = command;
  replacement_command.identity += ".replacement";
  const auto restarted = supervisor.ensure(replacement_command, second_root);
  EXPECT_EQ(restarted.decision, ControllerLaunchDecision::kRestart);
  ASSERT_TRUE(fake.wait_for(fake.out(restarted.process->pid(), ".roslog")));
  ASSERT_TRUE(fake.wait_for(fake.out(restarted.process->pid(), ".roshome")));
  EXPECT_EQ(read_file(fake.out(restarted.process->pid(), ".roslog")),
            (second_root / "ros").string());
  EXPECT_EQ(read_file(fake.out(restarted.process->pid(), ".roshome")), shared_home.string());
  // A restart is a new occurrence with its own pending load.
  EXPECT_NE(restarted.process->controller_load(), first.process->controller_load());
  EXPECT_EQ(restarted.process->controller_load()->load(), ControllerLoad::kPending);
  ASSERT_NE(std::getenv("ROS_HOME"), nullptr);
  EXPECT_EQ(std::string(std::getenv("ROS_HOME")), shared_home.string());
  EXPECT_TRUE(supervisor.discard_candidate(restarted));
  EXPECT_EQ(first.process->exit_evidence()->upstream_log_directory,
            first_root / "ros");
}

TEST(ControllerLaunchSupervisor,
     InvalidArtifactRootRefusesBeforeProcessEffects) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  EXPECT_THROW(static_cast<void>(supervisor.ensure(command, {})),
               manyforge::core::ProblemError);
  EXPECT_THROW(
      static_cast<void>(supervisor.ensure(command, "relative-artifacts")),
      manyforge::core::ProblemError);
  EXPECT_FALSE(
      supervisor.observe(command.controllable_component_id).has_value());
  EXPECT_FALSE(std::filesystem::exists(fake.root() / "out"));
  const auto original =
      supervisor.ensure(command, fake.root() / "original-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(original.process->pid(), ".args")));
  auto changed = command;
  changed.identity += " changed";
  const auto blocked = fake.root() / "blocked-artifacts";
  {
    std::ofstream file(blocked);
    file << "a regular file cannot be a writable artifact directory";
  }
  EXPECT_THROW(static_cast<void>(supervisor.ensure(changed, {})),
               manyforge::core::ProblemError);
  EXPECT_THROW(static_cast<void>(supervisor.ensure(changed, blocked)),
               manyforge::core::ProblemError);
  EXPECT_TRUE(alive(original.process->pid()));
  const auto observed = supervisor.observe(command.controllable_component_id);
  ASSERT_TRUE(observed.has_value());
  EXPECT_EQ(observed->identity, original.process->command().identity);
  EXPECT_TRUE(observed->running);
}

TEST(ControllerLaunchSupervisor,
     DiscardCandidatePreservesBorrowedAndSupersedingProcesses) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto candidate = supervisor.ensure(command, log);
  ASSERT_TRUE(fake.wait_for(fake.out(candidate.process->pid(), ".args")));
  const auto borrowed = supervisor.ensure(command, log);
  ASSERT_EQ(borrowed.decision, ControllerLaunchDecision::kKeep);
  EXPECT_FALSE(supervisor.discard_candidate(borrowed));
  EXPECT_FALSE(supervisor.discard_candidate(
      {ControllerLaunchDecision::kStart, nullptr}));
  EXPECT_TRUE(alive(candidate.process->pid()));

  const auto peer =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:aa", "dual_ur5e")),
                        fake.root() / "peer.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(peer.process->pid(), ".args")));
  EXPECT_TRUE(supervisor.discard_candidate(candidate));
  EXPECT_FALSE(supervisor.discard_candidate(candidate));
  EXPECT_TRUE(candidate.process->exited().has_value());
  EXPECT_FALSE(ControllerLaunchSupervisor::fault_source(candidate.process)()
                   .has_value());
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
  EXPECT_TRUE(alive(peer.process->pid()));

  // Even a new process with the same launch identity is a different occurrence.
  const auto successor = supervisor.ensure(command, log);
  ASSERT_TRUE(fake.wait_for(fake.out(successor.process->pid(), ".args")));
  EXPECT_EQ(successor.process->command().identity,
            candidate.process->command().identity);
  EXPECT_FALSE(supervisor.discard_candidate(candidate));
  EXPECT_TRUE(alive(successor.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
  EXPECT_TRUE(supervisor.observe("dual_lite6")->running);
}

TEST(ControllerLaunchSupervisor,
     DiscardSupersededRestartCandidateCannotStopTheCurrentLaunch) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  const auto first = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())), log);
  const auto restarted =
      supervisor.ensure(ros2_control_launch_command(
                            mock_artifacts(fake.root(), "sha256:changed")),
                        log);
  ASSERT_EQ(restarted.decision, ControllerLaunchDecision::kRestart);
  ASSERT_TRUE(fake.wait_for(fake.out(restarted.process->pid(), ".args")));
  const auto peer =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:peer", "dual_ur5e")),
                        fake.root() / "failed-replace-peer.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(peer.process->pid(), ".args")));
  EXPECT_FALSE(supervisor.discard_candidate(first));
  EXPECT_TRUE(alive(restarted.process->pid()));
  // Failed candidate installation discards the replacement after the original
  // occurrence was retired. Strong receipts remain pinned through cleanup.
  EXPECT_TRUE(supervisor.discard_candidate(restarted));
  EXPECT_TRUE(first.process->exited().has_value());
  EXPECT_TRUE(restarted.process->exited().has_value());
  EXPECT_FALSE(alive(first.process->pid()));
  EXPECT_FALSE(alive(restarted.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
  EXPECT_TRUE(supervisor.component_output_counters("dual_lite6").has_value());
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
  EXPECT_NE(first.process->command().identity,
            restarted.process->command().identity);
  EXPECT_FALSE(
      ControllerLaunchSupervisor::fault_source(first.process)().has_value());
  EXPECT_FALSE(ControllerLaunchSupervisor::fault_source(restarted.process)()
                   .has_value());
}

TEST(ControllerLaunchSupervisor, AnExitedLaunchIsAFaultAndIsNeverRestartedByItself) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto started =
      supervisor.ensure(command, fake.root() / "launch.artifacts");
  const auto fault = ControllerLaunchSupervisor::fault_source(started.process);
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  EXPECT_FALSE(fault().has_value());

  // The launch dies while the cell is active.
  ASSERT_EQ(::kill(-started.process->pid(), SIGKILL), 0);
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 200 && !reason.has_value(); ++attempt) {
    reason = fault();
    if (!reason.has_value()) std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_NE(reason->find("controller_launch_exited"), std::string::npos);
  EXPECT_NE(reason->find("signal 9"), std::string::npos);
  // Nothing restarted it.
  ASSERT_TRUE(supervisor.observe("dual_lite6").has_value());
  EXPECT_FALSE(supervisor.observe("dual_lite6")->running);
  EXPECT_TRUE(fault().has_value());

  // The next activation of the component starts a new launch.
  const auto again =
      supervisor.ensure(command, fake.root() / "launch.artifacts");
  EXPECT_EQ(again.decision, ControllerLaunchDecision::kRestart);
  EXPECT_NE(again.process->pid(), started.process->pid());
  EXPECT_TRUE(supervisor.observe("dual_lite6")->running);
}

TEST(ControllerLaunchSupervisor, ALeaderExitWakesItsWatchers) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  const auto woken = std::make_shared<std::promise<void>>();
  auto awakened = woken->get_future();
  const auto watch = std::make_shared<const std::function<void()>>([woken] { woken->set_value(); });
  started.process->watch_exit(watch);
  EXPECT_EQ(awakened.wait_for(0s), std::future_status::timeout);
  ASSERT_EQ(::kill(-started.process->pid(), SIGKILL), 0);
  ASSERT_EQ(awakened.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(started.process->exited().has_value());

  int late = 0;
  started.process->watch_exit(std::make_shared<const std::function<void()>>([&] { ++late; }));
  EXPECT_EQ(late, 1);
}

// OD-663: the launch's PR_SET_PDEATHSIG follows the process-wide spawn thread,
// not the thread whose ensure started it.
TEST(ControllerLaunchSupervisor, ALaunchOutlivesTheThreadWhoseEnsureStartedIt) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  std::shared_ptr<ControllerLaunchProcess> process;
  std::thread starter([&] {
    process = supervisor
                  .ensure(ros2_control_launch_command(mock_artifacts(fake.root())),
                          fake.root() / "launch.artifacts")
                  .process;
  });
  starter.join();
  ASSERT_NE(process, nullptr);
  ASSERT_TRUE(fake.wait_for(fake.out(process->pid(), ".args")));
  // The signal of an ended spawning thread is sent after join returns: give
  // it time to land.
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(process->exited().has_value());
  ASSERT_TRUE(supervisor.observe("dual_lite6").has_value());
  EXPECT_TRUE(supervisor.observe("dual_lite6")->running);
}

TEST(ControllerLaunchOutputTail, KeepsTheLastLinesWithinTheByteBoundOnACharacterBoundary) {
  EXPECT_EQ(LaunchOutputTailDetail("").text, "");
  EXPECT_FALSE(LaunchOutputTailDetail("").cut);
  EXPECT_EQ(LaunchOutputTailDetail("\n \r\n").text, "");
  EXPECT_EQ(LaunchOutputTailDetail("first\nlast line\n\n").text, "first\nlast line");
  EXPECT_FALSE(LaunchOutputTailDetail("first\nlast line\n\n").cut);

  std::string lines;
  for (int index = 0; index < 50; ++index) lines += "line " + std::to_string(index) + "\n";
  const auto last_tail = LaunchOutputTailDetail(lines);
  EXPECT_TRUE(last_tail.cut);
  const auto &last_lines = last_tail.text;
  EXPECT_EQ(std::count(last_lines.begin(), last_lines.end(), '\n'),
            static_cast<std::ptrdiff_t>(kLaunchOutputTailLines - 1U));
  EXPECT_TRUE(last_lines.starts_with("line 10\n"));
  EXPECT_TRUE(last_lines.ends_with("line 49"));

  // 5000 bytes of two-byte characters: the cut never splits one.
  std::string wide;
  for (int index = 0; index < 2500; ++index) wide += "\xc3\xa9";
  const auto bounded_tail = LaunchOutputTailDetail(wide);
  EXPECT_TRUE(bounded_tail.cut);
  const auto &bounded = bounded_tail.text;
  EXPECT_LE(bounded.size(), kLaunchOutputTailBytes);
  EXPECT_GE(bounded.size(), kLaunchOutputTailBytes - 1U);
  EXPECT_EQ(static_cast<unsigned char>(bounded.front()), 0xc3U);

  // OD-552: text that is not NFC is normalized and kept; an invalid byte is
  // kept as `\xNN`; the front cut never starts inside an escape.
  EXPECT_EQ(LaunchOutputTailDetail("Cafe\xcc\x81").text, "Caf\xc3\xa9");
  EXPECT_FALSE(LaunchOutputTailDetail("Cafe\xcc\x81").cut);
  EXPECT_EQ(LaunchOutputTailDetail("temp \xb0").text, "temp \\xB0");
  EXPECT_FALSE(LaunchOutputTailDetail("temp \xb0").cut);
  std::string escapes;
  for (std::size_t index = 0; index < kLaunchOutputTailBytes; ++index) escapes += "\xff";
  escapes += "z";  // the byte bound then falls one byte into an escape
  const auto escaped_tail = LaunchOutputTailDetail(escapes);
  EXPECT_TRUE(escaped_tail.cut);
  EXPECT_EQ(escaped_tail.text.size(), kLaunchOutputTailBytes - 3U);
  EXPECT_TRUE(escaped_tail.text.starts_with("\\xFF"));
  EXPECT_TRUE(escaped_tail.text.ends_with("\\xFFz"));
}

TEST(ControllerLaunchOutputTail, DisplayCutPreservesTheExceptionAndMarksTheCut) {
  const std::string exception = "[assistant_host-1] ModuleNotFoundError: No module named 'fastapi'";
  const std::string footer =
      "\n[assistant_host-1] assistant_bridge_exited: returncode=1\n"
      "[ERROR] [assistant_host-1]: process has died [pid 379, exit code 1, cmd 'assistant_host --ros-args ...']";
  const std::string traceback = "[assistant_host-1] Traceback (most recent call last):\n[assistant_host-1]   " +
                                std::string(1500U, 'x') + "\n" + exception + footer;
  const auto retained = LaunchOutputTailDetail(traceback);
  ASSERT_FALSE(retained.cut);
  ASSERT_EQ(retained.text, traceback);

  const auto display = CutOutputTail(retained);
  EXPECT_TRUE(display.cut);
  EXPECT_EQ(display.text.size(), manyforge::link::kExternalTextBytes);
  EXPECT_TRUE(display.text.ends_with(exception + footer));
  EXPECT_EQ(retained.text, traceback);
}

TEST(ControllerLaunchOutputTail, ExceptionRespectsTheCallersByteLimit) {
  const auto output = std::string("Error: driver failed\n") + std::string(2000U, 'x');
  const auto detail = LaunchOutputTailDetail(output, 64U);
  EXPECT_TRUE(detail.cut);
  EXPECT_TRUE(detail.text.starts_with("Error: driver failed\n[... output cut ...]\n"));
  EXPECT_EQ(detail.text.size(), 64U);
  EXPECT_EQ(LaunchOutputTailDetail(output, 6U).text, "failed");
  EXPECT_TRUE(LaunchOutputTailDetail(output, 0U).text.empty());
}

TEST(ControllerLaunchOutputTail, ExceptionsSurviveNoiseBeyondBothCuts) {
  const std::string noise = std::string(kLaunchOutputTailBytes + 1U, 'x') + "\nlast output";
  struct Case {
    std::string_view output;
    std::string_view exception;
  };
  for (const auto& test : {
           Case{"Traceback (most recent call last):\n  File \"old.py\", line 1\nValueError: earlier\n"
                "[assistant_host-1] Traceback (most recent call last):\n"
                "[assistant_host-1]   File \"bridge.py\", line 26\n"
                "[assistant_host-1] KeyboardInterrupt\nerror: later incidental diagnostic\n",
                "[assistant_host-1] KeyboardInterrupt"},
           Case{"[node-1] terminate called after throwing an instance of 'std::runtime_error'\n"
                "[node-1]   what():  driver failure\n",
                "[node-1] terminate called after throwing an instance of 'std::runtime_error'\n"
                "[node-1]   what():  driver failure"},
           Case{"Error: earlier\nerror: final diagnostic\n", "error: final diagnostic"},
           Case{"Error: only diagnostic\n", "Error: only diagnostic"},
       }) {
    SCOPED_TRACE(test.output);
    const auto detail = LaunchOutputTailDetail(std::string(test.output) + noise);
    EXPECT_TRUE(detail.cut);
    const auto shown = CutOutputTail(detail);
    EXPECT_TRUE(shown.cut);
    EXPECT_LE(shown.text.size(), manyforge::link::kExternalTextBytes);
    EXPECT_TRUE(shown.text.starts_with(std::string(test.exception) + "\n[... output cut ...]\n"));
    EXPECT_TRUE(shown.text.ends_with("last output"));
  }
}

TEST(ControllerLaunchOutputTail, ExceptionAndMarkerCountTowardTheLineBound) {
  std::string output = "terminate called after throwing an instance of 'std::runtime_error'\n"
                       "  what(): driver failure\n";
  for (int i = 0; i < 80; ++i) output += "noise " + std::to_string(i) + "\n";
  const auto shown = CutOutputTail(LaunchOutputTailDetail(output));
  EXPECT_TRUE(shown.cut);
  EXPECT_TRUE(shown.text.starts_with("terminate called after throwing"));
  EXPECT_EQ(std::count(shown.text.begin(), shown.text.end(), '\n'), kLaunchOutputTailLines - 1U);
  EXPECT_TRUE(shown.text.ends_with("noise 79"));
}

TEST(ControllerLaunchOutputTail, DisplayCutRespectsBoundariesAndExistingCut) {
  const auto utf8 = LaunchOutputTailDetail("a\xc3\xa9" "end");
  EXPECT_EQ(CutOutputTail(utf8, 4U).text, "end");
  EXPECT_TRUE(CutOutputTail(utf8, 4U).cut);
  const auto escaped = LaunchOutputTailDetail("a\xff" "end");
  EXPECT_EQ(CutOutputTail(escaped, 6U).text, "end");
  EXPECT_TRUE(CutOutputTail(escaped, 6U).cut);
  EXPECT_EQ(CutOutputTail(escaped, 0U).text, "");
  EXPECT_TRUE(CutOutputTail(escaped, 0U).cut);
  EXPECT_EQ(CutOutputTail(escaped).text, escaped.text);
  EXPECT_FALSE(CutOutputTail(escaped).cut);
  EXPECT_TRUE(CutOutputTail(CutOutputTail(escaped, 6U)).cut);
}

TEST(ControllerLaunchSupervisor, StartHeaderBoundsDisplayButRetainsFullLaunchIdentity) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  auto command = ros2_control_launch_command(mock_artifacts(fake.root()));
  command.identity.clear();
  for (int repeat = 0; repeat < 1000; ++repeat) command.identity += "Café\\\"\n";
  const auto started = supervisor.ensure(command, fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  const auto tail = started.process->output_snapshot().tail;
  EXPECT_NE(tail.find("[truncated]"), std::string::npos);
  const auto field_begin = tail.find(" launch_identity=");
  ASSERT_NE(field_begin, std::string::npos);
  const auto value_begin = field_begin + std::string(" launch_identity=").size();
  const auto value_end = tail.find('\n', value_begin);
  ASSERT_NE(value_end, std::string::npos);
  const auto rendered = tail.substr(value_begin, value_end - value_begin);
  EXPECT_LE(rendered.size(), 4096U);
  EXPECT_TRUE(rendered.ends_with("[truncated]\""));
  std::istringstream quoted_field(rendered);
  std::string decoded;
  quoted_field >> std::quoted(decoded);
  EXPECT_TRUE(quoted_field);
  quoted_field >> std::ws;
  EXPECT_TRUE(quoted_field.eof());
  EXPECT_TRUE(decoded.ends_with("[truncated]"));

  EXPECT_EQ(tail.find(command.identity), std::string::npos);
  EXPECT_EQ(started.process->command().identity, command.identity);
  started.process->stop(100ms);
  const auto evidence = started.process->exit_evidence();
  ASSERT_TRUE(evidence);
  EXPECT_EQ(evidence->launch_identity, command.identity);
}

TEST(ControllerLaunchSupervisor,
     ExitEvidenceAndCclcCorrelationAreCapturedOnceInMemory) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto log = fake.root() / "launch.artifacts";
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto started =
      supervisor.ensure(command, log, "Bootstrap runtime_epoch=epoch.1");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  {
    std::ofstream output(log / "existing-output.log", std::ios::app);
    output << "preserve earlier launch output\n";
    for (int index = 0; index < 24; ++index)
      output << "diagnostic line " << index << "\n";
    output << std::string(5000U, 'x') << "\nlast crash detail\n";
  }
  const auto before_fault = read_file(log / "existing-output.log");
  int context_reads = 0;
  started.process->update_request_context(
      "apply_id=apply.7 apply_generation=7");
  ControllerLaunchReadinessEvidence readiness;
  readiness.known = true;
  readiness.controller_bound = true;
  readiness.arm_controller_active = true;
  readiness.controller_manager_present = true;
  readiness.controller_observed = true;
  readiness.controller_loaded = true;
  readiness.hardware_ready = true;
  readiness.joint_sample_available = true;
  readiness.binding_epoch = 17U;
  readiness.sample_age_ns = 1234;
  const auto fault =
      ControllerLaunchSupervisor::fault_source(started.process, [&] {
        ++context_reads;
        // Re-entry proves the callback is outside the process lock.
        EXPECT_TRUE(started.process->exit_evidence().has_value());
        return readiness;
      });
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 200 && !reason; ++attempt) {
    reason = fault();
    if (!reason)
      std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_LE(reason->size(), 1024U);
  EXPECT_NE(reason->find("signal 9"), std::string::npos);
  EXPECT_NE(reason->find("component=\"dual_lite6\""), std::string::npos);
  EXPECT_NE(reason->find(log.string()), std::string::npos);
  EXPECT_NE(reason->find("apply_id=apply.7"), std::string::npos);
  EXPECT_EQ(reason->find("last crash detail"), std::string::npos);
  EXPECT_EQ(read_file(log / "existing-output.log"), before_fault);
  const auto evidence = started.process->exit_evidence();
  ASSERT_TRUE(evidence.has_value());
  EXPECT_EQ(evidence->pid, started.process->pid());
  EXPECT_FALSE(evidence->exit_status.has_value());
  EXPECT_EQ(evidence->signal, 9);
  EXPECT_FALSE(evidence->core_dumped);
  EXPECT_GT(evidence->observed_utc_ns, 0);
  EXPECT_EQ(evidence->controllable_component_id, "dual_lite6");
  EXPECT_EQ(evidence->launch_identity, command.identity);
  EXPECT_EQ(evidence->robot_description_sha256,
            command.robot_description_sha256);
  EXPECT_EQ(evidence->controllers_sha256, command.controllers_sha256);
  EXPECT_EQ(evidence->upstream_log_directory, log / "ros");
  EXPECT_EQ(evidence->request_context, "apply_id=apply.7 apply_generation=7");
  ASSERT_TRUE(evidence->readiness.has_value());
  EXPECT_EQ(evidence->readiness->known, true);
  EXPECT_EQ(evidence->readiness->controller_bound, true);
  EXPECT_EQ(evidence->readiness->arm_controller_active, true);
  EXPECT_EQ(evidence->readiness->controller_manager_present, true);
  EXPECT_EQ(evidence->readiness->controller_observed, true);
  EXPECT_EQ(evidence->readiness->controller_loaded, true);
  EXPECT_EQ(evidence->readiness->hardware_ready, true);
  EXPECT_EQ(evidence->readiness->joint_sample_available, true);
  EXPECT_EQ(evidence->readiness->binding_epoch, 17U);
  EXPECT_EQ(evidence->readiness->sample_age_ns, 1234);
  EXPECT_GT(evidence->readiness->captured_utc_ns, 0);
  started.process->update_request_context("apply_id=apply.later");
  readiness.arm_controller_active = false;
  EXPECT_EQ(fault(), reason);
  EXPECT_EQ(context_reads, 1);
  EXPECT_EQ(started.process->exit_evidence()->request_context,
            evidence->request_context);
  EXPECT_EQ(started.process->exit_evidence()->readiness->arm_controller_active,
            true);
  EXPECT_EQ(started.process->exit_evidence()->readiness->captured_utc_ns,
            evidence->readiness->captured_utc_ns);
  EXPECT_EQ(started.process->exit_evidence()->observed_utc_ns,
            evidence->observed_utc_ns);

  EXPECT_TRUE(started.process->append_incident_correlation(
      "cclc.incident.7", "apply_id=apply.7", *reason));
  const auto after_correlation = started.process->output_snapshot();
  EXPECT_NE(after_correlation.tail.find("cclc.incident.7"), std::string::npos);
  EXPECT_NE(after_correlation.tail.find("apply_id=apply.7"), std::string::npos);
  EXPECT_FALSE(started.process->append_incident_correlation(
      "cclc.incident.7", "apply_id=apply.7", *reason));
  EXPECT_EQ(started.process->output_snapshot().tail, after_correlation.tail);
  EXPECT_EQ(read_file(log / "existing-output.log"), before_fault);
  EXPECT_TRUE(supervisor.discard_candidate(started));
  const auto after_shutdown = started.process->output_snapshot();
  EXPECT_NE(after_shutdown.tail.find("manyforge_controller_launch_end"),
            std::string::npos);
  EXPECT_NE(after_shutdown.tail.find("Bootstrap runtime_epoch=epoch.1"),
            std::string::npos);
  EXPECT_EQ(read_file(log / "existing-output.log"), before_fault);
}

// Saturate a private stdout sink before construction, then restore the test
// runner's stdout. The supervisor's separately opened sink remains unread.
class StalledStdout final {
public:
  StalledStdout() {
    int pipe[2];
    if (::pipe2(pipe, O_CLOEXEC) != 0)
      throw std::runtime_error("test output pipe failed");
    reader_ = pipe[0];
    const int writer = pipe[1];
    saved_ = ::dup(STDOUT_FILENO);
    if (saved_ < 0 || ::fcntl(writer, F_SETFL, O_NONBLOCK) < 0)
      throw std::runtime_error("test output setup failed");
    const std::string bytes(4096U, 'x');
    while (::write(writer, bytes.data(), bytes.size()) > 0) {
    }
    if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
        ::fcntl(writer, F_SETFL, 0) < 0 || ::dup2(writer, STDOUT_FILENO) < 0)
      throw std::runtime_error("test output saturation failed");
    ::close(writer);
  }
  void restore() {
    if (saved_ >= 0) {
      static_cast<void>(::dup2(saved_, STDOUT_FILENO));
      ::close(saved_);
      saved_ = -1;
    }
  }
  ssize_t drain(const std::size_t count) {
    std::string bytes(count, '\0');
    return ::read(reader_, bytes.data(), bytes.size());
  }
  ~StalledStdout() {
    restore();
    if (reader_ >= 0)
      ::close(reader_);
  }

private:
  int saved_{-1};
  int reader_{-1};
};

TEST(ControllerLaunchSupervisor,
     StalledForwardingDoesNotDelayPrimaryFaultOrStop) {
  FakeLaunch fake;
  StalledStdout stalled;
  ControllerLaunchSupervisor supervisor(100ms);
  EXPECT_EQ(::fcntl(STDOUT_FILENO, F_GETFL) & O_NONBLOCK, 0);
  stalled.restore();
  const auto log = fake.root() / "launch.artifacts";
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())), log);
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  EXPECT_FALSE(std::filesystem::exists(log / "controller_launch.log"));
  EXPECT_TRUE(started.process->append_incident_correlation(
      "cclc.existing", "apply_id=apply.7", "known launch exit"));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_GT(started.process->output_snapshot().dropped_forward_bytes, 0U);
  EXPECT_GT(started.process->output_snapshot().dropped_forward_lines, 0U);
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !started.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(started.process->exited().has_value());
  const auto source = ControllerLaunchSupervisor::fault_source(started.process);
  auto primary = std::async(std::launch::async, source);
  const auto primary_ready = primary.wait_for(200ms);
  auto stopped =
      std::async(std::launch::async, [&] { started.process->stop(0ms); });
  const auto stop_ready = stopped.wait_for(200ms);
  // Release the sink on timing failure before collecting futures, so a
  // diagnostic-under-lock regression reports failure instead of hanging.
  if (primary_ready != std::future_status::ready ||
      stop_ready != std::future_status::ready)
    static_cast<void>(stalled.drain(4096U));
  EXPECT_EQ(primary_ready, std::future_status::ready);
  EXPECT_EQ(stop_ready, std::future_status::ready);
  EXPECT_TRUE(primary.get().has_value());
  stopped.get();
  EXPECT_FALSE(std::filesystem::exists(log / "controller_launch.log"));
}

TEST(ControllerLaunchSupervisor, MemoryOutputCapsRecentLinesAndRawBytes) {
  FakeLaunch fake;
  StalledStdout stalled;
  ControllerLaunchSupervisor supervisor(100ms);
  stalled.restore();
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "unused-controller-output.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  for (int index = 0; index < 2100; ++index)
    EXPECT_TRUE(started.process->append_incident_correlation(
        "existing.cclc." + std::to_string(index), "apply_id=apply.9",
        "selected incident"));
  const auto lines = started.process->output_snapshot();
  EXPECT_LE(lines.line_count, 2000U);
  EXPECT_LE(lines.tail.size(), 128U * 1024U);
  EXPECT_TRUE(lines.truncated);
  EXPECT_NE(lines.tail.find("existing.cclc.2099"), std::string::npos);
  EXPECT_EQ(lines.tail.find("existing.cclc.0\""), std::string::npos);
  // A launch fault's detail is the end of the same retained output.
  const auto detail_tail = started.process->output_tail_detail();
  EXPECT_EQ(detail_tail.text, LaunchOutputTailDetail(lines.tail).text);
  EXPECT_EQ(detail_tail.cut, LaunchOutputTailDetail(lines.tail).cut);
  const auto &detail = detail_tail.text;
  EXPECT_LE(detail.size(), kLaunchOutputTailBytes);
  EXPECT_NE(detail.find("existing.cclc.2099"), std::string::npos);
  // A fault's search covers the whole retained output, beyond the detail.
  EXPECT_TRUE(started.process->output_contains(lines.tail.substr(0U, 64U)));
  EXPECT_TRUE(started.process->output_contains("existing.cclc.2099"));
  EXPECT_FALSE(started.process->output_contains("existing.cclc.0\""));
  EXPECT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.large", "",
      std::string(200U * 1024U, 'x') + "final detail"));
  const auto bytes = started.process->output_snapshot();
  EXPECT_LE(bytes.tail.size(), 128U * 1024U);
  EXPECT_LE(bytes.line_count, 2000U);
  EXPECT_TRUE(bytes.truncated);
  EXPECT_NE(bytes.tail.find("final detail"), std::string::npos);
  EXPECT_GT(bytes.dropped_forward_bytes, 0U);
}

class RegularStdout final {
public:
  explicit RegularStdout(const std::filesystem::path &path) {
    saved_ = ::dup(STDOUT_FILENO);
    if (saved_ < 0)
      throw std::runtime_error("cannot save test stdout");
    const int file =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (file < 0 || ::dup2(file, STDOUT_FILENO) < 0) {
      if (file >= 0)
        ::close(file);
      restore();
      throw std::runtime_error("cannot redirect test stdout to regular file");
    }
    ::close(file);
  }
  void restore() {
    if (saved_ >= 0) {
      static_cast<void>(::dup2(saved_, STDOUT_FILENO));
      ::close(saved_);
      saved_ = -1;
    }
  }
  ~RegularStdout() { restore(); }

private:
  int saved_{-1};
};

TEST(ControllerLaunchSupervisor, RegularForwardSinkDropsWithoutWritingFile) {
  FakeLaunch fake;
  const auto sink = fake.root() / "regular-host-output.log";
  {
    std::ofstream file(sink);
    file << "preserve existing operator output\n";
  }
  const auto before = read_file(sink);
  RegularStdout redirected(sink);
  ControllerLaunchSupervisor supervisor(100ms);
  EXPECT_EQ(::fcntl(STDOUT_FILENO, F_GETFL) & O_NONBLOCK, 0);
  redirected.restore();
  supervisor.enqueue_host_log("INFO closed incident pruning count=1");
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "regular-sink-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  EXPECT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.regular-sink", "apply_id=apply.11", "selected incident"));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto output = started.process->output_snapshot();
  EXPECT_GT(output.dropped_forward_bytes, 0U);
  EXPECT_GT(output.dropped_forward_lines, 0U);
  EXPECT_NE(output.tail.find("existing.cclc.regular-sink"), std::string::npos);
  EXPECT_EQ(read_file(sink), before);
  EXPECT_TRUE(supervisor.discard_candidate(started));
  EXPECT_EQ(read_file(sink), before);
}

class StalledSocketStdout final {
public:
  StalledSocketStdout() {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
      throw std::runtime_error("cannot prepare test socket sink");
    writer_ = pair[0];
    peer_ = pair[1];
    saved_ = ::dup(STDOUT_FILENO);
    if (saved_ < 0) {
      ::close(writer_);
      release();
      throw std::runtime_error("cannot save test stdout");
    }
    if (::dup2(writer_, STDOUT_FILENO) < 0) {
      restore();
      ::close(writer_);
      release();
      throw std::runtime_error("cannot redirect test socket sink");
    }
  }
  void saturate() {
    const std::string bytes(4096U, 'x');
    while (::send(writer_, bytes.data(), bytes.size(),
                  MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK)
      throw std::runtime_error("cannot saturate test socket sink");
  }
  std::string receive() {
    std::string bytes(8192U, '\0');
    const auto count = ::recv(peer_, bytes.data(), bytes.size(), MSG_DONTWAIT);
    if (count <= 0)
      return {};
    bytes.resize(static_cast<std::size_t>(count));
    return bytes;
  }
  int flags() const { return ::fcntl(writer_, F_GETFL); }
  bool small_send_buffer() {
    const int bytes = 4096;
    return ::setsockopt(writer_, SOL_SOCKET, SO_SNDBUF, &bytes,
                        sizeof(bytes)) == 0;
  }
  void restore() {
    if (saved_ >= 0) {
      static_cast<void>(::dup2(saved_, STDOUT_FILENO));
      ::close(saved_);
      saved_ = -1;
    }
  }
  void release() {
    if (peer_ >= 0) {
      ::close(peer_);
      peer_ = -1;
    }
  }
  ~StalledSocketStdout() {
    restore();
    release();
    if (writer_ >= 0)
      ::close(writer_);
  }

private:
  int writer_{-1};
  int peer_{-1};
  int saved_{-1};
};

TEST(ControllerLaunchSupervisor,
     SocketForwardingDropsWithoutChangingSharedFlags) {
  FakeLaunch fake;
  StalledSocketStdout stalled;
  const auto flags = stalled.flags();
  ASSERT_EQ(flags & O_NONBLOCK, 0);
  ControllerLaunchSupervisor supervisor(100ms);
  EXPECT_EQ(stalled.flags(), flags);
  stalled.restore();
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "socket-sink-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  std::string forwarded;
  for (int attempt = 0; attempt < 200; ++attempt) {
    forwarded += stalled.receive();
    if (forwarded.find("manyforge_controller_launch_start") !=
        std::string::npos)
      break;
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_NE(
      forwarded.find("manyforge_controller_output component=\"dual_lite6\""),
      std::string::npos);
  EXPECT_NE(forwarded.find("manyforge_controller_launch_start"),
            std::string::npos);
  // Positive delivery above proves this is the approved socket route, rather
  // than merely an unavailable sink whose output is always counted as lost.
  stalled.saturate();
  EXPECT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.socket", "apply_id=apply.12", "selected incident"));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_GT(started.process->output_snapshot().dropped_forward_bytes, 0U);
  EXPECT_GT(started.process->output_snapshot().dropped_forward_lines, 0U);
  EXPECT_EQ(stalled.flags(), flags);
  // A closed peer takes the same suffix-loss path without SIGPIPE or flag
  // edits.
  const auto before_closed = started.process->output_snapshot();
  stalled.release();
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.socket.closed", "apply_id=apply.12", "closed peer"));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes ==
           before_closed.dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto closed = started.process->output_snapshot();
  EXPECT_GT(closed.dropped_forward_bytes, before_closed.dropped_forward_bytes);
  EXPECT_GT(closed.dropped_forward_lines, before_closed.dropped_forward_lines);
  EXPECT_EQ(stalled.flags(), flags);
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !started.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(started.process->exited().has_value());
  auto primary =
      std::async(std::launch::async,
                 ControllerLaunchSupervisor::fault_source(started.process));
  const auto primary_ready = primary.wait_for(200ms);
  auto stopped =
      std::async(std::launch::async, [&] { started.process->stop(0ms); });
  const auto stop_ready = stopped.wait_for(200ms);
  if (primary_ready != std::future_status::ready ||
      stop_ready != std::future_status::ready)
    stalled.release();
  EXPECT_EQ(primary_ready, std::future_status::ready);
  EXPECT_EQ(stop_ready, std::future_status::ready);
  EXPECT_TRUE(primary.get().has_value());
  stopped.get();
  EXPECT_EQ(stalled.flags(), flags);
}

TEST(ControllerLaunchSupervisor, PartialSocketSendCountsOnlyUnsentSuffix) {
  FakeLaunch fake;
  StalledSocketStdout sink;
  ASSERT_TRUE(sink.small_send_buffer());
  const auto flags = sink.flags();
  ControllerLaunchSupervisor supervisor(100ms);
  sink.restore();
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "partial-socket-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  std::string initial;
  for (int attempt = 0;
       attempt < 200 &&
       initial.find("manyforge_controller_launch_start") == std::string::npos;
       ++attempt) {
    initial += sink.receive();
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_NE(initial.find("manyforge_controller_launch_start"),
            std::string::npos);
  const auto before = started.process->output_snapshot();
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.socket.partial", "apply_id=apply.13",
      std::string(11000U, 'x')));
  const auto queued = started.process->output_snapshot();
  const auto tag = "manyforge_controller_output component=\"dual_lite6\" pid=" +
                   std::to_string(started.process->pid()) + " ";
  const auto attempted = tag.size() + queued.tail.size() - before.tail.size();
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes ==
           before.dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto after = started.process->output_snapshot();
  const auto lost = after.dropped_forward_bytes - before.dropped_forward_bytes;
  EXPECT_GT(lost, 0U);
  EXPECT_LT(lost, attempted);
  EXPECT_EQ(after.dropped_forward_lines - before.dropped_forward_lines, 1U);
  std::string accepted;
  for (int attempt = 0; attempt < 200 && accepted.size() + lost < attempted;
       ++attempt) {
    accepted += sink.receive();
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_EQ(accepted.size() + lost, attempted);
  EXPECT_EQ(sink.flags(), flags);
}

class TerminalStdout final {
public:
  TerminalStdout() {
    master_ = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (master_ < 0 || ::grantpt(master_) != 0 || ::unlockpt(master_) != 0)
      throw std::runtime_error("cannot prepare test terminal");
    const char *name = ::ptsname(master_);
    if (name == nullptr)
      throw std::runtime_error("cannot resolve test terminal");
    path_ = name;
    slave_ = ::open(path_.c_str(), O_WRONLY | O_NOCTTY | O_CLOEXEC);
    saved_ = ::dup(STDOUT_FILENO);
    if (slave_ < 0 || saved_ < 0 || ::dup2(slave_, STDOUT_FILENO) < 0)
      throw std::runtime_error("cannot redirect test terminal");
  }
  void restore() {
    if (saved_ >= 0) {
      static_cast<void>(::dup2(saved_, STDOUT_FILENO));
      ::close(saved_);
      saved_ = -1;
    }
  }
  int flags() const { return ::fcntl(slave_, F_GETFL); }
  std::string receive() {
    char bytes[8192];
    const auto count = ::read(master_, bytes, sizeof(bytes));
    return count > 0 ? std::string(bytes, static_cast<std::size_t>(count)) : "";
  }
  bool pause_output() {
    if (::tcflow(slave_, TCOOFF) != 0)
      return false;
    const int writer =
        ::open(path_.c_str(), O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (writer < 0)
      return false;
    const char byte = 'x';
    const auto written = ::write(writer, &byte, 1U);
    const auto failure = errno;
    ::close(writer);
    return written < 0 && (failure == EAGAIN || failure == EWOULDBLOCK);
  }
  bool resume_output() { return ::tcflow(slave_, TCOON) == 0; }
  ~TerminalStdout() {
    restore();
    if (slave_ >= 0) {
      static_cast<void>(resume_output());
      ::close(slave_);
    }
    if (master_ >= 0)
      ::close(master_);
  }

private:
  int master_{-1};
  int slave_{-1};
  int saved_{-1};
  std::string path_;
};

TEST(ControllerLaunchSupervisor,
     TerminalForwardingUsesPrivateNonblockingFlags) {
  FakeLaunch fake;
  TerminalStdout sink;
  const auto flags = sink.flags();
  ASSERT_EQ(flags & O_NONBLOCK, 0);
  ControllerLaunchSupervisor supervisor(100ms);
  EXPECT_EQ(sink.flags(), flags);
  sink.restore();
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "terminal-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  std::string forwarded;
  for (int attempt = 0;
       attempt < 200 &&
       forwarded.find("manyforge_controller_launch_start") == std::string::npos;
       ++attempt) {
    forwarded += sink.receive();
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_NE(forwarded.find("manyforge_controller_launch_start"),
            std::string::npos);
  ASSERT_TRUE(sink.pause_output());
  const auto before = started.process->output_snapshot();
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.terminal", "apply_id=apply.14", "flow-stopped terminal"));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes ==
           before.dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_GT(started.process->output_snapshot().dropped_forward_bytes,
            before.dropped_forward_bytes);
  EXPECT_EQ(sink.flags(), flags);
  auto stopped =
      std::async(std::launch::async, [&] { started.process->stop(0ms); });
  const auto ready = stopped.wait_for(200ms);
  if (ready != std::future_status::ready) {
    EXPECT_TRUE(sink.resume_output());
  }
  EXPECT_EQ(ready, std::future_status::ready);
  stopped.get();
  EXPECT_TRUE(sink.resume_output());
  EXPECT_EQ(sink.flags(), flags);
}

TEST(ControllerLaunchSupervisor,
     ReleasedOccurrenceForwardsCorrelatedEndRecord) {
  FakeLaunch fake;
  StalledSocketStdout sink;
  ControllerLaunchSupervisor supervisor(100ms);
  sink.restore();
  auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "released-output-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.released", "apply_id=apply.15", "selected incident"));
  EXPECT_TRUE(supervisor.retire_exact(started.process));
  started.process.reset();
  // No process owner remains; only the collector's bounded output owner may
  // forward the end line after child EOF and process destruction.
  std::string forwarded;
  for (int attempt = 0; attempt < 200; ++attempt) {
    forwarded += sink.receive();
    const auto end = forwarded.find("manyforge_controller_launch_end");
    if (end != std::string::npos &&
        forwarded.find("incident_id=\"existing.cclc.released\"", end) !=
            std::string::npos)
      break;
    std::this_thread::sleep_for(10ms);
  }
  const auto end = forwarded.find("manyforge_controller_launch_end");
  ASSERT_NE(end, std::string::npos);
  EXPECT_NE(forwarded.find("incident_id=\"existing.cclc.released\"", end),
            std::string::npos);
  supervisor.enqueue_host_log("INFO closed incidents pruned count=1");
  for (int attempt = 0;
       attempt < 200 &&
       forwarded.find("manyforge_host_notice") == std::string::npos;
       ++attempt) {
    forwarded += sink.receive();
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_NE(forwarded.find("manyforge_host_notice pid="), std::string::npos);
  EXPECT_EQ(forwarded.find("component=\"host\""), std::string::npos);
}

TEST(ControllerLaunchSupervisor,
     ExactRetirementNeverStopsSupersedingOrPeerProcess) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto first = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "first-retired-artifacts");
  auto replacement_command = ros2_control_launch_command(
      mock_artifacts(fake.root(), "sha256:changed"));
  const auto replacement = supervisor.ensure(
      replacement_command, fake.root() / "replacement-artifacts");
  const auto peer =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:peer", "other_robot")),
                        fake.root() / "peer-artifacts");
  EXPECT_FALSE(supervisor.retire_exact(first.process));
  EXPECT_TRUE(alive(replacement.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
  EXPECT_TRUE(supervisor.retire_exact(replacement.process));
  EXPECT_FALSE(alive(replacement.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
  EXPECT_FALSE(supervisor.retire_exact(replacement.process));
}

TEST(ControllerLaunchSupervisor, HostShutdownSignalsAllGroups) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(10s);
  const auto probe = [&](const std::string &name) {
    const auto root = fake.root().string();
    return std::vector<std::string>{"sh", "-c",
                                    "trap 'printf int > " + root + "/" + name +
                                        ".int' INT; "
                                        "printf ready > " +
                                        root + "/" + name +
                                        ".ready; "
                                        "while [ ! -f " +
                                        root +
                                        "/release ]; do sleep 0.02; done"};
  };
  auto a = ros2_control_launch_command(mock_artifacts(fake.root()));
  auto b = ros2_control_launch_command(
      mock_artifacts(fake.root(), "sha256:peer", "peer"));
  a.argv = probe("a");
  b.argv = probe("b");
  const auto first = supervisor.ensure(a, fake.root() / "a-artifacts");
  const auto second = supervisor.ensure(b, fake.root() / "b-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.root() / "a.ready"));
  ASSERT_TRUE(fake.wait_for(fake.root() / "b.ready"));
  const auto snapshot = supervisor.BeginHostShutdown();
  EXPECT_TRUE(fake.wait_for(fake.root() / "a.int"));
  EXPECT_TRUE(fake.wait_for(fake.root() / "b.int"));
  auto progress = supervisor.PollHostShutdown(snapshot);
  EXPECT_EQ(progress.total, 2U);
  EXPECT_EQ(progress.signalled, 2U);
  EXPECT_EQ(progress.pending, 2U);
  EXPECT_EQ(progress.escalated, 0U);
  EXPECT_TRUE(alive(first.process->pid()));
  EXPECT_THROW(static_cast<void>(
                   supervisor.ensure(a, fake.root() / "refused-artifacts")),
               manyforge::core::TypedError);
  {
    std::ofstream release(fake.root() / "release");
    release << "release";
  }
  for (int i = 0; i < 200 && progress.pending != 0U; ++i) {
    std::this_thread::sleep_for(10ms);
    progress = supervisor.PollHostShutdown(snapshot);
  }
  EXPECT_EQ(progress.pending, 0U);
  EXPECT_EQ(progress.reaped, 2U);
  EXPECT_EQ(progress.drained, 2U);
  EXPECT_EQ(progress.unknown, 0U);
  EXPECT_FALSE(alive(first.process->pid()));
  EXPECT_FALSE(alive(second.process->pid()));
}

TEST(ControllerLaunchSupervisor,
     AggregateDoesNotRenewConcurrentExactRetirementGrace) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(10s);
  auto command = ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto root = fake.root().string();
  command.argv = {"sh", "-c",
                  "trap 'printf int > " + root +
                      "/interrupt' INT; printf ready > " + root +
                      "/ready; while :; do sleep 0.02; done"};
  const auto started = supervisor.ensure(command, fake.root() / "artifacts",
                                         "first-stop-context");
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.first.incident", "first-stop-context", "first stop"));
  ASSERT_TRUE(fake.wait_for(fake.root() / "ready"));
  auto existing =
      std::async(std::launch::async, [&] { started.process->stop(500ms); });
  EXPECT_TRUE(fake.wait_for(fake.root() / "interrupt"));
  ASSERT_EQ(existing.wait_for(0ms), std::future_status::timeout);
  started.process->update_request_context("later-retain-context");
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.later.incident", "later-retain-context", "later retain"));
  const auto snapshot = supervisor.BeginHostShutdown();
  auto progress = supervisor.PollHostShutdown(snapshot);
  for (int i = 0; i < 100 && progress.pending != 0U; ++i) {
    std::this_thread::sleep_for(10ms);
    progress = supervisor.PollHostShutdown(snapshot);
  }
  // The first actual retirement's 500ms grace is not replaced by host 10s.
  EXPECT_EQ(progress.pending, 0U);
  EXPECT_EQ(progress.reaped, 1U);
  EXPECT_EQ(existing.wait_for(1s), std::future_status::ready);
  existing.get();
  const auto tail = started.process->output_snapshot().tail;
  const auto end = tail.find("manyforge_controller_launch_end");
  ASSERT_NE(end, std::string::npos);
  EXPECT_NE(tail.find("request_context=\"first-stop-context\"", end),
            std::string::npos);
  EXPECT_NE(tail.find("incident_id=\"existing.first.incident\"", end),
            std::string::npos);
}

TEST(ControllerLaunchSupervisor,
     CountersSurviveReplaceRemoveReaddAndLateOutput) {
  FakeLaunch fake;
  StalledStdout sink;
  ControllerLaunchSupervisor supervisor(100ms);
  sink.restore();
  EXPECT_FALSE(
      supervisor.component_output_counters("never_launched").has_value());
  auto first = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "counter-first-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(first.process->pid(), ".args")));
  for (int attempt = 0;
       attempt < 200 &&
       first.process->output_counters().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto first_loss = first.process->output_counters();
  ASSERT_GT(first_loss.dropped_forward_bytes, 0U);
  auto replacement = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root(), "sha256:new")),
      fake.root() / "counter-replacement-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(replacement.process->pid(), ".args")));
  for (int attempt = 0;
       attempt < 200 &&
       replacement.process->output_counters().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto before_late = supervisor.component_output_counters("dual_lite6");
  ASSERT_TRUE(before_late.has_value());
  EXPECT_GE(before_late->dropped_forward_bytes,
            first_loss.dropped_forward_bytes +
                replacement.process->output_counters().dropped_forward_bytes);
  // Old occurrence output can be recorded after its replacement is installed.
  ASSERT_TRUE(first.process->append_incident_correlation(
      "existing.cclc.old.late", "apply_id=apply.16", "late old occurrence"));
  for (int attempt = 0;
       attempt < 200 &&
       supervisor.component_output_counters("dual_lite6")
               ->dropped_forward_bytes <= before_late->dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto after_late = supervisor.component_output_counters("dual_lite6");
  ASSERT_TRUE(after_late.has_value());
  EXPECT_GT(after_late->dropped_forward_bytes,
            before_late->dropped_forward_bytes);
  EXPECT_TRUE(supervisor.retire_exact(replacement.process));
  first.process.reset();
  replacement.process.reset();
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
  const auto removed = supervisor.component_output_counters("dual_lite6");
  ASSERT_TRUE(removed.has_value());
  EXPECT_GE(removed->dropped_forward_bytes, after_late->dropped_forward_bytes);
  const auto readded = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "counter-readded-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(readded.process->pid(), ".args")));
  for (int attempt = 0;
       attempt < 200 &&
       readded.process->output_counters().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto after_readd = supervisor.component_output_counters("dual_lite6");
  ASSERT_TRUE(after_readd.has_value());
  EXPECT_GE(after_readd->dropped_forward_bytes,
            removed->dropped_forward_bytes +
                readded.process->output_counters().dropped_forward_bytes);
  const auto host_before = supervisor.host_output_counters();
  supervisor.enqueue_host_log("INFO closed incidents pruned count=1");
  for (int attempt = 0;
       attempt < 200 &&
       supervisor.host_output_counters().dropped_forward_bytes ==
           host_before.dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto host_after = supervisor.host_output_counters();
  EXPECT_GT(host_after.dropped_forward_bytes,
            host_before.dropped_forward_bytes);
  EXPECT_GT(host_after.dropped_forward_lines,
            host_before.dropped_forward_lines);
  supervisor.stop_all();
  EXPECT_GE(supervisor.host_output_counters().dropped_forward_bytes,
            host_after.dropped_forward_bytes);
  EXPECT_FALSE(
      supervisor.component_output_counters("never_launched").has_value());
}

[[nodiscard]] bool wait_for_unreaped_exit(const int pid) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    siginfo_t status{};
    if (::waitid(P_PID, static_cast<id_t>(pid), &status,
                 WEXITED | WNOHANG | WNOWAIT) == 0 &&
        status.si_pid == pid)
      return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

TEST(ControllerLaunchSupervisor, PureFaultProjectionDoesNotObserveOrCacheExit) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "7", 1);
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "pure-fault-artifacts", "apply_id=pure.fault");
  ASSERT_TRUE(wait_for_unreaped_exit(started.process->pid()));
  const auto &process = *started.process;
  // The process has exited, but only the existing producer may observe it.
  for (int read = 0; read < 3; ++read) {
    const auto cache = process.ReadCachedFaultState();
    EXPECT_FALSE(cache.exit_evidence);
    EXPECT_FALSE(cache.fault_reason);
    EXPECT_FALSE(cache.unexpected_exit_observed);
    EXPECT_FALSE(ProjectControllerLaunchFault(cache));
  }
  const auto evidence = started.process->exit_evidence();
  ASSERT_TRUE(evidence);
  const auto before = process.ReadCachedFaultState();
  ASSERT_TRUE(before.exit_evidence);
  EXPECT_FALSE(before.exit_evidence->readiness);
  EXPECT_FALSE(before.fault_reason);
  const auto expected = DescribeControllerLaunchFault(*evidence);
  for (int read = 0; read < 3; ++read) {
    const auto cache = process.ReadCachedFaultState();
    EXPECT_EQ(ProjectControllerLaunchFault(cache), expected);
    EXPECT_FALSE(cache.fault_reason);
    ASSERT_TRUE(cache.exit_evidence);
    EXPECT_FALSE(cache.exit_evidence->readiness);
    EXPECT_EQ(cache.exit_evidence->observed_utc_ns, evidence->observed_utc_ns);
    EXPECT_EQ(cache.exit_evidence->pid, evidence->pid);
    EXPECT_EQ(cache.stopping, before.stopping);
    EXPECT_EQ(cache.unexpected_exit_observed, before.unexpected_exit_observed);
  }
  EXPECT_EQ(started.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kNotRequested);
  int captures = 0;
  const auto lifecycle = ControllerLaunchSupervisor::fault_source(
      started.process, [&] {
        ++captures;
        return ControllerLaunchReadinessEvidence{};
      });
  EXPECT_EQ(lifecycle(), expected);
  EXPECT_EQ(captures, 1);
  const auto committed = process.ReadCachedFaultState();
  EXPECT_EQ(committed.fault_reason, expected);
  ASSERT_TRUE(committed.exit_evidence);
  EXPECT_TRUE(committed.exit_evidence->readiness);
  EXPECT_EQ(ProjectControllerLaunchFault(committed), lifecycle());
  EXPECT_EQ(captures, 1);
}

TEST(ControllerLaunchFaultProjection, RetainsControlledStopSuppression) {
  ControllerLaunchExitEvidence evidence;
  evidence.description = "status 7";
  evidence.controllable_component_id = "component.1";
  ControllerLaunchCachedFaultState cache{true, false, evidence, "retained fault"};
  EXPECT_FALSE(ProjectControllerLaunchFault(cache));
  cache.unexpected_exit_observed = true;
  EXPECT_EQ(ProjectControllerLaunchFault(cache), "retained fault");
  cache.fault_reason.reset();
  EXPECT_EQ(ProjectControllerLaunchFault(cache), DescribeControllerLaunchFault(evidence));
  EXPECT_FALSE(cache.fault_reason);
}

// S4 (C19): the exit's pid, signal, core dump and digests reach the fault typed,
// only while the launch reports a fault.
TEST(ControllerLaunchFaultProjection, TheExitCarriesItsTypedDetails) {
  ControllerLaunchExitEvidence evidence;
  evidence.pid = 4242;
  evidence.core_dumped = true;
  evidence.robot_description_sha256 = "description.sha";
  evidence.controllers_sha256 = "controllers.sha";
  evidence.signal = 11;
  ControllerLaunchCachedFaultState cache{true, false, evidence, std::nullopt};
  EXPECT_FALSE(ControllerLaunchProcessExit(cache));  // a controlled stop
  cache.unexpected_exit_observed = true;
  EXPECT_EQ(ControllerLaunchProcessExit(cache),
            std::optional(Ros2ControlProcessExit{4242, true, "description.sha", "controllers.sha",
                                                 std::nullopt, 11}));
  cache.exit_evidence.reset();
  cache.fault_reason = "retained fault";
  EXPECT_EQ(ControllerLaunchProcessExit(cache), std::optional(Ros2ControlProcessExit{}));
}

TEST(ControllerLaunchSupervisor,
     ReplacementStopDoesNotBlockCountersAndConcurrentEnsureKeepsOneSuccessor) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto original = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "unlocked-stop-original.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(original.process->pid(), ".args")));
  const auto peer =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:peer", "dual_ur5e")),
                        fake.root() / "unlocked-stop-peer.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(peer.process->pid(), ".args")));
  auto blocker = std::make_unique<GroupChild>(original.process->pid());
  const auto command = ros2_control_launch_command(
      mock_artifacts(fake.root(), "sha256:replacement"));
  auto first = std::async(std::launch::async, [&] {
    return supervisor.ensure(command,
                             fake.root() / "unlocked-stop-first.artifacts");
  });
  EXPECT_TRUE(wait_for_unreaped_exit(original.process->pid()));
  // The leader has exited but this test-owned group child keeps stop active.
  auto second = std::async(std::launch::async, [&] {
    return supervisor.ensure(command,
                             fake.root() / "unlocked-stop-second.artifacts");
  });
  auto observation = std::async(
      std::launch::async, [&] { return supervisor.observe("dual_lite6"); });
  EXPECT_EQ(first.wait_for(10ms), std::future_status::timeout);
  EXPECT_EQ(second.wait_for(10ms), std::future_status::timeout);
  // Scalar observation remains responsive while the owned group blocks stop.
  const auto observation_ready = observation.wait_for(200ms);
  auto counters = std::async(std::launch::async, [&] {
    return supervisor.component_output_counters("dual_lite6");
  });
  const auto ready = counters.wait_for(200ms);
  // Always release the owned blocker before waiting on test futures.
  blocker.reset();
  EXPECT_EQ(observation_ready, std::future_status::ready);
  const auto observed = observation.get();
  ASSERT_TRUE(observed.has_value());
  EXPECT_EQ(observed->identity, original.process->command().identity);
  EXPECT_FALSE(observed->running);
  EXPECT_EQ(ready, std::future_status::ready);
  EXPECT_TRUE(counters.get().has_value());
  const auto installed = first.get();
  const auto concurrent = second.get();
  EXPECT_EQ(installed.process, concurrent.process);
  EXPECT_TRUE((installed.decision == ControllerLaunchDecision::kRestart &&
               concurrent.decision == ControllerLaunchDecision::kKeep) ||
              (concurrent.decision == ControllerLaunchDecision::kRestart &&
               installed.decision == ControllerLaunchDecision::kKeep));
  EXPECT_FALSE(alive(original.process->pid()));
  EXPECT_TRUE(alive(installed.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
  ASSERT_TRUE(supervisor.observe("dual_lite6").has_value());
  EXPECT_EQ(supervisor.observe("dual_lite6")->identity, command.identity);
}

/// A launch for the concurrency tests: `sh` marks its PID below
/// `root/pids`, then becomes `sleep`, so SIGINT ends it at once and it starts
/// no other process. Two variants per component differ in identity.
[[nodiscard]] ControllerLaunchCommand
concurrent_launch_command(const std::filesystem::path &root,
                          const std::string &component, const int variant) {
  auto command = ros2_control_launch_command(mock_artifacts(
      root, "sha256:v" + std::to_string(variant), component));
  command.argv = {"sh", "-c",
                  ": > " + (root / "pids").string() + "/$$.pid; exec sleep 30"};
  return command;
}

/// Concurrent ensure / restart / exact retirement on a few components, with
/// a fixed operation sequence per thread (the interleaving is free).
class ConcurrentLaunchMix final {
public:
  ConcurrentLaunchMix(ControllerLaunchSupervisor &supervisor,
                      std::filesystem::path root)
      : supervisor_(supervisor), root_(std::move(root)) {
    std::filesystem::create_directories(root_ / "pids");
  }

  static constexpr int kThreads = 4;
  static constexpr int kOperations = 6;
  const std::vector<std::string> components{"mix_a", "mix_b", "mix_c"};

  /// Runs every thread's operations; `after_operation` runs on the operating
  /// thread after each one.
  void run(const std::function<void()> &after_operation = {}) {
    std::vector<std::thread> threads;
    for (int thread = 0; thread < kThreads; ++thread) {
      threads.emplace_back([this, thread, &after_operation] {
        for (int step = 0; step < kOperations; ++step) {
          operate(thread, step);
          if (after_operation)
            after_operation();
        }
      });
    }
    for (auto &thread : threads)
      thread.join();
  }

  [[nodiscard]] ControllerLaunchCommand command(const std::string &component,
                                                const int variant) const {
    return concurrent_launch_command(root_, component, variant);
  }
  [[nodiscard]] std::filesystem::path artifacts(const std::string &component) const {
    return root_ / "artifacts" / component;
  }
  [[nodiscard]] std::vector<std::shared_ptr<ControllerLaunchProcess>> returned() {
    std::lock_guard lock(mutex_);
    return {returned_.begin(), returned_.end()};
  }
  /// PIDs of every launch that reached its shell, tracked or not.
  [[nodiscard]] std::vector<int> marked_pids() const {
    std::vector<int> pids;
    for (const auto &entry : std::filesystem::directory_iterator(root_ / "pids"))
      pids.push_back(std::stoi(entry.path().stem().string()));
    return pids;
  }

  std::atomic<bool> shutdown_begun{false};
  std::atomic<bool> shutdown_returned{false};
  std::atomic<int> completed{0};
  std::atomic<int> refused{0};
  std::atomic<int> unexpected_errors{0};
  std::atomic<int> accepted_after_shutdown{0};

private:
  void operate(const int thread, const int step) {
    const auto &component =
        components[static_cast<std::size_t>(thread + step) % components.size()];
    const auto operation = (thread * 7 + step * 3) % 4;
    std::shared_ptr<ControllerLaunchProcess> latest;
    {
      std::lock_guard lock(mutex_);
      if (const auto found = latest_.find(component); found != latest_.end())
        latest = found->second;
    }
    // Restart and retirement only target a launch published before the
    // shutdown began, so neither can hide a launch published after its cut.
    const bool may_stop = latest != nullptr && !shutdown_begun.load();
    try {
      if (operation == 3 && may_stop) {
        static_cast<void>(supervisor_.retire_exact(latest));
      } else {
        const bool after = shutdown_returned.load();
        ControllerLaunchSupervisor::Ensured ensured;
        if (operation == 2 && may_stop)
          ensured = supervisor_.restart(latest, "mix restart");
        else
          ensured = supervisor_.ensure(command(component, (thread + step) % 2),
                                       artifacts(component), "mix ensure");
        if (after)
          ++accepted_after_shutdown;
        std::lock_guard lock(mutex_);
        latest_[component] = ensured.process;
        returned_.insert(ensured.process);
      }
    } catch (const manyforge::core::TypedError &error) {
      if (error.error().code == "component_not_ready" &&
          manyforge::core::HasReason(error.error(), manyforge::core::ErrorReason::owner_closing) &&
          shutdown_begun.load())
        ++refused;
      else
        ++unexpected_errors;
    } catch (...) {
      ++unexpected_errors;
    }
    ++completed;
  }

  ControllerLaunchSupervisor &supervisor_;
  std::filesystem::path root_;
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<ControllerLaunchProcess>> latest_;
  std::set<std::shared_ptr<ControllerLaunchProcess>> returned_;
};

TEST(ControllerLaunchSupervisor,
     ConcurrentStartsRestartsAndRetirementsKeepOneTrackedLaunchPerComponent) {
  TemporaryRoot root;
  ControllerLaunchSupervisor supervisor(2s);
  ConcurrentLaunchMix mix(supervisor, root.path());
  mix.run();
  EXPECT_EQ(mix.unexpected_errors.load(), 0);
  EXPECT_EQ(mix.completed.load(),
            ConcurrentLaunchMix::kThreads * ConcurrentLaunchMix::kOperations);
  const auto returned = mix.returned();
  // At most the supervisor's current launch of a component runs.
  for (const auto &component : mix.components) {
    std::vector<std::shared_ptr<ControllerLaunchProcess>> live;
    for (const auto &process : returned)
      if (process->command().controllable_component_id == component &&
          alive(process->pid()))
        live.push_back(process);
    const auto observed = supervisor.observe(component);
    if (observed && observed->running) {
      ASSERT_EQ(live.size(), 1U) << component;
      EXPECT_EQ(live.front()->command().identity, observed->identity);
    } else {
      EXPECT_TRUE(live.empty()) << component;
    }
  }
  // Every component then has exactly one live launch, and no launch the
  // supervisor does not hold runs.
  std::set<int> current;
  for (const auto &component : mix.components) {
    const auto ensured =
        supervisor.ensure(mix.command(component, 0), mix.artifacts(component));
    current.insert(ensured.process->pid());
    EXPECT_TRUE(alive(ensured.process->pid()));
  }
  EXPECT_EQ(current.size(), mix.components.size());
  for (const auto &process : mix.returned()) {
    if (!current.contains(process->pid())) {
      EXPECT_FALSE(alive(process->pid())) << process->pid();
    }
  }
  for (const auto pid : mix.marked_pids()) {
    if (!current.contains(pid)) {
      EXPECT_FALSE(alive(pid)) << pid;
    }
  }
  supervisor.stop_all();
  for (const auto pid : current)
    EXPECT_FALSE(alive(pid));
}

TEST(ControllerLaunchSupervisor,
     HostShutdownDuringConcurrentStartsSeesEveryPublishedLaunch) {
  TemporaryRoot root;
  ControllerLaunchSupervisor supervisor(2s);
  ConcurrentLaunchMix mix(supervisor, root.path());
  ControllerLaunchSupervisor::HostShutdownSnapshot snapshot;
  std::once_flag cut;
  const int halfway =
      ConcurrentLaunchMix::kThreads * ConcurrentLaunchMix::kOperations / 2;
  // The thread completing the middle operation takes the cut while the
  // others keep starting, restarting and retiring.
  mix.run([&] {
    if (mix.completed.load() >= halfway) {
      std::call_once(cut, [&] {
        mix.shutdown_begun = true;
        snapshot = supervisor.BeginHostShutdown();
        mix.shutdown_returned = true;
      });
    }
  });
  ASSERT_TRUE(mix.shutdown_returned.load());
  EXPECT_EQ(mix.unexpected_errors.load(), 0);
  // An ensure begun after the cut is refused as before.
  EXPECT_EQ(mix.accepted_after_shutdown.load(), 0);
  EXPECT_THROW(static_cast<void>(supervisor.ensure(
                   mix.command("mix_a", 1), mix.artifacts("mix_a"))),
               manyforge::core::TypedError);
  // One tracked launch per component in the cut.
  std::set<std::string> cut_components;
  for (const auto &process : snapshot)
    EXPECT_TRUE(
        cut_components.insert(process->command().controllable_component_id)
            .second);
  // Every launch returned is in the cut, or was stopped before it.
  const std::set<std::shared_ptr<ControllerLaunchProcess>> in_cut(
      snapshot.begin(), snapshot.end());
  for (const auto &process : mix.returned()) {
    if (!in_cut.contains(process)) {
      EXPECT_TRUE(process->exited().has_value()) << process->pid();
    }
  }
  auto progress = supervisor.PollHostShutdown(snapshot);
  for (int i = 0; i < 200 && progress.pending != 0U; ++i) {
    std::this_thread::sleep_for(10ms);
    progress = supervisor.PollHostShutdown(snapshot);
  }
  EXPECT_EQ(progress.total, snapshot.size());
  EXPECT_EQ(progress.pending, 0U);
  EXPECT_EQ(progress.unknown, 0U);
  for (const auto &process : mix.returned())
    EXPECT_FALSE(alive(process->pid())) << process->pid();
  for (const auto pid : mix.marked_pids())
    EXPECT_FALSE(alive(pid)) << pid;
}

TEST(ControllerLaunchSupervisor,
     StopAllSnapshotDoesNotBlockCountersOrClearLaterPublications) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto original = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "stop-all-original.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(original.process->pid(), ".args")));
  auto blocker = std::make_unique<GroupChild>(original.process->pid());
  auto stopped = std::async(std::launch::async, [&] { supervisor.stop_all(); });
  EXPECT_TRUE(wait_for_unreaped_exit(original.process->pid()));
  const auto command = ros2_control_launch_command(
      mock_artifacts(fake.root(), "sha256:later"));
  auto replacement = std::async(std::launch::async, [&] {
    return supervisor.ensure(command,
                             fake.root() / "stop-all-replacement.artifacts");
  });
  auto peer = std::async(std::launch::async, [&] {
    return supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                                 fake.root(), "sha256:peer", "dual_ur5e")),
                             fake.root() / "stop-all-later-peer.artifacts");
  });
  auto counters = std::async(std::launch::async, [&] {
    return supervisor.component_output_counters("dual_lite6");
  });
  const auto counter_ready = counters.wait_for(200ms);
  const auto peer_ready = peer.wait_for(200ms);
  EXPECT_EQ(stopped.wait_for(0ms), std::future_status::timeout);
  blocker.reset();
  EXPECT_EQ(counter_ready, std::future_status::ready);
  EXPECT_EQ(peer_ready, std::future_status::ready);
  EXPECT_TRUE(counters.get().has_value());
  stopped.get();
  const auto installed = replacement.get();
  const auto later_peer = peer.get();
  EXPECT_FALSE(alive(original.process->pid()));
  EXPECT_TRUE(alive(installed.process->pid()));
  EXPECT_TRUE(alive(later_peer.process->pid()));
  ASSERT_TRUE(supervisor.observe("dual_lite6").has_value());
  EXPECT_EQ(supervisor.observe("dual_lite6")->identity, command.identity);
  EXPECT_TRUE(supervisor.observe("dual_ur5e")->running);
}

TEST(ControllerLaunchSupervisor, PartialForwardWriteCountsOnlyUnsentBytes) {
  FakeLaunch fake;
  StalledStdout stalled;
  ControllerLaunchSupervisor supervisor(100ms);
  stalled.restore();
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "partial-write-artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes == 0U;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto before = started.process->output_snapshot();
  ASSERT_GT(before.dropped_forward_bytes, 0U);
  ASSERT_EQ(stalled.drain(4096U), 4096);
  ASSERT_TRUE(started.process->append_incident_correlation(
      "existing.cclc.partial", "apply_id=apply.10", std::string(6000U, 'x')));
  const auto queued = started.process->output_snapshot();
  const auto raw_record_bytes = queued.tail.size() - before.tail.size();
  const auto tag = "manyforge_controller_output component=\"dual_lite6\" pid=" +
                   std::to_string(started.process->pid()) + " ";
  for (int attempt = 0;
       attempt < 200 &&
       started.process->output_snapshot().dropped_forward_bytes ==
           before.dropped_forward_bytes;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto after = started.process->output_snapshot();
  const auto lost = after.dropped_forward_bytes - before.dropped_forward_bytes;
  EXPECT_GT(lost, 0U);
  EXPECT_LT(lost, tag.size() + raw_record_bytes);
  EXPECT_EQ(after.dropped_forward_lines - before.dropped_forward_lines, 1U);
}

TEST(ControllerLaunchSupervisor, BlockingChildOutputDrainsWhileHostSinkIsFull) {
  FakeLaunch fake;
  StalledStdout stalled;
  ControllerLaunchSupervisor supervisor(100ms);
  stalled.restore();
  ControllerLaunchCommand command;
  command.controllable_component_id = "output_probe";
  command.identity = "test output probe";
  command.argv = {
      "sh", "-c",
      "cat /proc/$$/fdinfo/1 > '" + (fake.root() / "child.fdinfo").string() +
          "'; awk 'BEGIN {for(i=0;i<8192;i++) printf \"%08d:%080d\\n\",i,i; "
          "for(i=0;i<3000;i++) print \"short line \"i; "
          "printf \"completed output marker\"}'; printf done > '" +
          (fake.root() / "output.done").string() +
          "'; trap 'exit 0' INT TERM; while :; do sleep 0.05; done"};
  const auto started =
      supervisor.ensure(command, fake.root() / "unused.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.root() / "output.done"));
  const auto info = read_file(fake.root() / "child.fdinfo");
  const auto flags_at = info.find("flags:");
  ASSERT_NE(flags_at, std::string::npos);
  std::istringstream flags_input(info.substr(flags_at + 6U));
  int flags = 0;
  flags_input >> std::oct >> flags;
  EXPECT_EQ(flags & O_NONBLOCK, 0);
  ControllerLaunchOutputSnapshot output;
  for (int attempt = 0; attempt < 200; ++attempt) {
    output = started.process->output_snapshot();
    if (output.tail.find("completed output marker") != std::string::npos)
      break;
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_NE(output.tail.find("completed output marker"), std::string::npos);
  EXPECT_LE(output.tail.size(), 128U * 1024U);
  EXPECT_EQ(output.line_count, 2000U);
  ASSERT_FALSE(output.tail.empty());
  EXPECT_EQ(output.tail.back(), 'r');
  EXPECT_NE(output.tail.find("short line 2999\n"), std::string::npos);
  EXPECT_EQ(output.tail.find("short line 0\n"), std::string::npos);
  EXPECT_TRUE(output.truncated);
  EXPECT_GT(output.dropped_forward_bytes, 0U);
  EXPECT_GT(output.dropped_forward_lines, 0U);
  EXPECT_FALSE(std::filesystem::exists(fake.root() / "unused.artifacts" /
                                       "controller_launch.log"));
  // A competing spawn still receives a turn after the bounded drain batch.
  const auto peer = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "peer-unused.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(peer.process->pid(), ".args")));
  EXPECT_TRUE(supervisor.discard_candidate(started));
  EXPECT_TRUE(alive(peer.process->pid()));
}

TEST(ControllerLaunchSupervisor, BoundedFaultContextPreservesUtf8Characters) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "7", 1);
  ControllerLaunchSupervisor supervisor(100ms);
  std::string context(287U, 'a');
  for (int count = 0; count < 300; ++count)
    context += "\xc3\xa9";
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "utf8-fault-artifacts", context);
  const auto source = ControllerLaunchSupervisor::fault_source(started.process);
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 200 && !reason; ++attempt) {
    reason = source();
    if (!reason)
      std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_LE(reason->size(), 1024U);
  EXPECT_NE(reason->find("[truncated]"), std::string::npos);
  // The fixture's only non-ASCII character is a two-byte NFC e-acute.
  for (std::size_t byte = 0U; byte < reason->size(); ++byte) {
    const auto value = static_cast<unsigned char>((*reason)[byte]);
    if (value < 0x80U)
      continue;
    ASSERT_EQ(value, 0xc3U);
    ASSERT_LT(byte + 1U, reason->size());
    EXPECT_EQ(static_cast<unsigned char>((*reason)[++byte]), 0xa9U);
  }
  EXPECT_EQ(source(), reason);
}

TEST(ControllerLaunchSupervisor,
     UnavailableReadinessDoesNotReplacePrimaryFault) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "3", 1);
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts", "apply_id=apply.8");
  int reads = 0;
  const auto source = ControllerLaunchSupervisor::fault_source(
      started.process, [&]() -> ControllerLaunchReadinessEvidence {
        ++reads;
        throw std::runtime_error("test-only cached readiness unavailable");
      });
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 200 && !reason; ++attempt) {
    reason = source();
    if (!reason)
      std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_NE(reason->find("status 3"), std::string::npos);
  EXPECT_EQ(source(), reason);
  EXPECT_EQ(reads, 1);
  const auto evidence = started.process->exit_evidence();
  ASSERT_TRUE(evidence.has_value());
  EXPECT_EQ(evidence->request_context, "apply_id=apply.8");
  EXPECT_FALSE(evidence->readiness.has_value());
}

TEST(ControllerLaunchSupervisor,
     LeaderOnlyCrashCleanupKillsItsGroupAndPreservesOtherOccurrences) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto crashed =
      supervisor.ensure(command, fake.root() / "crashed.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(crashed.process->pid(), ".args")));
  GroupChild orphan(crashed.process->pid());
  const auto peer =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:aa", "dual_ur5e")),
                        fake.root() / "peer.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(peer.process->pid(), ".args")));

  ASSERT_EQ(::kill(crashed.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !crashed.process->exited().has_value();
       ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(crashed.process->exited().has_value());
  // WNOWAIT observation keeps the zombie leader's identity until group cleanup.
  siginfo_t status{};
  ASSERT_EQ(::waitid(P_PID, static_cast<id_t>(crashed.process->pid()), &status,
                     WEXITED | WNOHANG | WNOWAIT),
            0);
  EXPECT_EQ(status.si_pid, crashed.process->pid());
  EXPECT_TRUE(orphan.running());
  EXPECT_TRUE(supervisor.discard_candidate(crashed));
  EXPECT_TRUE(orphan.reap_killed());
  EXPECT_TRUE(alive(peer.process->pid()));

  const auto successor =
      supervisor.ensure(command, fake.root() / "successor.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(successor.process->pid(), ".args")));
  EXPECT_FALSE(supervisor.discard_candidate(crashed));
  // Old handles may still call stop(), but ownership was released before reuse.
  crashed.process->stop(0ms);
  EXPECT_TRUE(alive(successor.process->pid()));
  EXPECT_TRUE(alive(peer.process->pid()));
}

TEST(ControllerLaunchSupervisor, ComponentExitBeforeStopRemainsUnexpectedWithoutAPriorRead) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "7", 1);
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "early-exit.artifacts");
  ASSERT_TRUE(wait_for_unreaped_exit(started.process->pid()));
  started.process->stop(100ms);
  ASSERT_TRUE(started.process->exited());
  EXPECT_EQ(started.process->unexpected_exit(), started.process->exited());
}

TEST(ControllerLaunchSupervisor, StopInterruptsOnlyTheRunningLeader) {
  // The running launch interrupts its own nodes; a second SIGINT from the
  // group signal could kill a node mid-shutdown (stale DDS endpoints).
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(200ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  GroupChild group_child(started.process->pid(), false);
  started.process->stop(200ms);
  EXPECT_TRUE(started.process->exited());
  EXPECT_FALSE(started.process->unexpected_exit());
  // Not interrupted by the stop; only the group SIGKILL after the grace.
  EXPECT_TRUE(group_child.reap_killed());
}

TEST(ControllerLaunchSupervisor, StoppedNodeDrainsAfterTheKill) {
  // A hung node (here SIGSTOPped) ignores the interrupt; the group SIGKILL
  // after the grace ends it a moment later. The stop waits for that drain:
  // a scan racing the kill left the group Unknown and every later Apply
  // refused "old component group has not drained".
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(200ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  GroupChild hung(started.process->pid());
  ASSERT_TRUE(hung.stop());
  testing_support::ScopedHostErrorHistory history;
  started.process->stop(200ms);
  const auto cleanup = started.process->cleanup_observation();
  EXPECT_EQ(cleanup.state, ControllerLaunchCleanupState::kDrained);
  EXPECT_TRUE(cleanup.receipt.has_value());
  EXPECT_TRUE(hung.reap_killed());
  // The kill is reported once, with its process group.
  started.process->stop(200ms);
  ASSERT_EQ(history->count(HostErrorReport::Kind::kOccurred, "component_process_killed"), 1U);
  const auto reports = history->reports();
  const auto *details = reports.front().error.details.Ashost_event();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->pid, started.process->pid());
}

TEST(ControllerLaunchSupervisor, LostLeaderOwnershipNeverSignalsItsOldGroup) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  GroupChild group_child(started.process->pid());
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !started.process->exited();
       ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(started.process->exited().has_value());
  const auto evidence = started.process->exit_evidence();
  // Simulate an external reaper after a prior WNOWAIT exit observation.
  ASSERT_EQ(::waitpid(started.process->pid(), nullptr, 0),
            started.process->pid());
  EXPECT_TRUE(supervisor.discard_candidate(started));
  EXPECT_TRUE(group_child.running());
  EXPECT_EQ(started.process->exit_evidence()->observed_utc_ns,
            evidence->observed_utc_ns);
  started.process->stop(0ms);
  EXPECT_TRUE(group_child.running());
  // GroupChild's test-owned destructor performs explicit probe cleanup.
}

TEST(ControllerLaunchSupervisor,
     ALaunchThatFailsAtStartIsReportedWithItsStatus) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "3", 1);
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  {
    std::filesystem::create_directories(log);
    std::ofstream output(log / "existing-output.log");
    for (int index = 0; index < 24; ++index)
      output << "prior line " << index << "\n";
  }
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())), log);
  const auto fault = ControllerLaunchSupervisor::fault_source(started.process);
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 200 && !reason.has_value(); ++attempt) {
    reason = fault();
    if (!reason.has_value()) std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_NE(reason->find("status 3"), std::string::npos);
  const auto evidence = started.process->exit_evidence();
  ASSERT_TRUE(evidence.has_value());
  EXPECT_EQ(evidence->exit_status, 3);
  EXPECT_FALSE(evidence->signal.has_value());
}

TEST(ControllerLaunchSupervisor, AMissingLauncherFailsTheActivation) {
  TemporaryRoot root;
  const char *path = std::getenv("PATH");
  const std::string previous = path == nullptr ? "" : path;
  ::setenv("PATH", (root.path() / "empty").string().c_str(), 1);
  ControllerLaunchSupervisor supervisor(2s);
  EXPECT_THROW(static_cast<void>(supervisor.ensure(
                   ros2_control_launch_command(mock_artifacts(root.path())),
                   root.path() / "launch.artifacts")),
               manyforge::core::ProblemError);
  ::setenv("PATH", previous.c_str(), 1);
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
}

TEST(ControllerLaunchSupervisor,
     TheLaunchInheritsNoHostDescriptorAndExactRetirementPreservesItsPeer) {
  FakeLaunch fake;
  // A non-CLOEXEC descriptor of the host (like its private channels).
  const int host_fd = ::open("/dev/null", O_RDONLY);
  ASSERT_GE(host_fd, 0);
  ASSERT_EQ(::dup2(host_fd, 77), 77);
  ControllerLaunchSupervisor supervisor(2s);
  const auto lite6 = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "lite6.artifacts");
  const auto ur5e =
      supervisor.ensure(ros2_control_launch_command(mock_artifacts(
                            fake.root(), "sha256:aa", "dual_ur5e")),
                        fake.root() / "ur5e.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(lite6.process->pid(), ".fds")));
  std::istringstream fds(read_file(fake.out(lite6.process->pid(), ".fds")));
  for (std::string fd; std::getline(fds, fd);) {
    EXPECT_NE(fd, "77");
    EXPECT_NE(fd, std::to_string(host_fd));
  }
  ::close(77);
  ::close(host_fd);

  EXPECT_TRUE(supervisor.retire_exact(lite6.process));
  EXPECT_TRUE(lite6.process->exited().has_value());
  EXPECT_FALSE(supervisor.observe("dual_lite6").has_value());
  EXPECT_TRUE(alive(ur5e.process->pid()));
  EXPECT_TRUE(supervisor.observe("dual_ur5e")->running);
}

} // namespace

TEST(ControllerLaunchSupervisor,
     UnexpectedExitQueuesOnceAndPreservesCrashWithExactDrainReceipt) {
  FakeLaunch fake;
  manyforge::core::ManualScheduler scheduler;
  ControllerLaunchSupervisor supervisor(2s);
  const auto command =
      ros2_control_launch_command(mock_artifacts(fake.root()));
  const auto crashed =
      supervisor.ensure(command, fake.root() / "crashed.artifacts");
  const auto peer =
      supervisor.ensure(ros2_control_launch_command(
                            mock_artifacts(fake.root(), "sha256:peer", "peer")),
                        fake.root() / "peer.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(crashed.process->pid(), ".args")));
  GroupChild child(crashed.process->pid(), false);
  int readiness_reads = 0;
  const auto installed_readiness = [&] {
    ++readiness_reads;
    EXPECT_TRUE(child.running());
    EXPECT_EQ(
        scheduler.pending_count(manyforge::core::SchedulerPriority::Background),
        0U);
    ControllerLaunchReadinessEvidence readiness;
    readiness.known = true;
    return readiness;
  };
  const auto fault = ControllerLaunchSupervisor::fault_source(
      crashed.process, installed_readiness);
  int candidate_readiness_reads = 0;
  {
    const auto candidate =
        supervisor.ensure(command, fake.root() / "candidate.artifacts");
    ASSERT_EQ(candidate.decision, ControllerLaunchDecision::kKeep);
    ASSERT_EQ(candidate.process, crashed.process);
    const auto candidate_readiness =
        std::make_shared<ControllerLaunchReadinessEvidence>();
    static_cast<void>(ControllerLaunchSupervisor::fault_source(
        candidate.process,
        [weak = std::weak_ptr<ControllerLaunchReadinessEvidence>(
             candidate_readiness),
         &candidate_readiness_reads] {
          ++candidate_readiness_reads;
          const auto value = weak.lock();
          return value ? *value : ControllerLaunchReadinessEvidence{};
        }));
    EXPECT_FALSE(supervisor.discard_candidate(candidate));
  }
  ASSERT_EQ(::kill(crashed.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !crashed.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(crashed.process->exited());
  const auto first_exit = crashed.process->exit_evidence();
  ASSERT_TRUE(first_exit);
  EXPECT_TRUE(supervisor.request_unexpected_exit_cleanup(
      crashed.process, scheduler, 0, installed_readiness));
  EXPECT_EQ(readiness_reads, 1);
  EXPECT_EQ(candidate_readiness_reads, 0);
  ASSERT_TRUE(crashed.process->exit_evidence()->readiness);
  EXPECT_EQ(crashed.process->exit_evidence()->readiness->known, true);
  const auto first_fault = fault();
  ASSERT_TRUE(first_fault);
  for (int tick = 0; tick < 20; ++tick)
    EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(crashed.process,
                                                            scheduler, 0));
  EXPECT_EQ(
      scheduler.pending_count(manyforge::core::SchedulerPriority::Background),
      1U);
  EXPECT_EQ(crashed.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kPending);
  scheduler.advance_to(0, manyforge::core::SchedulerPriority::Background);
  const auto cleaned = crashed.process->cleanup_observation();
  ASSERT_EQ(cleaned.state, ControllerLaunchCleanupState::kDrained);
  ASSERT_TRUE(cleaned.receipt);
  EXPECT_EQ(cleaned.receipt->leader_pid, crashed.process->pid());
  EXPECT_EQ(cleaned.receipt->controllable_component_id,
            command.controllable_component_id);
  EXPECT_EQ(cleaned.receipt->launch_identity, command.identity);
  EXPECT_GT(cleaned.receipt->observed_utc_ns, 0);
  EXPECT_TRUE(child.reap_signal(SIGINT));
  EXPECT_TRUE(alive(peer.process->pid()));
  EXPECT_EQ(fault(), first_fault);
  EXPECT_EQ(crashed.process->exit_evidence()->observed_utc_ns,
            first_exit->observed_utc_ns);
  EXPECT_EQ(crashed.process->exit_evidence()->signal,
            std::optional<int>(SIGKILL));
  EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(crashed.process,
                                                          scheduler, 0));
  const auto successor =
      supervisor.ensure(command, fake.root() / "successor.artifacts");
  EXPECT_NE(successor.process, crashed.process);
  EXPECT_EQ(successor.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kNotRequested);
  EXPECT_FALSE(successor.process->cleanup_observation().receipt);
  EXPECT_TRUE(alive(successor.process->pid()));
}

TEST(ControllerLaunchSupervisor, HistoryReceivesOutputBeforeEitherDisplayLimit) {
  FakeLaunch fake;
  const std::string traceback = "Traceback start\n" + std::string(6000U, 'x') +
                                "\nModuleNotFoundError: missing bridge dependency";
  {
    std::ofstream script(fake.root() / "bin" / "ros2");
    script << "#!/bin/sh\nprintf '%s\\n' '" << traceback << "' >&2\nexit 1\n";
  }
  const auto scheduler = std::make_shared<SimpleScheduler>();
  const auto clock = std::make_shared<WallClock>();
  ControllerLaunchSupervisor supervisor(2s);
  using Evidence = std::pair<ControllerLaunchExitEvidence, ControllerLaunchOutputSnapshot>;
  const auto recorded = std::make_shared<std::promise<Evidence>>();
  auto record = recorded->get_future();
  supervisor.install_exit_cleanup(
      scheduler, clock, [recorded](const ControllerLaunchExitEvidence &exit,
                                   const ControllerLaunchOutputSnapshot &output) {
        recorded->set_value({exit, output});
      });
  const auto launched = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())), fake.root() / "exit.artifacts");
  ASSERT_EQ(record.wait_for(5s), std::future_status::ready);
  const auto [exit, output] = record.get();
  EXPECT_EQ(exit.pid, launched.process->pid());
  EXPECT_EQ(exit.controllable_component_id, launched.process->command().controllable_component_id);
  EXPECT_EQ(exit.exit_status, std::optional<int>(1));
  EXPECT_NE(output.tail.find("Traceback start"), std::string::npos);
  EXPECT_NE(output.tail.find("ModuleNotFoundError: missing bridge dependency"), std::string::npos);
  EXPECT_FALSE(output.truncated);
  EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(launched.process, *scheduler, clock->now()));
  supervisor.install_exit_cleanup(nullptr, nullptr);
}

TEST(ControllerLaunchSupervisor, HistoryRecordsExitWhileAnEscapedGrandchildHoldsThePipe) {
  FakeLaunch fake;
  const auto writer_pid = fake.root() / "writer.pid";
  const auto release = fake.root() / "release";
  int previous_subreaper = 0;
  ASSERT_EQ(::prctl(PR_GET_CHILD_SUBREAPER, &previous_subreaper), 0);
  ASSERT_EQ(::prctl(PR_SET_CHILD_SUBREAPER, 1), 0);
  struct WriterCleanup final {
    std::filesystem::path pid_file;
    std::filesystem::path release;
    int previous_subreaper;
    ~WriterCleanup() {
      std::ofstream{release};
      int pid = -1;
      std::ifstream(pid_file) >> pid;
      if (pid > 0) {
        int status = 0;
        // The supervisor has released the launch leader by now. Always reap
        // its escaped child, including when a fatal assertion skipped release.
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      }
      ::prctl(PR_SET_CHILD_SUBREAPER, previous_subreaper);
    }
  } writer_cleanup{writer_pid, release, previous_subreaper};
  {
    std::ofstream script(fake.root() / "bin" / "ros2");
    script << R"sh(#!/bin/sh
setsid /bin/sh -c '
    printf "%s\n" "$$" > "$1/writer.pid"
    while [ ! -e "$1/release" ]; do sleep 0.01; done
    printf "%s\n" "after-leader-exit" >&2
' writer "$1" &
while [ ! -s "$1/writer.pid" ]; do sleep 0.01; done
printf '%s\n' 'before-leader-exit' >&2
exit 17
)sh";
  }
  const auto scheduler = std::make_shared<SimpleScheduler>();
  const auto clock = std::make_shared<WallClock>();
  ControllerLaunchSupervisor supervisor(2s);
  using Evidence = std::pair<ControllerLaunchExitEvidence, ControllerLaunchOutputSnapshot>;
  const auto captured = std::make_shared<std::promise<Evidence>>();
  auto record = captured->get_future();
  supervisor.install_exit_cleanup(
      scheduler, clock, [captured](const ControllerLaunchExitEvidence &exit,
                                   const ControllerLaunchOutputSnapshot &output) {
        captured->set_value({exit, output});
      });
  auto command = ros2_control_launch_command(mock_artifacts(fake.root()));
  command.argv = {"ros2", fake.root().string()};
  const auto launched = supervisor.ensure(command, fake.root() / "exit.artifacts");
  ASSERT_EQ(record.wait_for(5s), std::future_status::ready);
  int pid = -1;
  ASSERT_TRUE(static_cast<bool>(std::ifstream(writer_pid) >> pid));
  ASSERT_GT(pid, 0);
  ASSERT_EQ(::getpgid(pid), pid);
  ASSERT_FALSE(std::filesystem::exists(release));
  const auto [exit, output] = record.get();
  EXPECT_EQ(exit.pid, launched.process->pid());
  EXPECT_EQ(exit.exit_status, std::optional<int>(17));
  EXPECT_NE(output.tail.find("before-leader-exit\n"), std::string::npos);

  std::ofstream{release};
  for (int attempt = 0; attempt < 200 &&
                        !launched.process->output_contains("after-leader-exit\n"); ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(launched.process->output_contains("after-leader-exit\n"));
  EXPECT_EQ(output.tail.find("after-leader-exit"), std::string::npos);
}

// OD-470 (bh): a launch leader's unexpected exit is cleaned up at the exit
// itself (its pidfd wakes the supervisor's spawner thread), with no status
// read and no other call: reading status causes no effect.
TEST(ControllerLaunchSupervisor, AnUnexpectedExitIsCleanedUpAtTheExitWithNoStatusRead) {
  FakeLaunch fake;
  const auto scheduler = std::make_shared<SimpleScheduler>();
  const auto clock = std::make_shared<WallClock>();
  ControllerLaunchSupervisor supervisor(2s);
  supervisor.install_exit_cleanup(scheduler, clock);
  const auto launched = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())), fake.root() / "exit.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(launched.process->pid(), ".args")));
  EXPECT_EQ(launched.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kNotRequested);
  ASSERT_EQ(::kill(launched.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 500 && launched.process->cleanup_observation().state !=
                                              ControllerLaunchCleanupState::kDrained;
       ++attempt)
    std::this_thread::sleep_for(10ms);
  const auto cleaned = launched.process->cleanup_observation();
  EXPECT_EQ(cleaned.state, ControllerLaunchCleanupState::kDrained);
  ASSERT_TRUE(cleaned.receipt);
  EXPECT_EQ(cleaned.receipt->leader_pid, launched.process->pid());
  ASSERT_TRUE(launched.process->exit_evidence());
  EXPECT_EQ(launched.process->exit_evidence()->signal, std::optional<int>(SIGKILL));
  supervisor.install_exit_cleanup(nullptr, nullptr);
}

TEST(ControllerLaunchSupervisor,
     BackgroundCleanupKeepsStatusResponsiveThroughoutTenSecondGrace) {
  FakeLaunch fake;
  SimpleScheduler scheduler;
  WallClock clock;
  const auto warm = std::make_shared<std::promise<void>>();
  auto warmed = warm->get_future();
  static_cast<void>(scheduler.schedule(
      clock.now(), [warm] { warm->set_value(); },
      manyforge::core::SchedulerPriority::Background));
  ASSERT_EQ(warmed.wait_for(2s), std::future_status::ready);
  ControllerLaunchSupervisor supervisor(10s);
  const auto crashed = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "crashed.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(crashed.process->pid(), ".args")));
  GroupChild child(crashed.process->pid());
  ASSERT_EQ(::kill(crashed.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !crashed.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(crashed.process->exited());
  const auto fault = ControllerLaunchSupervisor::fault_source(crashed.process);
  const auto first_fault = fault();
  ASSERT_TRUE(first_fault);
  ASSERT_TRUE(supervisor.request_unexpected_exit_cleanup(
      crashed.process, scheduler, clock.now()));
  const auto finished = std::make_shared<std::promise<void>>();
  auto completed = finished->get_future();
  static_cast<void>(scheduler.schedule(
      clock.now(), [finished] { finished->set_value(); },
      manyforge::core::SchedulerPriority::Background));
  ASSERT_EQ(completed.wait_for(100ms), std::future_status::timeout);
  EXPECT_TRUE(child.running());
  const auto before = std::chrono::steady_clock::now();
  for (int tick = 0; tick < 100; ++tick) {
    const auto status = supervisor.observe(
        crashed.process->command().controllable_component_id);
    ASSERT_TRUE(status);
    EXPECT_FALSE(status->running);
    EXPECT_TRUE(crashed.process->exit_evidence());
    EXPECT_EQ(crashed.process->cleanup_observation().state,
              ControllerLaunchCleanupState::kPending);
    EXPECT_EQ(fault(), first_fault);
    EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(
        crashed.process, scheduler, clock.now()));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - before, 750ms);
  ASSERT_EQ(completed.wait_for(12s), std::future_status::ready);
  EXPECT_TRUE(child.reap_killed());
  const auto outcome = crashed.process->cleanup_observation();
  // The post-KILL drain is awaited, never a one-shot scan racing the kill.
  EXPECT_EQ(outcome.state, ControllerLaunchCleanupState::kDrained);
  EXPECT_TRUE(outcome.receipt.has_value());
  EXPECT_EQ(fault(), first_fault);
}

TEST(ControllerLaunchSupervisor,
     QueuedCleanupDiscardLeavesNormalShutdownAndEvidenceIntact) {
  FakeLaunch fake;
  std::shared_ptr<ControllerLaunchProcess> process;
  std::optional<ControllerLaunchExitEvidence> first_exit;
  {
    ControllerLaunchSupervisor supervisor(2s);
    auto scheduler = std::make_unique<manyforge::core::ManualScheduler>();
    const auto started = supervisor.ensure(
        ros2_control_launch_command(mock_artifacts(fake.root())),
        fake.root() / "launch.artifacts");
    process = started.process;
    ASSERT_TRUE(fake.wait_for(fake.out(process->pid(), ".args")));
    ASSERT_EQ(::kill(process->pid(), SIGKILL), 0);
    for (int attempt = 0; attempt < 200 && !process->exited(); ++attempt)
      std::this_thread::sleep_for(10ms);
    first_exit = process->exit_evidence();
    ASSERT_TRUE(first_exit);
    ASSERT_TRUE(
        supervisor.request_unexpected_exit_cleanup(process, *scheduler, 0));
    EXPECT_EQ(scheduler->pending_count(
                  manyforge::core::SchedulerPriority::Background),
              1U);
    scheduler.reset(); // Like scheduler shutdown discarding an unstarted task.
    EXPECT_EQ(process->cleanup_observation().state,
              ControllerLaunchCleanupState::kPending);
  } // Normal supervisor teardown still retires and reaps the pinned occurrence.
  EXPECT_NE(process->cleanup_observation().state,
            ControllerLaunchCleanupState::kPending);
  EXPECT_EQ(process->exit_evidence()->observed_utc_ns, first_exit->observed_utc_ns);
  EXPECT_EQ(process->exit_evidence()->signal, std::optional<int>(SIGKILL));
  EXPECT_TRUE(ControllerLaunchSupervisor::fault_source(process)());
}

TEST(ControllerLaunchSupervisor,
     ExternallyReapedUnexpectedLeaderCannotProduceDrainReceipt) {
  FakeLaunch fake;
  manyforge::core::ManualScheduler scheduler;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  GroupChild child(started.process->pid());
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  ASSERT_EQ(::waitpid(started.process->pid(), nullptr, 0),
            started.process->pid());
  EXPECT_TRUE(supervisor.request_unexpected_exit_cleanup(started.process,
                                                         scheduler, 0));
  scheduler.advance_to(0, manyforge::core::SchedulerPriority::Background);
  EXPECT_EQ(started.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kUnknown);
  EXPECT_FALSE(started.process->cleanup_observation().receipt);
  EXPECT_TRUE(child.running());
  EXPECT_TRUE(ControllerLaunchSupervisor::fault_source(started.process)());
}

TEST(ControllerLaunchSupervisor,
     CleanupSchedulingFailureIsUnknownAndNeverAutomaticallyRetried) {
  class RejectingScheduler final : public manyforge::core::IScheduler {
  public:
    manyforge::core::ScheduleHandle
    schedule(manyforge::core::TimePoint, std::function<void()>,
             manyforge::core::SchedulerPriority) override {
      ++attempts;
      throw std::runtime_error("test-only scheduler queue unavailable");
    }
    void cancel(manyforge::core::ScheduleHandle) override {}
    int attempts{0};
  } scheduler;
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(100ms);
  const auto started = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  ASSERT_EQ(::kill(started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 200 && !started.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(started.process->exited());
  EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(started.process,
                                                          scheduler, 0));
  EXPECT_EQ(started.process->cleanup_observation().state,
            ControllerLaunchCleanupState::kUnknown);
  EXPECT_FALSE(started.process->cleanup_observation().receipt);
  EXPECT_FALSE(supervisor.request_unexpected_exit_cleanup(started.process,
                                                          scheduler, 0));
  EXPECT_EQ(scheduler.attempts, 1);
  EXPECT_TRUE(ControllerLaunchSupervisor::fault_source(started.process)());
}

// sim-plc-peer-design-02/03: the simulated PLC lane (ROS-free parts).
namespace {

[[nodiscard]] std::vector<SimulatedPlcRow> plc_rows() {
  return {{"ros_set_bool", std::nullopt, "/plc_io/in_0"},
          {"ros_bool", "/plc_io/ready", std::nullopt},
          {"mock", std::nullopt, std::nullopt},
          {"ros_bool", "/plc_io/out_0", std::nullopt},
          {"ros_bool", "/plc_io/ready", std::nullopt}};
}

[[nodiscard]] SimulatedPlcPlan plc_plan(const std::filesystem::path &dir) {
  auto plan = plan_simulated_plc(true, "plc_io", plc_rows(), dir);
  if (!plan) throw std::logic_error("fixture plan absent");
  return *plan;
}

} // namespace

TEST(SimulatedPlcPlan, OnlyASimulatedUnitGetsASimulatedPlc) {
  // Structural Real-lane guard: a unit hosting a real (measured)
  // component yields no PLC (per-component authority).
  EXPECT_FALSE(
      plan_simulated_plc(false, "plc_io", plc_rows(), "/cfg").has_value());
  const auto plan =
      plan_simulated_plc(true, "plc_io", plc_rows(), "/cfg");
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->device_id, "plc_io");
  EXPECT_EQ(plan->config_dir, std::filesystem::path("/cfg"));
  // Sorted, unique, Mock rows ignored.
  EXPECT_EQ(plan->subscribed_topics,
            (std::vector<std::string>{"/plc_io/out_0", "/plc_io/ready"}));
  EXPECT_EQ(plan->served_services,
            std::vector<std::string>{"/plc_io/in_0"});
}

TEST(SimulatedPlcPlan, OnlyGenericRosDevicesGetOne) {
  EXPECT_FALSE(plan_simulated_plc(true, "station_io",
                                  {{"mock", std::nullopt, std::nullopt},
                                   {"mock_output", std::nullopt, std::nullopt}},
                                  "/cfg"));
  EXPECT_FALSE(plan_simulated_plc(true, "plc_io", {}, "/cfg"));
  // Robot-provided I/O is served by the robot's own peer, never a sim PLC.
  auto rows = plc_rows();
  rows.push_back({"ros2_control_gpio", "/io_states", std::nullopt});
  EXPECT_FALSE(plan_simulated_plc(true, "plc_io", rows, "/cfg"));
  // A generic row without its address is not a generic ROS endpoint.
  EXPECT_FALSE(plan_simulated_plc(true, "plc_io",
                                  {{"ros_bool", std::nullopt, std::nullopt}},
                                  "/cfg"));
}

TEST(SimulatedPlcPlan, ConfigDirectoryPrefersTheOverrideThenTheStateRoot) {
  EXPECT_EQ(resolve_simulated_plc_config_dir("/site/plc", "/state"),
            std::filesystem::path("/site/plc"));
  EXPECT_EQ(resolve_simulated_plc_config_dir("", "/state"),
            std::filesystem::path("/state/sim_plc"));
  EXPECT_EQ(resolve_simulated_plc_config_dir(nullptr, nullptr),
            std::filesystem::path("/tmp/manyforge-state/sim_plc"));
  EXPECT_EQ(resolve_simulated_plc_config_dir(nullptr, ""),
            std::filesystem::path("/tmp/manyforge-state/sim_plc"));
}

TEST(SimulatedPlcLaunchCommand, ContractArgvLaneAndKeepAcrossApply) {
  const auto command = simulated_plc_launch_command(plc_plan("/cfg/sim_plc"));
  EXPECT_EQ(command.argv,
            (std::vector<std::string>{"ros2", "launch", "manyforge_ros_bringup",
                                      "sim_plc.launch.py", "device:=plc_io",
                                      "config_dir:=/cfg/sim_plc"}));
  EXPECT_EQ(command.controllable_component_id, "plc_io");
  EXPECT_EQ(command.lane, ControllerLaunchLane::kSimulatedPlc);
  EXPECT_TRUE(command.keep_across_apply);
  EXPECT_THROW((void)simulated_plc_launch_command(SimulatedPlcPlan{}),
               ControllerLaunchProcessError);
}

TEST(SimulatedPlcLaunchCommand, IdentityIsLaunchInputsNotTheSettingsFile) {
  TemporaryRoot root;
  const auto dir = root.path() / "sim_plc";
  std::filesystem::create_directories(dir);
  const auto settings = dir / "plc_io.yaml";
  std::ofstream(settings) << "inputs: 8\n";
  const auto first = simulated_plc_launch_command(plc_plan(dir));
  std::ofstream(settings, std::ios::trunc) << "inputs: 2\nready: false\n";
  const auto edited = simulated_plc_launch_command(plc_plan(dir));
  EXPECT_EQ(first.identity, edited.identity);
  EXPECT_EQ(first.argv, edited.argv);

  auto other_device = plc_plan(dir);
  other_device.device_id = "plc_b";
  auto other_dir = plc_plan(root.path() / "elsewhere");
  auto other_topic = plc_plan(dir);
  other_topic.subscribed_topics.push_back("/plc_io/out_1");
  auto other_service = plc_plan(dir);
  other_service.served_services = {"/plc_io/in_1"};
  for (const auto &changed : {other_device, other_dir, other_topic, other_service})
    EXPECT_NE(simulated_plc_launch_command(changed).identity, first.identity);
}

TEST(SimulatedPlcLaunchCommand, KeepRestartRulesFollowTheIdentity) {
  const auto command = simulated_plc_launch_command(plc_plan("/cfg"));
  EXPECT_EQ(decide_controller_launch(std::nullopt, command),
            ControllerLaunchDecision::kStart);
  EXPECT_EQ(decide_controller_launch(
                ControllerLaunchObservation{command.identity, true, true},
                command),
            ControllerLaunchDecision::kKeep);
  EXPECT_EQ(decide_controller_launch(
                ControllerLaunchObservation{"changed", true, true}, command),
            ControllerLaunchDecision::kRestart);
  EXPECT_EQ(decide_controller_launch(
                ControllerLaunchObservation{command.identity, true, false},
                command),
            ControllerLaunchDecision::kRestart);
}

// A launch whose controller load was refused or ended unknown is restarted by
// the next Apply, even when unchanged (OD-597 (12)); its calls are never
// re-sent on the same launch.
TEST(ControllerLaunchDecision, AnEndedLoadIsClearedByARestart) {
  const auto command = simulated_plc_launch_command(plc_plan("/cfg"));
  EXPECT_EQ(decide_controller_launch(
                ControllerLaunchObservation{command.identity, true, true, true},
                command),
            ControllerLaunchDecision::kRestart);
  EXPECT_EQ(decide_controller_launch(
                ControllerLaunchObservation{command.identity, true, true, false},
                command),
            ControllerLaunchDecision::kKeep);
}

TEST(SimulatedPlcSupervisor, StartsKeepsRestartsAndRetiresWithoutAFault) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto log = fake.root() / "launch.artifacts";
  const auto plan = plc_plan(fake.root() / "sim_plc");
  const auto first = supervisor.ensure(simulated_plc_launch_command(plan), log);
  EXPECT_EQ(first.decision, ControllerLaunchDecision::kStart);
  ASSERT_TRUE(fake.wait_for(fake.out(first.process->pid(), ".args")));
  EXPECT_NE(read_file(fake.out(first.process->pid(), ".args"))
                .find("sim_plc.launch.py\ndevice:=plc_io\n"),
            std::string::npos);
  const auto kept = supervisor.ensure(simulated_plc_launch_command(plan), log);
  EXPECT_EQ(kept.decision, ControllerLaunchDecision::kKeep);
  EXPECT_EQ(kept.process, first.process);

  auto changed_plan = plan;
  changed_plan.served_services.push_back("/plc_io/in_1");
  const auto changed =
      supervisor.ensure(simulated_plc_launch_command(changed_plan), log);
  EXPECT_EQ(changed.decision, ControllerLaunchDecision::kRestart);
  EXPECT_TRUE(first.process->exited().has_value());
  EXPECT_FALSE(ControllerLaunchSupervisor::fault_source(first.process)());

  // Removal/Close retire the exact occurrence; an ordered stop is no fault.
  ASSERT_TRUE(supervisor.retire_exact(changed.process));
  EXPECT_TRUE(changed.process->exited().has_value());
  EXPECT_FALSE(ControllerLaunchSupervisor::fault_source(changed.process)());
  EXPECT_FALSE(supervisor.observe("plc_io").has_value() &&
               supervisor.observe("plc_io")->running);
}

TEST(SimulatedPlcSupervisor, ANonZeroExitIsAFaultNamingTheCode) {
  FakeLaunch fake;
  ::setenv("FAKE_LAUNCH_EXIT", "3", 1); // endpoint occupied
  ControllerLaunchSupervisor supervisor(2s);
  const auto started =
      supervisor.ensure(simulated_plc_launch_command(plc_plan(fake.root())),
                        fake.root() / "launch.artifacts");
  const auto fault = ControllerLaunchSupervisor::fault_source(started.process);
  std::optional<std::string> reason;
  for (int attempt = 0; attempt < 300 && !reason; ++attempt) {
    reason = fault();
    if (!reason) std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(reason.has_value());
  EXPECT_NE(reason->find("exited with status 3"), std::string::npos) << *reason;
  EXPECT_NE(reason->find("component=\"plc_io\""), std::string::npos) << *reason;
  ::unsetenv("FAKE_LAUNCH_EXIT");
  // The next Apply restarts it (never the supervisor by itself).
  const auto again =
      supervisor.ensure(simulated_plc_launch_command(plc_plan(fake.root())),
                        fake.root() / "launch.artifacts");
  EXPECT_EQ(again.decision, ControllerLaunchDecision::kRestart);
  supervisor.stop_all();
}

TEST(SimulatedPlcSupervisor, ADeadSimulatedPlcIsNotAnApplyKeeper) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto started =
      supervisor.ensure(simulated_plc_launch_command(plc_plan(fake.root())),
                        fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  // A running pure-I/O owner's simulated PLC keeps its component.
  EXPECT_TRUE(owned_launch_live(started.process.get(), false, false));
  ASSERT_EQ(::kill(-started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 300 && !started.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(started.process->exited());
  // Dead: not a keeper, so the next (even Program-only) Apply rebuilds the
  // device and restarts its PLC.
  EXPECT_FALSE(owned_launch_live(started.process.get(), false, false));
  // Unchanged rules for owners without their own launch.
  EXPECT_TRUE(owned_launch_live(nullptr, false, false));
  EXPECT_FALSE(owned_launch_live(nullptr, true, false));
  EXPECT_TRUE(owned_launch_live(nullptr, true, true));
  const auto again =
      supervisor.ensure(simulated_plc_launch_command(plc_plan(fake.root())),
                        fake.root() / "launch.artifacts");
  EXPECT_EQ(again.decision, ControllerLaunchDecision::kRestart);
  EXPECT_TRUE(owned_launch_live(again.process.get(), false, false));
  supervisor.stop_all();
}

TEST(SimulatedPlcSupervisor, ARebuiltDeviceKeepsItsPlcWhileTheLaunchIdentityHolds) {
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto plan = plc_plan(fake.root());
  const auto started = supervisor.ensure(simulated_plc_launch_command(plan),
                                         fake.root() / "launch.artifacts");
  ASSERT_TRUE(fake.wait_for(fake.out(started.process->pid(), ".args")));
  EXPECT_TRUE(simulated_plc_launch_survives(started.process.get(), plan));
  auto changed = plan;
  changed.served_services.push_back("/plc_io/in_1");
  EXPECT_FALSE(simulated_plc_launch_survives(started.process.get(), changed));
  // Device removed or Close: no candidate plan.
  EXPECT_FALSE(simulated_plc_launch_survives(started.process.get(), std::nullopt));
  EXPECT_FALSE(simulated_plc_launch_survives(nullptr, plan));
  // The supervisor's ensure-by-identity then keeps the same process.
  const auto kept = supervisor.ensure(simulated_plc_launch_command(plan),
                                      fake.root() / "launch.artifacts");
  EXPECT_EQ(kept.decision, ControllerLaunchDecision::kKeep);
  EXPECT_EQ(kept.process, started.process);
  ASSERT_EQ(::kill(-started.process->pid(), SIGKILL), 0);
  for (int attempt = 0; attempt < 300 && !started.process->exited(); ++attempt)
    std::this_thread::sleep_for(10ms);
  EXPECT_FALSE(simulated_plc_launch_survives(started.process.get(), plan));
  // Another lane's process never survives as a simulated PLC.
  const auto mock = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root())),
      fake.root() / "launch.artifacts");
  EXPECT_FALSE(simulated_plc_launch_survives(mock.process.get(), plan));
  supervisor.stop_all();
}

#ifdef MANYFORGE_TEST_RETIRED_COMPOSITION
TEST(ControllerLaunchSupervisor, RetiredCompositionProtectsPreparedProcessAndRetiresUnique) {
  namespace host = manyforge::roboplan_backend::host_detail;
  namespace core = manyforge::core;
  FakeLaunch fake;
  ControllerLaunchSupervisor supervisor(2s);
  const auto protected_process = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root(), "sha256:aa", "protected")),
      fake.root() / "protected-launch").process;
  const auto unique_process = supervisor.ensure(
      ros2_control_launch_command(mock_artifacts(fake.root(), "sha256:bb", "unique")),
      fake.root() / "unique-launch").process;
  ASSERT_TRUE(fake.wait_for(fake.out(protected_process->pid(), ".args")));
  ASSERT_TRUE(fake.wait_for(fake.out(unique_process->pid(), ".args")));
  const int protected_pid = protected_process->pid();
  const int unique_pid = unique_process->pid();
  auto view = [](const std::string &name) {
    return std::make_unique<host::Composition>(
        core::ControllableComponentId(name), nullptr, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt, host::CanonicalValue(nullptr),
        host::CanonicalValue(nullptr), nullptr, nullptr, core::ProjectionRevisionDTO{},
        core::ActiveBundlePublicationGeneration(1U), std::nullopt, std::nullopt);
  };
  std::unique_ptr<host::Composition> active, failed;
  auto prepared = view("prepared");
  prepared->controller_process = protected_process;
  auto retired = view("retired");
  retired->controller_process = protected_process;
  auto unique = view("unique");
  unique->controller_process = unique_process;
  retired->participant_compositions.push_back(std::move(unique));
  WallClock clock;
  core::ManualScheduler scheduler;
  const auto database = fake.root() / "retirement.sqlite";
  core::SqliteOperationJournal journal(database, core::CellId("retired-process"), 16U);
  core::ResourceAddressedExecutionKernelConfig kernel_config{
      core::ApplicationStartId{0x3f9a0000000000a1ULL}, core::CellId("retired-process"), 16U};
  kernel_config.empty_runtime_retained_bundle_id = core::RetainedBundleId("retired-process-bundle");
  kernel_config.empty_runtime_graph_revision = core::GraphRevision("retired-process-graph");
  auto kernel = core::testing::make_heap_resource_addressed_kernel(
      {}, clock, scheduler, journal, kernel_config);
  std::mutex mutex;
  std::set<core::IResolvedParticipantExecutionEngine *> engines;
  const host::Composition *logged = nullptr;
  std::optional<manyforge::roboplan_backend::RetiringOccupancyMap> retiring_map;
  std::vector<const ControllerLaunchProcess *> retired_processes;
  int reclaimed = 0;
  host::TryReleaseRetiredComposition(
      mutex, active, prepared, failed, retired, engines, logged, retiring_map, [&] { return kernel.get(); },
      [](const host::Composition &) { return std::set<core::IResolvedParticipantExecutionEngine *>{}; },
      [](const host::Composition &root) {
        std::vector<std::pair<int, const host::Composition *>> result{{0, &root}};
        for (const auto &child : root.participant_compositions) result.emplace_back(0, child.get());
        return result;
      },
      [&](const auto &process) { retired_processes.push_back(process.get()); return supervisor.retire_exact(process); },
      [&] { ++reclaimed; },
      [](bool ok, const char *message) { if (!ok) throw std::runtime_error(message); });
  EXPECT_FALSE(retired);
  EXPECT_EQ(reclaimed, 1);
  ASSERT_EQ(retired_processes.size(), 1U);
  EXPECT_EQ(retired_processes.front(), unique_process.get());
  EXPECT_TRUE(alive(protected_pid));
  EXPECT_FALSE(alive(unique_pid));

  // A different pending entry pins the real process after the prepared root
  // is removed; this retired tree must not stop it.
  prepared.reset();
  retired = view("retired-again");
  retired->controller_process = protected_process;
  host::RetainedComponentSnapshot retained{
      nullptr, nullptr, nullptr,
      {core::ProductId("fixture-product"), core::RetainedProductKind::kPlanningCollisionModel,
       core::ProductContractId("fixture-contract"), core::ProductContractRevision("fixture-revision"), {}},
      std::nullopt, host::CanonicalValue(nullptr), host::CanonicalValue(nullptr), nullptr, protected_process};
  host::PendingDiscard pending{nullptr, {std::move(retained)}, "pending-process", false};
  std::vector<host::ProtectedCompositionPins> pending_pins;
  std::set<core::IResolvedParticipantExecutionEngine *> pending_engines;
  const auto registrations = [](const host::Composition &) {
    return std::set<core::IResolvedParticipantExecutionEngine *>{};
  };
  host::CollectRetainedPendingProtection(pending, pending_pins, pending_engines, registrations);
  host::TryReleaseRetiredComposition(
      mutex, active, prepared, failed, retired, engines, logged, retiring_map, [&] { return kernel.get(); }, registrations,
      [](const host::Composition &root) {
        std::vector<std::pair<int, const host::Composition *>> result{{0, &root}};
        for (const auto &child : root.participant_compositions) result.emplace_back(0, child.get());
        return result;
      },
      [&](const auto &process) { retired_processes.push_back(process.get()); return supervisor.retire_exact(process); },
      [&] { ++reclaimed; },
      [](bool ok, const char *message) { if (!ok) throw std::runtime_error(message); },
      pending_pins, pending_engines);
  EXPECT_FALSE(retired);
  EXPECT_EQ(retired_processes.size(), 1U);
  EXPECT_TRUE(alive(protected_pid));
  EXPECT_EQ(pending.snapshots.front().controller_process.get(), protected_process.get());
  kernel.reset();
  journal.Close();
}
#endif
