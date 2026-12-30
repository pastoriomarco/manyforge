#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>
#include <manyforge_roboplan/host_error_report.hpp>
#include "child_spawn_thread.hpp"
#include <manyforge_content_identity/content_identity.hpp>

#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <fstream>
#include <iomanip>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <set>
#include <sstream>

extern char **environ;

namespace manyforge::roboplan_backend {
namespace {

[[noreturn]] void fail_closing() {
  auto error = core::MakeError("component_not_ready", core::ErrorReason::owner_closing);
  error.producer = "execution_host";
  throw core::TypedError(std::move(error));
}

[[noreturn]] void fail_spawn(const int error_number) {
  auto error = core::MakeError("component_process_start_failed");
  error.producer = "execution_host";
  core::SetExternalText(error, std::strerror(error_number));
  throw core::TypedError(std::move(error));
}

constexpr std::string_view kRos2 = "ros2";
constexpr std::string_view kBringupPackage = "manyforge_ros_bringup";
constexpr std::string_view kRos2ControlLaunchFile = "ros2_control.launch.py";
constexpr std::string_view kIsaacGripperLaunchFile = "isaac_gripper.launch.py";
constexpr std::string_view kSimulatedPlcLaunchFile = "sim_plc.launch.py";
constexpr std::string_view kPoseSourceLaunchFile = "pose_source.launch.py";
constexpr std::string_view kAiModelLaunchFile = "ai_model.launch.py";

[[nodiscard]] int parent_death_signal(const ControllerLaunchCommand &command) {
  const auto &argv = command.argv;
  // The parent-death signal applies only to these qualified ROS launch roles. Arbitrary
  // controller commands retain their existing SIGTERM policy.
  if (argv.size() >= 4U && argv[0] == kRos2 && argv[1] == "launch" &&
      argv[2] == kBringupPackage &&
      ((command.lane == ControllerLaunchLane::kRos2Control &&
        argv[3] == kRos2ControlLaunchFile) ||
       (command.lane == ControllerLaunchLane::kIsaac &&
        argv[3] == kIsaacGripperLaunchFile) ||
       (command.lane == ControllerLaunchLane::kSimulatedPlc &&
        argv[3] == kSimulatedPlcLaunchFile) ||
       (command.lane == ControllerLaunchLane::kPoseSource &&
        argv[3] == kPoseSourceLaunchFile) ||
       (command.lane == ControllerLaunchLane::kAiModel &&
        argv[3] == kAiModelLaunchFile) ||
       // A component process's launch file keeps SIGINT out of its tasks.
       command.lane == ControllerLaunchLane::kComponent))
    return SIGINT;
  return SIGTERM;
}

[[nodiscard]] std::string argument_name(const std::string &argument) {
  const auto separator = argument.find(":=");
  // `ros2 launch` rejects an empty value before anything starts: an absent
  // value is an omitted argument, never `name:=`.
  if (separator == std::string::npos || separator == 0U ||
      separator + 2U == argument.size()) {
    throw core::ProblemError(argument, core::ProblemKind::syntax);
  }
  return argument.substr(0U, separator);
}

[[nodiscard]] std::string
identity_of(const ControllerLaunchArtifacts &artifacts,
            const std::vector<std::string> &further) {
  std::ostringstream out;
  out << (artifacts.lane == ControllerLaunchLane::kRos2Control ? "ros2_control" : "isaac")
      << '\n'
      << artifacts.controllable_component_id << '\n'
      << artifacts.controller_profile << '\n'
      << artifacts.runtime_namespace << '\n'
      << artifacts.arm_controller_name << '\n';
  // ROS name tokens contain no comma. Preserve the existing empty and
  // single-controller identities exactly.
  for (std::size_t i = 0; i < artifacts.gripper_controller_names.size(); ++i) {
    if (i != 0U) out << ',';
    out << artifacts.gripper_controller_names[i];
  }
  out << '\n' << artifacts.frame_prefix << '\n'
      << artifacts.robot_description_sha256 << '\n'
      << artifacts.controllers_sha256 << '\n';
  for (const auto &argument : further) out << argument << '\n';
  return out.str();
}

void require_artifacts(const ControllerLaunchArtifacts &artifacts,
                       const ControllerLaunchLane lane) {
  if (artifacts.lane != lane || artifacts.controllable_component_id.empty() ||
      artifacts.runtime_namespace.empty() ||
      artifacts.robot_description_file.empty() ||
      artifacts.controllers_file.empty() ||
      artifacts.robot_description_sha256.empty() ||
      artifacts.controllers_sha256.empty()) {
    throw core::ProblemError("artifacts." + artifacts.controllable_component_id,
                             core::ProblemKind::incomplete);
  }
}

[[nodiscard]] std::optional<std::string>
resolve_executable(const std::string &name) {
  if (name.find('/') != std::string::npos) {
    return ::access(name.c_str(), X_OK) == 0 ? std::optional(name)
                                             : std::nullopt;
  }
  const char *path = std::getenv("PATH");
  if (path == nullptr) return std::nullopt;
  std::string_view rest(path);
  while (true) {
    const auto colon = rest.find(':');
    const auto directory = rest.substr(0U, colon);
    if (!directory.empty()) {
      auto candidate = std::string(directory) + "/" + name;
      struct stat status {};
      if (::stat(candidate.c_str(), &status) == 0 &&
          S_ISREG(status.st_mode) && ::access(candidate.c_str(), X_OK) == 0) {
        return candidate;
      }
    }
    if (colon == std::string_view::npos) break;
    rest.remove_prefix(colon + 1U);
  }
  return std::nullopt;
}

[[nodiscard]] std::string describe_status(const int status) {
  const std::string subject = "controller launch";
  if (WIFEXITED(status)) {
    return subject + " exited with status " +
           std::to_string(WEXITSTATUS(status));
  }
  if (WIFSIGNALED(status)) {
    return subject + " was terminated by signal " +
           std::to_string(WTERMSIG(status));
  }
  return subject + " ended";
}


[[nodiscard]] std::int64_t observed_utc_now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/// Presentation of a UTC ns instant for log lines (ISO 8601, 9 digits, Z).
[[nodiscard]] std::string utc_text(const std::int64_t utc_ns) {
  constexpr std::int64_t kNanosPerSecond = 1'000'000'000;
  const auto fraction = utc_ns % kNanosPerSecond;
  const auto whole = static_cast<std::time_t>(utc_ns / kNanosPerSecond);
  std::tm utc{};
  if (::gmtime_r(&whole, &utc) == nullptr)
    return "unavailable";
  std::ostringstream out;
  out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%S") << '.' << std::setfill('0')
      << std::setw(9) << fraction << 'Z';
  return out.str();
}

[[nodiscard]] std::string log_field(const std::string_view value) {
  std::string escaped;
  for (const char character : value) {
    switch (character) {
    case '\n':
      escaped += "\\n";
      break;
    case '\r':
      escaped += "\\r";
      break;
    case '\t':
      escaped += "\\t";
      break;
    default:
      escaped += character;
      break;
    }
  }
  std::ostringstream out;
  out << std::quoted(escaped);
  return out.str();
}

[[nodiscard]] std::string bounded_text(std::string text,
                                       const std::size_t limit) {
  constexpr std::string_view marker = "[truncated]";
  if (text.size() <= limit)
    return text;
  if (limit <= marker.size())
    return std::string(marker.substr(0U, limit));
  auto end = limit - marker.size();
  // Preserve a complete UTF-8 prefix; NFC input stays NFC after truncation.
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U)
    --end;
  text.resize(end);
  text += marker;
  return text;
}

// Bound the encoded quoted field without splitting an escape or losing its quote.
[[nodiscard]] std::string bounded_log_field(const std::string_view value,
                                           const std::size_t limit) {
  auto rendered = log_field(value);
  if (rendered.size() <= limit) return rendered;
  std::size_t low = 0U;
  std::size_t high = value.size();
  std::string result = log_field("[truncated]");
  while (low <= high) {
    const auto middle = low + (high - low) / 2U;
    auto end = middle;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U)
      --end;
    auto candidate = log_field(std::string(value.substr(0U, end)) + "[truncated]");
    if (candidate.size() <= limit) {
      result = std::move(candidate);
      low = middle + 1U;
    } else {
      if (middle == 0U) break;
      high = middle - 1U;
    }
  }
  return result;
}

[[nodiscard]] std::uint64_t output_lines(const std::string_view text) {
  if (text.empty())
    return 0U;
  return static_cast<std::uint64_t>(
             std::count(text.begin(), text.end(), '\n')) +
         (text.back() == '\n' ? 0U : 1U);
}

// A zombie leader pins the group identity but does not mean a launch node is
// still running. Only used during the existing bounded Linux shutdown helper.
// Failure to inspect a member is conservatively treated as a live group.
[[nodiscard]] bool group_has_running_members(const int group_id) {
  std::error_code error;
  std::filesystem::directory_iterator entries("/proc", error);
  if (error)
    return true;
  const std::filesystem::directory_iterator end;
  for (; entries != end; entries.increment(error)) {
    if (error)
      return true;
    const auto name = entries->path().filename().string();
    if (name.empty() ||
        !std::all_of(name.begin(), name.end(), [](const char value) {
          return value >= '0' && value <= '9';
        })) {
      continue;
    }
    std::ifstream input(entries->path() / "stat");
    std::string line;
    if (!std::getline(input, line)) {
      // A process that disappeared during the scan is harmless. An existing
      // unreadable process leaves membership indeterminate.
      if (std::filesystem::exists(entries->path(), error) || error)
        return true;
      continue;
    }
    const auto command_end = line.rfind(')');
    if (command_end == std::string::npos)
      return true;
    std::istringstream fields(line.substr(command_end + 1U));
    char state = 0;
    int parent_id = 0;
    int process_group = 0;
    if (!(fields >> state >> parent_id >> process_group))
      return true;
    if (process_group == group_id && state != 'Z' && state != 'X')
      return true;
  }
  return static_cast<bool>(error);
}

void prepare_upstream_log_directory(
    const std::filesystem::path &artifacts_root) {
  if (artifacts_root.empty() || !artifacts_root.is_absolute())
    throw core::ProblemError("artifacts_root", core::ProblemKind::invalid_value);
  const auto upstream_logs = artifacts_root / "ros";
  std::error_code directory_error;
  std::filesystem::create_directories(upstream_logs, directory_error);
  if (directory_error)
    throw core::ProblemError(upstream_logs.string(), core::ProblemKind::unavailable,
                             directory_error.message());
  for (const auto &directory : {artifacts_root, upstream_logs}) {
    if (!std::filesystem::is_directory(directory, directory_error)) {
      if (directory_error)
        throw core::ProblemError(directory.string(), core::ProblemKind::unavailable,
                                 directory_error.message());
      throw core::ProblemError(directory.string(), core::ProblemKind::wrong_type);
    }
    if (::faccessat(AT_FDCWD, directory.c_str(), W_OK | X_OK, AT_EACCESS) != 0)
      throw core::ProblemError(directory.string(), core::ProblemKind::unavailable,
                               std::strerror(errno));
  }
}

struct SpawnResult final {
  int pid{-1};
  int output_read_fd{-1};
  /// The leader's pidfd (CLOEXEC): readable once it exits (OD-470 (bh)).
  int exit_fd{-1};
};

/// fork+exec; runs on the ChildSpawnThread (OD-663), whose life the
/// launch's PR_SET_PDEATHSIG follows.
[[nodiscard]] SpawnResult
spawn_now(const std::vector<std::string> &argv,
          const std::filesystem::path &artifacts_root,
          const int parent_death_signal) {
  if (argv.empty())
    throw core::ProblemError("argv", core::ProblemKind::empty);
  const auto executable = resolve_executable(argv.front());
  if (!executable.has_value()) {
    throw core::ProblemError(argv.front(), core::ProblemKind::missing);
  }
  const auto upstream_logs = artifacts_root / "ros";
  // Prepare complete private exec inputs before fork; never mutate host
  // environ. The launch logs below its own artifact root.
  std::vector<std::string> environment;
  for (auto entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    const std::string_view value(*entry);
    if (value.substr(0U, 12U) != "ROS_LOG_DIR=") environment.emplace_back(value);
  }
  environment.push_back("ROS_LOG_DIR=" + upstream_logs.string());
  std::vector<char *> environment_args;
  for (auto &entry : environment)
    environment_args.push_back(entry.data());
  environment_args.push_back(nullptr);
  int output[2];
  if (::pipe2(output, O_CLOEXEC) != 0)
    fail_spawn(errno);
  // Only the read end is nonblocking. Child writes retain normal ROS semantics.
  if (::fcntl(output[0], F_SETFL, O_NONBLOCK) < 0) {
    const int reader_errno = errno;
    ::close(output[0]);
    ::close(output[1]);
    fail_spawn(reader_errno);
  }
  const int null_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  int report[2];
  if (null_fd < 0 || ::pipe2(report, O_CLOEXEC) != 0) {
    const int descriptor_errno = errno;
    ::close(output[0]);
    ::close(output[1]);
    if (null_fd >= 0) ::close(null_fd);
    fail_spawn(descriptor_errno);
  }
  std::vector<char *> args;
  for (const auto &argument : argv) {
    args.push_back(const_cast<char *>(argument.c_str()));
  }
  args.push_back(nullptr);
  const pid_t parent = ::getpid();
  const pid_t child = ::fork();
  if (child == 0) {
    // Async-signal-safe calls only until exec.
    sigset_t all;
    ::sigemptyset(&all);
    ::sigprocmask(SIG_SETMASK, &all, nullptr);
    for (const int signal_number : {SIGINT, SIGTERM, SIGPIPE, SIGCHLD,
                                    SIGHUP, SIGQUIT}) {
      ::signal(signal_number, SIG_DFL);
    }
    int failure = 0;
    if (::setpgid(0, 0) != 0 ||
        ::prctl(PR_SET_PDEATHSIG, parent_death_signal) != 0) {
      failure = errno;
    } else if (::getppid() != parent) {
      failure = ESRCH;
    } else if (::dup2(null_fd, STDIN_FILENO) < 0 ||
               ::dup2(output[1], STDOUT_FILENO) < 0 ||
               ::dup2(output[1], STDERR_FILENO) < 0) {
      failure = errno;
    }
    if (failure == 0) {
      // Keep only stdio and the CLOEXEC report pipe: the host's private
      // channels and sockets never reach the launch.
      for (int fd = 3; fd < 65536; ++fd) {
        if (fd != report[1]) ::close(fd);
      }
      ::execve(executable->c_str(), args.data(), environment_args.data());
      failure = errno;
    }
    const auto ignored = ::write(report[1], &failure, sizeof(failure));
    static_cast<void>(ignored);
    ::_exit(127);
  }
  const int fork_errno = errno;
  ::close(report[1]);
  ::close(output[1]);
  ::close(null_fd);
  if (child < 0) {
    ::close(output[0]);
    ::close(report[0]);
    fail_spawn(fork_errno);
  }
  int child_errno = 0;
  ssize_t read_bytes = 0;
  do {
    read_bytes = ::read(report[0], &child_errno, sizeof(child_errno));
  } while (read_bytes < 0 && errno == EINTR);
  ::close(report[0]);
  if (read_bytes > 0) {
    ::close(output[0]);
    while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
    }
    fail_spawn(child_errno);
  }
  // The leader is this thread's unreaped child, so its pid names it exactly.
  const int exit_fd = static_cast<int>(::syscall(SYS_pidfd_open, child, 0));
  if (exit_fd < 0) {
    const int pidfd_errno = errno;
    ::kill(-child, SIGKILL);
    ::close(output[0]);
    while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
    }
    fail_spawn(pidfd_errno);
  }
  return SpawnResult{child, output[0], exit_fd};
}

} // namespace

ControllerLaunchCommand
ros2_control_launch_command(const ControllerLaunchArtifacts &artifacts) {
  require_artifacts(artifacts, ControllerLaunchLane::kRos2Control);
  if (artifacts.launch_arguments.empty()) {
    throw core::ProblemError("launch_arguments." + artifacts.controllable_component_id,
                             core::ProblemKind::missing);
  }
  ControllerLaunchCommand command;
  command.controllable_component_id = artifacts.controllable_component_id;
  command.lane = ControllerLaunchLane::kRos2Control;
  command.argv = {std::string(kRos2), "launch", std::string(kBringupPackage),
                  std::string(kRos2ControlLaunchFile)};
  std::set<std::string> names;
  // The hardware plugin and remappings, and the driver parameters' exact
  // bytes, join the identity.
  std::vector<std::string> hardware;
  for (const auto &argument : artifacts.launch_arguments) {
    if (!names.insert(argument_name(argument)).second) {
      throw core::ProblemError(argument_name(argument), core::ProblemKind::duplicate);
    }
    if (argument.starts_with("hardware_")) hardware.push_back(argument);
    command.argv.push_back(argument);
  }
  if (!artifacts.driver_parameters_sha256.empty()) {
    hardware.push_back(artifacts.driver_parameters_sha256);
  }
  command.identity = identity_of(artifacts, hardware);
  command.robot_description_sha256 = artifacts.robot_description_sha256;
  command.controllers_sha256 = artifacts.controllers_sha256;
  command.controller_profile = artifacts.controller_profile;
  command.runtime_namespace = artifacts.runtime_namespace;
  command.arm_controller_name = artifacts.arm_controller_name;
  command.gripper_controller_names = artifacts.gripper_controller_names;
  command.frame_prefix = artifacts.frame_prefix;
  command.controllers_yaml = artifacts.controllers_yaml;
  command.started_controllers_file = artifacts.started_controllers_file;
  // What the launch's spawners loaded before OD-488, in the same roles: the
  // broadcaster active; the arm, else a tool's gripper, and the writer inactive.
  command.controllers.push_back({std::string(kJointStateBroadcasterControllerName), true});
  if (!artifacts.arm_controller_name.empty())
    command.controllers.push_back({artifacts.arm_controller_name, false});
  else
    for (const auto &name : artifacts.gripper_controller_names)
      command.controllers.push_back({name, false});
  if (artifacts.mock_reset_position)
    command.controllers.push_back({artifacts.mock_reset_position->controller_name, false});
  command.keep_across_apply = true;
  return command;
}

ControllerLaunchCommand
isaac_gripper_launch_command(const ControllerLaunchArtifacts &artifacts,
                             const std::optional<IsaacGripperBridgeLane> &bridge,
                             const std::optional<double> gripper_state_freshness_timeout_s) {
  if (artifacts.lane != ControllerLaunchLane::kIsaac ||
      artifacts.robot_description_file.empty() ||
      artifacts.robot_description_sha256.empty() ||
      bridge.has_value() != gripper_state_freshness_timeout_s.has_value()) {
    throw core::ProblemError("artifacts." + artifacts.controllable_component_id,
                             core::ProblemKind::incomplete);
  }
  std::vector<std::string> arguments{
      "robot_description_file:=" + artifacts.robot_description_file.string(),
      "runtime_namespace:=" + artifacts.runtime_namespace,
  };
  if (!artifacts.frame_prefix.empty()) {
    arguments.push_back("frame_prefix:=" + artifacts.frame_prefix);
  }
  // The identity: everything but the per-activation description path.
  std::vector<std::string> further{artifacts.runtime_namespace,
                                   artifacts.frame_prefix};
  if (bridge.has_value()) {
    std::array<char, 64> text{};
    const auto written = std::to_chars(text.data(), text.data() + text.size(),
                                       *gripper_state_freshness_timeout_s);
    for (auto argument :
         {"gripper_bridge_parameters:=" + bridge->parameters_file,
          "gripper_action_name:=" + bridge->action_name,
          "gripper_command_topic:=" + bridge->command_topic,
          "gripper_state_topic:=" + bridge->state_topic,
          "gripper_state_freshness_timeout_s:=" +
              std::string(text.data(), written.ptr)}) {
      further.push_back(argument);
      arguments.push_back(std::move(argument));
    }
  }
  ControllerLaunchCommand command;
  command.controllable_component_id = artifacts.controllable_component_id;
  command.lane = ControllerLaunchLane::kIsaac;
  command.argv = {std::string(kRos2), "launch", std::string(kBringupPackage),
                  std::string(kIsaacGripperLaunchFile)};
  command.argv.insert(command.argv.end(), arguments.begin(), arguments.end());
  command.identity = "isaac_gripper\n" + artifacts.controllable_component_id +
                     "\n" + artifacts.controller_profile + "\n" +
                     artifacts.robot_description_sha256 + "\n";
  for (const auto &value : further) command.identity += value + "\n";
  command.robot_description_sha256 = artifacts.robot_description_sha256;
  command.controller_profile = artifacts.controller_profile;
  command.runtime_namespace = artifacts.runtime_namespace;
  command.frame_prefix = artifacts.frame_prefix;
  // An unchanged tool keeps its process across Apply.
  command.keep_across_apply = true;
  return command;
}

namespace {

// INTERIM, TO BE DELETED: until the Components panel drives the
// per-component bring-up request, a Deployment Apply that activates a
// component whose launch has exited brings it up again (a new launch through
// the normal activation path). Delete this function and its single call as
// soon as the Components panel works; the exited case then stays failed until
// the explicit bring-up request.
[[nodiscard]] ControllerLaunchDecision
interim_apply_brings_up_an_exited_launch() {
  return ControllerLaunchDecision::kRestart;
}

} // namespace

bool owned_launch_live(ControllerLaunchProcess *const process,
                       const bool owns_physical,
                       const bool local_no_output_owner) {
  if (process != nullptr)
    return !process->exited() &&
           process->cleanup_observation().state ==
               ControllerLaunchCleanupState::kNotRequested &&
           process->controller_load()->load() != ControllerLoad::kEnded;
  return !owns_physical || local_no_output_owner;
}

ControllerLaunchDecision decide_controller_launch(
    const std::optional<ControllerLaunchObservation> &current,
    const ControllerLaunchCommand &next) {
  if (!current.has_value()) return ControllerLaunchDecision::kStart;
  if (!current->running) return interim_apply_brings_up_an_exited_launch();
  // A refused or unknown controller load is cleared by a new launch only
  // (OD-488 (28), OD-597 (12)): its calls are never re-sent.
  if (current->load_ended) return ControllerLaunchDecision::kRestart;
  if (next.keep_across_apply &&
      current->keep_across_apply && current->identity == next.identity) {
    return ControllerLaunchDecision::kKeep;
  }
  return ControllerLaunchDecision::kRestart;
}

struct ControllerLaunchProcess::ForwardingCounters final {
  std::atomic<std::uint64_t> lines{0U};
  std::atomic<std::uint64_t> bytes{0U};

  ControllerLaunchForwardingCounters read() const {
    return {lines.load(std::memory_order_relaxed),
            bytes.load(std::memory_order_relaxed)};
  }
};

struct ControllerLaunchProcess::Output final {
  static constexpr std::size_t kTailBytes = 128U * 1024U;
  static constexpr std::uint64_t kTailLines = 2000U;
  static constexpr std::size_t kPendingBytes = 16U * 1024U;
  mutable std::mutex mutex;
  ControllerLaunchOutputSnapshot snapshot;
  std::optional<core::ExternalText> fault_tail;
  std::deque<std::string> pending;
  std::size_t pending_bytes{0U};
  std::uint64_t tail_newlines{0U};
  bool producer_finished{false};
  bool wake_unavailable{false};
  int wake_fd{-1};
  const std::string tag;
  const std::shared_ptr<ForwardingCounters> totals;

  Output(const std::string &component, const int pid, const bool host = false,
         std::shared_ptr<ForwardingCounters> counters = {})
      : tag(host ? "manyforge_host_notice pid=" + std::to_string(pid) + " "
                 : "manyforge_controller_output component=" +
                       log_field(component) + " pid=" + std::to_string(pid) +
                       " "),
        totals(std::move(counters)) {
    snapshot.tail.reserve(kTailBytes);
  }

  void record_loss_locked(const std::uint64_t lines,
                          const std::uint64_t bytes) {
    snapshot.dropped_forward_bytes += bytes;
    snapshot.dropped_forward_lines += lines;
    if (totals) {
      totals->bytes.fetch_add(bytes, std::memory_order_relaxed);
      totals->lines.fetch_add(lines, std::memory_order_relaxed);
    }
  }

  void dropped_locked(const std::string_view bytes) {
    record_loss_locked(output_lines(bytes), bytes.size());
  }

  ~Output() {
    if (wake_fd >= 0)
      ::close(wake_fd);
  }

  void attach_wake(const int descriptor) {
    // Each output owns a dup of the existing eventfd, never the Spawner or
    // process. A concurrent append cannot write a closed/reused descriptor.
    const auto duplicate = ::fcntl(descriptor, F_DUPFD_CLOEXEC, 3);
    std::lock_guard lock(mutex);
    if (duplicate < 0) {
      // An optional wake failure must not turn a started launch into a failed
      // activation. Keep draining its pipe/ring, but count forwarding loss.
      wake_unavailable = true;
      for (const auto &packet : pending)
        dropped_locked(packet);
      pending.clear();
      pending_bytes = 0U;
      return;
    }
    wake_fd = duplicate;
  }

  void notify(const int descriptor) const {
    if (descriptor >= 0) {
      const std::uint64_t value = 1U;
      const auto written = ::write(descriptor, &value, sizeof(value));
      if (written == static_cast<ssize_t>(sizeof(value)))
        return;
      if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return; // The eventfd is already readable; no additional wake is
                // needed.
      // Intentionally preserve the existing ignored unexpected-error outcome.
      // A different wake-failure policy requires a separate maintainer
      // decision.
    }
  }

  void erase_prefix_locked(std::size_t bytes) {
    // A byte limit must not leave half of a UTF-8 character at the front.
    while (bytes < snapshot.tail.size() &&
           (static_cast<unsigned char>(snapshot.tail[bytes]) & 0xc0U) == 0x80U)
      ++bytes;
    tail_newlines -= static_cast<std::uint64_t>(
        std::count(snapshot.tail.begin(), snapshot.tail.begin() + bytes, '\n'));
    snapshot.tail.erase(0U, bytes);
    snapshot.truncated = true;
  }

  void append(const std::string_view text, const bool wake = true) {
    if (text.empty())
      return;
    int descriptor = -1;
    {
      std::lock_guard lock(mutex);
      fault_tail.reset();
      if (text.size() > kTailBytes) {
        auto begin = text.size() - kTailBytes;
        while (begin < text.size() &&
               (static_cast<unsigned char>(text[begin]) & 0xc0U) == 0x80U)
          ++begin;
        snapshot.tail.assign(text.substr(begin));
        tail_newlines = static_cast<std::uint64_t>(
            std::count(snapshot.tail.begin(), snapshot.tail.end(), '\n'));
        snapshot.truncated = true;
      } else {
        if (snapshot.tail.size() + text.size() > kTailBytes)
          erase_prefix_locked(snapshot.tail.size() + text.size() - kTailBytes);
        snapshot.tail.append(text);
        tail_newlines += static_cast<std::uint64_t>(
            std::count(text.begin(), text.end(), '\n'));
      }
      auto lines =
          tail_newlines +
          (!snapshot.tail.empty() && snapshot.tail.back() != '\n' ? 1U : 0U);
      if (lines > kTailLines) {
        std::size_t remove = 0U;
        for (auto excess = lines - kTailLines; excess > 0U; --excess)
          remove = snapshot.tail.find('\n', remove) + 1U;
        erase_prefix_locked(remove);
        lines =
            tail_newlines +
            (!snapshot.tail.empty() && snapshot.tail.back() != '\n' ? 1U : 0U);
      }
      snapshot.line_count = lines;
      std::size_t begin = 0U;
      while (begin < text.size()) {
        const auto newline = text.find('\n', begin);
        const auto end =
            newline == std::string_view::npos ? text.size() : newline + 1U;
        const auto segment = text.substr(begin, end - begin);
        if (wake_unavailable ||
            tag.size() + segment.size() + (segment.back() == '\n' ? 0U : 1U) >
                kPendingBytes) {
          record_loss_locked(1U, tag.size() + segment.size() +
                                     (segment.back() == '\n' ? 0U : 1U));
          begin = end;
          continue;
        }
        auto packet = tag + std::string(segment);
        if (packet.back() != '\n')
          packet += '\n';
        // No waiting for space. The recent ring and forwarding loss are
        // separate.
        while (pending_bytes + packet.size() > kPendingBytes) {
          dropped_locked(pending.front());
          pending_bytes -= pending.front().size();
          pending.pop_front();
        }
        pending_bytes += packet.size();
        pending.push_back(std::move(packet));
        begin = end;
      }
      descriptor = wake ? wake_fd : -1;
    }
    // Only a nonblocking wake write, after releasing every diagnostic lock.
    notify(descriptor);
  }

  void finish_producer() {
    int descriptor = -1;
    {
      std::lock_guard lock(mutex);
      producer_finished = true;
      descriptor = wake_fd;
    }
    notify(descriptor);
  }

  bool has_pending() const {
    std::lock_guard lock(mutex);
    return !pending.empty();
  }

  bool can_retire() const {
    std::lock_guard lock(mutex);
    // With no wake descriptor every future fragment is already counted as
    // lost, so retaining the collector owner after EOF serves no purpose.
    return (producer_finished || wake_unavailable) && pending.empty();
  }

  void discard_pending() {
    std::lock_guard lock(mutex);
    for (const auto &packet : pending)
      dropped_locked(packet);
    pending.clear();
    pending_bytes = 0U;
  }

  std::optional<std::string> take(const std::size_t limit) {
    std::lock_guard lock(mutex);
    if (pending.empty() || pending.front().size() > limit)
      return std::nullopt;
    auto packet = std::move(pending.front());
    pending.pop_front();
    pending_bytes -= packet.size();
    return packet;
  }

  void dropped(const std::string_view bytes) {
    std::lock_guard lock(mutex);
    dropped_locked(bytes);
  }

  ControllerLaunchOutputSnapshot read() const {
    std::lock_guard lock(mutex);
    return snapshot;
  }

  ControllerLaunchForwardingCounters counters() const {
    std::lock_guard lock(mutex);
    return {snapshot.dropped_forward_lines, snapshot.dropped_forward_bytes};
  }
};

ControllerLaunchProcess::ControllerLaunchProcess(
    ControllerLaunchCommand command, std::string controller_manager, const int pid,
    std::filesystem::path upstream_log_directory, std::string context,
    std::shared_ptr<ForwardingCounters> counters)
    : command_(std::move(command)), controller_manager_(std::move(controller_manager)),
      pid_(pid),
      upstream_log_directory_(std::move(upstream_log_directory)),
      start_context_(std::move(context)),
      current_request_context_(start_context_) {
  output_ = std::make_shared<Output>(this->command().controllable_component_id, pid_,
                                     false, std::move(counters));
}

void ControllerLaunchProcess::append_start_header() {
  const auto line =
      "manyforge_controller_launch_start observed_utc=" +
      utc_text(observed_utc_now()) +
      " component=" + log_field(command().controllable_component_id) +
      " pid=" + std::to_string(pid_) +
      (controller_manager_.empty() ? std::string()
                                   : " controller_manager=" + log_field(controller_manager_)) +
      " request_context=" + log_field(start_context_) +
      " launch_identity=" + bounded_log_field(command().identity, 4096U) + "\n";
  output_->append(line);
}

ControllerLaunchProcess::~ControllerLaunchProcess() {
  stop(std::chrono::seconds(10));
  output_->finish_producer();
}

void ControllerLaunchProcess::observe_exit_locked() {
  if (!group_owned_)
    return;
  const std::string subject = "controller launch";
  siginfo_t status{};
  int result = 0;
  do {
    result = ::waitid(P_PID, static_cast<id_t>(pid_), &status,
                      WEXITED | WNOHANG | WNOWAIT);
  } while (result < 0 && errno == EINTR);
  if (result == 0 && status.si_pid == pid_) {
    if (!exit_.has_value()) {
      if (status.si_code == CLD_EXITED) {
        exit_ = subject + " exited with status " +
                std::to_string(status.si_status);
      } else {
        exit_ = subject + " was terminated by signal " +
                std::to_string(status.si_status);
      }
    }
    if (!stopping_)
      unexpected_exit_observed_ = true;
    capture_exit_locked(
        status.si_code == CLD_EXITED ? std::optional<int>(status.si_status)
                                     : std::nullopt,
        status.si_code == CLD_EXITED ? std::nullopt
                                     : std::optional<int>(status.si_status),
        status.si_code == CLD_DUMPED);
  } else if (result < 0 && errno == ECHILD) {
    // Another owner has reaped the leader. Its PID/group can be reused, so
    // there is no longer an identity proof for group signalling.
    group_owned_ = false;
    if (!stopping_)
      unexpected_exit_observed_ = true;
    if (!exit_.has_value()) {
      exit_ = subject + " process is no longer a child of this host";
    }
    capture_exit_locked(std::nullopt, std::nullopt, false);
  }
}

void ControllerLaunchProcess::capture_exit_locked(
    const std::optional<int> exit_status, const std::optional<int> signal,
    const bool core_dumped) {
  if (exit_evidence_.has_value())
    return;
  exit_evidence_ =
      ControllerLaunchExitEvidence{pid_,
                                   exit_status,
                                   signal,
                                   core_dumped,
                                   observed_utc_now(),
                                   command().controllable_component_id,
                                   command().identity,
                                   command().robot_description_sha256,
                                   command().controllers_sha256,
                                   upstream_log_directory_,
                                   exit_.value_or("controller launch ended"),
                                   current_request_context_,
                                   std::nullopt};
}

std::optional<ControllerLaunchExitEvidence>
ControllerLaunchProcess::exit_evidence() {
  std::lock_guard lock(mutex_);
  observe_exit_locked();
  return exit_evidence_;
}

void ControllerLaunchProcess::update_request_context(std::string context) {
  std::lock_guard lock(mutex_);
  current_request_context_ = std::move(context);
}

bool ControllerLaunchProcess::append_incident_correlation(
    const std::string &incident_id, const std::string &context,
    const std::string &summary) {
  if (incident_id.empty())
    return false;
  std::string line;
  {
    std::lock_guard lock(mutex_);
    if (last_incident_id_ == incident_id)
      return false;
    const auto correlation_context =
        current_request_context_ +
        (context.empty() ? std::string() : " " + context);
    last_incident_id_ = incident_id;
    last_incident_context_ = correlation_context;
    line = "manyforge_controller_launch_incident incident_id=" +
           log_field(incident_id) + " observed_utc=" + utc_text(observed_utc_now()) +
           " component=" + log_field(command().controllable_component_id) +
           " pid=" + std::to_string(pid_) +
           " request_context=" + log_field(correlation_context) +
           " summary=" + log_field(summary) + "\n";
  }
  output_->append(line);
  return true;
}

ControllerLaunchOutputSnapshot
ControllerLaunchProcess::output_snapshot() const {
  return output_->read();
}

namespace {

link::CutText LaunchOutputSuffix(std::string_view text, std::size_t bytes, std::size_t lines) {
  std::size_t start = text.size() - std::min(text.size(), bytes);
  for (auto index = text.size(); index > start; --index) {
    if (text[index - 1U] == '\n' && --lines == 0U) {
      start = index;
      break;
    }
  }
  return link::CutToSuffixCeiling(text, text.size() - start);
}

std::string_view ExceptionLines(std::string_view text) {
  std::string_view exception;
  std::string_view fallback;
  std::string_view terminate_line;
  bool traceback = false;
  for (std::size_t start = 0; start < text.size();) {
    const auto end = text.find('\n', start);
    const auto line = text.substr(start, end == std::string_view::npos ? end : end - start);
    start += line.size() + 1U;
    auto message = line;
    // ROS launch prefixes each child line, including indented traceback frames.
    if (message.starts_with('[')) {
      const auto prefix_end = message.find("] ");
      if (prefix_end != std::string_view::npos) message.remove_prefix(prefix_end + 2U);
    }

    if (message.ends_with('\r')) message.remove_suffix(1U);
    if (message.find("Error") != std::string_view::npos ||
        message.find("error:") != std::string_view::npos)
      fallback = line;
    if (!terminate_line.empty() && message.find("what():") != std::string_view::npos) {
      exception = std::string_view(terminate_line.data(), line.data() + line.size() - terminate_line.data());
    }
    terminate_line = {};
    if (message.find("terminate called after throwing") != std::string_view::npos) {
      terminate_line = exception = line;
    }
    if (message.starts_with("Traceback (most recent call last):")) {
      traceback = true;
    } else if (traceback && !message.empty() && message.front() != ' ' && message.front() != '\t') {
      // The unindented Python exception type may be qualified and may have
      // no message (for example KeyboardInterrupt).
      const auto type = message.substr(0, message.find(':'));
      if (!type.empty() && type.find_first_not_of(
              "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == std::string_view::npos)
        exception = line;
      traceback = false;
    }
  }
  return exception.empty() ? fallback : exception;
}

}  // namespace

core::ExternalText LaunchOutputTailDetail(std::string_view retained, const std::size_t ceiling) {
  core::ExternalText tail;
  while (!retained.empty() && (retained.back() == '\n' || retained.back() == '\r' ||
                               retained.back() == ' '))
    retained.remove_suffix(1U);
  // OD-552: the output is kept, never dropped: each invalid byte as `\xNN`,
  // the rest NFC; the tail's bounds then cut it from the front.
  const std::string escaped = content_identity::utf8_nfc_escaping_invalid(retained);
  const auto kept = LaunchOutputSuffix(escaped, ceiling, kLaunchOutputTailLines);
  const auto display_limit = std::min(ceiling, link::kExternalTextBytes);
  const auto display = link::CutToSuffixCeiling(kept.text, display_limit);
  if (kept.cut || display.cut) {
    const auto exception = ExceptionLines(escaped);
    if (!exception.empty() && exception.data() < display.text.data()) {
      // Reserve space before either cut can discard the exception. Fill the
      // rest with the newest lines after it, without duplicating its text.
      constexpr std::string_view marker = "\n[... output cut ...]\n";
      if (display_limit <= marker.size()) {
        tail.text = link::CutToSuffixCeiling(exception, display_limit).text;
        tail.cut = true;
        return tail;
      }
      const auto kept_exception = link::CutToSuffixCeiling(exception, display_limit - marker.size());
      const auto after_exception = static_cast<std::size_t>(exception.data() + exception.size() - escaped.data());
      auto trailing = std::string_view(escaped).substr(after_exception);
      if (trailing.starts_with('\n')) trailing.remove_prefix(1U);
      const auto tail_budget = display_limit - marker.size() - kept_exception.text.size();
      const auto used_lines = std::count(kept_exception.text.begin(), kept_exception.text.end(), '\n') + 2U;
      tail.text = kept_exception.text;
      tail.text += marker;
      tail.text += LaunchOutputSuffix(trailing, tail_budget, kLaunchOutputTailLines - used_lines).text;
      tail.cut = true;
      return tail;
    }
  }
  tail.text = kept.text;
  tail.cut = kept.cut;
  return tail;
}

core::ExternalText ControllerLaunchProcess::output_tail_detail() const {
  std::lock_guard lock(output_->mutex);
  if (!output_->fault_tail) {
    output_->fault_tail = LaunchOutputTailDetail(output_->snapshot.tail);
    output_->fault_tail->cut |= output_->snapshot.truncated;
  }
  return *output_->fault_tail;
}

bool ControllerLaunchProcess::output_contains(const std::string_view text) const {
  std::lock_guard lock(output_->mutex);
  return output_->snapshot.tail.find(text) != std::string::npos;
}

ControllerLaunchForwardingCounters
ControllerLaunchProcess::output_counters() const {
  return output_->counters();
}

std::optional<std::string> ControllerLaunchProcess::exited() {
  std::lock_guard lock(mutex_);
  observe_exit_locked();
  return exit_;
}

std::optional<std::string> ControllerLaunchProcess::unexpected_exit() {
  std::lock_guard lock(mutex_);
  // begin_stop observes the leader under this lock before setting stopping_.
  observe_exit_locked();
  return unexpected_exit_observed_ ? exit_ : std::nullopt;
}

void ControllerLaunchProcess::watch_exit(std::weak_ptr<const std::function<void()>> on_exit) {
  {
    std::lock_guard lock(mutex_);
    if (!exit_notified_ && !exit_) {
      std::erase_if(exit_watchers_, [](const auto &watcher) { return watcher.expired(); });
      exit_watchers_.push_back(std::move(on_exit));
      return;
    }
  }
  if (const auto call = on_exit.lock()) (*call)();
}

void ControllerLaunchProcess::notify_exit_watches() {
  std::vector<std::weak_ptr<const std::function<void()>>> watchers;
  {
    std::lock_guard lock(mutex_);
    exit_notified_ = true;
    watchers.swap(exit_watchers_);
  }
  for (const auto &watcher : watchers)
    if (const auto call = watcher.lock()) (*call)();
}

ControllerLaunchCleanupObservation
ControllerLaunchProcess::cleanup_observation() {
  std::lock_guard lock(mutex_);
  return cleanup_;
}

void ControllerLaunchProcess::begin_stop(
    const std::chrono::milliseconds grace) noexcept {
  std::lock_guard retirement_lock(retirement_mutex_);
  std::lock_guard lock(mutex_);
  if (stop_deadline_.has_value() || stop_complete_)
    return;
  observe_exit_locked();
  stopping_ = true;
  // A Background cleanup and aggregate shutdown share this exact first signal
  // time. Neither another caller nor another poll can extend the grace.
  if (group_owned_) {
    // A running launch interrupts its own nodes, once each. Signalling its
    // group too gives every node a second SIGINT, which can arrive after
    // rclcpp's shutdown restored the default action: the node then dies
    // before its DDS participant leaves, and its endpoints stay in the graph
    // until the DDS lease ends (a replacement sees duplicate_component_instance).
    // A leader already gone forwards nothing: its group gets the SIGINT.
    stop_signal_sent_ = ::kill(exit_ ? -pid_ : pid_, SIGINT) == 0;
    stop_context_ = current_request_context_;
    stop_incident_id_ = last_incident_id_;
  }
  stop_deadline_ = std::chrono::steady_clock::now() + grace;
}

bool ControllerLaunchProcess::poll_stop() noexcept {
  std::lock_guard retirement_lock(retirement_mutex_);
  const auto &context = stop_context_;
  const auto &incident_id = stop_incident_id_;
  bool owned = false;
  bool exited = false;
  {
    std::lock_guard lock(mutex_);
    if (stop_complete_)
      return true;
    if (!stop_deadline_)
      return false;
    observe_exit_locked();
    owned = group_owned_;
    exited = exit_.has_value();
  }
  const auto no_live_members = [&] {
    try {
      return !group_has_running_members(pid_);
    } catch (...) {
      return false; // Allocation/read errors never establish absence.
    }
  };
  if (owned && !stop_escalated_) {
    if (exited && no_live_members())
      stop_scanned_drained_ = true;
    if (!stop_scanned_drained_ &&
        std::chrono::steady_clock::now() < *stop_deadline_)
      return false;
    {
      std::lock_guard lock(mutex_);
      observe_exit_locked();
      if (group_owned_)
        stop_kill_sent_ = ::kill(-pid_, SIGKILL) == 0;
      stop_forced_ = stop_kill_sent_ && !stop_scanned_drained_;
      stop_escalated_ = true;
    }
  }
  // SIGKILL is delivered asynchronously: a member (e.g. a stopped or hung
  // node) is still listed for a moment after it. Scanning once right after
  // the kill left the group Unknown for good, and every later Apply then
  // refused "old component group has not drained". Like the leader's reap
  // below, the post-KILL drain is awaited (a kill can't be ignored).
  if (owned && stop_escalated_ && !stop_scanned_drained_) {
    if (!no_live_members())
      return false;
    stop_scanned_drained_ = true;
  }
  {
    std::lock_guard lock(mutex_);
    if (group_owned_) {
      int status = 0;
      observe_exit_locked();
      const auto result = ::waitpid(pid_, &status, WNOHANG);
      const int wait_error = errno;
      if (result == 0 || (result < 0 && wait_error == EINTR))
        return false; // Post-KILL reap keeps the original unbounded wait.
      if (result == pid_) {
        exact_leader_reaped_ = true;
        if (!exit_)
          exit_ = describe_status(status);
        capture_exit_locked(
            WIFEXITED(status) ? std::optional<int>(WEXITSTATUS(status))
                              : std::nullopt,
            WIFSIGNALED(status) ? std::optional<int>(WTERMSIG(status))
                                : std::nullopt,
            WIFSIGNALED(status) && WCOREDUMP(status));
      } else {
        if (!exit_)
          exit_ = "controller launch process is no longer a child of this host";
        capture_exit_locked(std::nullopt, std::nullopt, false);
      }
      group_owned_ = false;
    }
    if (cleanup_.state != ControllerLaunchCleanupState::kDrained) {
      cleanup_.state = ControllerLaunchCleanupState::kUnknown;
      if (stop_scanned_drained_ && exact_leader_reaped_) {
        try {
          cleanup_.receipt = ControllerLaunchGroupDrainReceipt{
              pid_, command_.controllable_component_id, command_.identity,
              observed_utc_now()};
          cleanup_.state = ControllerLaunchCleanupState::kDrained;
        } catch (...) {
          // Missing receipt stays Unknown, independently of exit evidence.
        }
      }
    }
    stop_complete_ = true;
  }
  // History's record of a group that outlived its time to stop.
  if (owned && stop_forced_) {
    link::ErrorDetailsHostEventT details;
    details.component_id = command().controllable_component_id;
    details.pid = pid_;
    RecordHostCondition("component_process:" + command().controllable_component_id,
                    core::MakeError("component_process_killed", std::move(details)),
                    core::LogSeverity::kWarning);
  }
  if (owned) {
    try {
      output_->append("manyforge_controller_launch_end observed_utc=" +
                      utc_text(observed_utc_now()) + " component=" +
                      log_field(command().controllable_component_id) +
                      " pid=" + std::to_string(pid_) +
                      " request_context=" + log_field(context) +
                      " incident_id=" + log_field(incident_id) + "\n");
    } catch (...) {
      // Containment completed; optional output loss cannot terminate the host.
    }
  }
  return true;
}

void ControllerLaunchProcess::stop(
    const std::chrono::milliseconds grace) noexcept {
  begin_stop(grace);
  while (!poll_stop())
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

struct ControllerLaunchSupervisor::Spawner final {
  struct Stream final {
    int fd{-1};
    // Strong output-only ownership preserves end records without keeping a
    // process alive or running its destructor on the collector thread.
    std::shared_ptr<ControllerLaunchProcess::Output> output;
  };
  /// A launch leader's pidfd and its occurrence (OD-470 (bh)); weak, so the
  /// watch never keeps a process alive.
  struct Exit final {
    int fd{-1};
    std::weak_ptr<ControllerLaunchProcess> process;
  };
  ControllerLaunchSupervisor &owner;
  std::mutex mutex;
  std::vector<Stream> registrations;
  std::vector<Exit> exit_registrations;
  bool closing{false};
  int wake_fd{-1};
  int forward_fd{-1};
  bool forward_is_socket{false};
  std::shared_ptr<ControllerLaunchProcess::Output> host_output;
  std::thread thread;

  void notify() const {
    const std::uint64_t value = 1U;
    const auto written = ::write(wake_fd, &value, sizeof(value));
    if (written == static_cast<ssize_t>(sizeof(value)))
      return;
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      return; // A wake is already pending; do not retry a nonblocking handoff.
    // Intentionally preserve the existing ignored unexpected-error outcome.
    // No new refusal/fatal policy is introduced for a corrupted wake
    // descriptor.
  }

  void consume_wake() const {
    std::uint64_t wake_count = 0U;
    const auto received = ::read(wake_fd, &wake_count, sizeof(wake_count));
    if (received == static_cast<ssize_t>(sizeof(wake_count)))
      return;
    if (received < 0 &&
        (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
      return; // No wake consumed this turn; continue the existing fair drain.
    // Intentionally ignore unexpected receipts as before, without ending the
    // long-lived parent thread or introducing retries/fatal handling.
  }

  explicit Spawner(ControllerLaunchSupervisor &supervisor) : owner(supervisor) {
    wake_fd = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd < 0)
      fail_spawn(errno);
    try {
      host_output = std::make_shared<ControllerLaunchProcess::Output>(
          "", ::getpid(), true);
      host_output->attach_wake(wake_fd);
    } catch (...) {
      ::close(wake_fd);
      throw;
    }
    // A separate open description: setting nonblocking must not change host
    // stdout or any child logger's status flags. Failure is counted as loss.
    forward_fd =
        ::open("/proc/self/fd/1", O_WRONLY | O_NONBLOCK | O_APPEND | O_CLOEXEC | O_NOCTTY);
    if (forward_fd < 0 && errno == ENXIO) {
      struct stat stdout_status {};
      if (::fstat(STDOUT_FILENO, &stdout_status) == 0 &&
          S_ISSOCK(stdout_status.st_mode)) {
        // Linux cannot reopen a socket through proc. This dup shares flags,
        // so socket forwarding uses per-call DONTWAIT and never changes them.
        forward_fd = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
      }
    }
    struct stat forward_status {};
    if (forward_fd >= 0 &&
        (::fstat(forward_fd, &forward_status) != 0 ||
         (!S_ISFIFO(forward_status.st_mode) &&
          !S_ISSOCK(forward_status.st_mode) &&
          !(S_ISCHR(forward_status.st_mode) && ::isatty(forward_fd))))) {
      // O_NONBLOCK cannot prevent regular-file IO stalls. Unsupported sinks
      // use the same drop accounting as unavailable sinks, without fallback.
      ::close(forward_fd);
      forward_fd = -1;
    }
    forward_is_socket = forward_fd >= 0 && S_ISSOCK(forward_status.st_mode);
    try {
      thread = std::thread([this] { run(); });
    } catch (...) {
      ::close(wake_fd);
      if (forward_fd >= 0)
        ::close(forward_fd);
      throw;
    }
  }

  void run() {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_ctrl_output"));
    sigset_t blocked;
    ::sigemptyset(&blocked);
    ::sigaddset(&blocked, SIGPIPE);
    // Broken host sinks are diagnostic loss, never a host termination.
    static_cast<void>(::pthread_sigmask(SIG_BLOCK, &blocked, nullptr));
    std::vector<Stream> streams{{-1, host_output}};
    std::vector<Exit> exits;
    std::size_t cursor = 0U;
    while (true) {
      bool finish = false;
      {
        std::lock_guard lock(mutex);
        for (auto &stream : registrations)
          streams.push_back(std::move(stream));
        registrations.clear();
        for (auto &exit : exit_registrations)
          exits.push_back(std::move(exit));
        exit_registrations.clear();
        finish = closing;
      }
      std::vector<pollfd> descriptors{{wake_fd, POLLIN, 0}};
      for (const auto &stream : streams)
        if (stream.fd >= 0)
          descriptors.push_back({stream.fd, POLLIN, 0});
      // Idle collectors sleep until child output, a registration, or a
      // producer's eventfd notice. Remaining bounded handoff work gets another
      // fair turn.
      const auto pending =
          std::any_of(streams.begin(), streams.end(), [](const auto &stream) {
            return stream.output->has_pending();
          });
      // OD-470 (bh): each launch leader's exit wakes this poll too.
      const auto first_exit = descriptors.size();
      for (const auto &exit : exits)
        descriptors.push_back({exit.fd, POLLIN, 0});
      static_cast<void>(::poll(descriptors.data(), descriptors.size(),
                               finish || pending ? 0 : -1));
      consume_wake();
      // An exited leader: its unexpected-exit cleanup is requested now (no
      // status read triggers it); the watch ends with the exit.
      for (std::size_t index = 0U; index < exits.size(); ++index) {
        if ((descriptors[first_exit + index].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
          continue;
        ::close(exits[index].fd);
        exits[index].fd = -1;
        if (const auto process = exits[index].process.lock()) {
          // A pidfd can wake before the pipe's last read. Freeze the byte
          // count now so an inherited writer cannot extend the drain.
          for (auto &stream : streams) {
            if (stream.output != process->output_ || stream.fd < 0) continue;
            int available = 0;
            if (::ioctl(stream.fd, FIONREAD, &available) == 0 && available > 0) {
              std::size_t remaining = static_cast<std::size_t>(available);
              while (remaining > 0U) {
                char bytes[4096];
                const auto got = ::read(stream.fd, bytes, std::min(remaining, sizeof(bytes)));
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                const auto count = static_cast<std::size_t>(got);
                stream.output->append(std::string_view(bytes, count), false);
                remaining -= count;
              }
            }
            break;
          }
          owner.exit_observed(process);
        }
        // OD-499 (57) F11: a component's process exit is its fault; the
        // host's reconciliation lane reads its adapters (lock-free).
        core::NotifyComponentChange();
      }
      exits.erase(std::remove_if(exits.begin(), exits.end(),
                                 [](const Exit &exit) { return exit.fd < 0; }),
                  exits.end());
      // Fair bounded turns: at most 64KiB overall and 16KiB per child per
      // pass. Normal child writes may still backpressure if the OS scheduler
      // delays this existing thread.
      std::size_t budget = 64U * 1024U;
      std::size_t forward_budget = 64U * 1024U;
      const auto count = streams.size();
      for (std::size_t turn = 0U; turn < count; ++turn) {
        auto &stream = streams[(cursor + turn) % count];
        const auto &output = stream.output;
        for (int read_turn = 0; stream.fd >= 0 && read_turn < 4 && budget > 0U;
             ++read_turn) {
          char bytes[4096];
          const auto read_size = std::min(budget, sizeof(bytes));
          const auto got = ::read(stream.fd, bytes, read_size);
          if (got > 0) {
            budget -= static_cast<std::size_t>(got);
            output->append(
                std::string_view(bytes, static_cast<std::size_t>(got)), false);
          } else {
            if (got == 0 ||
                (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
              ::close(stream.fd);
              stream.fd = -1;
            }
            break;
          }
        }
        for (int forward_turn = 0; forward_turn < 4 && forward_budget > 0U;
             ++forward_turn) {
          const auto packet = output->take(forward_budget);
          if (!packet)
            break;
          forward_budget -= std::min(forward_budget, packet->size());
          const auto sent =
              forward_fd < 0 ? -1
              : forward_is_socket
                  ? ::send(forward_fd, packet->data(), packet->size(),
                           MSG_DONTWAIT | MSG_NOSIGNAL)
                  : ::write(forward_fd, packet->data(), packet->size());
          const auto accepted = sent > 0 ? static_cast<std::size_t>(sent) : 0U;
          if (accepted < packet->size())
            output->dropped(std::string_view(*packet).substr(accepted));
        }
      }
      if (count > 0U)
        cursor = (cursor + 1U) % count;
      streams.erase(std::remove_if(streams.begin(), streams.end(),
                                   [](const auto &stream) {
                                     return stream.fd < 0 &&
                                            stream.output->can_retire();
                                   }),
                    streams.end());
      if (finish)
        break;
    }
    // Teardown never waits for a blocked sink or an escaped pipe writer.
    // Account every queued fragment before releasing its output owner.
    for (const auto &stream : streams) {
      if (stream.fd >= 0)
        ::close(stream.fd);
      stream.output->discard_pending();
    }
    for (const auto &exit : exits) ::close(exit.fd);
    // Registrations queued while closing cannot leak their read descriptors.
    std::vector<Stream> remaining;
    std::vector<Exit> remaining_exits;
    {
      std::lock_guard lock(mutex);
      remaining = std::move(registrations);
      remaining_exits = std::move(exit_registrations);
    }
    for (const auto &exit : remaining_exits) ::close(exit.fd);
    for (const auto &stream : remaining) {
      if (stream.fd >= 0)
        ::close(stream.fd);
      stream.output->discard_pending();
    }
  }

  ~Spawner() {
    {
      std::lock_guard lock(mutex);
      closing = true;
    }
    notify();
    if (thread.joinable()) thread.join();
    ::close(wake_fd);
    if (forward_fd >= 0)
      ::close(forward_fd);
  }

  SpawnResult spawn(const std::vector<std::string> &argv,
                    const std::filesystem::path &artifacts_root,
                    const int parent_death_signal = SIGTERM) {
    {
      std::lock_guard lock(mutex);
      if (closing) fail_closing();
    }
    return ChildSpawnThread::run(
        [&] { return spawn_now(argv, artifacts_root, parent_death_signal); });
  }

  void register_output(
      const int fd,
      const std::shared_ptr<ControllerLaunchProcess::Output> &output) {
    {
      std::lock_guard lock(mutex);
      registrations.push_back(Stream{fd, output});
    }
    notify();
  }

  /// OD-470 (bh): watch `process`'s leader pidfd (owned from here on).
  void register_exit(const int fd, const std::shared_ptr<ControllerLaunchProcess> &process) {
    {
      std::lock_guard lock(mutex);
      exit_registrations.push_back(Exit{fd, process});
    }
    notify();
  }
};

void ControllerLaunchSupervisor::install_exit_cleanup(
    std::shared_ptr<core::IScheduler> scheduler,
    std::shared_ptr<const core::IClock> clock, ExitCleanupCallback record) noexcept {
  exit_cleanup_.store(scheduler && clock ? std::make_shared<const ExitCleanup>(
                                               ExitCleanup{std::move(scheduler), std::move(clock),
                                                           std::move(record)})
                                         : nullptr);
}

void ControllerLaunchSupervisor::exit_observed(
    const std::shared_ptr<ControllerLaunchProcess> &process) noexcept {
  process->notify_exit_watches();
  const auto cleanup = exit_cleanup_.load();
  if (!cleanup) return;
  std::function<ControllerLaunchReadinessEvidence()> readiness;
  {
    std::lock_guard lock(process->mutex_);
    readiness = process->exit_readiness_;
  }
  // Without an installed handle's source the evidence is "not known", as the
  // status read's source for a composition without a handle was.
  if (!readiness) readiness = [] { return ControllerLaunchReadinessEvidence{}; };
  if (!request_unexpected_exit_cleanup(process, *cleanup->scheduler, cleanup->clock->now(),
                                       std::move(readiness)) || !cleanup->record)
    return;
  auto evidence = process->exit_evidence();
  if (!evidence) return;
  // Freeze the retained tail on the collector before its next read. A
  // descendant can keep the write end open after the leader has exited.
  try {
    static_cast<void>(cleanup->scheduler->schedule(
        cleanup->clock->now(),
        [record = cleanup->record, exit = std::move(*evidence), output = process->output_snapshot()] {
          record(exit, output);
        },
        core::SchedulerPriority::Background));
  } catch (const std::runtime_error &) {
    // The host closed scheduler admission during shutdown.
  }
}

ControllerLaunchSupervisor::ControllerLaunchSupervisor(
    const std::chrono::milliseconds stop_grace)
    : stop_grace_(stop_grace), spawner_(std::make_unique<Spawner>(*this)) {}

ControllerLaunchSupervisor::~ControllerLaunchSupervisor() {
  stop_all();
  spawner_.reset();
}

ControllerLaunchSupervisor::Ensured
ControllerLaunchSupervisor::ensure(const ControllerLaunchCommand &command,
                                   const std::filesystem::path &artifacts_root,
                                   std::string context) {
  if (command.controllable_component_id.empty() || command.argv.empty() ||
      command.identity.empty()) {
    throw core::ProblemError("launch_command", core::ProblemKind::incomplete);
  }
  // Refused before any predecessor wait or stop, as before.
  if (artifacts_root.empty() || !artifacts_root.is_absolute())
    throw core::ProblemError("artifacts_root", core::ProblemKind::invalid_value);
  const auto &component = command.controllable_component_id;
  const auto not_starting = [&] { return !starting_.contains(component); };
  while (true) {
    std::shared_ptr<ControllerLaunchProcess> predecessor;
    {
      std::unique_lock lock(mutex_);
      // A start of this component in progress is awaited (lock released) and
      // its result read, as the map lock was awaited across its spawn before.
      start_done_.wait(lock, not_starting);
      if (host_shutdown_started_) fail_closing();
      const auto found = processes_.find(command.controllable_component_id);
      if (found != processes_.end())
        predecessor = found->second.current;
    }
    // Neither the process mutex nor filesystem preflight may hold the map lock
    // needed by the scalar status counters.
    std::optional<ControllerLaunchObservation> current;
    if (predecessor) {
      current =
          ControllerLaunchObservation{predecessor->command().identity,
                                      predecessor->command().keep_across_apply,
                                      !predecessor->exited().has_value(),
                                      predecessor->controller_load()->load() ==
                                          ControllerLoad::kEnded};
    }
    const auto decision = decide_controller_launch(current, command);
    if (decision != ControllerLaunchDecision::kKeep) {
      // Refuse an unusable root before retiring this exact predecessor. Retain
      // continues using the physical occurrence's original ROS_LOG_DIR.
      prepare_upstream_log_directory(artifacts_root);
      if (predecessor)
        predecessor->stop(stop_grace_);
    }
    std::unique_lock lock(mutex_);
    if (host_shutdown_started_) fail_closing();
    if (!not_starting()) {
      // Another caller began this component's start meanwhile: await it, then
      // reconsider, as for any concurrent ownership change.
      start_done_.wait(lock, not_starting);
      continue;
    }
    const auto found = processes_.find(command.controllable_component_id);
    const auto actual =
        found == processes_.end() ? nullptr : found->second.current;
    if (actual != predecessor) {
      // Only concurrent ownership changes are reconsidered. Launch/preflight
      // failures escape immediately, never retrying or restoring a process.
      lock.unlock();
      continue;
    }
    if (decision == ControllerLaunchDecision::kKeep)
      return {decision, predecessor};
    // The checked predecessor has ended before serialized spawn/publish.
    // Re-read the stable slot's counters: a null current can span a concurrent
    // start/remove, whose since-host-start loss must still be preserved.
    auto counters =
        found == processes_.end()
            ? std::make_shared<ControllerLaunchProcess::ForwardingCounters>()
            : found->second.counters;
    if (found != processes_.end())
      found->second.current.reset();
    // This start's controller manager: the component's next generation, so a
    // predecessor that ended without a goodbye (still on the ROS graph until
    // its lease expires) is never taken for it.
    std::string manager_node;
    if (!command.started_controllers_file.empty()) {
      manager_node =
          controller_manager_occurrence_name(++controller_manager_generations_[component]);
    }
    // Mark the start, spawn without the map lock (the ChildSpawnThread forks
    // and execs), then publish and unmark under it. A failed start leaves the
    // slot as cleared above (or absent) and its error escapes as before.
    starting_.insert(component);
    lock.unlock();
    std::shared_ptr<ControllerLaunchProcess> process;
    SpawnResult spawned;
    try {
      auto argv = command.argv;
      if (!manager_node.empty()) {
        write_started_controllers(command.started_controllers_file, command.controllers_yaml,
                                  command.runtime_namespace, manager_node);
        argv.push_back("controller_manager_name:=" + manager_node);
      }
      spawned = spawner_->spawn(argv, artifacts_root, parent_death_signal(command));
      process =
          std::shared_ptr<ControllerLaunchProcess>(new ControllerLaunchProcess(
              command,
              manager_node.empty() ? std::string()
                                   : command.runtime_namespace + "/" + manager_node,
              spawned.pid, artifacts_root / "ros", std::move(context), counters));
    } catch (...) {
      if (spawned.exit_fd >= 0) ::close(spawned.exit_fd);
      lock.lock();
      starting_.erase(component);
      start_done_.notify_all();
      throw;
    }
    lock.lock();
    processes_.insert_or_assign(command.controllable_component_id,
                                Slot{process, std::move(counters)});
    starting_.erase(component);
    start_done_.notify_all();
    lock.unlock();
    process->output_->attach_wake(spawner_->wake_fd);
    spawner_->register_output(spawned.output_read_fd, process->output_);
    spawner_->register_exit(spawned.exit_fd, process);
    process->append_start_header();
    return {decision, std::move(process)};
  }
}

ControllerLaunchSupervisor::Ensured
ControllerLaunchSupervisor::restart(const std::shared_ptr<ControllerLaunchProcess> &current,
                                    std::string context) {
  if (!current)
    throw core::ProblemError("process", core::ProblemKind::missing);
  // The stopped occurrence is no longer running: `ensure` starts its command
  // again (the artifacts root is the parent of its ROS_LOG_DIR).
  current->stop(stop_grace_);
  return ensure(current->command(), current->upstream_log_directory_.parent_path(),
                std::move(context));
}

bool ControllerLaunchSupervisor::discard_candidate(
    const Ensured &candidate_launch) {
  if (candidate_launch.decision == ControllerLaunchDecision::kKeep ||
      candidate_launch.process == nullptr) {
    return false;
  }
  return retire_exact(candidate_launch.process);
}

bool ControllerLaunchSupervisor::retire_exact(
    const std::shared_ptr<ControllerLaunchProcess> &expected) {
  if (!expected)
    return false;
  const auto &component = expected->command().controllable_component_id;
  {
    std::lock_guard lock(mutex_);
    const auto found = processes_.find(component);
    if (found == processes_.end() || found->second.current != expected)
      return false;
  }
  // Keep the predecessor registered until containment completes. A concurrent
  // ensure must also stop it before starting the successor.
  expected->stop(stop_grace_);
  std::lock_guard lock(mutex_);
  const auto found = processes_.find(component);
  if (found != processes_.end() && found->second.current == expected)
    found->second.current.reset();
  return true;
}

ControllerLaunchSupervisor::HostShutdownSnapshot
ControllerLaunchSupervisor::BeginHostShutdown() {
  HostShutdownSnapshot snapshot;
  {
    std::unique_lock lock(mutex_);
    host_shutdown_started_ = true;
    // Closed above, so no start begins now; one in progress is published
    // before the cut copies the slots.
    start_done_.wait(lock, [&] { return starting_.empty(); });
    for (const auto &[component, slot] : processes_) {
      static_cast<void>(component);
      if (slot.current)
        snapshot.push_back(slot.current);
    }
  }
  for (const auto &process : snapshot)
    process->begin_stop(stop_grace_);
  return snapshot;
}

ControllerLaunchSupervisor::ShutdownProgress
ControllerLaunchSupervisor::PollHostShutdown(
    const HostShutdownSnapshot &snapshot) noexcept {
  ShutdownProgress progress;
  progress.total = snapshot.size();
  for (const auto &process : snapshot) {
    const bool complete = process->poll_stop();
    {
      std::lock_guard retirement_lock(process->retirement_mutex_);
      std::lock_guard lock(process->mutex_);
      progress.signalled += process->stop_signal_sent_;
      progress.escalated += process->stop_kill_sent_;
      progress.reaped += process->exact_leader_reaped_;
      progress.drained +=
          process->stop_scanned_drained_ && process->exact_leader_reaped_;
      progress.unknown += complete && !(process->stop_scanned_drained_ &&
                                        process->exact_leader_reaped_);
      if (!complete) {
        ++progress.pending;
        if (progress.pending_pid < 0)
          progress.pending_pid = process->pid_;
      }
    }
    if (complete) {
      std::lock_guard lock(mutex_);
      const auto found =
          processes_.find(process->command_.controllable_component_id);
      if (found != processes_.end() && found->second.current == process)
        found->second.current.reset();
    }
  }
  return progress;
}

void ControllerLaunchSupervisor::stop_all() noexcept {
  HostShutdownSnapshot current;
  {
    std::unique_lock lock(mutex_);
    start_done_.wait(lock, [&] { return starting_.empty(); });
    for (const auto &[component, slot] : processes_) {
      static_cast<void>(component);
      if (slot.current)
        current.push_back(slot.current);
    }
  }
  // Ordinary stop_all does not close submission. Its exact snapshot preserves
  // any concurrently published successor, while all original graces overlap.
  for (const auto &process : current)
    process->begin_stop(stop_grace_);
  while (PollHostShutdown(current).pending != 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

void ControllerLaunchSupervisor::enqueue_host_log(std::string line) noexcept {
  try {
    line = bounded_text(std::move(line), 4096U);
    if (line.empty() || line.back() != '\n')
      line += '\n';
    spawner_->host_output->append(line);
  } catch (...) {
    // A best-effort notice cannot change committed host state.
  }
}

std::optional<ControllerLaunchForwardingCounters>
ControllerLaunchSupervisor::component_output_counters(
    const std::string &component) const {
  std::shared_ptr<ControllerLaunchProcess::ForwardingCounters> counters;
  {
    std::unique_lock lock(mutex_);
    start_done_.wait(lock, [&] { return !starting_.contains(component); });
    const auto found = processes_.find(component);
    if (found == processes_.end())
      return std::nullopt;
    counters = found->second.counters;
  }
  return counters->read();
}

ControllerLaunchForwardingCounters
ControllerLaunchSupervisor::host_output_counters() const {
  return spawner_->host_output->counters();
}

std::optional<ControllerLaunchObservation>
ControllerLaunchSupervisor::observe(const std::string &controllable_component_id) {
  std::shared_ptr<ControllerLaunchProcess> current;
  {
    std::unique_lock lock(mutex_);
    start_done_.wait(lock, [&] {
      return !starting_.contains(controllable_component_id);
    });
    const auto found = processes_.find(controllable_component_id);
    if (found == processes_.end() || !found->second.current)
      return std::nullopt;
    current = found->second.current;
  }
  return ControllerLaunchObservation{current->command().identity,
                                     current->command().keep_across_apply,
                                     !current->exited().has_value(),
                                     current->controller_load()->load() ==
                                         ControllerLoad::kEnded};
}

bool ControllerLaunchProcess::capture_exit_readiness(
    const std::function<ControllerLaunchReadinessEvidence()> &readiness) {
  {
    std::lock_guard lock(mutex_);
    observe_exit_locked();
    if (!exit_evidence_)
      return false;
    if (readiness_capture_complete_)
      return true;
    if (readiness_capture_started_)
      return false;
    readiness_capture_started_ = true;
  }
  // This is the existing cached handle callback, never a synchronous ROS query.
  // A concurrent status tick must not queue effects until this attempt
  // finishes.
  std::optional<ControllerLaunchReadinessEvidence> captured;
  try {
    if (readiness) {
      captured = readiness();
      if (captured->captured_utc_ns == 0)
        captured->captured_utc_ns = observed_utc_now();
    }
  } catch (...) {
    // Unknown readiness preserves the original primary fault.
  }
  std::lock_guard lock(mutex_);
  exit_evidence_->readiness = std::move(captured);
  readiness_capture_complete_ = true;
  return true;
}

ControllerLaunchCachedFaultState
ControllerLaunchProcess::ReadCachedFaultState() const {
  std::lock_guard lock(mutex_);
  return {stopping_, unexpected_exit_observed_, exit_evidence_, fault_reason_};
}

std::string DescribeControllerLaunchFault(
    const ControllerLaunchExitEvidence &evidence) {
  std::string reason =
      "controller_launch_exited: " + evidence.description +
      " component=" + log_field(evidence.controllable_component_id) +
      " pid=" + std::to_string(evidence.pid) +
      " observed_utc=" + utc_text(evidence.observed_utc_ns) +
      " core_dumped=" + (evidence.core_dumped ? "true" : "false") +
      " robot_description_sha256=" +
      log_field(evidence.robot_description_sha256) +
      " controllers_sha256=" + log_field(evidence.controllers_sha256) +
      " upstream_log_directory=" +
      log_field(evidence.upstream_log_directory.string());
  reason +=
      " context=" + bounded_text(log_field(evidence.request_context), 300U);
  reason = bounded_text(std::move(reason), 1024U);
  return reason;
}

std::optional<std::string> ProjectControllerLaunchFault(
    const ControllerLaunchCachedFaultState &state) {
  if (state.stopping && !state.unexpected_exit_observed)
    return std::nullopt;
  if (state.fault_reason)
    return state.fault_reason;
  if (!state.exit_evidence)
    return std::nullopt;
  return DescribeControllerLaunchFault(*state.exit_evidence);
}

std::optional<Ros2ControlProcessExit> ControllerLaunchProcessExit(
    const ControllerLaunchCachedFaultState &state) {
  if (!ProjectControllerLaunchFault(state)) return std::nullopt;
  Ros2ControlProcessExit exit;
  if (state.exit_evidence) {
    exit.pid = state.exit_evidence->pid;
    exit.core_dumped = state.exit_evidence->core_dumped;
    exit.exit_status = state.exit_evidence->exit_status;
    exit.signal = state.exit_evidence->signal;
    exit.robot_description_sha256 = state.exit_evidence->robot_description_sha256;
    exit.controllers_sha256 = state.exit_evidence->controllers_sha256;
  }
  return exit;
}

std::function<std::optional<std::string>()>
ControllerLaunchSupervisor::fault_source(
    std::shared_ptr<ControllerLaunchProcess> process,
    std::function<ControllerLaunchReadinessEvidence()> readiness) {
  if (process == nullptr)
    throw core::ProblemError("process", core::ProblemKind::missing);
  if (readiness) {
    // The exit cleanup (requested at the exit itself) captures the same.
    std::lock_guard lock(process->mutex_);
    process->exit_readiness_ = readiness;
  }
  return [process = std::move(process),
          readiness = std::move(readiness)]() -> std::optional<std::string> {
    const auto evidence = process->exit_evidence();
    {
      std::lock_guard lock(process->mutex_);
      // A stop this host ordered (restart or teardown) is not a failure.
      if (process->stopping_ && !process->unexpected_exit_observed_)
        return std::nullopt;
      if (process->fault_reason_.has_value())
        return process->fault_reason_;
    }
    if (!evidence.has_value())
      return std::nullopt;
    static_cast<void>(process->capture_exit_readiness(readiness));
    auto reason = DescribeControllerLaunchFault(*evidence);
    std::lock_guard lock(process->mutex_);
    if (process->stopping_ && !process->unexpected_exit_observed_)
      return std::nullopt;
    if (!process->fault_reason_.has_value()) {
      process->fault_reason_ = std::move(reason);
    }
    return process->fault_reason_;
  };
}

bool ControllerLaunchSupervisor::request_unexpected_exit_cleanup(
    const std::shared_ptr<ControllerLaunchProcess> &expected,
    core::IScheduler &scheduler, const std::int64_t now_ns,
    std::function<ControllerLaunchReadinessEvidence()> readiness) {
  if (!expected || now_ns < 0)
    return false;
  if (!expected->capture_exit_readiness(readiness))
    return false;
  {
    std::lock_guard lock(expected->mutex_);
    expected->observe_exit_locked();
    if (!expected->unexpected_exit_observed_ ||
        expected->cleanup_.state != ControllerLaunchCleanupState::kNotRequested)
      return false;
    expected->cleanup_.state = ControllerLaunchCleanupState::kPending;
  }
  try {
    // A due callback may start before schedule returns. The consumed state and
    // owning occurrence are published first; no supervisor/host is captured.
    static_cast<void>(scheduler.schedule(
        now_ns, [expected, grace = stop_grace_] { expected->stop(grace); },
        core::SchedulerPriority::Background));
    return true;
  } catch (...) {
    std::lock_guard lock(expected->mutex_);
    if (expected->cleanup_.state == ControllerLaunchCleanupState::kPending)
      expected->cleanup_.state = ControllerLaunchCleanupState::kUnknown;
    return false;
  }
}

ControllerLaunchSupervisor &host_controller_launch_supervisor() {
  static ControllerLaunchSupervisor supervisor;
  return supervisor;
}

} // namespace manyforge::roboplan_backend
