#include "application_process_supervisor.hpp"
#include "manyforge_headless/cell_admission_readiness_reducer.hpp"
#include "manyforge_headless/manager_package_generation.hpp"
#include "manyforge_headless/owner_publication.hpp"
#include "manyforge_headless/scene_runtime_pose_projector.hpp"
#include "manyforge_headless/scene_runtime_state_owner.hpp"
#include "manager_local_exchange_internal.hpp"
#include "manager_records_reader_internal.hpp"
#include "engine_silence_internal.hpp"
#include "manager_run_relay_internal.hpp"
#include "manyforge_headless/applied_program_projection.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/node_availability_join.hpp"
#include "manyforge_headless/run_readiness.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"
#include "manager_status_stream.hpp"
#include "program_runner_publisher_fault_internal.hpp"
#include "scene_admission_reconciliation_internal.hpp"
#include "scene_change_ring_internal.hpp"
#include "scene_revision_fact_internal.hpp"
#include <manyforge_deployment/execution_runtime_contract.hpp>

#include <manyforge_component_manager/canonical_empty_bootstrap_coordinator.hpp>
#include <manyforge_component_manager/durable_store_set.hpp>
#include <manyforge_component_manager/manager_active_runtime_coordinator.hpp>
#include <manyforge_component_manager/manager_liveness_transport.hpp>
#include <manyforge_component_manager/manager_named_apply_coordinator.hpp>
#include <manyforge_deployment/initial_scene_projection.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/cell_collision_rule_members.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_collision/mesh_file_topology.hpp>
#include <manyforge_deployment/activation_content_collection.hpp>
#include <manyforge_deployment/prepared_activation_repository.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include "manager_reference_diagnostics_internal.hpp"
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_component_manager/manager_runtime_convergence_coordinator.hpp>
#include <manyforge_component_manager/retained_execution_host_unit_adapter.hpp>
#include <manyforge_component_manager/site_settings.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <manyforge_scene/logical_scene_owner.hpp>
#include <manyforge_scene/logical_scene_value_codec.hpp>
#include <manyforge_scene/scene_transaction_codec.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::headless {
namespace {

namespace component_manager = manyforge::component_manager;
namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;
namespace scene = manyforge::scene;

using content_identity::CanonicalValue;

constexpr std::string_view kManagerCommandApiVersion =
    "manyforge.manager_command.v5";

// Preserve the scene-runtime operation's existing refusal code while keeping
// a typed lower-level cause and its producer for diagnosis.
core::ErrorDTO SceneRuntimeFailureFromException(
    std::string code, const std::exception &error,
    std::map<std::string, std::string> details = {}) {
  if (const auto *typed = dynamic_cast<const core::TypedError *>(&error)) {
    details.emplace("cause_code", typed->code());
    details.emplace("cause_producer", typed->producer().empty()
        ? "component_manager" : typed->producer());
    for (const auto &[key, value] : typed->details())
      details.emplace("cause." + key, value);
  }
  return {std::move(code), error.what(), std::move(details)};
}
constexpr std::string_view kManagerCommandResponseApiVersion =
    "manyforge.manager_command_response.v3";
// The owner named by a Manager response error unless a typed cause names
// another producer (for example a forwarded Kernel refusal).
constexpr std::string_view kManagerProducer = "component_manager";
constexpr std::string_view kManagerSocketFileName = "manager-command.sock";
constexpr std::string_view kManagerDaemonLockFileName = ".manager-daemon.lock";
constexpr std::string_view kProgramRunnerLivenessApiVersion =
    "manyforge.program_runner_liveness.v3";
constexpr std::string_view kProgramRunnerLivenessPolicyId =
    "manyforge.program-runner.manager-presence.v1";
constexpr std::string_view kProgramRunnerLivenessPolicyRevision = "1";
constexpr std::size_t kMaximumProgramRunnerLivenessPacketBytes = 16U * 1024U;
constexpr std::size_t kMaximumKernelStopResponseBytes = 1024U * 1024U;
// A scene request packet plus its envelope.
constexpr std::size_t kMaximumCommandBytes = 264U * 1024U;
// The largest scene the owner commits plus its response envelope.
constexpr std::size_t kMaximumResponseBytes =
    scene::kMaximumLogicalSceneSnapshotBytes + 16U * 1024U;
constexpr std::size_t kMaximumCommandIdentityBytes = 256U;
// The run relays' connect limit to the engine's sockets (S1.10): only the
// connect is limited (OD-214), as Headless's link limited it.
constexpr std::chrono::milliseconds kRunRelayConnectLimit{10000};
constexpr std::size_t kMaximumScenePoseQueryResources = 128U;
constexpr std::uint64_t kMaximumPoseObservationLifetimeNs =
    60ULL * 1000ULL * 1000ULL * 1000ULL;
constexpr std::size_t kMaximumPoseObserverSessions =
    kDefaultMaximumPoseObservationKeys;
constexpr std::size_t kRandomTokenBytes = 16U;
constexpr std::size_t kSocketBacklog = 16U;
/// The main loop's status tick (OD-216): each one shows the status stream's
/// readers that the loop runs. Fixed, independent of the reconcile period, so
/// a long reconcile period never reads as a Manager that does not answer.
constexpr std::chrono::milliseconds kStatusTickPeriod{500};
constexpr int kMaximumBootstrapAdvances = 8;

volatile sig_atomic_t g_stop_requested = 0;
/// Every SIGTERM/SIGINT is one stop request (OD-187). The first starts the
/// orderly stop; a later one, while the stop sequence runs, forces it. A
/// lock-free atomic: its update is async-signal-safe.
std::atomic<unsigned> g_stop_signal_count{0U};
static_assert(std::atomic<unsigned>::is_always_lock_free);
/// Written only by the main thread: the stop sequence runs, and whether a
/// `shutdown_runtime` request started it (that request is the first stop
/// request). Atomics because the execution host adapter reads them through
/// StopForceRequested.
std::atomic<bool> g_stop_sequence_running{false};
std::atomic<bool> g_stop_started_by_command{false};

/// The execution host adapter's abandon eventfd while the daemon lives, -1
/// otherwise. A stop signal writes it, so the stop ends every host wait at
/// once, on any thread: also the main thread's own (launch, scene commit,
/// Apply acceptance), which cannot reach the stop sequence while it waits.
std::atomic<int> g_abandon_signal_fd{-1};
static_assert(std::atomic<int>::is_always_lock_free);

void HandleStopSignal(int) {
  const int saved_errno = errno;
  g_stop_requested = 1;
  g_stop_signal_count.fetch_add(1U, std::memory_order_relaxed);
  // One eventfd write: async-signal-safe. A later signal only adds to the
  // counter; the waits see it as already written.
  if (const int fd = g_abandon_signal_fd.load(std::memory_order_acquire);
      fd >= 0) {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result = ::write(fd, &one, sizeof(one));
  }
  errno = saved_errno;
}

/// True once a second stop request came while the stop sequence runs: the
/// remaining processes are then ended (OD-187 (1)). Memory reads only.
[[nodiscard]] bool StopForceRequested() noexcept {
  if (!g_stop_sequence_running.load(std::memory_order_acquire)) return false;
  const auto requests =
      g_stop_signal_count.load(std::memory_order_relaxed) +
      (g_stop_started_by_command.load(std::memory_order_relaxed) ? 1U : 0U);
  return requests >= 2U;
}

/// A repeating failure's line, printed once per change: `text` is printed
/// only when it differs from `last`, the last one printed. The site clears
/// `last` on its next success, so a new episode prints again.
void LogOnChange(std::optional<std::string> &last,
                 const core::LogSeverity severity, std::string text) {
  if (last == text) return;
  core::LogLine(severity, text);
  last = std::move(text);
}

/// `<manager-run-root>/application-end.json`
/// (`manyforge.application_end.v1`): how the application ended, written once
/// by the main thread at the end of the stop sequence; the launcher puts it
/// into the run's session marker.
inline constexpr std::string_view kApplicationEndFileName =
    "application-end.json";

/// The process whose exit ended the application, as observed at its reap.
struct ApplicationEndProcess final {
  std::string role;
  pid_t pid{};
  bool signaled{};
  int value{};
  bool core_dumped{};
};

/// The first application-ending event, held in memory until it is written.
struct ApplicationEnd final {
  /// "process_exit", "stop_signal", "shutdown_runtime" or
  /// "manager_failure".
  std::string_view ended_by;
  std::optional<ApplicationEndProcess> process;
  /// UTC, ISO-8601 with milliseconds and `Z`.
  std::string ended_at_wall;
};

std::string UtcWallText(const std::chrono::system_clock::time_point time) {
  const auto milliseconds =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          time.time_since_epoch())
          .count();
  const std::time_t seconds = static_cast<std::time_t>(milliseconds / 1000);
  std::tm value{};
  static_cast<void>(::gmtime_r(&seconds, &value));
  std::array<char, 32> output{};
  const auto count = std::snprintf(
      output.data(), output.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
      value.tm_year + 1900, value.tm_mon + 1, value.tm_mday, value.tm_hour,
      value.tm_min, value.tm_sec, static_cast<int>(milliseconds % 1000));
  return std::string(output.data(), static_cast<std::size_t>(count));
}

class FileDescriptor final {
public:
  explicit FileDescriptor(const int value = -1) noexcept : value_(value) {}
  ~FileDescriptor() {
    if (value_ >= 0) {
      static_cast<void>(::close(value_));
    }
  }
  FileDescriptor(const FileDescriptor &) = delete;
  FileDescriptor &operator=(const FileDescriptor &) = delete;
  FileDescriptor(FileDescriptor &&other) noexcept
      : value_(std::exchange(other.value_, -1)) {}
  FileDescriptor &operator=(FileDescriptor &&other) noexcept {
    if (this != &other) {
      if (value_ >= 0) {
        static_cast<void>(::close(value_));
      }
      value_ = std::exchange(other.value_, -1);
    }
    return *this;
  }
  [[nodiscard]] int get() const noexcept { return value_; }
  [[nodiscard]] explicit operator bool() const noexcept { return value_ >= 0; }

private:
  int value_;
};

[[noreturn]] void FailErrno(const std::string_view context) {
  throw std::runtime_error(
      std::string(context) + ": " +
      std::system_error(errno, std::generic_category()).what());
}

[[noreturn]] void Fail(const std::string &detail) {
  throw std::runtime_error("Manager daemon: " + detail);
}

void Require(const bool condition, const std::string &detail) {
  if (!condition) {
    Fail(detail);
  }
}

std::filesystem::path ExistingDirectory(std::filesystem::path path,
                                        const std::string_view label) {
  Require(!path.empty(), std::string(label) + " cannot be empty");
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  Require(!error && !std::filesystem::is_symlink(status) &&
              std::filesystem::is_directory(status),
          std::string(label) + " must be an existing non-symlink directory");
  return path;
}

std::filesystem::path ExistingPrivateDirectory(std::filesystem::path path,
                                               const std::string_view label) {
  Require(path.is_absolute(),
          std::string(label) + " must be an absolute directory capability");
  Require(path.lexically_normal() == path,
          std::string(label) + " must use its canonical lexical spelling");
  std::error_code error;
  Require(std::filesystem::canonical(path, error) == path && !error,
          std::string(label) + " must be one canonical directory capability");
  struct stat before {};
  Require(::lstat(path.c_str(), &before) == 0 && S_ISDIR(before.st_mode) &&
              !S_ISLNK(before.st_mode),
          std::string(label) + " must be one plain directory");
  const int descriptor =
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  struct stat opened {};
  struct stat after {};
  const bool valid =
      descriptor >= 0 && ::fstat(descriptor, &opened) == 0 &&
      ::lstat(path.c_str(), &after) == 0 && opened.st_dev == before.st_dev &&
      opened.st_ino == before.st_ino && after.st_dev == before.st_dev &&
      after.st_ino == before.st_ino && S_ISDIR(opened.st_mode) &&
      S_ISDIR(after.st_mode) && opened.st_uid == ::geteuid() &&
      after.st_uid == ::geteuid() &&
      (opened.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
      (after.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
      (opened.st_mode & (S_IRUSR | S_IWUSR | S_IXUSR)) ==
          (S_IRUSR | S_IWUSR | S_IXUSR) &&
      (after.st_mode & (S_IRUSR | S_IWUSR | S_IXUSR)) ==
          (S_IRUSR | S_IWUSR | S_IXUSR);
  if (descriptor >= 0) {
    static_cast<void>(::close(descriptor));
  }
  Require(valid, std::string(label) + " identity, owner, or mode is unsafe");
  return path;
}

void RequireDisjointDirectories(const std::filesystem::path &left,
                                const std::filesystem::path &right,
                                const std::string_view labels) {
  std::error_code error;
  const auto canonical_left = std::filesystem::canonical(left, error);
  Require(!error, std::string(labels) + " left directory is unavailable");
  const auto canonical_right = std::filesystem::canonical(right, error);
  Require(!error, std::string(labels) + " right directory is unavailable");
  const auto mismatch =
      std::mismatch(canonical_left.begin(), canonical_left.end(),
                    canonical_right.begin(), canonical_right.end());
  Require(mismatch.first != canonical_left.end() &&
              mismatch.second != canonical_right.end(),
          std::string(labels) + " must be disjoint directory trees");
}

std::filesystem::path InstalledTargetRoot() {
  std::error_code error;
  const auto executable = std::filesystem::canonical("/proc/self/exe", error);
  Require(!error && executable.is_absolute() && executable.has_parent_path(),
          "Manager executable installed-target root is unavailable");
  return ExistingDirectory(executable.parent_path(),
                           "Manager installed-target root");
}

std::string RandomToken(const std::string_view prefix) {
  std::array<unsigned char, kRandomTokenBytes> bytes{};
  std::size_t offset = 0U;
  while (offset < bytes.size()) {
    const auto count =
        ::getrandom(bytes.data() + offset, bytes.size() - offset, 0);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      FailErrno("mint owner token");
    }
    offset += static_cast<std::size_t>(count);
  }
  constexpr char kHex[] = "0123456789abcdef";
  std::string result(prefix);
  result.reserve(result.size() + bytes.size() * 2U);
  for (const auto byte : bytes) {
    result.push_back(kHex[(byte >> 4U) & 0x0fU]);
    result.push_back(kHex[byte & 0x0fU]);
  }
  return result;
}

/// Mints the application-start identity `A`: 64 random bits, never 0
/// (contract 1.1). Called once, in the Manager constructor, before any child
/// exists.
core::ApplicationStartId MintApplicationStartId() {
  for (;;) {
    std::uint64_t value = 0U;
    auto *bytes = reinterpret_cast<unsigned char *>(&value);
    std::size_t offset = 0U;
    while (offset < sizeof(value)) {
      const auto count =
          ::getrandom(bytes + offset, sizeof(value) - offset, 0);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) FailErrno("mint application-start identity");
      offset += static_cast<std::size_t>(count);
    }
    if (value != 0U) return core::ApplicationStartId{value};
  }
}

std::string ApplicationStartText(const core::ApplicationStartId id) {
  const auto text = core::FormatApplicationStartId(id);
  return std::string(text.data(), text.size());
}

/// The refusal of a Manager state that holds a previous run: a typed start-up
/// error, written by `main` as the state-marker errors are.
class ManagerPreviousRunError final : public std::runtime_error {
public:
  explicit ManagerPreviousRunError(core::ErrorDTO error)
      : std::runtime_error(error.message), error_(std::move(error)) {}

  [[nodiscard]] const core::ErrorDTO &error() const noexcept { return error_; }

private:
  core::ErrorDTO error_;
};

class DaemonLock final {
public:
  explicit DaemonLock(const std::filesystem::path &state_root) {
    const auto path = state_root / std::string(kManagerDaemonLockFileName);
    descriptor_ = FileDescriptor(
        ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
               S_IRUSR | S_IWUSR));
    if (!descriptor_) {
      FailErrno("open Manager daemon lock");
    }
    struct stat status {};
    if (::fstat(descriptor_.get(), &status) != 0) {
      FailErrno("inspect Manager daemon lock");
    }
    Require(S_ISREG(status.st_mode),
            "Manager daemon lock is not a regular file");
    if (::flock(descriptor_.get(), LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK || errno == EAGAIN) {
        Fail("another Manager daemon already owns this state root");
      }
      FailErrno("acquire Manager daemon lock");
    }
  }

private:
  FileDescriptor descriptor_;
};

/// One of the Manager's listening sockets in its run root: the command
/// socket, or the status stream's own socket (OD-216).
class CommandSocket final {
public:
  explicit CommandSocket(
      const std::filesystem::path &state_root,
      const std::string_view file_name = kManagerSocketFileName)
      : path_(state_root / std::string(file_name)) {
    const auto spelling = path_.string();
    Require(spelling.size() < sizeof(sockaddr_un::sun_path),
            "Manager command socket path is too long");

    struct stat existing {};
    if (::lstat(path_.c_str(), &existing) == 0) {
      Require(S_ISSOCK(existing.st_mode),
              "Manager command path exists and is not a socket");
      if (::unlink(path_.c_str()) != 0) {
        FailErrno("remove stale Manager command socket");
      }
    } else if (errno != ENOENT) {
      FailErrno("inspect Manager command socket path");
    }

    descriptor_ = FileDescriptor(
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!descriptor_) {
      FailErrno("create Manager command socket");
    }
    const int receive_buffer_bytes = static_cast<int>(kMaximumCommandBytes);
    if (::setsockopt(descriptor_.get(), SOL_SOCKET, SO_RCVBUF,
                     &receive_buffer_bytes,
                     sizeof(receive_buffer_bytes)) != 0) {
      FailErrno("configure Manager command socket buffers");
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, spelling.c_str(), spelling.size() + 1U);
    if (::bind(descriptor_.get(), reinterpret_cast<sockaddr *>(&address),
               sizeof(address)) != 0) {
      FailErrno("bind Manager command socket");
    }
    if (::chmod(path_.c_str(), S_IRUSR | S_IWUSR) != 0) {
      FailErrno("restrict Manager command socket permissions");
    }
    if (::lstat(path_.c_str(), &bound_status_) != 0 ||
        !S_ISSOCK(bound_status_.st_mode)) {
      Fail("bound Manager command path is not a socket");
    }
    if (::listen(descriptor_.get(), static_cast<int>(kSocketBacklog)) != 0) {
      FailErrno("listen on Manager command socket");
    }
  }

  ~CommandSocket() { Close(); }

  void Close() noexcept {
    if (!descriptor_) return;
    struct stat current {};
    if (::lstat(path_.c_str(), &current) == 0 &&
        current.st_dev == bound_status_.st_dev &&
        current.st_ino == bound_status_.st_ino) {
      static_cast<void>(::unlink(path_.c_str()));
    }
    descriptor_ = FileDescriptor{};
  }

  [[nodiscard]] int get() const noexcept { return descriptor_.get(); }

private:
  std::filesystem::path path_;
  FileDescriptor descriptor_;
  struct stat bound_status_ {};
};

struct DaemonConfig final {
  std::filesystem::path install_root;
  std::filesystem::path activation_root;
  std::filesystem::path canonical_empty_admission_filename{
      "canonical-empty-admission.json"};
  std::filesystem::path manager_state_root;
  std::filesystem::path manager_run_root;
  std::filesystem::path execution_state_root;
  std::filesystem::path execution_run_root;
  std::filesystem::path program_runner_liveness_socket;
  /// The run-start reads and check (S1.10, OD-416 D5): the artifact root,
  /// node catalog and node-environment manifest Headless reads; all three or
  /// none (none: those reads and every run start are refused
  /// `node_environment_projection_unavailable`).
  std::filesystem::path artifact_root;
  std::filesystem::path node_catalog_path;
  std::filesystem::path node_environment_manifest_path;
  /// History's directory (S1.10b, OD-416 D4: the Manager owns the store,
  /// `history.v<N>.sqlite3`, and serves it on `manager-history.sock`).
  std::filesystem::path historian_directory;
  /// Optional generic machine site document (`manyforge.site.v1`).
  std::optional<std::filesystem::path> site_settings_path;
  /// `manyforge.application_processes.v1`, written by the launcher.
  std::filesystem::path application_processes_path;
  std::chrono::milliseconds reconciliation_period{500};
};

/// Reads one caller-written startup document; `label` names it in failures.
[[nodiscard]] std::string ReadStartupDocument(const std::filesystem::path &path,
                                              const std::string &label) {
  FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (file.get() < 0) FailErrno("open " + label + " " + path.string());
  struct stat status {};
  if (::fstat(file.get(), &status) != 0)
    FailErrno("inspect " + label + " " + path.string());
  Require(S_ISREG(status.st_mode), label + " must be a regular file: " + path.string());
  std::string document;
  std::array<char, 4096U> buffer{};
  while (true) {
    const auto count = ::read(file.get(), buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) FailErrno("read " + label + " " + path.string());
    if (count == 0) break;
    document.append(buffer.data(), static_cast<std::size_t>(count));
  }
  return document;
}

/// Reads and validates the generic site document once at startup; malformed
/// input refuses startup. Only the exact validated bytes reach the adapter.
[[nodiscard]] std::optional<std::string>
LoadSiteSettingsDocument(const std::optional<std::filesystem::path> &path) {
  if (!path.has_value()) return std::nullopt;
  auto document = ReadStartupDocument(*path, "site settings");
  static_cast<void>(component_manager::ParseSiteSettings(document));
  return document;
}
enum class CommandKind {
  kDeploymentCandidatePreview,
  kApply,
  kApplyStatus,
  kApplyAcknowledge,
  kApplyReleaseForNew,
  kSceneCommit,
  kSceneOwnerRead,
  kSceneCandidatePreview,
  kScenePoseQuery,
  kSceneRuntimeOwnerRead,
  kSceneRuntimeObserverOpen,
  kSceneRuntimeObserve,
  kSceneRuntimeLatchBeforePlanning,
  kSceneRuntimeLatchBetweenNodes,
  /// A run-start read (S1.10, O21): `ManagerCommand::run_start_read`.
  kRunStartRead,
  kShutdownRuntime,
};

/// The run-start read kinds of manager_command v5 (contract §7, O21), on
/// manager-command.sock and on the engine link's `manager` element.
/// The applied selection, status and committed activation carry the
/// identities of the Program and its binding, each read on its own
/// (`applied_program`, `applied_binding`) within its declared artifact bound;
/// the engine derives the frame facts from the retained model map it reads
/// by bundle identity (`retained_model_map`, S2.5).
/// `component_frame_lookup` (S2.6): whether a component frame exists in
/// the active retained model, for the model receiver's check of a pose
/// output (Headless's LookupComponentFrame, the same implementation).
constexpr std::array<std::string_view, 12U> kRunStartReads{
    "applied_binding",   "applied_program", "applied_selection",
    "applied_status",    "cell_latch",      "committed_activation",
    "component_frame_lookup", "manager_graph", "manager_status",
    "node_environment",  "retained_model_map", "run_readiness"};

[[nodiscard]] bool
RequiresCurrentPackageGeneration(const CommandKind command) noexcept {
  switch (command) {
  case CommandKind::kDeploymentCandidatePreview:
  case CommandKind::kSceneCommit:
  case CommandKind::kSceneCandidatePreview:
  case CommandKind::kSceneRuntimeObserverOpen:
  case CommandKind::kSceneRuntimeObserve:
  case CommandKind::kSceneRuntimeLatchBeforePlanning:
  case CommandKind::kSceneRuntimeLatchBetweenNodes:
    return true;
  case CommandKind::kSceneOwnerRead:
  case CommandKind::kApply:
  case CommandKind::kApplyStatus:
  case CommandKind::kApplyAcknowledge:
  case CommandKind::kApplyReleaseForNew:
  case CommandKind::kScenePoseQuery:
  case CommandKind::kSceneRuntimeOwnerRead:
  case CommandKind::kRunStartRead:
  case CommandKind::kShutdownRuntime:
    return false;
  }
  return true;
}

struct DeploymentCandidateReceipt final {
  core::DeploymentRevision deployment_revision;
  core::ContentDigest prepared_activation_id;
  core::RetainedBundleId candidate_retained_bundle_id;
  core::GraphRevision candidate_graph_revision;
  core::RetainedBundleId expected_current_retained_bundle_id;
  core::GraphRevision expected_current_graph_revision;
  core::AdmissionGeneration expected_admission_generation;
  /// Digest of the authoritative impact shown with this preview. Apply
  /// is refused if the recomputed impact differs, and a destructive impact
  /// must be explicitly accepted by echoing this digest.
  core::ContentDigest impact_digest;
  bool destructive_impact{};
  core::ContentDigest receipt_digest;

  friend bool operator==(const DeploymentCandidateReceipt &,
                         const DeploymentCandidateReceipt &) = default;
};

constexpr std::size_t kMaximumDeploymentCandidateReceipts = 256U;

struct PoseObserverBinding final {
  std::string object_id;
  std::string policy_id;
  bool eligible{};

  friend bool operator==(const PoseObserverBinding &,
                         const PoseObserverBinding &) = default;
  friend bool operator<(const PoseObserverBinding &left,
                        const PoseObserverBinding &right) noexcept {
    return std::tie(left.object_id, left.policy_id) <
           std::tie(right.object_id, right.policy_id);
  }
};

struct ManagerCommand final {
  CommandKind kind;
  std::optional<core::RequestKey> request_key{};
  std::optional<std::string> source_label{};
  std::optional<core::SceneTransactionRequestDTO> scene_transaction{};
  std::optional<core::DeploymentRevision> deployment_revision{};
  std::optional<core::RetainedBundleId> expected_current_retained_bundle_id{};
  std::optional<core::GraphRevision> expected_current_graph_revision{};
  std::optional<core::AdmissionGeneration> expected_admission_generation{};
  std::optional<core::CellAdmissionClaimDTO> parent_authoring_claim{};
  std::optional<DeploymentCandidateReceipt> deployment_candidate_receipt{};
  std::optional<component_manager::ManagerApplyPreparedActivationDTO>
      prepared_activation{};
  component_manager::ManagerSceneInitialization scene_initialization{
      component_manager::ManagerSceneInitialization::kPreserve};
  std::optional<core::ProjectionRevisionDTO> expected_scene_projection{};
  std::vector<core::SceneResourceId> scene_resource_ids{};
  std::optional<core::ResolvedSceneCandidatePreviewRequestDTO>
      scene_candidate_preview{};
  std::optional<SceneRuntimeIdentity> expected_scene_runtime_identity{};
  std::optional<std::string> pose_source_id{};
  std::optional<std::string> pose_source_epoch{};
  std::optional<std::uint64_t> pose_source_sequence{};
  std::optional<std::string> pose_object_id{};
  std::optional<std::string> pose_policy_id{};
  std::optional<std::uint64_t> pose_lifetime_ns{};
  std::optional<PoseSourceQuality> pose_payload_quality{};
  std::optional<bool> pose_eligible{};
  std::optional<CanonicalValue> pose_payload{};
  std::vector<PoseObserverBinding> pose_observer_bindings{};
  std::optional<core::RetainedBundleId> candidate_retained_bundle_id{};
  std::optional<core::GraphRevision> candidate_graph_revision{};
  std::optional<core::ContentDigest> prepared_activation_id{};
  std::optional<core::ContentDigest> accepted_impact_digest{};
  std::optional<core::ApplyId> apply_id{};
  std::optional<core::ApplyGeneration> apply_generation{};
  /// kRunStartRead: the read's kind and its members: `run_readiness`'s
  /// cycle facts when the reader sends its own (the engine on L2, G2), the
  /// identity `applied_program` and `applied_binding` name.
  std::string run_start_read{};
  std::optional<CanonicalValue> run_start_members{};
};

const CanonicalValue &RequiredMember(const CanonicalValue &root,
                                     const std::string_view name) {
  const auto *member = root.find_object_member(name);
  Require(member != nullptr, "command is missing field " + std::string(name));
  return *member;
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name,
                           const std::size_t maximum_bytes = kMaximumCommandIdentityBytes) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr && !value->empty() &&
              value->size() <= maximum_bytes,
          "command field " + std::string(name) +
              " must be one bounded non-empty string");
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr,
          "command field " + std::string(name) + " must be boolean");
  return *value;
}

void RequireExactObjectSize(const CanonicalValue &value, std::size_t size,
                            std::string_view label);
std::uint64_t RequiredUnsigned(const CanonicalValue &value,
                               std::string_view label);

CanonicalValue
DeploymentCandidateReceiptPayload(const DeploymentCandidateReceipt &receipt) {
  return CanonicalValue(CanonicalValue::Object{
      {"candidate_graph_revision",
       CanonicalValue(receipt.candidate_graph_revision.value())},
      {"candidate_retained_bundle_id",
       CanonicalValue(receipt.candidate_retained_bundle_id.value())},
      {"deployment_revision",
       CanonicalValue(receipt.deployment_revision.value())},
      {"expected_admission_generation",
       CanonicalValue(
           static_cast<double>(receipt.expected_admission_generation.value()))},
      {"expected_current",
       CanonicalValue(CanonicalValue::Object{
           {"graph_revision",
            CanonicalValue(receipt.expected_current_graph_revision.value())},
           {"retained_bundle_id",
            CanonicalValue(
                receipt.expected_current_retained_bundle_id.value())},
       })},
      {"destructive_impact", CanonicalValue(receipt.destructive_impact)},
      {"impact_digest", CanonicalValue(receipt.impact_digest.value())},
      {"prepared_activation_id",
       CanonicalValue(receipt.prepared_activation_id.value())},
      {"schema_version",
       CanonicalValue("manyforge.manager_deployment_candidate_receipt.v3")},
  });
}

core::ContentDigest
DeploymentCandidateReceiptDigest(const DeploymentCandidateReceipt &receipt) {
  return core::ContentDigest(
      content_identity::sha256_digest(content_identity::canonical_json(
          DeploymentCandidateReceiptPayload(receipt))));
}

CanonicalValue
DeploymentCandidateReceiptValue(const DeploymentCandidateReceipt &receipt) {
  auto payload = std::get<CanonicalValue::Object>(
      DeploymentCandidateReceiptPayload(receipt).storage());
  payload.emplace_back("receipt_digest",
                       CanonicalValue(receipt.receipt_digest.value()));
  return CanonicalValue(std::move(payload));
}

DeploymentCandidateReceipt
RequiredDeploymentCandidateReceipt(const CanonicalValue &value) {
  RequireExactObjectSize(value, 10U, "deployment candidate receipt");
  Require(RequiredString(value, "schema_version") ==
              "manyforge.manager_deployment_candidate_receipt.v3",
          "deployment candidate receipt schema is unsupported");
  const auto &expected = RequiredMember(value, "expected_current");
  RequireExactObjectSize(expected, 2U, "deployment candidate expected current");
  DeploymentCandidateReceipt receipt{
      core::DeploymentRevision(RequiredString(value, "deployment_revision")),
      core::ContentDigest(RequiredString(value, "prepared_activation_id")),
      core::RetainedBundleId(
          RequiredString(value, "candidate_retained_bundle_id")),
      core::GraphRevision(RequiredString(value, "candidate_graph_revision")),
      core::RetainedBundleId(RequiredString(expected, "retained_bundle_id")),
      core::GraphRevision(RequiredString(expected, "graph_revision")),
      core::AdmissionGeneration(RequiredUnsigned(
          RequiredMember(value, "expected_admission_generation"),
          "deployment candidate admission generation")),
      core::ContentDigest(RequiredString(value, "impact_digest")),
      RequiredBool(value, "destructive_impact"),
      core::ContentDigest(RequiredString(value, "receipt_digest")),
  };
  Require(
      core::IsExactLowercaseSha256Digest(receipt.impact_digest.value()) &&
      core::IsExactLowercaseSha256Digest(receipt.deployment_revision.value()) &&
          core::IsExactLowercaseSha256Digest(
              receipt.prepared_activation_id.value()) &&
          core::IsExactLowercaseSha256Digest(receipt.receipt_digest.value()) &&
          content_identity::digest_equal(
              receipt.receipt_digest.value(),
              DeploymentCandidateReceiptDigest(receipt).value()),
      "deployment candidate receipt identity is invalid");
  return receipt;
}

/// Decode the exact prepared activation accepted by one named Apply.
///
/// The Manager records these facts in the durable intent and never reopens a
/// mutable Scenario/catalog selection, draft or current-selection fact to
/// reconstruct the operation input.
component_manager::ManagerApplyPreparedActivationDTO RequiredPreparedActivation(
    const CanonicalValue &value) {
  // Development cutover: only the current prepared-activation version is
  // accepted; v3/v4 carried the removed launch-time parameter overrides.
  const auto schema = RequiredString(value, "schema_version");
  Require(schema == deployment::kPreparedActivationInputSchemaVersion,
          "Apply prepared activation schema is unsupported (only " +
              std::string(deployment::kPreparedActivationInputSchemaVersion) +
              "; launch-time Program parameter overrides were removed)");
  RequireExactObjectSize(value, 12U, "Apply prepared activation");
  const auto captured_input_digest =
      RequiredString(value, "captured_input_digest");
  const auto deployment_revision = RequiredString(value, "deployment_revision");
  const auto prepared_activation_id =
      RequiredString(value, "prepared_activation_id");
  Require(core::IsExactLowercaseSha256Digest(captured_input_digest),
          "Apply captured_input_digest must be canonical SHA-256");
  Require(core::IsExactLowercaseSha256Digest(deployment_revision),
          "Apply prepared activation deployment_revision must be canonical "
          "SHA-256");
  Require(core::IsExactLowercaseSha256Digest(prepared_activation_id),
          "Apply prepared_activation_id must be canonical SHA-256");
  // Exactly one typed Program outcome: the candidate binding, or the
  // named non-executable result for the preserved authored Program.
  const auto &program_outcome = RequiredMember(value, "program_outcome");
  std::optional<core::ProgramBindingId> program_binding_id;
  const auto outcome_kind = RequiredString(program_outcome, "kind");
  const bool no_program = outcome_kind == "no_program";
  if (no_program) {
    RequireExactObjectSize(program_outcome, 1U, "Apply Program outcome");
    Require(RequiredMember(value, "program_revision").is_null() &&
                RequiredString(value, "assistant_mode") == "optional",
            "no_program must have no Program identity");
  } else if (outcome_kind == "bound") {
    RequireExactObjectSize(program_outcome, 2U, "Apply Program outcome");
    const auto binding_id = RequiredString(program_outcome, "program_binding_id");
    Require(core::IsExactLowercaseSha256Digest(binding_id),
            "Apply program_binding_id must be canonical SHA-256");
    program_binding_id = core::ProgramBindingId(binding_id);
  } else {
    Require(outcome_kind == "non_executable",
            "Apply Program outcome kind is unsupported");
    RequireExactObjectSize(program_outcome, 2U, "Apply Program outcome");
    const auto outcome = [&]() {
      try {
        return deployment::DecodeProgramNonExecutableOutcome(
            content_identity::canonical_json(
                RequiredMember(program_outcome, "outcome")));
      } catch (const deployment::ProgramBindingOutcomeError &error) {
        Fail(std::string("Apply Program outcome is invalid: ") +
             error.what());
      }
    }();
    Require(outcome.program_revision.value() ==
                    RequiredString(value, "program_revision") &&
                outcome.retained_bundle_id.value() ==
                    RequiredString(value, "retained_bundle_id") &&
                outcome.graph_revision.value() ==
                    RequiredString(value, "graph_revision"),
            "Apply Program outcome differs from its prepared activation");
  }
  for (const auto field : {"retained_bundle_id",
                           "graph_revision",
                           "node_environment_digest"}) {
    Require(core::IsExactLowercaseSha256Digest(RequiredString(value, field)),
            "Apply prepared activation digest is not canonical");
  }
  const auto assistant_mode = RequiredString(value, "assistant_mode");
  Require(assistant_mode == "required" || assistant_mode == "optional" ||
              assistant_mode == "forbidden",
          "Apply prepared activation assistant_mode is unsupported");
  static_cast<void>(deployment::parse_prepared_activation_origin(
      RequiredMember(value, "origin")));
  if (!no_program) {
    Require(core::IsExactLowercaseSha256Digest(RequiredString(value, "program_revision")),
            "Apply Program revision is not canonical");
  }
  return {
      core::ContentDigest(captured_input_digest),
      core::DeploymentRevision(deployment_revision),
      std::move(program_binding_id),
      core::ContentDigest(prepared_activation_id),
      content_identity::canonical_json(value),
  };
}

/// A new Apply is accepted only for a prepared value the preparer published
/// in the trusted activation store: its identity and content reverify, its
/// Program outcome recompiles to exactly the recorded binding or named
/// non-executable result, and the request summary equals it exactly.
/// A caller therefore cannot submit an outcome the preparer did not produce.
bool PreparedActivationIsStoredExactly(
    const std::filesystem::path &activation_root,
    const component_manager::ManagerApplyPreparedActivationDTO &activation) {
  if (activation_root.empty()) {
    return false;
  }
  const auto stored =
      deployment::FilesystemPreparedActivationRepository(activation_root)
          .get_verified(activation.prepared_activation_id);
  if (stored == nullptr) {
    return false;
  }
  CanonicalValue::Object summary;
  for (const auto &[name, value] : stored->normalized_root().as_object()) {
    if (name != "activation_payload") {
      summary.emplace_back(name, value);
    }
  }
  return content_identity::canonical_json(CanonicalValue(std::move(summary))) ==
         activation.canonical_receipt_json;
}

CanonicalValue PreparedReceipt(
    const component_manager::ManagerApplyPreparedActivationDTO &activation) {
  return content_identity::parse_canonical_json(
      activation.canonical_receipt_json,
      {component_manager::kMaximumManagerApplyPreparedReceiptBytes, 16U,
       4096U});
}

/// The scene meshes one Apply captured: resource URI to content digest, the
/// `scene_meshes` of its prepared receipt (verified by the preparer and at
/// acceptance: exactly its Program's meshes, each stored in the activation
/// raw-artifact store).
using SceneMeshTable = std::map<std::string, std::string, std::less<>>;

SceneMeshTable ReceiptSceneMeshes(const CanonicalValue &receipt) {
  const auto &rows = RequiredMember(receipt, "scene_meshes");
  Require(rows.is_array(), "prepared receipt scene_meshes must be an array");
  SceneMeshTable table;
  for (const auto &row : rows.as_array()) {
    table.emplace(RequiredString(row, "resource_uri", 4096U),
                  RequiredString(row, "content_digest"));
  }
  return table;
}

/// The captured content of one scene mesh URI; refused when its Apply did
/// not capture it.
const std::string &CapturedSceneMeshDigest(const SceneMeshTable &table,
                                           const std::string &resource_uri) {
  const auto found = table.find(resource_uri);
  if (found == table.end()) {
    throw core::TypedError(
        "scene_mesh_unavailable",
        "scene mesh " + resource_uri +
            " was not captured: the active Apply holds no content for it",
        {{"resource_uri", resource_uri}});
  }
  return found->second;
}

std::optional<std::string> OptionalString(const CanonicalValue &root,
                                          const std::string_view name) {
  const auto &member = RequiredMember(root, name);
  if (std::holds_alternative<std::nullptr_t>(member.storage())) {
    return std::nullopt;
  }
  const auto *value = std::get_if<std::string>(&member.storage());
  Require(value != nullptr && !value->empty() &&
              value->size() <= kMaximumCommandIdentityBytes,
          "command field " + std::string(name) +
              " must be null or one bounded non-empty string");
  return *value;
}

void RequireExactObjectSize(const CanonicalValue &value, const std::size_t size,
                            const std::string_view label) {
  Require(value.is_object() && value.as_object().size() == size,
          std::string(label) + " has an unknown or missing field");
}

/// A request key (contract 1.4): exactly 32 hex characters.
core::RequestKey RequiredRequestKey(const CanonicalValue &root,
                                    const std::string_view name) {
  const auto *text = std::get_if<std::string>(&RequiredMember(root, name).storage());
  const auto key = text != nullptr ? core::ParseRequestKey(*text) : std::nullopt;
  Require(key.has_value(), "command field " + std::string(name) + " must be a request key");
  return *key;
}

/// The request context `{request_key, source_label}` (contract 1.4).
core::PublicRequestContextDTO RequiredRequestContext(const CanonicalValue &context,
                                                     const std::string_view label) {
  RequireExactObjectSize(context, 2U, label);
  return {RequiredRequestKey(context, "request_key"),
          RequiredString(context, "source_label")};
}

CanonicalValue RequestKeyValue(const core::RequestKey &key) {
  return CanonicalValue(core::RequestKeyText(key));
}

std::uint64_t RequiredUnsigned(const CanonicalValue &value,
                               std::string_view label);
std::uint64_t RequiredNonnegativeUnsigned(const CanonicalValue &value,
                                          std::string_view label);

/// The Program engine's progress in a liveness answer (v3, OD-418 (3)):
/// its event loop's completed turns, and whether work waits for it.
struct ProgramEngineProgress final {
  std::uint64_t counter{};
  bool work_pending{};
};

struct ProgramRunnerLivenessIdentity final {
  core::RuntimeUnitId runtime_unit_id;
  core::RuntimeEpoch runtime_epoch;
  core::ProgramCycleStatusDTO program_cycle_status;
  ProgramEngineProgress progress;
};

struct ProgramRunnerLivenessRenewal final {
  core::ManagerLivenessObservationDTO observation;
  core::ProgramCycleStatusDTO program_cycle_status;
  ProgramEngineProgress progress;
};

ProgramEngineProgress RequiredEngineProgress(const CanonicalValue &value);

core::ProgramCycleStatusDTO
RequiredProgramCycleStatus(const CanonicalValue &value) {
  RequireExactObjectSize(value, 6U, "Program Runner cycle status");
  const auto state_name = RequiredString(value, "state");
  core::ProgramCycleStateDTO state;
  if (state_name == "idle_after_reset") {
    state = core::ProgramCycleStateDTO::kIdleAfterReset;
  } else if (state_name == "starting") {
    state = core::ProgramCycleStateDTO::kStarting;
  } else if (state_name == "running") {
    state = core::ProgramCycleStateDTO::kRunning;
  } else if (state_name == "stopping") {
    state = core::ProgramCycleStateDTO::kStopping;
  } else if (state_name == "terminal_awaiting_reset") {
    state = core::ProgramCycleStateDTO::kTerminalAwaitingReset;
  } else if (state_name == "resetting") {
    state = core::ProgramCycleStateDTO::kResetting;
  } else if (state_name == "intervention_or_recovery") {
    state = core::ProgramCycleStateDTO::kInterventionOrRecovery;
  } else {
    Fail("Program Runner cycle status has an unsupported state");
  }
  const auto &run_id = RequiredMember(value, "program_run_id");
  const auto claim_generation =
      std::holds_alternative<std::nullptr_t>(
          RequiredMember(value, "cycle_claim_generation").storage())
          ? std::nullopt
          : std::optional<core::CellAdmissionClaimGeneration>(RequiredUnsigned(
                RequiredMember(value, "cycle_claim_generation"),
                "Program Runner cycle claim generation"));
  const auto terminal =
      OptionalString(value, "terminal_or_settlement_reference");
  core::ProgramCycleStatusDTO result;
  result.cycle_generation = RequiredUnsigned(
      RequiredMember(value, "cycle_generation"), "Program Runner cycle generation");
  result.state = state;
  if (!run_id.is_null())
    result.program_run_id = core::ProgramRunNumber(
        RequiredUnsigned(run_id, "Program Runner run number"));
  result.cycle_claim_generation = claim_generation;
  if (terminal.has_value())
    result.terminal_or_settlement_reference = core::ContentDigest(*terminal);
  const auto& accepted_reset = RequiredMember(value, "accepted_reset");
  if (!std::holds_alternative<std::nullptr_t>(accepted_reset.storage())) {
    RequireExactObjectSize(accepted_reset, 5U, "accepted Program Reset");
    const auto& reset_claim = RequiredMember(accepted_reset, "reset_claim_generation");
    result.accepted_reset = core::AcceptedProgramResetDTO{
        RequiredRequestKey(accepted_reset, "request_key"),
        core::ContentDigest(RequiredString(accepted_reset, "request_payload_digest")),
        RequiredBool(accepted_reset, "reload_initial_scene"),
        RequiredBool(accepted_reset, "reset_robot_position"),
        std::holds_alternative<std::nullptr_t>(reset_claim.storage())
            ? std::nullopt
            : std::optional<core::CellAdmissionClaimGeneration>(
                  core::CellAdmissionClaimGeneration(RequiredUnsigned(reset_claim, "Reset claim generation")))};
  }
  Require(core::ValidateProgramCycleStatus(result).ok(),
          "Program Runner cycle status is malformed");
  return result;
}

/// A local exchange (Program Runner, Kernel Stop control) ended by its
/// caller's application stop (OD-296 (a), OD-306 (a)): not a lost contact,
/// so it is never reported as one.
class LocalExchangeStopped final : public std::runtime_error {
public:
  explicit LocalExchangeStopped(const std::string &peer_name)
      : std::runtime_error(peer_name +
                           " exchange ended by the application stop") {}
};

/// The Program Runner exchanges outstanding now (OD-296 (a)), read by the
/// Manager's status tick as information only: nothing ends, halts or faults
/// on it. A leaf lock held for memory work only; a full table only skips the
/// record.
class ProgramRunnerExchangeBoard final {
public:
  struct Row final {
    /// The exchange's number; 0 = free slot. A new value is a new exchange.
    std::uint64_t episode{};
    /// "probe" or "heartbeat" (static strings).
    const char *exchange{};
    std::chrono::steady_clock::time_point since{};
  };

  [[nodiscard]] std::uint64_t Begin(const char *exchange) noexcept {
    std::lock_guard lock(mutex_);
    for (auto &slot : slots_) {
      if (slot.episode == 0U) {
        slot = Row{++next_episode_, exchange, std::chrono::steady_clock::now()};
        return slot.episode;
      }
    }
    return 0U;
  }

  void End(const std::uint64_t episode) noexcept {
    if (episode == 0U) return;
    std::lock_guard lock(mutex_);
    for (auto &slot : slots_)
      if (slot.episode == episode) slot = Row{};
  }

  /// The oldest outstanding exchange, if any.
  [[nodiscard]] std::optional<Row> Oldest() const noexcept {
    std::lock_guard lock(mutex_);
    const Row *oldest = nullptr;
    for (const auto &slot : slots_)
      if (slot.episode != 0U &&
          (oldest == nullptr || slot.episode < oldest->episode))
        oldest = &slot;
    return oldest != nullptr ? std::optional<Row>(*oldest) : std::nullopt;
  }

private:
  mutable std::mutex mutex_;
  std::uint64_t next_episode_{};
  // The Runner lane, the Apply lane and the command lane at most.
  std::array<Row, 4U> slots_{};
};

/// How a local exchange ends besides its reply (OD-296 (a), OD-306 (a)):
/// the peer refusing or closing the connection (a lost contact), or its
/// caller's application stop (`LocalExchangeStopped`). There is no time
/// limit: a slow Program Runner or execution host is waited for.
struct LocalExchangeEnd final {
  /// An eventfd that stays readable once the caller's stop came: the Runner
  /// lane's own stop, or the execution host adapter's abandon signal (the
  /// application stop) for the other lanes.
  int stop_fd{-1};
  /// Program Runner exchanges only: the outstanding-exchange board.
  ProgramRunnerExchangeBoard *board{};
  const char *exchange{};
  /// In place of `stop_fd` where the abandon signal is already written for
  /// the whole stop (the application-stop Halt): true once the stop is
  /// forced, checked between short poll slices.
  bool (*stop_requested)() noexcept = nullptr;
};

// One request and one reply over an exact same-user SEQPACKET socket, with no
// time limit (OD-296 (a), OD-306 (a)): each wait ends on its event, on the
// peer refusing or closing the connection, or on `end`'s stop, which throws
// LocalExchangeStopped.
CanonicalValue ExchangeLocalPacket(const std::filesystem::path &path,
                                   const CanonicalValue &request,
                                   const std::string_view peer_name,
                                   const content_identity::CanonicalJsonParseLimits
                                       &limits,
                                   const LocalExchangeEnd &end) {
  const std::string label(peer_name);
  // Information only: the exchange is outstanding until this returns.
  struct Outstanding final {
    ProgramRunnerExchangeBoard *board;
    std::uint64_t episode;
    ~Outstanding() {
      if (board != nullptr) board->End(episode);
    }
  } const outstanding{
      end.board,
      end.board != nullptr ? end.board->Begin(end.exchange) : 0U};
  // True when `events` are ready; false when the peer closed the connection.
  const auto wait = [&](const int fd, const short events) {
    const auto ended =
        detail::WaitForLocalPeer(fd, events, end.stop_fd, end.stop_requested);
    if (ended == detail::LocalPeerWaitEnd::kStopped)
      throw LocalExchangeStopped(label);
    return ended == detail::LocalPeerWaitEnd::kReady;
  };
  const auto maximum_bytes = limits.maximum_bytes;
  const auto spelling = path.string();
  Require(!spelling.empty() && spelling.size() < sizeof(sockaddr_un::sun_path),
          label + " socket path is invalid");
  struct stat path_status {};
  const bool present = ::lstat(path.c_str(), &path_status) == 0;
  Require(present || errno != ENOENT,
          label + " socket does not exist yet (the process has not started or is not ready)");
  Require(present && S_ISSOCK(path_status.st_mode) &&
              path_status.st_uid == ::geteuid(),
          label + " socket is not a socket owned by this user");
  FileDescriptor connection(
      ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!connection) {
    FailErrno("create " + label + " connection");
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, spelling.c_str(), spelling.size() + 1U);
  if (::connect(connection.get(), reinterpret_cast<sockaddr *>(&address),
                sizeof(address)) != 0 &&
      errno != EINPROGRESS) {
    FailErrno("connect " + label + " socket");
  }
  Require(wait(connection.get(), POLLOUT), label + " connection was closed");
  int socket_error = 0;
  socklen_t socket_error_size = sizeof(socket_error);
  Require(::getsockopt(connection.get(), SOL_SOCKET, SO_ERROR, &socket_error,
                       &socket_error_size) == 0 &&
              socket_error == 0,
          label + " connection was rejected");
  struct ucred peer {};
  socklen_t peer_size = sizeof(peer);
  Require(::getsockopt(connection.get(), SOL_SOCKET, SO_PEERCRED, &peer,
                       &peer_size) == 0 &&
              peer_size == sizeof(peer) && peer.uid == ::geteuid(),
          label + " peer uid is foreign");

  const auto encoded = content_identity::canonical_json(request);
  Require(encoded.size() <= maximum_bytes,
          label + " request exceeds its byte bound");
  const auto sent =
      ::send(connection.get(), encoded.data(), encoded.size(), MSG_NOSIGNAL);
  Require(sent == static_cast<ssize_t>(encoded.size()),
          label + " request was not sent exactly");
  Require(wait(connection.get(), POLLIN),
          label + " connection was closed before the acknowledgement");
  std::vector<char> response(maximum_bytes + 1U);
  iovec vector{response.data(), response.size()};
  msghdr message{};
  message.msg_iov = &vector;
  message.msg_iovlen = 1U;
  const auto received = ::recvmsg(connection.get(), &message, 0);
  Require(received > 0 &&
              received <= static_cast<ssize_t>(
                              maximum_bytes) &&
              (message.msg_flags & MSG_TRUNC) == 0,
          label + " acknowledgement is empty or oversized");
  const std::string_view bytes(response.data(),
                               static_cast<std::size_t>(received));
  CanonicalValue decoded;
  try {
    decoded = content_identity::parse_canonical_json(
        bytes, limits);
  } catch (const std::exception &error) {
    Fail(label + " acknowledgement is invalid: " +
         std::string(error.what()));
  }
  return decoded;
}

/// One Program Runner liveness exchange (OD-296 (a)): it ends on the reply,
/// on the Runner refusing or closing the connection (a lost contact) or on
/// `end`'s stop; no time limit on either side.
CanonicalValue
ExchangeProgramRunnerLivenessPacket(const std::filesystem::path &path,
                                    const CanonicalValue &request,
                                    LocalExchangeEnd end,
                                    const char *exchange) {
  end.exchange = exchange;
  return ExchangeLocalPacket(
      path, request, "Program Runner liveness",
      {kMaximumProgramRunnerLivenessPacketBytes, 4U, 64U}, end);
}

ProgramRunnerLivenessIdentity
ProbeProgramRunnerLiveness(const std::filesystem::path &path,
                           const core::CellId &cell_id,
                           const LocalExchangeEnd &end) {
  const auto response = ExchangeProgramRunnerLivenessPacket(
      path, CanonicalValue(CanonicalValue::Object{
                {"api_version",
                 CanonicalValue(std::string(kProgramRunnerLivenessApiVersion))},
                {"cell_id", CanonicalValue(cell_id.value())},
                {"kind", CanonicalValue("probe")},
            }),
      end, "probe");
  RequireExactObjectSize(response, 9U, "Program Runner liveness probe");
  Require(RequiredString(response, "api_version") ==
                  kProgramRunnerLivenessApiVersion &&
              RequiredString(response, "kind") == "probe_ack",
          "Program Runner liveness probe returned a foreign identity");
  return {
      core::RuntimeUnitId(RequiredString(response, "receiver_runtime_unit_id")),
      core::RuntimeEpoch(RequiredString(response, "receiver_runtime_epoch")),
      RequiredProgramCycleStatus(
          RequiredMember(response, "program_cycle_status")),
      RequiredEngineProgress(RequiredMember(response, "engine_progress"))};
}

ProgramEngineProgress RequiredEngineProgress(const CanonicalValue &value) {
  RequireExactObjectSize(value, 2U, "Program engine progress");
  return {RequiredNonnegativeUnsigned(RequiredMember(value, "counter"),
                                      "Program engine progress counter"),
          RequiredBool(value, "work_pending")};
}

ProgramRunnerLivenessRenewal RenewProgramRunnerLiveness(
    const std::filesystem::path &path,
    const ProgramRunnerLivenessIdentity &receiver,
    const core::ManagerLivenessRequiredSetDTO &required_set,
    const std::uint64_t sequence,
    const std::optional<core::ContentDigest> &reconciliation_digest,
    const LocalExchangeEnd &end) {
  const auto response = ExchangeProgramRunnerLivenessPacket(
      path,
      CanonicalValue(CanonicalValue::Object{
          {"active_bundle_id",
           CanonicalValue(required_set.active_bundle_id.value())},
          {"api_version",
           CanonicalValue(std::string(kProgramRunnerLivenessApiVersion))},
          {"cell_id", CanonicalValue(required_set.cell_id.value())},
          {"heartbeat_sequence", CanonicalValue(static_cast<double>(sequence))},
          {"kind", CanonicalValue("heartbeat")},
          {"manager_runtime_unit_id",
           CanonicalValue(required_set.manager_runtime_unit_id.value())},
          {"receiver_runtime_epoch",
           CanonicalValue(receiver.runtime_epoch.value())},
          {"receiver_runtime_unit_id",
           CanonicalValue(receiver.runtime_unit_id.value())},
          {"reconciliation_digest",
           reconciliation_digest.has_value()
               ? CanonicalValue(reconciliation_digest->value())
               : CanonicalValue(nullptr)},
          {"required_runtime_set_digest",
           CanonicalValue(required_set.required_runtime_set_digest.value())},
          {"runtime_policy_id",
           CanonicalValue(std::string(kProgramRunnerLivenessPolicyId))},
          {"runtime_policy_revision",
           CanonicalValue(std::string(kProgramRunnerLivenessPolicyRevision))},
      }),
      end, "heartbeat");
  RequireExactObjectSize(response, 10U, "Program Runner heartbeat ack");
  const auto receiver_status_sequence =
      RequiredUnsigned(RequiredMember(response, "receiver_status_sequence"),
                       "Program Runner receiver status sequence");
  const auto fault_reference = OptionalString(response, "fault_reference");
  const auto state = RequiredString(response, "state");
  const auto fenced = RequiredBool(response, "command_fenced");
  const auto current = state == "current" && !fenced;
  Require(RequiredString(response, "api_version") ==
                  kProgramRunnerLivenessApiVersion &&
              RequiredString(response, "schema_version") ==
                  "manyforge.program_runner_liveness_status.v3" &&
              RequiredString(response, "kind") == "heartbeat_ack" &&
              (!fault_reference.has_value() ||
               (fault_reference->starts_with("sha256:") &&
                fault_reference->size() == 71U)),
          "Program Runner liveness acknowledgement is not exact");
  const auto parsed_state = detail::DecodeProgramRunnerManagerState(state);
  core::ManagerLivenessObservationDTO observation{
      {required_set.cell_id, receiver.runtime_unit_id, receiver.runtime_epoch,
       required_set.manager_runtime_unit_id,
       core::RuntimePolicyId(std::string(kProgramRunnerLivenessPolicyId)),
       core::RuntimePolicyRevision(
           std::string(kProgramRunnerLivenessPolicyRevision)),
       sequence, receiver_status_sequence,
       parsed_state, fenced,
       fault_reference.has_value() ? std::optional<core::ContentDigest>(
                                         core::ContentDigest(*fault_reference))
                                   : std::nullopt},
      required_set.active_bundle_id,
      required_set.required_runtime_set_digest};
  Require(core::ValidateManagerLivenessObservation(observation).ok(),
          "Program Runner liveness observation is malformed");
  const auto cycle = RequiredProgramCycleStatus(
      RequiredMember(response, "program_cycle_status"));
  detail::CheckProgramRunnerHealth(RequiredMember(response, "runner_fault"),
                                  cycle, fenced);
  Require(current || (!reconciliation_digest.has_value() &&
                      state == "unreconciled" && fenced),
          "Program Runner liveness acknowledgement is not exact");
  return {std::move(observation), cycle,
          RequiredEngineProgress(RequiredMember(response, "engine_progress"))};
}

std::uint64_t RequiredUnsigned(const CanonicalValue &value,
                               const std::string_view label) {
  constexpr auto kMaximumSafeInteger = 9007199254740991ULL;
  const auto *number = std::get_if<double>(&value.storage());
  Require(number != nullptr && *number >= 1.0 &&
              *number <= static_cast<double>(kMaximumSafeInteger),
          std::string(label) + " must be one positive safe integer");
  const auto result = static_cast<std::uint64_t>(*number);
  Require(static_cast<double>(result) == *number,
          std::string(label) + " must be integral");
  return result;
}

std::uint64_t RequiredNonnegativeUnsigned(const CanonicalValue &value,
                                          const std::string_view label) {
  constexpr auto kMaximumSafeInteger = 9007199254740991ULL;
  const auto *number = std::get_if<double>(&value.storage());
  Require(number != nullptr && *number >= 0.0 &&
              *number <= static_cast<double>(kMaximumSafeInteger),
          std::string(label) + " must be one nonnegative safe integer");
  const auto result = static_cast<std::uint64_t>(*number);
  Require(static_cast<double>(result) == *number,
          std::string(label) + " must be integral");
  return result;
}

core::CellAdmissionClaimDTO
RequiredParentAuthoringClaim(const CanonicalValue &value) {
  RequireExactObjectSize(value, 4U, "parent authoring claim");
  const auto &intent_value = RequiredMember(value, "intent");
  RequireExactObjectSize(intent_value, 8U, "parent authoring claim intent");
  Require(RequiredString(intent_value, "claim_kind") == "authoring_mutation" &&
              RequiredString(intent_value, "owner_role") == "authoring_owner",
          "parent claim is not an authoring-owner mutation claim");
  const auto &program_cycle =
      RequiredMember(intent_value, "program_cycle_evidence");
  const auto &intervention =
      RequiredMember(intent_value, "intervention_evidence");
  Require(program_cycle.is_null() && intervention.is_null(),
          "parent authoring claim carries unsupported nested evidence");
  const auto &scope = RequiredMember(intent_value, "scope");
  RequireExactObjectSize(scope, 2U, "parent authoring claim scope");
  const auto *resources = std::get_if<CanonicalValue::Array>(
      &RequiredMember(scope, "resources").storage());
  const auto *configurations = std::get_if<CanonicalValue::Array>(
      &RequiredMember(scope, "configurations").storage());
  Require(resources != nullptr && resources->empty() &&
              configurations != nullptr && configurations->empty(),
          "parent authoring claim must have the cell-global empty scope");
  // An authoring claim carries no owner transaction number.
  Require(RequiredMember(intent_value, "owner_transaction_id").is_null(),
          "parent authoring claim carries an owner transaction id");
  const auto request = RequiredRequestKey(intent_value, "request_key");
  const auto expected_generation = core::AdmissionGeneration(RequiredUnsigned(
      RequiredMember(intent_value, "expected_admission_generation"),
      "parent expected_admission_generation"));
  const auto claim_generation = core::CellAdmissionClaimGeneration(
      RequiredUnsigned(RequiredMember(value, "claim_generation"),
                       "parent claim_generation"));
  const auto acquired_generation = core::AdmissionGeneration(
      RequiredUnsigned(RequiredMember(value, "acquired_admission_generation"),
                       "parent acquired_admission_generation"));
  const auto accepted_at = manyforge::content_identity::parse_nonnegative_int64(
      RequiredMember(value, "accepted_at_ns"));
  core::CellAdmissionClaimDTO claim{
      {
          core::CellAdmissionClaimKindDTO::kAuthoringMutation,
          core::ApplicationRole::kAuthoringOwner,
          std::nullopt,
          request,
          expected_generation,
          {},
          std::nullopt,
          std::nullopt,
      },
      claim_generation,
      acquired_generation,
      accepted_at,
  };
  Require(core::ValidateCellAdmissionClaimIntent(claim.intent).ok(),
          "parent authoring claim is invalid");
  return claim;
}

SceneRuntimeIdentity RequiredSceneRuntimeIdentity(const CanonicalValue &value) {
  RequireExactObjectSize(value, 5U, "scene-runtime identity");
  SceneRuntimeIdentity result{
      RequiredString(value, "retained_bundle_id"),
      RequiredString(value, "graph_revision"),
      RequiredNonnegativeUnsigned(
          RequiredMember(value, "deployment_generation"),
          "deployment_generation"),
      RequiredNonnegativeUnsigned(RequiredMember(value, "program_generation"),
                                  "program_generation"),
      RequiredUnsigned(RequiredMember(value, "runtime_generation"),
                       "runtime_generation"),
  };
  Require(result.valid(), "scene-runtime identity is invalid");
  return result;
}

core::ProjectionRevisionDTO
RequiredProjectionRevision(const CanonicalValue &value) {
  RequireExactObjectSize(value, 3U, "projection revision");
  const auto retained_bundle_id = RequiredString(value, "retained_bundle_id");
  const auto graph_revision = RequiredString(value, "graph_revision");
  Require(core::IsExactLowercaseSha256Digest(retained_bundle_id) &&
              core::IsExactLowercaseSha256Digest(graph_revision),
          "projection structural identities must be canonical SHA-256");
  const auto &scene = RequiredMember(value, "scene_revision");
  RequireExactObjectSize(scene, 3U, "scene revision");
  const auto scene_id = RequiredString(scene, "scene_id");
  const auto content_hash = RequiredString(scene, "content_hash");
  Require(core::IsExactLowercaseSha256Digest(scene_id) &&
              core::IsExactLowercaseSha256Digest(content_hash),
          "scene identities must be canonical SHA-256");
  core::ProjectionRevisionDTO result{
      core::RetainedBundleId(retained_bundle_id),
      core::GraphRevision(graph_revision),
      core::SceneRevision{
          core::SceneId(scene_id),
          RequiredUnsigned(RequiredMember(scene, "revision_id"),
                           "scene revision_id"),
          core::ContentDigest(content_hash),
      },
  };
  Require(result.valid(), "projection revision is invalid");
  return result;
}

std::vector<core::SceneResourceId>
RequiredSceneResourceIds(const CanonicalValue &value) {
  const auto *rows = std::get_if<CanonicalValue::Array>(&value.storage());
  Require(rows != nullptr && !rows->empty() &&
              rows->size() <= kMaximumScenePoseQueryResources,
          "scene_resource_ids must be one bounded non-empty array");
  std::vector<core::SceneResourceId> result;
  result.reserve(rows->size());
  std::string previous;
  for (const auto &row : *rows) {
    const auto *identity = std::get_if<std::string>(&row.storage());
    Require(identity != nullptr && !identity->empty() &&
                identity->size() <= kMaximumCommandIdentityBytes &&
                std::all_of(identity->begin(), identity->end(),
                            [](const char character) {
                              const auto byte =
                                  static_cast<unsigned char>(character);
                              return byte >= 0x21U && byte <= 0x7EU;
                            }) &&
                (previous.empty() || previous < *identity),
            "scene_resource_ids must be canonical bounded identities");
    previous = *identity;
    result.emplace_back(*identity);
  }
  return result;
}

std::vector<PoseObserverBinding>
RequiredPoseObserverBindings(const CanonicalValue &value) {
  const auto *rows = std::get_if<CanonicalValue::Array>(&value.storage());
  Require(rows != nullptr && !rows->empty() &&
              rows->size() <= kMaximumPoseObserverSessions,
          "pose observer bindings must be one bounded non-empty array");
  std::vector<PoseObserverBinding> result;
  result.reserve(rows->size());
  std::optional<std::string> writable_object_id;
  for (const auto &row : *rows) {
    RequireExactObjectSize(row, 3U, "pose observer binding");
    PoseObserverBinding binding{RequiredString(row, "object_id"),
                                RequiredString(row, "policy_id"),
                                RequiredBool(row, "eligible")};
    if (binding.eligible) {
      // Object links observe as "scene"; the application policy is the
      // Deployment link row (EffectivePosePolicy).
      Require(binding.policy_id == "scene",
              "eligible pose observer binding uses an unsupported policy");
      Require(!writable_object_id.has_value() ||
                  *writable_object_id != binding.object_id,
              "pose observer bindings declare more than one writable policy "
              "for one object");
      writable_object_id = binding.object_id;
    }
    Require(result.empty() || result.back() < binding,
            "pose observer bindings must be unique and canonically ordered");
    result.push_back(std::move(binding));
  }
  return result;
}

ManagerCommand DecodeCommand(const std::string_view bytes) {
  Require(!bytes.empty() && bytes.size() <= kMaximumCommandBytes,
          "command packet is empty or exceeds its byte bound");
  CanonicalValue root;
  try {
    root = deployment::parse_strict_json_model_yaml(bytes).root();
  } catch (const std::exception &error) {
    Fail("command is not a strict bounded JSON value: " +
         std::string(error.what()));
  }
  Require(content_identity::canonical_json(root) == bytes,
          "command must use exact canonical JSON encoding");
  Require(root.is_object(), "command root must be an object");
  Require(RequiredString(root, "api_version") == kManagerCommandApiVersion,
          "command api_version is unsupported");
  const auto command = RequiredString(root, "command");
  if (command == "deployment_candidate_preview") {
    RequireExactObjectSize(root, 8U, "deployment candidate preview command");
    const auto deployment_revision =
        RequiredString(root, "deployment_revision");
    Require(core::IsExactLowercaseSha256Digest(deployment_revision),
            "candidate deployment_revision must be canonical SHA-256");
    const auto &expected = RequiredMember(root, "expected_current");
    RequireExactObjectSize(expected, 2U, "candidate preview expected_current");
    ManagerCommand result{
        .kind = CommandKind::kDeploymentCandidatePreview,
        .deployment_revision = core::DeploymentRevision(deployment_revision),
        .expected_current_retained_bundle_id = core::RetainedBundleId(
            RequiredString(expected, "retained_bundle_id")),
        .expected_current_graph_revision =
            core::GraphRevision(RequiredString(expected, "graph_revision")),
        .expected_admission_generation =
            core::AdmissionGeneration(RequiredUnsigned(
                RequiredMember(root, "expected_admission_generation"),
                "candidate expected_admission_generation")),
        .candidate_retained_bundle_id = core::RetainedBundleId(
            RequiredString(root, "candidate_retained_bundle_id")),
        .candidate_graph_revision = core::GraphRevision(
            RequiredString(root, "candidate_graph_revision")),
        .prepared_activation_id = core::ContentDigest(
            RequiredString(root, "prepared_activation_id")),
    };
    Require(!result.candidate_retained_bundle_id->empty() &&
                !result.candidate_graph_revision->empty() &&
                core::IsExactLowercaseSha256Digest(
                    result.prepared_activation_id->value()),
            "candidate preview prepared activation identity is invalid");
    return result;
  }
  if (command == "shutdown_runtime") {
    RequireExactObjectSize(root, 2U, "shutdown command");
    return ManagerCommand{.kind = CommandKind::kShutdownRuntime};
  }
  if (command == "scene_commit") {
    RequireExactObjectSize(root, 3U, "scene commit command");
    auto transaction = scene::DecodeCanonicalSceneTransactionRequest(
        content_identity::canonical_json(RequiredMember(root, "transaction")));
    ManagerCommand result{
        .kind = CommandKind::kSceneCommit,
        .request_key = transaction.request_context.request_key,
        .source_label = transaction.request_context.source_label};
    result.scene_transaction = std::move(transaction);
    return result;
  }
  if (command == "scene_owner_read") {
    // Optional `scene_resource_ids`: only these resources' rows (OD-380).
    const auto *ids = root.find_object_member("scene_resource_ids");
    RequireExactObjectSize(root, ids != nullptr ? 3U : 2U,
                           "scene owner read command");
    ManagerCommand result{.kind = CommandKind::kSceneOwnerRead};
    if (ids != nullptr)
      result.scene_resource_ids = RequiredSceneResourceIds(*ids);
    return result;
  }
  if (command == "scene_candidate_preview") {
    RequireExactObjectSize(root, 3U, "scene candidate preview command");
    ManagerCommand result{.kind = CommandKind::kSceneCandidatePreview};
    result.scene_candidate_preview =
        scene::DecodeResolvedSceneCandidatePreviewRequest(
            content_identity::canonical_json(
                RequiredMember(root, "candidate_request")));
    return result;
  }
  if (command == "scene_pose_query") {
    RequireExactObjectSize(root, 4U, "scene pose query command");
    ManagerCommand result{.kind = CommandKind::kScenePoseQuery};
    result.expected_scene_projection = RequiredProjectionRevision(
        RequiredMember(root, "expected_projection_revision"));
    result.scene_resource_ids =
        RequiredSceneResourceIds(RequiredMember(root, "scene_resource_ids"));
    return result;
  }
  if (command == "scene_runtime_owner_read") {
    RequireExactObjectSize(root, 2U, "scene-runtime owner read command");
    return ManagerCommand{.kind = CommandKind::kSceneRuntimeOwnerRead};
  }
  if (command == "scene_runtime_observer_open") {
    RequireExactObjectSize(root, 6U, "scene-runtime observer open command");
    ManagerCommand result{.kind = CommandKind::kSceneRuntimeObserverOpen};
    result.pose_observer_bindings =
        RequiredPoseObserverBindings(RequiredMember(root, "bindings"));
    result.expected_scene_runtime_identity = RequiredSceneRuntimeIdentity(
        RequiredMember(root, "expected_runtime_identity"));
    result.pose_source_epoch = RequiredString(root, "source_epoch");
    result.pose_source_id = RequiredString(root, "source_id");
    return result;
  }
  if (command == "scene_runtime_observe") {
    RequireExactObjectSize(root, 12U, "scene-runtime observe command");
    ManagerCommand result{.kind = CommandKind::kSceneRuntimeObserve};
    result.expected_scene_runtime_identity = RequiredSceneRuntimeIdentity(
        RequiredMember(root, "expected_runtime_identity"));
    result.pose_source_id = RequiredString(root, "source_id");
    result.pose_source_epoch = RequiredString(root, "source_epoch");
    result.pose_source_sequence = RequiredUnsigned(
        RequiredMember(root, "source_sequence"), "source_sequence");
    result.pose_object_id = RequiredString(root, "object_id");
    result.pose_policy_id = RequiredString(root, "policy_id");
    result.pose_lifetime_ns =
        RequiredUnsigned(RequiredMember(root, "lifetime_ns"), "lifetime_ns");
    Require(*result.pose_lifetime_ns <= kMaximumPoseObservationLifetimeNs,
            "lifetime_ns exceeds the scene-runtime observation bound");
    const auto quality = RequiredString(root, "payload_quality");
    Require(quality == "good" || quality == "unknown",
            "payload_quality must be good or unknown");
    result.pose_payload_quality = quality == "good" ? PoseSourceQuality::kGood
                                            : PoseSourceQuality::kUnknown;
    result.pose_eligible = RequiredBool(root, "eligible");
    const auto &payload = RequiredMember(root, "payload");
    Require(payload.is_object(), "pose observation payload must be an object");
    result.pose_payload = payload;
    return result;
  }
  if (command == "scene_runtime_latch_before_planning" ||
      command == "scene_runtime_latch_between_nodes") {
    const bool between_nodes = command == "scene_runtime_latch_between_nodes";
    RequireExactObjectSize(
        root,
        between_nodes && root.find_object_member("scene_resource_ids") ? 4U : 3U,
        "scene-runtime before-planning latch command");
    ManagerCommand result{
        .kind = between_nodes ? CommandKind::kSceneRuntimeLatchBetweenNodes
                              : CommandKind::kSceneRuntimeLatchBeforePlanning};
    if (const auto *ids = root.find_object_member("scene_resource_ids"))
      result.scene_resource_ids = RequiredSceneResourceIds(*ids);
    result.expected_scene_runtime_identity = RequiredSceneRuntimeIdentity(
        RequiredMember(root, "expected_runtime_identity"));
    return result;
  }
  if (command == "apply_status" || command == "apply_acknowledge" ||
      command == "apply_release_for_new") {
    const bool acknowledging = command != "apply_status";
    const bool for_new = command == "apply_release_for_new";
    try {
      RequireExactObjectSize(root, for_new ? 3U : acknowledging ? 5U : 4U,
                             "Apply status command");
      ManagerCommand result{.kind = command == "apply_status" ? CommandKind::kApplyStatus
                                    : for_new ? CommandKind::kApplyReleaseForNew
                                              : CommandKind::kApplyAcknowledge};
      if (!for_new) {
        result.apply_id =
            core::ApplyId(RequiredUnsigned(RequiredMember(root, "apply_id"), "apply_id"));
        result.apply_generation = core::ApplyGeneration(RequiredUnsigned(
            RequiredMember(root, "apply_generation"), "apply_generation"));
      }
      if (acknowledging) {
        auto context = RequiredRequestContext(RequiredMember(root, "request_context"),
                                              "Apply acknowledgement request context");
        result.request_key = context.request_key;
        result.source_label = std::move(context.source_label);
      }
      return result;
    } catch (const std::exception &error) {
      if (!acknowledging) throw;
      auto cause = core::CauseOf(error, "invalid_request", kManagerProducer);
      if (dynamic_cast<const core::TypedError *>(&error) == nullptr) {
        cause.error.details["command"] = "invalid";
      }
      cause.error.details["effect"] = "none";
      throw core::TypedError(cause.error, std::move(cause.producer));
    }
  }
  if (std::find(kRunStartReads.begin(), kRunStartReads.end(), command) !=
      kRunStartReads.end()) {
    ManagerCommand result{.kind = CommandKind::kRunStartRead};
    result.run_start_read = command;
    if (command == "run_readiness" && root.as_object().size() == 3U) {
      // The reader's own cycle facts: {state, resume_halt_allowed}.
      const auto &cycle = RequiredMember(root, "program_cycle");
      RequireExactObjectSize(cycle, 2U, "run readiness program_cycle");
      static_cast<void>(RequiredString(cycle, "state"));
      static_cast<void>(RequiredBool(cycle, "resume_halt_allowed"));
      result.run_start_members = cycle;
    } else if (command == "component_frame_lookup") {
      // The lookup's own members beside the envelope:
      // {schema_version, retained_bundle_id, graph_revision, frame}.
      RequireExactObjectSize(root, 6U, "component frame lookup command");
      CanonicalValue::Object request;
      for (const auto &[name, value] : root.as_object())
        if (name != "api_version" && name != "command") request.emplace_back(name, value);
      result.run_start_members = CanonicalValue(std::move(request));
    } else if (command == "applied_program" || command == "applied_binding" ||
               command == "retained_model_map") {
      // The artifact of the identity the selection named (content-addressed).
      RequireExactObjectSize(root, 3U, "run-start artifact read command");
      const std::string_view member =
          command == "applied_program"   ? "program_revision"
          : command == "applied_binding" ? "program_binding_id"
                                         : "retained_bundle_id";
      const auto identity = RequiredString(root, member);
      Require(!identity.empty(), "run-start artifact read names no identity");
      result.run_start_members = CanonicalValue(CanonicalValue::Object{
          {std::string(member), CanonicalValue(std::string(identity))}});
    } else {
      RequireExactObjectSize(root, 2U, "run-start read command");
    }
    return result;
  }
  Require(command == "apply", "command kind is unsupported");
  RequireExactObjectSize(root, 12U, "Apply command");
  const auto request_key = RequiredRequestKey(root, "request_key");
  auto source_label = RequiredString(root, "source_label");
  const auto deployment_revision = RequiredString(root, "deployment_revision");
  Require(core::IsExactLowercaseSha256Digest(deployment_revision),
          "Apply deployment_revision must be canonical SHA-256");
  const auto &expected = RequiredMember(root, "expected_current");
  RequireExactObjectSize(expected, 2U, "Apply expected_current");
  const auto expected_graph_revision =
      RequiredString(expected, "graph_revision");
  const auto expected_retained_bundle_id =
      RequiredString(expected, "retained_bundle_id");
  Require(RequiredBool(root, "reject_if_affected_busy"),
          "Apply busy disposition must be reject_if_affected_busy");
  const auto &admission_context = RequiredMember(root, "admission_context");
  const auto admission_kind = RequiredString(admission_context, "kind");
  ManagerCommand result{.kind = CommandKind::kApply,
                        .request_key = request_key,
                        .source_label = std::move(source_label)};
  result.deployment_revision = core::DeploymentRevision(deployment_revision);
  // Explicit acceptance of a destructive preview impact; null when
  // the caller accepts none.
  if (const auto accepted = OptionalString(root, "accepted_impact_digest")) {
    Require(core::IsExactLowercaseSha256Digest(*accepted),
            "Apply accepted_impact_digest must be canonical SHA-256");
    result.accepted_impact_digest = core::ContentDigest(*accepted);
  }
  result.deployment_candidate_receipt = RequiredDeploymentCandidateReceipt(
      RequiredMember(root, "candidate_receipt"));
  result.prepared_activation =
      RequiredPreparedActivation(RequiredMember(root, "prepared_activation"));
  const auto initialization = RequiredString(root, "scene_initialization");
  Require(initialization == "preserve" || initialization == "initialize",
          "Apply Scene initialization purpose is unsupported");
  result.scene_initialization =
      initialization == "initialize"
          ? component_manager::ManagerSceneInitialization::kInitialize
          : component_manager::ManagerSceneInitialization::kPreserve;
  result.expected_current_retained_bundle_id =
      core::RetainedBundleId(expected_retained_bundle_id);
  result.expected_current_graph_revision =
      core::GraphRevision(expected_graph_revision);
  if (admission_kind == "direct") {
    RequireExactObjectSize(admission_context, 2U, "direct admission context");
    result.expected_admission_generation =
        core::AdmissionGeneration(RequiredUnsigned(
            RequiredMember(admission_context, "expected_admission_generation"),
            "expected_admission_generation"));
  } else {
    Require(admission_kind == "parent_authoring_claim",
            "Apply admission context kind is unsupported");
    RequireExactObjectSize(admission_context, 2U, "parent admission context");
    result.parent_authoring_claim = RequiredParentAuthoringClaim(
        RequiredMember(admission_context, "claim"));
  }
  return result;
}

CanonicalValue Unsigned(const std::uint64_t value,
                        const std::string_view label) {
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  Require(value <= kMaximumSafeInteger,
          std::string(label) + " exceeds the I-JSON safe-integral range");
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue ProjectionRevision(const core::ProjectionRevisionDTO &value) {
  Require(value.valid(), "scene response projection revision is invalid");
  return CanonicalValue(CanonicalValue::Object{
      {"graph_revision", CanonicalValue(value.graph_revision.value())},
      {"retained_bundle_id", CanonicalValue(value.retained_bundle_id.value())},
      {"scene_revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            CanonicalValue(value.scene_revision.content_hash.value())},
           {"revision_id",
            Unsigned(value.scene_revision.revision_id, "scene revision")},
           {"scene_id", CanonicalValue(value.scene_revision.scene_id.value())},
       })},
  });
}

CanonicalValue Pose(const core::Pose3DTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"orientation_xyzw", CanonicalValue(CanonicalValue::Array{
                               CanonicalValue(value.orientation.x),
                               CanonicalValue(value.orientation.y),
                               CanonicalValue(value.orientation.z),
                               CanonicalValue(value.orientation.w),
                           })},
      {"position_m", CanonicalValue(CanonicalValue::Object{
                         {"x", CanonicalValue(value.position_m.x_m)},
                         {"y", CanonicalValue(value.position_m.y_m)},
                         {"z", CanonicalValue(value.position_m.z_m)},
                     })},
  });
}

CanonicalValue SceneRuntimeFrame(
    const core::ComponentSceneFrameRefDTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"controllable_component_id",
       CanonicalValue(value.controllable_component_id.value())},
      {"frame_role_id", CanonicalValue(value.frame_role_id.value())},
      {"kind", CanonicalValue("component")},
      {"model_instance_id", CanonicalValue(value.model_instance_id.value())},
  });
}

CanonicalValue SceneRuntimePoseDistanceValue(
    const SceneRuntimePoseDistance &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"rotation_rad", CanonicalValue(value.rotation_rad)},
      {"translation_m", CanonicalValue(value.translation_m)},
  });
}

void AppendSceneRuntimePoseMeasurement(
    CanonicalValue::Object &row,
    const SceneRuntimePoseMeasurement &measurement) {
  if (measurement.holder) {
    row.emplace_back(
        "holder",
        CanonicalValue(CanonicalValue::Object{
            {"command_target_id",
             CanonicalValue(measurement.holder->command_target_id.value())},
            {"controllable_component_id",
             CanonicalValue(
                 measurement.holder->controllable_component_id.value())},
            {"gripper_link", CanonicalValue(measurement.holder->gripper_link)},
        }));
  }
  const auto measured_against = std::visit(
      [](const auto &value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) {
          return CanonicalValue(value);
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"entity", CanonicalValue(value.entity)},
              {"link", CanonicalValue(value.link)},
          });
        }
      },
      measurement.measured_against);
  row.emplace_back("measured_against", measured_against);
  row.emplace_back("frame", SceneRuntimeFrame(measurement.frame));
  row.emplace_back("current_offset", Pose(measurement.current_offset));
  if (measurement.source_header_frame_id) {
    row.emplace_back("source_header_frame_id",
                     CanonicalValue(*measurement.source_header_frame_id));
  }
  if (measurement.baseline_offset && measurement.drift) {
    row.emplace_back("baseline_offset", Pose(*measurement.baseline_offset));
    row.emplace_back("drift",
                     SceneRuntimePoseDistanceValue(*measurement.drift));
  }
}

CanonicalValue ScenePoseResponse(
    const core::ProjectionRevisionDTO &projection_revision,
    const std::vector<std::pair<core::SceneResourceId, core::Pose3DTO>>
        &poses) {
  CanonicalValue::Array rows;
  rows.reserve(poses.size());
  for (const auto &[scene_resource_id, pose] : poses) {
    rows.emplace_back(CanonicalValue::Object{
        {"pose_in_cell", Pose(pose)},
        {"scene_resource_id", CanonicalValue(scene_resource_id.value())},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"ok", CanonicalValue(true)},
      {"poses", CanonicalValue(std::move(rows))},
      {"projection_revision", ProjectionRevision(projection_revision)},
  });
}

CanonicalValue
SceneRuntimeIdentityResponseValue(const SceneRuntimeIdentity &identity) {
  Require(identity.valid(), "scene-runtime response identity is invalid");
  return CanonicalValue(CanonicalValue::Object{
      {"deployment_generation",
       Unsigned(identity.deployment_generation, "deployment generation")},
      {"graph_revision", CanonicalValue(identity.graph_revision)},
      {"program_generation",
       Unsigned(identity.program_generation, "program generation")},
      {"retained_bundle_id", CanonicalValue(identity.retained_bundle_id)},
      {"runtime_generation",
       Unsigned(identity.runtime_generation, "runtime generation")},
  });
}

CanonicalValue
SceneRuntimeOwnerReadResponse(const std::string_view cell_id,
                              const SceneRuntimeStateSnapshot &snapshot) {
  Require(!cell_id.empty() && snapshot.runtime_identity.has_value(),
          "scene-runtime owner read is internally incomplete");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"cell_id", CanonicalValue(std::string(cell_id))},
      {"initialization_generation", Unsigned(snapshot.initialization_generation,
                                             "initialization generation")},
      {"initialization_state",
       CanonicalValue(std::string(ToString(snapshot.state)))},
      {"ok", CanonicalValue(true)},
      {"runtime_identity",
       SceneRuntimeIdentityResponseValue(*snapshot.runtime_identity)},
  });
}

using ConfiguredPoseSource = deployment::ros2_control_execution_runtime_contract::
    Configuration::PoseSource;

/// The active bundle's pose-source component rows (source_id =
/// component id) across its ROS execution runtime units.
[[nodiscard]] std::vector<ConfiguredPoseSource>
ConfiguredPoseSources(const deployment::RetainedBundle &bundle) {
  std::vector<ConfiguredPoseSource> result;
  for (const auto &unit : bundle.value().cell_graph.runtime_units) {
    if (unit.runtime_profile_id.value() !=
        deployment::ros2_control_execution_runtime_contract::kRuntimeProfileId)
      continue;
    auto configuration =
        deployment::ros2_control_execution_runtime_contract::require_configuration(
            bundle, unit.runtime_unit_id);
    for (auto &source : configuration.pose_sources)
      result.push_back(std::move(source));
  }
  return result;
}

[[nodiscard]] bool
IsConfiguredPoseBinding(const std::vector<ConfiguredPoseSource> &sources,
                        const PoseObservationKey &key, const bool eligible) {
  return std::any_of(sources.begin(), sources.end(), [&](const auto &source) {
    return source.controllable_component_id.value() == key.source_id &&
           std::any_of(source.bindings.begin(), source.bindings.end(),
                       [&](const auto &binding) {
                         return binding.object_id == key.object_id &&
                                binding.policy_id == key.policy_id &&
                                binding.eligible == eligible;
                       });
  });
}

CanonicalValue SceneRuntimeObserverOpenResponse(
    const std::string_view cell_id, const SceneRuntimeIdentity &identity,
    const std::string_view source_id, const std::string_view source_epoch,
    const std::uint64_t source_epoch_order,
    const std::vector<PoseObserverBinding> &bindings) {
  CanonicalValue::Array binding_values;
  binding_values.reserve(bindings.size());
  for (const auto &binding : bindings) {
    binding_values.emplace_back(CanonicalValue::Object{
        {"eligible", CanonicalValue(binding.eligible)},
        {"object_id", CanonicalValue(binding.object_id)},
        {"policy_id", CanonicalValue(binding.policy_id)},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"bindings", CanonicalValue(std::move(binding_values))},
      {"cell_id", CanonicalValue(std::string(cell_id))},
      {"ok", CanonicalValue(true)},
      {"runtime_identity", SceneRuntimeIdentityResponseValue(identity)},
      {"source_epoch", CanonicalValue(std::string(source_epoch))},
      {"source_epoch_order",
       Unsigned(source_epoch_order, "source epoch order")},
      {"source_id", CanonicalValue(std::string(source_id))},
  });
}

CanonicalValue SceneRuntimeObserveResponse(
    const PoseSourceObservation &observation,
    const PoseObservationAcceptance &acceptance,
    const SceneRuntimePoseApplicationResult &application,
    const std::uint64_t scene_runtime_source_generation) {
  Require(application.valid(),
          "scene-runtime observation application result is invalid");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"disposition",
       CanonicalValue(std::string(ToString(acceptance.disposition)))},
      {"fresh", CanonicalValue(acceptance.fresh)},
      {"initialization_generation",
       Unsigned(acceptance.initialization_generation,
                "initialization generation")},
      {"object_id", CanonicalValue(observation.key.object_id)},
      {"ok", CanonicalValue(true)},
      {"policy_id", CanonicalValue(observation.key.policy_id)},
      {"scene_application_status",
       CanonicalValue(std::string(ToString(application.status)))},
      {"scene_projection_revision",
       application.projection_revision.has_value()
           ? ProjectionRevision(*application.projection_revision)
           : CanonicalValue(nullptr)},
      {"scene_request_id",
       application.scene_request_key.has_value()
           ? RequestKeyValue(*application.scene_request_key)
           : CanonicalValue(nullptr)},
      {"scene_runtime_source_generation",
       Unsigned(scene_runtime_source_generation,
                "scene runtime source generation")},
      {"scene_update_status", application.update_status.has_value()
                                  ? CanonicalValue(std::string(core::to_string(
                                        *application.update_status)))
                                  : CanonicalValue(nullptr)},
      {"source_epoch", CanonicalValue(observation.source_epoch)},
      {"source_epoch_order",
       Unsigned(observation.source_epoch_order, "source epoch order")},
      {"source_id", CanonicalValue(observation.key.source_id)},
      {"source_sequence",
       Unsigned(observation.source_sequence, "source sequence")},
  });
}

struct BeforePlanningLatchResult final {
  core::ProjectionRevisionDTO initial_projection_revision;
  core::ProjectionRevisionDTO projection_revision;
  std::uint64_t latched_observation_count{};
  std::uint64_t committed_observation_count{};
  /// Observations whose exact pose was already in the logical scene; this
  /// includes unchanged samples, which leave the projection revision
  /// unchanged.
  std::uint64_t already_applied_observation_count{};
  std::uint64_t skipped_attached_observation_count{};
  std::uint64_t scene_runtime_source_generation{};
};

CanonicalValue SceneRuntimeBeforePlanningLatchResponse(
    const SceneRuntimeIdentity &runtime_identity,
    const BeforePlanningLatchResult &result) {
  Require(runtime_identity.valid() &&
              result.initial_projection_revision.valid() &&
              result.projection_revision.valid() &&
              result.latched_observation_count ==
                  result.committed_observation_count +
                      result.already_applied_observation_count +
                      result.skipped_attached_observation_count &&
              result.scene_runtime_source_generation != 0U,
          "scene-runtime before-planning latch result is invalid");
  return CanonicalValue(CanonicalValue::Object{
      {"already_applied_observation_count",
       Unsigned(result.already_applied_observation_count,
                "already applied observation count")},
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"committed_observation_count",
       Unsigned(result.committed_observation_count,
                "committed observation count")},
      {"initial_projection_revision",
       ProjectionRevision(result.initial_projection_revision)},
      {"latched_observation_count",
       Unsigned(result.latched_observation_count, "latched observation count")},
      {"ok", CanonicalValue(true)},
      {"projection_revision", ProjectionRevision(result.projection_revision)},
      {"runtime_identity", SceneRuntimeIdentityResponseValue(runtime_identity)},
      {"scene_runtime_source_generation",
       Unsigned(result.scene_runtime_source_generation,
                "scene runtime source generation")},
      {"skipped_attached_observation_count",
       Unsigned(result.skipped_attached_observation_count,
                "skipped attached observation count")},
  });
}

CanonicalValue CanonicalCodecValue(const std::string_view bytes,
                                   const std::string_view label) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  Require(content_identity::canonical_json(parsed.root()) == bytes,
          std::string(label) + " codec did not return canonical JSON");
  return parsed.root();
}

CanonicalValue
SceneOwnerReadResponse(const core::ProjectionRevisionDTO &projection_revision,
                       const core::LogicalSceneSnapshotDTO &snapshot) {
  Require(projection_revision.valid() &&
              snapshot.locally_valid() &&
              snapshot.revision == projection_revision.scene_revision,
          "logical-scene owner read is internally inconsistent");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"logical_scene",
       CanonicalCodecValue(scene::EncodeLogicalSceneSnapshot(snapshot),
                           "logical-scene snapshot")},
      {"ok", CanonicalValue(true)},
      {"projection_revision", ProjectionRevision(projection_revision)},
  });
}

/// The error of a refused Manager response: the ErrorDTO plus its producer.
CanonicalValue ResponseErrorValue(const core::ErrorDTO &error,
                                  const std::string_view producer = kManagerProducer) {
  Require(!error.code.empty(), "Manager response error has no code");
  CanonicalValue::Object details;
  details.reserve(error.details.size());
  for (const auto &[key, value] : error.details) {
    details.emplace_back(key, CanonicalValue(value));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"code", CanonicalValue(error.code)},
      {"details", CanonicalValue(std::move(details))},
      {"message", CanonicalValue(error.message)},
      {"producer", CanonicalValue(std::string(producer))},
  });
}

CanonicalValue SceneCandidatePreviewResponse(
    const core::Result<core::SceneCandidatePreviewDTO> &result) {
  if (!result.ok()) {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version",
         CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
        {"error", ResponseErrorValue(result.error())},
        {"ok", CanonicalValue(false)},
    });
  }
  const auto encoded = scene::EncodeSceneCandidatePreview(result.value());
  if (encoded.size() > kMaximumResponseBytes - 1024U) {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version",
         CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
        {"error",
         ResponseErrorValue(core::ErrorDTO{
             "scene_candidate_preview_oversized",
             "scene candidate preview exceeds the bounded Manager transport",
             {}})},
        {"ok", CanonicalValue(false)},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"candidate_preview",
       CanonicalCodecValue(encoded, "scene candidate preview")},
      {"ok", CanonicalValue(true)},
  });
}

CanonicalValue SceneCommitResponse(const ManagerCommand &command,
                                   const core::SceneCommitResultDTO &result) {
  Require(command.scene_transaction.has_value() &&
              command.request_key.has_value(),
          "decoded scene command lacks request identity");
  Require(result.presence_valid() &&
              result.request_key == *command.request_key,
          "scene owner returned an invalid or mismatched result");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"committed_projection_revision",
       result.committed_projection_revision.has_value()
           ? ProjectionRevision(*result.committed_projection_revision)
           : CanonicalValue(nullptr)},
      {"error", result.error.has_value() ? ResponseErrorValue(*result.error)
                                         : CanonicalValue(nullptr)},
      {"ok", CanonicalValue(result.success)},
      {"projection_status",
       CanonicalValue(std::string(core::to_string(result.projection_status)))},
      {"replay_status",
       CanonicalValue(std::string(core::to_string(result.replay_status)))},
      {"request_key", RequestKeyValue(*command.request_key)},
      {"transaction_sequence",
       result.transaction_sequence.has_value()
           ? Unsigned(*result.transaction_sequence, "transaction sequence")
           : CanonicalValue(nullptr)},
      {"update_status",
       result.update_status.has_value()
           ? CanonicalValue(std::string(core::to_string(*result.update_status)))
           : CanonicalValue(nullptr)},
  });
}

CanonicalValue
DetailedErrorResponse(const std::string_view code,
                      const std::string_view message,
                      const std::map<std::string, std::string> &details,
                      const std::string_view producer = kManagerProducer) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"error", ResponseErrorValue(core::ErrorDTO{std::string(code),
                                                  std::string(message), details},
                                   producer)},
      {"ok", CanonicalValue(false)},
  });
}

CanonicalValue ErrorResponse(const std::string_view code,
                             const std::string_view message) {
  return DetailedErrorResponse(code, message, {});
}

/// The refusal for one caught failure: a typed cause keeps its code, details
/// and producer; any other exception is `fallback_code` with its text.
core::TypedCause ManagerCauseOf(const std::exception &error,
                                const std::string_view fallback_code) {
  if (dynamic_cast<const deployment::ProgramReferenceValidationRefusal *>(&error)) {
    const core::TypedError typed("program_reference_validation_failed", error.what());
    return core::CauseOf(typed, fallback_code, kManagerProducer);
  }
  if (const auto *program =
          dynamic_cast<const deployment::ProgramContractError *>(&error);
      program != nullptr && !program->code().empty()) {
    // The contract's typed details travel with the code (string-valued, as
    // every ErrorDTO detail; `accepted` as its canonical JSON list).
    std::map<std::string, std::string> details;
    if (const auto &format = program->unsupported_format()) {
      details = {{"actual_api_version", format->actual_api_version},
                 {"supported_api_version", format->supported_api_version}};
    } else if (const auto &timing = program->node_timing_unsupported()) {
      CanonicalValue::Array accepted;
      for (const auto &value : timing->accepted) accepted.emplace_back(value);
      details = {{"node_id", timing->node_id},
                 {"instance_id", timing->instance_id},
                 {"timing", timing->timing},
                 {"accepted", content_identity::canonical_json(CanonicalValue(std::move(accepted)))}};
    }
    const core::TypedError typed(program->code(), program->what(), std::move(details));
    return core::CauseOf(typed, fallback_code, kManagerProducer);
  }
  return core::CauseOf(error, fallback_code, kManagerProducer);
}

CanonicalValue WithReferenceDiagnostics(CanonicalValue response,
                                        const std::exception &error) {
  const auto *refusal = dynamic_cast<const deployment::ProgramReferenceValidationRefusal *>(&error);
  if (!refusal) return response;
  return detail::AttachReferenceDiagnostics(std::move(response), refusal->diagnostics());
}

CanonicalValue CaughtErrorResponse(const std::exception &error,
                                   const std::string_view fallback_code) {
  const auto cause = ManagerCauseOf(error, fallback_code);
  return WithReferenceDiagnostics(
      DetailedErrorResponse(cause.error.code, cause.error.message,
                            cause.error.details, cause.producer), error);
}

CanonicalValue ApplyDetailedErrorResponse(
    const ManagerCommand &command, const core::ErrorDTO &error,
    const std::string_view producer = kManagerProducer) {
  Require(command.request_key.has_value(),
          "decoded Apply command lacks request identity");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"error", ResponseErrorValue(error, producer)},
      {"ok", CanonicalValue(false)},
      {"request_key", RequestKeyValue(*command.request_key)},
  });
}

CanonicalValue ApplyKnownNoEffectDetailedErrorResponse(
    const ManagerCommand &command, const core::ErrorDTO &error,
    const std::string_view producer = kManagerProducer) {
  auto marked = error;
  marked.details["effect"] = "none";
  return ApplyDetailedErrorResponse(command, marked, producer);
}

CanonicalValue ApplyKnownNoEffectErrorResponse(
    const ManagerCommand &command, const std::string_view code,
    const std::string_view message) {
  return ApplyKnownNoEffectDetailedErrorResponse(
      command, core::ErrorDTO{std::string(code), std::string(message), {}});
}

CanonicalValue ApplyUnavailableResponse(const ManagerCommand &command) {
  return ApplyKnownNoEffectErrorResponse(
      command, kKernelOwnerUnavailableReasonCode,
      "operational Apply requires one converged managed Kernel execution "
      "host");
}

template <typename Record, typename Identity>
CanonicalValue DeploymentRecordDiff(const std::vector<Record> &current,
                                    const std::vector<Record> &candidate,
                                    Identity identity) {
  std::map<std::string, const Record *> current_by_id;
  std::map<std::string, const Record *> candidate_by_id;
  for (const auto &record : current) {
    current_by_id.emplace(std::string(identity(record)), &record);
  }
  for (const auto &record : candidate) {
    candidate_by_id.emplace(std::string(identity(record)), &record);
  }
  CanonicalValue::Array added;
  CanonicalValue::Array removed;
  CanonicalValue::Array changed;
  for (const auto &[id, record] : candidate_by_id) {
    const auto present = current_by_id.find(id);
    if (present == current_by_id.end()) {
      added.emplace_back(id);
    } else if (*present->second != *record) {
      changed.emplace_back(id);
    }
  }
  for (const auto &[id, record] : current_by_id) {
    static_cast<void>(record);
    if (!candidate_by_id.contains(id)) {
      removed.emplace_back(id);
    }
  }
  return CanonicalValue(CanonicalValue::Object{
      {"added", CanonicalValue(std::move(added))},
      {"changed", CanonicalValue(std::move(changed))},
      {"removed", CanonicalValue(std::move(removed))},
  });
}

CanonicalValue DeploymentGraphDiff(const core::CellGraphDTO &current,
                                   const core::CellGraphDTO &candidate) {
  return CanonicalValue(CanonicalValue::Object{
      {"component_attachments",
       DeploymentRecordDiff(current.component_attachments,
                            candidate.component_attachments,
                            [](const core::ComponentAttachmentEdgeDTO &record) {
                              return record.component_attachment_id.value();
                            })},
      {"controllable_components",
       DeploymentRecordDiff(current.controllable_components,
                            candidate.controllable_components,
                            [](const core::ControllableComponentDTO &record) {
                              return record.controllable_component_id.value();
                            })},
      {"control_bindings",
       DeploymentRecordDiff(current.control_bindings,
                            candidate.control_bindings,
                            [](const core::ControlBindingDTO &record) {
                              return record.control_binding_id.value();
                            })},
      {"control_domains",
       DeploymentRecordDiff(current.control_domains, candidate.control_domains,
                            [](const core::ControlDomainDTO &record) {
                              return record.control_domain_id.value();
                            })},
      {"model_instances",
       DeploymentRecordDiff(current.model_instances, candidate.model_instances,
                            [](const core::ModelInstanceDTO &record) {
                              return record.model_instance_id.value();
                            })},
      {"runtime_units",
       DeploymentRecordDiff(current.runtime_units, candidate.runtime_units,
                            [](const core::RuntimeUnitDTO &record) {
                              return record.runtime_unit_id.value();
                            })},
  });
}

/// The one authoritative impact of applying `candidate` over `current`:
/// the per-component runtime decision, shared Scene/attachment consequences
/// and the prepared Program outcome, all derived from verified facts. Clients
/// present it and bind their confirmation to it; they never re-derive it.
CanonicalValue DeploymentApplyImpact(
    const deployment::RetainedBundle &current,
    const deployment::RetainedBundle &candidate,
    const std::filesystem::path &activation_root,
    const core::ContentDigest &prepared_activation_id,
    const deployment::SiteFacts &site_facts, CanonicalValue collision_rules,
    const std::function<CanonicalValue(const deployment::PreparedActivationInput &)>
        &mesh_depth_reports) {
  const auto delta =
      deployment::derive_apply_component_delta(current, candidate, site_facts);
  Require(!activation_root.empty(),
          "Deployment impact requires the trusted activation store");
  const auto prepared =
      deployment::FilesystemPreparedActivationRepository(activation_root)
          .get_verified(prepared_activation_id);
  Require(prepared != nullptr &&
              prepared->retained_bundle_id() == candidate.retained_bundle_id(),
          "Deployment impact names no stored prepared activation for the "
          "candidate");
  CanonicalValue::Array components;
  bool destructive = false;
  for (const auto &change : delta.components) {
    destructive = destructive ||
                  change.disposition ==
                      deployment::ApplyComponentDisposition::kRemove ||
                  change.disposition ==
                      deployment::ApplyComponentDisposition::kReplace;
    CanonicalValue::Array reasons;
    for (const auto &reason : change.replacement_reasons) {
      reasons.emplace_back(reason);
    }
    components.emplace_back(CanonicalValue::Object{
        {"controllable_component_id",
         CanonicalValue(change.controllable_component_id.value())},
        {"disposition",
         CanonicalValue(std::string(deployment::to_string(change.disposition)))},
        {"replacement_reasons", CanonicalValue(std::move(reasons))},
    });
  }
  CanonicalValue::Array attachments;
  for (const auto &component : delta.attachment_changed_components) {
    attachments.emplace_back(component.value());
  }
  // Children that stay in the cell, detached at their authored root pose.
  CanonicalValue::Array detached;
  for (const auto &component : deployment::detached_attachment_children(
           current.value().cell_graph, candidate.value().cell_graph)) {
    detached.emplace_back(component.value());
  }
  const auto &outcome = prepared->program_outcome();
  destructive = destructive || outcome.has_value();
  return CanonicalValue(CanonicalValue::Object{
      {"attachment_changed_components", CanonicalValue(std::move(attachments))},
      {"collision_rules", std::move(collision_rules)},
      {"component_delta_digest",
       CanonicalValue(deployment::DigestApplyComponentDelta(delta).value())},
      {"components", CanonicalValue(std::move(components))},
      {"destructive", CanonicalValue(destructive)},
      {"detached_components", CanonicalValue(std::move(detached))},
      {"mesh_depth_reports", mesh_depth_reports(*prepared)},
      {"program",
       CanonicalValue(CanonicalValue::Object{
           {"executable", CanonicalValue(prepared->program_binding_id().has_value())},
           {"non_executable",
            outcome.has_value()
                ? content_identity::parse_canonical_json(
                      deployment::EncodeProgramNonExecutableOutcome(*outcome))
                : CanonicalValue(nullptr)},
           {"program_revision",
            prepared->program_revision().has_value()
                ? CanonicalValue(prepared->program_revision()->value())
                : CanonicalValue(nullptr)},
       })},
      {"shared_scene_projection_changed",
       CanonicalValue(delta.shared_scene_projection_changed)},
  });
}

core::ContentDigest DeploymentApplyImpactDigest(const CanonicalValue &impact) {
  return core::ContentDigest(content_identity::sha256_digest(
      content_identity::canonical_json(impact)));
}

CanonicalValue
DeploymentCandidatePreviewResponse(const DeploymentCandidateReceipt &receipt,
                                   const core::CellGraphDTO &current_graph,
                                   const core::CellGraphDTO &candidate_graph,
                                   CanonicalValue impact) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"candidate_receipt", DeploymentCandidateReceiptValue(receipt)},
      {"converged", CanonicalValue(current_graph == candidate_graph)},
      {"diff", DeploymentGraphDiff(current_graph, candidate_graph)},
      {"impact", std::move(impact)},
      {"ok", CanonicalValue(true)},
  });
}

CanonicalValue
ApplyResponse(const ManagerCommand &command,
              const component_manager::ManagerNamedApplyResult &result) {
  Require(command.request_key.has_value(),
          "decoded Apply command lacks request identity");
  const auto succeeded =
      result.state ==
      component_manager::ManagerNamedApplyResultState::kSucceeded;
  Require(succeeded ==
              (result.terminal_outcome.has_value() &&
               result.terminal_outcome->succeeded()),
          "Manager Apply result has inconsistent terminal evidence");
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"apply_generation",
       Unsigned(result.apply_generation.value(), "Apply generation")},
      {"apply_id", Unsigned(result.apply_id.value(), "Apply number")},
      {"candidate_projection_revision",
       succeeded
           ? ProjectionRevision(
                 *result.terminal_outcome->candidate_projection_revision)
           : CanonicalValue(nullptr)},
      {"error", CanonicalValue(nullptr)},
      {"ok", CanonicalValue(true)},
      {"replay_status",
       CanonicalValue(result.request_replayed ? "replayed_exact"
                                              : "accepted_new")},
      {"request_key", RequestKeyValue(*command.request_key)},
      {"state",
       CanonicalValue(result.state ==
                              component_manager::ManagerNamedApplyResultState::
                                  kPending
                          ? std::string("pending")
                          : std::string(component_manager::ToString(
                                result.terminal_outcome->state)))},
  });
}

/// Compact immutable identity of the preparation accepted by one Apply.
/// The complete receipt remains in the Manager journal; observation does not
/// expand that private input into a second public status shape.
CanonicalValue ApplyPreparedActivationValue(
    const component_manager::ManagerApplyPreparedActivationDTO &activation) {
  return CanonicalValue(CanonicalValue::Object{
      {"captured_input_digest",
       CanonicalValue(activation.captured_input_digest.value())},
      {"deployment_revision",
       CanonicalValue(activation.deployment_revision.value())},
      // Null exactly for a prepared non-executable Program.
      {"program_binding_id",
       activation.program_binding_id.has_value()
           ? CanonicalValue(activation.program_binding_id->value())
           : CanonicalValue(nullptr)},
      {"prepared_activation_id",
       CanonicalValue(activation.prepared_activation_id.value())},
  });
}

/// One bounded lifecycle status for one durable Apply generation.
///
/// The status exposes only durable facts: the operation identity, the accepted
/// prepared-activation identity, the deepest durably reached milestone with its
/// exact evidence digest, and exactly one terminal outcome. `phase` and
/// `last_progress` are pure projections over immutable parent-linked records; no
/// mutable phase label, heartbeat or socket responsiveness is reported as
/// progress. A failure is reported once, with its first retained failure and
/// effect certainty, and is never repaired, retried or rolled back.
/// A journaled success whose admission claim release is still pending
/// (`success_settlement_pending`) is answered `pending` (OD-387): `succeeded`
/// means the claim is released and the cell usable.
CanonicalValue ApplyStatusResponse(
    const component_manager::PersistedManagerApplyStatus &status,
    const component_manager::FailedApplyAcknowledgementState failure_acknowledgement,
    const bool success_settlement_pending) {
  const auto &intent = status.intent.intent;
  const auto *terminal = status.terminal_outcome.has_value()
                             ? &status.terminal_outcome->terminal_outcome
                             : nullptr;
  const bool settling =
      terminal != nullptr && terminal->succeeded() && success_settlement_pending;
  if (settling)
    terminal = nullptr;
  // While the success settles, progress ignores the terminal record, as the
  // owner publication's ApplyPhase(..., settling) does.
  const auto progress = [&] {
    if (!settling)
      return component_manager::DeriveManagerApplyProgress(status);
    auto before_terminal = status;
    before_terminal.terminal_outcome.reset();
    return component_manager::DeriveManagerApplyProgress(before_terminal);
  }();
  const auto phase =
      CanonicalValue(std::string(component_manager::ToString(progress.phase)));
  const bool succeeded =
      terminal != nullptr && terminal->state ==
                                 component_manager::
                                     ManagerApplyTerminalOutcomeState::kSucceeded;
  auto failure = CanonicalValue(nullptr);
  if (terminal != nullptr && terminal->failure.has_value()) {
    const auto &retained = *terminal->failure;
    CanonicalValue::Object cause_details;
    for (const auto &[key, value] : retained.cause_details) {
      cause_details.emplace_back(key, CanonicalValue(value));
    }
    failure = CanonicalValue(CanonicalValue::Object{
        {"cause_code", CanonicalValue(retained.cause_code)},
        {"cause_details", CanonicalValue(std::move(cause_details))},
        {"code", CanonicalValue(retained.failure_code)},
        {"effect_boundary",
         CanonicalValue(std::string(
             component_manager::ToString(retained.effect_boundary)))},
        {"effect_disposition",
         CanonicalValue(std::string(
             component_manager::ToString(retained.effect_disposition)))},
        {"message", CanonicalValue(retained.failure_message)},
        {"phase", CanonicalValue(
                      std::string(component_manager::ToString(retained.phase)))},
        {"producer", CanonicalValue(retained.producer)},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"apply_generation",
       Unsigned(intent.apply_generation.value(), "Apply generation")},
      {"apply_id", Unsigned(intent.apply_id.value(), "Apply number")},
      {"candidate_projection_revision",
       succeeded ? ProjectionRevision(*terminal->candidate_projection_revision)
                 : CanonicalValue(nullptr)},
      {"error", CanonicalValue(nullptr)},
      {"failure", std::move(failure)},
      {"failure_acknowledgement",
       CanonicalValue(std::string(component_manager::ToString(failure_acknowledgement)))},
      {"last_progress",
       CanonicalValue(CanonicalValue::Object{
           {"phase", phase},
           {"record_digest", CanonicalValue(progress.record_digest.value())},
       })},
      {"ok", CanonicalValue(true)},
      {"phase", phase},
      {"prepared_activation",
       ApplyPreparedActivationValue(intent.prepared_activation)},
      {"scene_initialization",
       CanonicalValue(std::string(
           component_manager::ToString(intent.scene_initialization)))},
      {"request_key", RequestKeyValue(intent.request_context.request_key)},
      {"state", CanonicalValue(terminal == nullptr
                                   ? std::string("pending")
                                   : std::string(component_manager::ToString(
                                         terminal->state)))},
  });
}

CanonicalValue
SuccessResponse(const std::string_view operation,
                const std::optional<std::uint64_t> manager_gen,
                const std::optional<std::uint64_t> scene_gen,
                const std::optional<std::uint64_t> scene_runtime_gen) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"manager_source_generation",
       manager_gen.has_value()
           ? CanonicalValue(static_cast<double>(*manager_gen))
           : CanonicalValue(nullptr)},
      {"ok", CanonicalValue(true)},
      {"operation", CanonicalValue(std::string(operation))},
      {"scene_source_generation",
       scene_gen.has_value() ? CanonicalValue(static_cast<double>(*scene_gen))
                             : CanonicalValue(nullptr)},
      {"scene_runtime_source_generation",
       scene_runtime_gen.has_value()
           ? CanonicalValue(static_cast<double>(*scene_runtime_gen))
           : CanonicalValue(nullptr)},
  });
}

/// A run-start read's reply (S1.10, O21): `{api_version, ok, read, value}`;
/// on the engine link the answer is `{read, value}`.
CanonicalValue RunStartReadResponse(const std::string_view read,
                                    CanonicalValue value) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"ok", CanonicalValue(true)},
      {"read", CanonicalValue(std::string(read))},
      {"value", std::move(value)},
  });
}

/// One command client's request, read without waiting: the lane polled the
/// client readable (S1.8, F2). nullopt when it closed, sent nothing whole or
/// sent more than a command's bound (the client loses its reply, as one that
/// closed).
std::optional<std::string> ReceiveCommand(const int client) {
  std::array<char, kMaximumCommandBytes + 1U> bytes{};
  ssize_t count = -1;
  do {
    count = ::recv(client, bytes.data(), bytes.size(), MSG_TRUNC | MSG_DONTWAIT);
  } while (count < 0 && errno == EINTR);
  if (count <= 0 || static_cast<std::size_t>(count) > kMaximumCommandBytes) {
    return std::nullopt;
  }
  return std::string(bytes.data(), static_cast<std::size_t>(count));
}

void TrySendResponse(const int client,
                     const CanonicalValue &response) noexcept {
  try {
    auto bytes = content_identity::canonical_json(response);
    if (bytes.empty()) {
      return;
    }
    if (bytes.size() >
        private_stream::AtomicResponseCapacity(client, kMaximumResponseBytes)) {
      bytes = content_identity::canonical_json(ErrorResponse(
          "manager_command_response_oversized",
          "Manager response exceeds the bounded private transport"));
    }
    // Never waits (S1.8, F2): one reply to a client that sent one request
    // fits its socket by AtomicResponseCapacity, so a full socket is a client
    // that is not reading.
    ssize_t count = -1;
    do {
      count = ::send(client, bytes.data(), bytes.size(),
                     MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (count < 0 && errno == EINTR);
    // The command effect is authoritative once completed. A disappearing or
    // slow client loses only its response and must reconcile the unknown
    // outcome; it must not terminate the sole Manager owner.
    static_cast<void>(count);
  } catch (...) {
    // Response construction/delivery is deliberately isolated from owner
    // availability. All responses are bounded canonical objects assembled by
    // this process, but even an allocation failure cannot be reported safely
    // through a client that may already be gone.
  }
}

/// A one-shot reply larger than one packet (S1.10, E5): its continuation
/// packets not yet sent, sent by the command lane as the client takes them
/// (POLLOUT), never waiting.
struct PendingReply final {
  FileDescriptor client;
  std::vector<std::string> packets;
  std::size_t next{};
};

/// Sends the packets the client's socket takes now; true when all are sent
/// or the client is gone (the reply is then dropped, as one to a client that
/// closed), false when some wait for room.
bool SendPendingPackets(PendingReply &reply) noexcept {
  while (reply.next < reply.packets.size()) {
    const auto &packet = reply.packets[reply.next];
    ssize_t count = -1;
    do {
      count = ::send(reply.client.get(), packet.data(), packet.size(),
                     MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (count < 0 && errno == EINTR);
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    if (count != static_cast<ssize_t>(packet.size())) return true;
    ++reply.next;
  }
  return true;
}

/// One one-shot reply (S1.10): one packet when it fits the client's socket,
/// as before; else continuation packets up to kMaximumManagerMessageBytes
/// (a run-start read's applied Program), the packets the socket does not take
/// now left in `pending` for the lane. Never waits.
void SendOneShotResponse(FileDescriptor client, const CanonicalValue &response,
                         std::vector<PendingReply> &pending) noexcept {
  try {
    auto bytes = content_identity::canonical_json(response);
    if (bytes.size() > gateway::kMaximumManagerMessageBytes)
      bytes = content_identity::canonical_json(ErrorResponse(
          "manager_command_response_oversized",
          "Manager response exceeds the bounded private transport"));
    const auto capacity =
        private_stream::AtomicResponseCapacity(client.get(), kMaximumResponseBytes);
    if (capacity == 0U) return;
    if (bytes.size() <= capacity) {
      TrySendResponse(client.get(), response);
      return;
    }
    PendingReply reply{std::move(client), {}, 0U};
    static_cast<void>(private_stream::ForEachPacket(
        bytes, private_stream::PacketSize(capacity),
        [&](const std::string_view packet) {
          reply.packets.emplace_back(packet);
          return true;
        }));
    if (!SendPendingPackets(reply)) pending.push_back(std::move(reply));
  } catch (...) {
    // As TrySendResponse: a client that may be gone loses only its reply.
  }
}

/// Where one command's reply goes (S1.8): the one-shot client that sent it,
/// or the engine's request on L2, whose answer is the reply without
/// `api_version`, `ok` and `command` (contract §1): `ok:true` is the result's
/// value, `ok:false` its typed refusal. Command lane only; never waits.
class CommandReply final {
public:
  CommandReply(FileDescriptor client,
               std::vector<PendingReply> &pending) noexcept
      : client_(std::move(client)), pending_(&pending) {}
  CommandReply(engine_link::EngineLinkReceiver &link,
               const std::uint64_t request_id) noexcept
      : link_(&link), request_id_(request_id) {}

  /// The engine request this reply answers; nullopt for a one-shot client.
  [[nodiscard]] std::optional<std::uint64_t> engine_request_id() const noexcept {
    return link_ != nullptr ? std::optional(request_id_) : std::nullopt;
  }

  /// A one-shot client's connection, for the shutdown hand-over; the
  /// engine link never sends `shutdown_runtime` (RouteEngineRequest).
  [[nodiscard]] FileDescriptor TakeClient() noexcept { return std::move(client_); }

  void Send(const CanonicalValue &response) noexcept {
    if (link_ == nullptr) {
      SendOneShotResponse(std::move(client_), response, *pending_);
      return;
    }
    try {
      const auto *ok = response.find_object_member("ok");
      if (ok != nullptr && ok->is_bool() && ok->as_bool()) {
        CanonicalValue::Object value;
        for (const auto &[name, member] : response.as_object())
          if (name != "api_version" && name != "ok" && name != "command")
            value.emplace_back(name, member);
        static_cast<void>(link_->SendResult(request_id_, std::move(value)));
        return;
      }
      static_cast<void>(link_->SendRefusal(request_id_, RefusalOf(response)));
    } catch (...) {
      // Allocation only: the engine records the request as unanswered when
      // the link closes; nothing else can be reported on it.
    }
  }

private:
  /// The reply's `error` member as the link's typed refusal.
  static engine_link::LinkError RefusalOf(const CanonicalValue &response) {
    engine_link::LinkError refusal{"manager_command_rejected",
                                   "The Manager refused this request.", {},
                                   std::string(kManagerProducer)};
    const auto *error = response.find_object_member("error");
    if (error == nullptr || !error->is_object()) return refusal;
    const auto text = [&](const std::string_view name) -> const std::string * {
      const auto *member = error->find_object_member(name);
      return member != nullptr && member->is_string() ? &member->as_string()
                                                      : nullptr;
    };
    if (const auto *code = text("code")) refusal.code = *code;
    if (const auto *message = text("message")) refusal.message = *message;
    if (const auto *producer = text("producer")) refusal.producer = *producer;
    if (const auto *details = error->find_object_member("details");
        details != nullptr && details->is_object())
      refusal.details = details->as_object();
    // A scene commit's refusal tells a proven no-effect refusal from an
    // unknown outcome by its projection status (Headless handed the runner
    // the whole reply, production_ports.py `_scene_result`): carried in the
    // refusal's details, the link's one place for it.
    if (const auto *status = response.find_object_member("projection_status");
        status != nullptr && status->is_string())
      refusal.details.emplace_back("projection_status", *status);
    return refusal;
  }

  FileDescriptor client_;
  std::vector<PendingReply> *pending_{};
  engine_link::EngineLinkReceiver *link_{};
  std::uint64_t request_id_{};
};

std::optional<component_manager::ManagerBootstrapRuntimePlanDTO>
BuildBootstrapRuntimePlan(
    const deployment::CanonicalEmptyRetainedBundleAdmission &admission,
    const deployment::IVerifiedRetainedProductArtifactSource &artifacts) {
  auto rows = component_manager::BuildVerifiedRuntimeConvergencePlan(
      admission.retained_bundle(), artifacts, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::
                       kLaunchEnvironmentContract)});
  if (rows.empty()) {
    return std::nullopt;
  }
  return component_manager::ManagerBootstrapRuntimePlanDTO{
      admission.retained_bundle_id(), admission.graph_revision(),
      admission.admission_digest(), std::move(rows)};
}

/// One sealed, generation-scoped view of the immutable retained package.
/// Filesystem bytes are verified on the first exact lookup; live loops reuse
/// only the resulting typed values. Replacing the view requires replacing the
/// owning Manager generation.
class ManagerVerifiedPackageView final
    : public deployment::IVerifiedRetainedBundleSource,
      public deployment::IVerifiedRetainedProductArtifactSource {
public:
  explicit ManagerVerifiedPackageView(
      std::filesystem::path package_root,
      std::optional<std::filesystem::path> activation_root =
          std::nullopt)
      : package_root_(package_root), activation_root_(activation_root),
        bundles_(package_root, activation_root),
        artifacts_(package_root, activation_root) {}

  [[nodiscard]] std::vector<core::AddObjectRequestDTO> initial_scene(
      const component_manager::ManagerApplyPreparedActivationDTO &activation,
      const deployment::RetainedBundle &bundle) const {
    const auto receipt = PreparedReceipt(activation);
    const auto required = [&](std::string_view key) {
      const auto *field = receipt.find_object_member(key);
      if (field == nullptr || !field->is_string() ||
          field->as_string().empty()) {
        throw std::invalid_argument(
            "Apply initial Scene has no exact prepared " + std::string(key));
      }
      return field->as_string();
    };
    const auto *outcome = receipt.find_object_member("program_outcome");
    const auto *bound_id =
        outcome == nullptr ? nullptr
                           : outcome->find_object_member("program_binding_id");
    const bool outcome_matches =
        activation.program_binding_id.has_value()
            ? bound_id != nullptr && bound_id->is_string() &&
                  bound_id->as_string() == activation.program_binding_id->value()
            : outcome != nullptr && bound_id == nullptr;
    if (required("prepared_activation_id") !=
            activation.prepared_activation_id.value() ||
        !outcome_matches ||
        required("retained_bundle_id") != bundle.retained_bundle_id().value() ||
        required("graph_revision") !=
            bundle.value().cell_graph.graph_revision.value() ||
        required("deployment_revision") !=
            activation.deployment_revision.value()) {
      throw std::invalid_argument(
          "Apply initial Scene prepared identity differs from candidate");
    }
    const auto &maps = bundle.value().compiled_products.symbol_role_maps;
    if (outcome != nullptr && RequiredString(*outcome, "kind") == "no_program") {
      if (!activation_root_.has_value() ||
          !PreparedActivationIsStoredExactly(*activation_root_, activation)) {
        throw std::invalid_argument("Apply empty Scene requires exact no_program evidence");
      }
      // Empty initial intents still go through the normal Scene staging and
      // attachment disposition path; they are not a direct Scene mutation.
      return {};
    }
    const bool empty_non_executable_candidate =
        !activation.program_binding_id.has_value() && maps.empty() &&
        bundle.value().cell_graph.controllable_components.empty();
    if (maps.size() != 1U && !empty_non_executable_candidate) {
      throw std::invalid_argument(
          "Apply initial Scene requires one exact retained model map");
    }
    std::optional<deployment::VerifiedRetainedModelMap> model_map;
    if (!maps.empty()) {
      deployment::FilesystemVerifiedRetainedModelMapSource map_source(
          package_root_, activation_root_);
      model_map = map_source.get_verified(
          {bundle.retained_bundle_id(), maps.front().product_id});
      if (!model_map.has_value()) {
        throw std::invalid_argument(
            "Apply initial Scene retained model map is unavailable");
      }
    }
    const auto read_program = [&](const std::filesystem::path &root) {
      return deployment::FilesystemVerifiedProgramSource(root).get_verified(
          core::ProgramRevision(required("program_revision")), bundle);
    };
    auto program = activation_root_.has_value()
                       ? read_program(*activation_root_)
                       : nullptr;
    if (program == nullptr)
      program = read_program(package_root_);
    if (!activation.program_binding_id.has_value()) {
      // A non-executable Program is placed through the roles that still
      // resolve against this verified candidate: an object on a surviving
      // frame keeps its place, one on an unresolved frame is refused by name,
      // never dropped. Unverifiable evidence fails closed.
      if (program == nullptr || !activation_root_.has_value()) {
        throw std::invalid_argument(
            "Apply initial Scene Program or prepared evidence is not retained");
      }
      const auto prepared =
          deployment::FilesystemPreparedActivationRepository(*activation_root_)
              .get_verified(activation.prepared_activation_id);
      if (prepared == nullptr ||
          prepared->retained_bundle_id() != bundle.retained_bundle_id() ||
          prepared->program_revision() != program->value().program_revision) {
        throw std::invalid_argument(
            "Apply initial Scene prepared evidence differs from candidate");
      }
      const auto outcome =
          deployment::recompile_prepared_program_outcome(*prepared);
      if (!outcome.resolved_references.has_value()) {
        throw std::invalid_argument(
            "Apply initial Scene outcome is not non-executable");
      }
      return WithCapturedSceneMeshes(
          deployment::project_resolved_initial_scene(
              *program, *outcome.resolved_references,
              bundle.value().cell_graph.cell_id),
          receipt);
    }
    const auto &catalog_root = activation_root_.has_value() ? *activation_root_ : package_root_;
    const deployment::FilesystemVerifiedCatalogArtifactSource catalog(catalog_root);
    const auto read_binding = [&](const std::filesystem::path &root) {
      if (!model_map.has_value()) {
        throw std::invalid_argument("Apply initial Scene binding has no retained model map");
      }
      return deployment::FilesystemVerifiedProgramBindingSource(root)
          .get_verified(*activation.program_binding_id, bundle, *model_map, catalog);
    };
    auto binding = activation_root_.has_value()
                       ? read_binding(*activation_root_)
                       : nullptr;
    if (binding == nullptr)
      binding = read_binding(package_root_);
    if (program == nullptr || binding == nullptr) {
      throw std::invalid_argument(
          "Apply initial Scene Program or binding is not retained");
    }
    return WithCapturedSceneMeshes(
        deployment::project_bound_initial_scene(
            *program, *binding, bundle.value().cell_graph.cell_id),
        receipt);
  }

  /// Every initial-Scene mesh gets the content the applied receipt captured.
  [[nodiscard]] static std::vector<core::AddObjectRequestDTO>
  WithCapturedSceneMeshes(std::vector<core::AddObjectRequestDTO> objects,
                          const CanonicalValue &receipt) {
    const auto table = ReceiptSceneMeshes(receipt);
    for (auto &object : objects) {
      if (auto *mesh = std::get_if<core::MeshShapeDTO>(&object.shape)) {
        mesh->content_digest =
            CapturedSceneMeshDigest(table, mesh->resource_uri);
      }
    }
    return objects;
  }

  [[nodiscard]] std::shared_ptr<const deployment::RetainedBundle> get_verified(
      const core::RetainedBundleId &retained_bundle_id) const override {
    std::lock_guard lock(mutex_);
    const auto cached = bundles_by_id_.find(retained_bundle_id.value());
    if (cached != bundles_by_id_.end()) {
      return cached->second;
    }
    auto verified = bundles_.get_verified(retained_bundle_id);
    if (verified == nullptr) {
      return nullptr;
    }
    return bundles_by_id_
        .emplace(retained_bundle_id.value(), std::move(verified))
        .first->second;
  }

  [[nodiscard]] std::optional<deployment::VerifiedRetainedProductArtifact>
  get_verified(
      const deployment::RetainedProductArtifactQuery &query) const override {
    std::lock_guard lock(mutex_);
    const auto cached =
        std::find_if(product_artifacts_.begin(), product_artifacts_.end(),
                     [&](const auto &entry) { return entry.first == query; });
    if (cached != product_artifacts_.end()) {
      return cached->second;
    }
    auto verified = artifacts_.get_verified(query);
    if (!verified.has_value()) {
      return std::nullopt;
    }
    product_artifacts_.emplace_back(query, std::move(*verified));
    return product_artifacts_.back().second;
  }

  // Fixed pose of an attachment carrier frame in a source-local link of the
  // carrier's model instance, plus the carrier's source link name. Only
  // successful resolutions are cached.
  [[nodiscard]] core::Result<SceneRuntimeReferenceLinkResolution>
  CarrierInReferenceLink(const core::RetainedBundleId &retained_bundle_id,
                         const core::ComponentSceneFrameRefDTO &carrier,
                         const std::string &reference_link) const {
    using Reply = core::Result<SceneRuntimeReferenceLinkResolution>;
    const auto refused = [&](std::string code, std::string message) {
      return Reply::Err(core::ErrorDTO{
          std::move(code), std::move(message),
          {{"reference_link", reference_link},
           {"frame_role_id", carrier.frame_role_id.value()},
           {"model_instance_id", carrier.model_instance_id.value()}}});
    };
    const auto key = std::make_tuple(
        retained_bundle_id.value(), carrier.controllable_component_id.value(),
        carrier.model_instance_id.value(), carrier.frame_role_id.value(),
        reference_link);
    {
      std::lock_guard lock(mutex_);
      if (const auto cached = carrier_reference_poses_.find(key);
          cached != carrier_reference_poses_.end())
        return Reply::Ok(cached->second);
    }
    try {
      const auto bundle = get_verified(retained_bundle_id);
      if (bundle == nullptr)
        return refused("scene_runtime_pose_reference_unresolved",
                       "retained bundle is unavailable");
      const auto &maps = bundle->value().compiled_products.symbol_role_maps;
      if (maps.size() != 1U)
        return refused("scene_runtime_pose_reference_unresolved",
                       "retained bundle has no exact model map");
      const auto model_map =
          deployment::FilesystemVerifiedRetainedModelMapSource(package_root_,
                                                               activation_root_)
              .get_verified({retained_bundle_id, maps.front().product_id});
      if (!model_map.has_value())
        return refused("scene_runtime_pose_reference_unresolved",
                       "retained model map is unavailable");
      std::vector<const std::string *> carrier_links;
      for (const auto &path : model_map->frame_paths())
        if (const auto *frame =
                std::get_if<deployment::CompositionComponentModelFrame>(
                    &path.terminal_frame);
            frame != nullptr &&
            frame->controllable_component_id ==
                carrier.controllable_component_id &&
            frame->model_instance_id == carrier.model_instance_id &&
            frame->frame_role_id == carrier.frame_role_id)
          carrier_links.push_back(&frame->compiled_frame_name);
      std::vector<const std::string *> reference_links;
      std::vector<const std::string *> carrier_source_links;
      for (const auto &symbol : model_map->symbols())
        if (symbol.source.model_instance_id == carrier.model_instance_id &&
            symbol.source.kind == deployment::OccurrenceSymbolKind::kLink &&
            symbol.source.scope_name.empty()) {
          if (symbol.source.source_name == reference_link)
            reference_links.push_back(&symbol.compiled_name);
          if (carrier_links.size() == 1U &&
              symbol.compiled_name == *carrier_links.front())
            carrier_source_links.push_back(&symbol.source.source_name);
        }
      if (carrier_links.size() != 1U || reference_links.size() != 1U ||
          carrier_source_links.size() != 1U)
        return refused("scene_runtime_pose_reference_link_unknown",
                       "reference link or carrier frame is not one retained "
                       "model link");
      const auto &planning = bundle->value().compiled_products.planning_collision_model;
      const auto urdf = get_verified(deployment::RetainedProductArtifactQuery{
          retained_bundle_id, planning.product_id, planning.product_kind,
          core::ArtifactRoleId("urdf")});
      if (!urdf.has_value())
        return refused("scene_runtime_pose_reference_unresolved",
                       "retained planning URDF is unavailable");
      auto transform = SceneRuntimeFixedLinkTransform(
          deployment::parse_model_documents_for_projection(urdf->bytes(),
                                                           std::nullopt)
              .urdf,
          *reference_links.front(), *carrier_links.front());
      if (!transform.ok())
        return Reply::Err(transform.error());
      SceneRuntimeReferenceLinkResolution result{
          transform.value(), *carrier_source_links.front()};
      std::lock_guard lock(mutex_);
      if (carrier_reference_poses_.size() >= 16U)
        carrier_reference_poses_.clear();
      carrier_reference_poses_.emplace(key, result);
      return Reply::Ok(std::move(result));
    } catch (const std::exception &error) {
      return Reply::Err(SceneRuntimeFailureFromException(
          "scene_runtime_pose_reference_unresolved", error,
          {{"reference_link", reference_link},
           {"frame_role_id", carrier.frame_role_id.value()},
           {"model_instance_id", carrier.model_instance_id.value()}}));
    }
  }

  /// The cell collision rule changes of applying `candidate` over `current`
  /// (the impact's `collision_rules`), resolved against each bundle's model
  /// map. Two candidate rules that hold one pair are refused with
  /// admission's typed error (`collision_rules_overlap`).
  [[nodiscard]] core::Result<CanonicalValue> CellCollisionRuleChanges(
      const deployment::RetainedBundle &current,
      const deployment::RetainedBundle &candidate) const {
    using Reply = core::Result<CanonicalValue>;
    const auto facts = [&](const deployment::RetainedBundle &bundle) {
      const auto &maps = bundle.value().compiled_products.symbol_role_maps;
      if (maps.size() != 1U) return deployment::CellCollisionFacts{};
      const auto model_map =
          deployment::FilesystemVerifiedRetainedModelMapSource(package_root_, activation_root_)
              .get_verified({bundle.retained_bundle_id(), maps.front().product_id});
      Require(model_map.has_value(),
              "Deployment impact retained model map is unavailable");
      return deployment::cell_collision_facts(*model_map);
    };
    const auto candidate_rules = deployment::bundle_cell_collision_rules(candidate);
    const auto candidate_facts = facts(candidate);
    if (auto overlap = deployment::cell_collision_rules_overlap(candidate_rules, candidate_facts))
      return Reply::Err(std::move(*overlap));
    return Reply::Ok(deployment::cell_collision_rule_changes(
        deployment::bundle_cell_collision_rules(current), facts(current), candidate_rules,
        candidate_facts));
  }

  /// The impact's `mesh_depth_reports` (OD-363): each cell rule with a depth
  /// and each trip depth of `candidate` that selects a mesh that is not
  /// closed. The meshes are read as the engine reads them: the planning
  /// model's link collision meshes and the prepared Scene meshes, through the
  /// engine's own topology check. Only the selected meshes are read.
  [[nodiscard]] CanonicalValue CellMeshDepthReports(
      const deployment::RetainedBundle &candidate,
      const deployment::PreparedActivationInput &prepared) const {
    const auto rules = deployment::bundle_cell_collision_rules(candidate);
    const auto io_signals =
        deployment::ResolveRetainedIoSignalCatalog(candidate.value().cell_graph);
    Require(io_signals.ok(), "Deployment impact I/O signals are unresolved");
    deployment::CellCollisionFacts facts;
    std::optional<deployment::VerifiedRetainedPlanningModel> model;
    const auto &products = candidate.value().compiled_products;
    if (products.symbol_role_maps.size() == 1U) {
      const auto model_map =
          deployment::FilesystemVerifiedRetainedModelMapSource(package_root_, activation_root_)
              .get_verified({candidate.retained_bundle_id(),
                             products.symbol_role_maps.front().product_id});
      Require(model_map.has_value(), "Deployment impact retained model map is unavailable");
      facts = deployment::cell_collision_facts(*model_map);
      // The installed package wins; a previewed candidate is read from the
      // activation store (as for the model map).
      model = deployment::FilesystemVerifiedRetainedPlanningModelSource(package_root_,
                                                                        activation_root_)
                  .get_verified(deployment::RetainedPlanningModelQuery{
                      candidate.retained_bundle_id(),
                      products.planning_collision_model.product_id});
      Require(model.has_value(), "Deployment impact retained planning model is unavailable");
    }

    // Every mesh of the candidate, by link and by Scene object.
    struct Mesh {
      std::string uri;
      std::string_view bytes;
      std::array<double, 3> scale;
    };
    std::map<std::string, std::vector<Mesh>> link_meshes;
    std::map<std::string, std::vector<Mesh>> scene_meshes;
    if (model.has_value()) {
      const auto documents =
          deployment::parse_model_documents_for_projection(model->urdf_bytes(), std::nullopt);
      for (const auto &link : documents.urdf.links) {
        for (const auto &collision : link.collisions) {
          const auto *mesh = std::get_if<deployment::UrdfMeshGeometryIr>(&collision.geometry);
          if (mesh == nullptr) continue;
          const auto resource = std::find_if(
              model->resources().begin(), model->resources().end(),
              [&](const auto &candidate_resource) {
                return candidate_resource.logical_uri() == mesh->logical_uri;
              });
          if (resource == model->resources().end()) continue;
          link_meshes[link.name].push_back({mesh->logical_uri, resource->bytes(), mesh->scale});
        }
      }
    }
    const auto &closure = prepared.closure();
    // Every initial-Scene mesh object of the Program, read from its `scene`
    // rows (optional in the Program contract): its id and mesh path are all
    // the report needs, and its captured content.
    if (closure.program != nullptr) {
      const auto &root = closure.program->normalized_program_root();
      const auto *scene = root.is_object() ? root.find_object_member("scene") : nullptr;
      if (scene != nullptr && scene->is_array()) {
        for (const auto &row : scene->as_array()) {
          const auto *id = row.is_object() ? row.find_object_member("scene_resource_id") : nullptr;
          const auto *shape = row.is_object() ? row.find_object_member("shape") : nullptr;
          if (id == nullptr || !id->is_string() || shape == nullptr || !shape->is_object())
            continue;
          const auto *type = shape->find_object_member("type");
          const auto *uri = shape->find_object_member("mesh_resource_uri");
          if (type == nullptr || !type->is_string() || type->as_string() != "mesh" ||
              uri == nullptr || !uri->is_string())
            continue;
          std::array<double, 3> scale{1.0, 1.0, 1.0};
          if (const auto *values = shape->find_object_member("mesh_scale");
              values != nullptr && values->is_array() && values->as_array().size() == 3U) {
            for (std::size_t axis = 0; axis < 3U; ++axis) {
              const auto &value = values->as_array()[axis];
              if (value.is_number()) scale[axis] = value.as_number();
            }
          }
          const auto captured = std::find_if(
              prepared.scene_meshes().begin(), prepared.scene_meshes().end(),
              [&](const auto &mesh) { return mesh.resource_uri == uri->as_string(); });
          if (captured == prepared.scene_meshes().end()) continue;
          const auto artifact = std::find_if(
              closure.raw_artifacts.begin(), closure.raw_artifacts.end(),
              [&](const auto &raw) { return raw.content_digest == captured->content_digest; });
          if (artifact == closure.raw_artifacts.end()) continue;
          scene_meshes[id->as_string()].push_back({uri->as_string(), artifact->bytes, scale});
        }
      }
    }

    // First the meshes the depths select (every mesh counted as open), then
    // only those are read.
    deployment::CellOpenMeshes selected;
    for (const auto &entry : link_meshes) selected.links[entry.first] = {};
    for (const auto &entry : scene_meshes) selected.scene_objects[entry.first] = {};
    const auto selected_rows =
        deployment::cell_mesh_depth_reports(rules, io_signals.value(), facts, selected);
    const auto open_uri = [](const std::vector<Mesh> &meshes) -> std::optional<std::string> {
      for (const auto &mesh : meshes) {
        const auto dot = mesh.uri.find_last_of('.');
        std::string hint = dot == std::string::npos ? std::string{} : mesh.uri.substr(dot + 1U);
        std::transform(hint.begin(), hint.end(), hint.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto topology = collision::read_mesh_topology(mesh.bytes, hint, mesh.scale);
        // A mesh assimp cannot read fails at Apply; it is not reported here.
        if (topology.has_value() && !topology->closed) return mesh.uri;
      }
      return std::nullopt;
    };
    deployment::CellOpenMeshes open;
    std::set<std::string> read_links;
    std::set<std::string> read_scene_objects;
    for (const auto &row : selected_rows.as_array()) {
      const auto &member = *row.find_object_member("member");
      if (member.find_object_member("kind")->as_string() == "link") {
        const auto &link = member.find_object_member("link")->as_string();
        if (!read_links.insert(link).second) continue;
        if (auto uri = open_uri(link_meshes.at(link))) open.links[link] = std::move(*uri);
      } else {
        const auto &id = member.find_object_member("scene_resource_id")->as_string();
        if (!read_scene_objects.insert(id).second) continue;
        if (auto uri = open_uri(scene_meshes.at(id))) open.scene_objects[id] = std::move(*uri);
      }
    }
    return deployment::cell_mesh_depth_reports(rules, io_signals.value(), facts, open);
  }

private:
  std::filesystem::path package_root_;
  std::optional<std::filesystem::path> activation_root_;
  deployment::FilesystemVerifiedRetainedBundleSource bundles_;
  deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts_;
  mutable std::mutex mutex_;
  mutable std::map<std::string,
                   std::shared_ptr<const deployment::RetainedBundle>>
      bundles_by_id_;
  mutable std::vector<std::pair<deployment::RetainedProductArtifactQuery,
                                deployment::VerifiedRetainedProductArtifact>>
      product_artifacts_;
  mutable std::map<std::tuple<std::string, std::string, std::string,
                              std::string, std::string>,
                   SceneRuntimeReferenceLinkResolution>
      carrier_reference_poses_;
};

[[nodiscard]] bool HasConvergedKernelApplyOwner(
    const component_manager::ManagerActiveRuntimeConvergenceResult &runtime) {
  if (runtime.state !=
      component_manager::ManagerActiveRuntimeConvergenceState::kConverged) {
    return false;
  }
  std::size_t execution_hosts = 0U;
  for (const auto &row : runtime.plan.runtime_units) {
    if (row.process_adapter_contract_id ==
        deployment::execution_runtime_contract::
            kProcessAdapterContractId) {
      ++execution_hosts;
    }
  }
  return execution_hosts == 1U;
}

class DaemonPlannedMaintenanceGate final
    : public component_manager::IPlannedMaintenanceGate {
public:
  using StateReader =
      std::function<component_manager::ManagementIdleState()>;
  using AdmissionCloser =
      std::function<component_manager::AdmissionCloseState(bool)>;

  DaemonPlannedMaintenanceGate(StateReader state_reader,
                               AdmissionCloser admission_closer)
      : state_reader_(std::move(state_reader)),
        admission_closer_(std::move(admission_closer)) {}

  [[nodiscard]] component_manager::ManagementIdleState
  ReadIdleState() const override {
    return state_reader_();
  }

  [[nodiscard]] component_manager::AdmissionCloseState
  CloseAdmissionAndProveClosed(const bool continue_posted) override {
    return admission_closer_(continue_posted);
  }

private:
  StateReader state_reader_;
  AdmissionCloser admission_closer_;
};

// Only the daemon's named coordinator owns this adapter. Its entries
// are called inside the original captured named operation; a replacement
// coordinator has no such capture and can only read retained Scene evidence.
class OriginalManagerSceneMaintenanceAdapter final
    : public core::IManagerSceneProjectionMaintenancePort {
public:
  OriginalManagerSceneMaintenanceAdapter(
      scene::LogicalSceneOwner &owner,
      const core::IManagerKernelApplyFencePort &original_parent_fence)
      : owner_(owner), original_parent_fence_(original_parent_fence) {}

  core::ProjectionRevisionDTO CurrentProjectionRevision() const override {
    return owner_.CurrentProjectionRevision();
  }
  core::ProjectionMaintenanceInitializationStatusDTO
  BeginMaintenanceInitialization(
      const core::ProjectionMaintenanceInitializationRequestDTO &request) override {
    return owner_.BeginMaintenanceInitialization(request);
  }
  core::ProjectionMaintenanceInitializationStatusDTO InstallInitialScene(
      const core::ProjectionMaintenanceInitializationRequestDTO &request) override {
    return owner_.InstallInitialScene(request);
  }
  core::ProjectionMaintenanceInitializationStatusDTO
  CompleteMaintenanceInitialization(
      const core::ProjectionMaintenanceCompletionDTO &completion) override {
    return owner_.CompleteMaintenanceInitialization(completion);
  }
  std::optional<core::ProjectionMaintenanceInitializationStatusDTO>
  ReadMaintenanceInitialization(
      const core::ProjectionMaintenanceInitializationQueryDTO &query) const override {
    return owner_.ReadMaintenanceInitialization(query);
  }
  std::vector<core::ProjectionHealthDTO> StageOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ApplyFenceAcquireAttemptQueryDTO &attempt) override {
    return owner_.StageOriginalManagerConfigurationAdoption(request, original_parent_fence_, attempt);
  }
  std::vector<core::ProjectionHealthDTO> ReadOriginalManagerConfigurationAdoptionProjectionHealth(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ApplyFenceAcquireAttemptQueryDTO &attempt) override {
    return owner_.ReadOriginalManagerConfigurationAdoptionProjectionHealth(request, original_parent_fence_, attempt);
  }
  core::ProjectionMaintenanceInitializationStatusDTO BeginOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request) override {
    return owner_.BeginOriginalManagerConfigurationAdoption(request, original_parent_fence_);
  }
  core::ProjectionMaintenanceInitializationStatusDTO CompleteOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ActiveBundlePublicationReceiptDTO &publication) override {
    return owner_.CompleteOriginalManagerConfigurationAdoption(request, publication, original_parent_fence_);
  }
  void EndOriginalManagerConfigurationAdoption(
      const core::ApplyId &apply_id, const core::ApplyGeneration apply_generation,
      const std::optional<core::ActiveBundlePublicationReceiptDTO> &publication) override {
    owner_.EndOriginalManagerConfigurationAdoption(apply_id, apply_generation, publication);
  }
  core::ProjectionAggregateHealthDTO ActiveProjectionHealth() const override {
    return owner_.ActiveProjectionHealth();
  }

private:
  scene::LogicalSceneOwner &owner_;
  const core::IManagerKernelApplyFencePort &original_parent_fence_;
};

/// AppliedProgramProjection instances for readers that may run at once (the
/// run relay's workers, S1.10): a reader takes one, reads with it alone and
/// gives it back, so no lock is held across its reads (core rule: a leaf
/// lock for memory work only); one more is made when every one is in use.
class AppliedProjectionPool final {
public:
  class Lease final {
  public:
    Lease(AppliedProjectionPool &pool,
          std::unique_ptr<AppliedProgramProjection> projection) noexcept
        : pool_(&pool), projection_(std::move(projection)) {}
    ~Lease() {
      if (projection_ != nullptr) pool_->Give(std::move(projection_));
    }
    Lease(const Lease &) = delete;
    Lease &operator=(const Lease &) = delete;
    [[nodiscard]] AppliedProgramProjection &operator*() const noexcept {
      return *projection_;
    }
    [[nodiscard]] AppliedProgramProjection *operator->() const noexcept {
      return projection_.get();
    }

  private:
    AppliedProjectionPool *pool_;
    std::unique_ptr<AppliedProgramProjection> projection_;
  };

  explicit AppliedProjectionPool(AppliedProgramProjectionConfig config)
      : config_(std::move(config)) {}

  [[nodiscard]] Lease Take() {
    std::unique_ptr<AppliedProgramProjection> projection;
    {
      const std::lock_guard lock(mutex_);
      if (!free_.empty()) {
        projection = std::move(free_.back());
        free_.pop_back();
      }
    }
    if (projection == nullptr)
      projection = std::make_unique<AppliedProgramProjection>(config_);
    return Lease(*this, std::move(projection));
  }

private:
  void Give(std::unique_ptr<AppliedProgramProjection> projection) noexcept {
    try {
      const std::lock_guard lock(mutex_);
      free_.push_back(std::move(projection));
    } catch (...) {
      // Memory only: the instance is dropped and made again when needed.
    }
  }

  AppliedProgramProjectionConfig config_;
  std::mutex mutex_;
  std::vector<std::unique_ptr<AppliedProgramProjection>> free_;
};

class ManagerDaemon final {
public:
  explicit ManagerDaemon(DaemonConfig config)
      : config_(ValidateConfig(std::move(config))),
        site_settings_document_(LoadSiteSettingsDocument(config_.site_settings_path)),
        site_facts_(component_manager::SiteFactsOfDocument(site_settings_document_)),
        started_at_(std::chrono::steady_clock::now()),
        package_generation_(config_.install_root,
                            deployment::runtime_contract_declaration_registry()
                                .package_manifest_set()),
        daemon_lock_(config_.manager_run_root),
        application_start_id_(MintApplicationStartId()),
        application_start_text_(ApplicationStartText(application_start_id_)),
        admission_(deployment::FilesystemCanonicalEmptyRetainedBundleSource(
                       package_generation_.descriptor_bound_root(),
                       config_.canonical_empty_admission_filename)
                       .load_verified()),
        verified_package_(
            package_generation_.descriptor_bound_root(),
            config_.activation_root.empty()
                ? std::nullopt
                : std::optional(config_.activation_root)),
        execution_host_adapter_(
            application_start_id_, InstalledTargetRoot(), package_generation_.descriptor_bound_root(),
            config_.manager_run_root,
            config_.execution_state_root, config_.execution_run_root,
            verified_package_, verified_package_, "linux",
            std::vector<std::string>{
                std::string(
                    deployment::ros2_control_execution_runtime_contract::
                        kLaunchEnvironmentContract)},
            config_.activation_root,
            site_settings_document_,
            // The Manager's current publication head, read by fence requests
            // after construction.
            [this] {
              const auto &store = stores_.active_bundle_publication_store();
              auto head = store.ReadActiveBundlePublication(
                  store.VerifyIntegrity().current_generation);
              if (!head.ok())
                throw core::TypedError(head.error(), "component_manager");
              return std::move(head.value());
            }),
        stores_(config_.manager_state_root, admission_, &record_writer_),
        scene_owner_(admission_, stores_.active_bundle_publication_store(),
                     verified_package_, execution_host_adapter_,
                     execution_host_adapter_),
        original_manager_scene_maintenance_(scene_owner_, execution_host_adapter_),
        scene_runtime_pose_projector_(
            scene_owner_, admission_.cell_id(),
            [this] { return MintRequestKey(); },
            [this](const core::RetainedBundleId &retained_bundle_id,
                   const core::ComponentSceneFrameRefDTO &carrier,
                   const std::string &reference_link) {
              return verified_package_.CarrierInReferenceLink(
                  retained_bundle_id, carrier, reference_link);
            },
            [this](const SceneRuntimeCarriedObjectLoss &loss) {
              return RequestCarrierStop(loss);
            },
            [this](const SceneRuntimeCarriedObjectLoss &loss) {
              return PublishCarriedObjectLostLevel(
                  loss.controllable_component_id, loss.command_target_id, loss);
            }),
        plan_source_(stores_.active_bundle_publication_store(),
                     stores_.apply_journal(),
                     BuildBootstrapRuntimePlan(admission_, verified_package_)),
        active_runtime_(
            plan_source_, execution_host_adapter_, execution_host_adapter_,
            [this] { return ElapsedNs(); },
            [this] { RequireCurrentPackageGeneration(); }),
        planned_maintenance_gate_(
            [this] { return ReadPlannedMaintenanceState(); },
            [this](const bool continue_posted) {
              return ClosePlannedMaintenanceAdmission(continue_posted);
            }),
        planned_maintenance_(plan_source_, planned_maintenance_gate_),
        named_apply_(
            stores_.apply_journal(), plan_source_, verified_package_,
            verified_package_, stores_.active_bundle_publication_store(),
            original_manager_scene_maintenance_, &scene_owner_, execution_host_adapter_,
            execution_host_adapter_, execution_host_adapter_,
            execution_host_adapter_, execution_host_adapter_,
            planned_maintenance_, "linux",
            {std::string(deployment::ros2_control_execution_runtime_contract::
                             kLaunchEnvironmentContract)},
            [this] { return ElapsedNs(); },
            // The Manager's Apply number, from 1 per start (contract 1.16.1).
            [this] {
              return core::ApplyId(
                  next_apply_number_.fetch_add(1U, std::memory_order_relaxed) + 1U);
            },
            [this](const auto &activation, const auto &bundle) {
              return verified_package_.initial_scene(activation, bundle);
            },
            [this] { RequireCurrentPackageGeneration(); },
            [this](const component_manager::ManagerApplyIntentDTO &) {
              TryPublishApplyTransition();
            },
            [this](const auto &intent, const auto attempt) {
              return PrepareSuccessfulApplySettlement(intent, attempt);
            },
            site_facts_),
        scene_runtime_owner_([] { return HostMonotonicNs(); },
                             [] { return RandomToken("scene-init-"); }),
        status_board_(status_signal_),
        status_stream_(status_board_, application_start_text_),
        application_processes_(
            ParseApplicationProcessList(ReadStartupDocument(
                config_.application_processes_path, "application processes")),
            application_start_id_,
            component_manager::CoreDumpLimitBytesOfDocument(site_settings_document_)) {
    // The constructor posts store records (bootstrap); a failure drains them
    // before the stores close, as the destructor does.
    // OD-187 (1): a second stop request during the stop sequence also ends
    // the execution host the adapter is waiting on.
    execution_host_adapter_.SetShutdownForce(&StopForceRequested);
    g_abandon_signal_fd.store(execution_host_adapter_.AbandonSignalFd(),
                              std::memory_order_release);
    // A stop signal that came before the fd was published.
    if (g_stop_requested != 0) execution_host_adapter_.AbandonExchanges();
    try {
      // Checked as soon as the stores it reads are open, before any process
      // is started (OD-242).
      RefuseAPreviousRun();
      // S1.10b (OD-416 D4): History is served before Headless starts, so
      // its first records and reads find it.
      StartHistory();
      // S3: the Manager is the one supervisor of the application. Its listed
      // processes start now, from the main thread, with `A`, in list order
      // and with no readiness wait (build spec 3.3; contract 1.1).
      application_processes_.StartImmediate();
      RequireCurrentPackageGeneration();
      EnsureBootstrap();
      RequireCurrentPackageGeneration();
      // Every application start begins with an empty cell (B1, OD-122 (8)):
      // the stores are fresh, so the current plan is the canonical-empty
      // bootstrap. This launches its execution host, once, on the main
      // thread, which lives as long as the Manager (build spec 3.2, 3.4).
      // Nothing from a previous run is recreated or resumed.
      static_cast<void>(LaunchEmptyRuntimeAndPublish());
    } catch (...) {
      g_abandon_signal_fd.store(-1, std::memory_order_release);
      CloseHistory();
      DrainAndCloseStores();
      throw;
    }
  }

  /// Runs after Run has returned or thrown: every lane is joined, so nothing
  /// posts any more.
  ~ManagerDaemon() {
    g_abandon_signal_fd.store(-1, std::memory_order_release);
    CloseHistory();
    DrainAndCloseStores();
  }

  /// OD-298 (a): the main thread only ticks and supervises. It keeps the
  /// status tick, the signals, the outstanding-exchange information and the
  /// supervision of the application's processes, and runs the stop
  /// sequence. Commands and the periodic reconcile run on the command lane,
  /// in today's order. The main thread waits for its next tick, a stop
  /// request (the abandon signal the stop signal writes) or a hand-over from
  /// the command lane; it never waits on the execution host, the Program
  /// Runner or a client.
  int Run() {
    CommandSocket command_socket(config_.manager_run_root);
    // OD-216: the status stream's own socket and accepting thread. Declared
    // after the socket: on return the thread stops (ending every
    // subscription) before the socket closes.
    CommandSocket status_socket(config_.manager_run_root,
                                kManagerStatusSocketFileName);
    // The engine's link L2 (contract §1), served by the command lane.
    CommandSocket engine_socket(config_.manager_run_root,
                                engine_link::kManagerEngineSocketName);
    // S1.10 (OD-416, M1 and M2): Headless's run path to the Program engine.
    // Destroyed after EndApplication: the command lane, which reads the
    // status relay, has stopped, and the engine's exit ends every relayed
    // exchange.
    detail::ManagerRunStatusRelay run_status_relay(config_.manager_run_root,
                                                   kRunRelayConnectLimit);
    detail::ManagerRunRelay run_relay(
        config_.manager_run_root, kRunRelayConnectLimit,
        [this](const std::string_view request,
               const gateway::ProgramRunnerLink &engine) {
          return CheckRunStart(request, engine);
        },
        &engine_silence_);
    run_status_relay.Start();
    run_relay.Start();
    run_status_relay_ = &run_status_relay;
    command_socket_ = &command_socket;
    engine_socket_ = &engine_socket;
    struct ClearRunHandles final {
      detail::ManagerRunStatusRelay *&relay;
      CommandSocket *&command_sock;
      CommandSocket *&engine_sock;
      ~ClearRunHandles() {
        relay = nullptr;
        command_sock = nullptr;
        engine_sock = nullptr;
      }
    } const clear_run_handles{run_status_relay_, command_socket_, engine_socket_};
    const std::jthread status_acceptor(
        [this, socket = status_socket.get()](const std::stop_token stop) {
          status_stream_.Run(socket, stop);
        });
    main_wake_fd_ = FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!main_wake_fd_) FailErrno("create the Manager main-thread wake");
    scene_fact_wake_fd_ =
        FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!scene_fact_wake_fd_) FailErrno("create the Manager scene-fact wake");
    // Before the lanes, stopped after them (it reads run_status_relay_).
    const std::jthread readiness_worker(
        [this](const std::stop_token stop) { RunReadinessWorker(stop); });
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    auto next_status_tick = std::chrono::steady_clock::now();
    std::string_view ended_by = "stop_signal";
    try {
      StartNativeManagerLivenessLane();
      StartApplyProgressLane();
      StartCommandLane(command_socket, engine_socket);
      while (g_stop_requested == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_status_tick) {
          status_board_.AdvanceTick();
          PublishOutstandingExchanges();
          status_board_.NotifyIfChanged();
          if (SuperviseApplication()) {
            EndApplication();
            return kApplicationComponentExitStatus;
          }
          next_status_tick = now + kStatusTickPeriod;
        }
        {
          std::lock_guard lock(command_lane_mutex_);
          if (command_lane_failure_.has_value())
            Fail("Manager command lane failed: " + *command_lane_failure_);
          if (shutdown_client_.has_value()) {
            // shutdown_runtime (the first stop request): the stop sequence
            // runs here; its client is answered once it ended.
            ended_by = "shutdown_runtime";
            break;
          }
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                next_status_tick - std::chrono::steady_clock::now());
        std::array<pollfd, 2U> descriptors{
            {{main_wake_fd_.get(), POLLIN, 0}, {stop_fd, POLLIN, 0}}};
        const int ready = ::poll(
            descriptors.data(), descriptors.size(),
            static_cast<int>(std::max<std::int64_t>(1, remaining.count())));
        if (ready < 0 && errno != EINTR) FailErrno("wait on the Manager main thread");
        if (ready > 0 && (descriptors[0].revents & POLLIN) != 0) {
          std::uint64_t count = 0U;
          [[maybe_unused]] const auto io_result = ::read(main_wake_fd_.get(), &count, sizeof(count));
        }
      }
      RecordApplicationEnd(ended_by, std::nullopt);
    } catch (...) {
      // A Manager-internal failure (memory only; the stop sequence's last
      // step writes it).
      RecordApplicationEnd("manager_failure", std::nullopt);
      EndApplication();
      throw;
    }
    // SIGTERM or SIGINT, or shutdown_runtime: the orderly stop (build spec
    // 3.3 item 5).
    EndApplication();
    std::optional<FileDescriptor> shutdown_client;
    {
      std::lock_guard lock(command_lane_mutex_);
      shutdown_client = std::move(shutdown_client_);
      shutdown_client_.reset();
    }
    if (shutdown_client.has_value())
      TrySendResponse(shutdown_client->get(),
                      SuccessResponse("shutdown_runtime", std::nullopt,
                                      std::nullopt, std::nullopt));
    return StoppedExitStatus();
  }

  /// The command lane (OD-298 (a)): the scene element's one line (contract
  /// §1, §5.6) and the Manager's one-shot commands, one at a time, with the
  /// periodic reconcile when it is due. Rebuilt in S1.8 (OD-411 (6), F2,
  /// JR-37): the lane polls the listening sockets, the engine's link L2,
  /// every accepted one-shot client that has not sent its request yet and the
  /// scene-fact wake. A client waits for its turn without a time limit and
  /// holds up no other: only a client that sent its request is served, and
  /// its reply is sent without waiting. Each turn serves L2 first (every
  /// frame it sent, EngineLinkReceiver::Serve, bounded), then one one-shot
  /// request (the oldest client that sent one), then accepts. So an L2 frame
  /// waits behind at most the one one-shot command being executed, never
  /// behind a client's socket. Its remaining waits are inside a command (the
  /// host or Runner exchanges, the report's audit) and the reconcile period
  /// (a period, not a limit). It ends on the application stop (the
  /// adapter's abandon signal) or after handing a shutdown_runtime request
  /// to the main thread. A failure of a socket is handed to the main thread,
  /// which ends the application.
  void StartCommandLane(const CommandSocket &socket,
                        const CommandSocket &engine_socket) {
    Require(!command_lane_.joinable(), "Manager command lane is already running");
    command_lane_ = std::thread([this, &socket, &engine_socket] {
      RunCommandLane(socket, engine_socket);
    });
  }

  void StopCommandLane() noexcept {
    // The abandon signal is written: the lane's waits end and it returns.
    if (command_lane_.joinable()) command_lane_.join();
    // DX-4322: close the command/engine listening sockets and drop any pending
    // client replies immediately after the lane stops so clients (e.g.
    // Headless during application stop) fail fast instead of blocking forever
    // in ReceiveManagerReply() against an unserviced kernel listen backlog.
    if (command_socket_ != nullptr) command_socket_->Close();
    if (engine_socket_ != nullptr) engine_socket_->Close();
    pending_replies_.clear();
  }

  void RunCommandLane(const CommandSocket &socket,
                      const CommandSocket &engine_socket) noexcept {
    // Fixed slots of the poll set; the waiting clients follow them.
    enum : std::size_t {
      kListening,
      kStop,
      kEngineListening,
      kEngineConnection,
      kSceneFactWake,
      kFirstClient,
    };
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    auto next_reconciliation =
        std::chrono::steady_clock::now() + config_.reconciliation_period;
    // Accepted one-shot clients without their request yet, in accept order.
    std::vector<FileDescriptor> waiting;
    std::vector<pollfd> descriptors;
    try {
      for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_reconciliation) {
          TryPeriodicReconcile();
          PushSceneRevisionFact();
          next_reconciliation =
              std::chrono::steady_clock::now() + config_.reconciliation_period;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                next_reconciliation - std::chrono::steady_clock::now());
        descriptors.clear();
        descriptors.push_back({socket.get(), POLLIN, 0});
        descriptors.push_back({stop_fd, POLLIN, 0});
        descriptors.push_back({engine_socket.get(), POLLIN, 0});
        descriptors.push_back({engine_link_.connection(), POLLIN, 0});
        descriptors.push_back({scene_fact_wake_fd_.get(), POLLIN, 0});
        for (const auto &client : waiting)
          descriptors.push_back({client.get(), POLLIN, 0});
        // S1.10: replies whose continuation packets wait for their client.
        const std::size_t first_pending = descriptors.size();
        for (const auto &reply : pending_replies_)
          descriptors.push_back({reply.client.get(), POLLOUT, 0});
        const int ready = ::poll(
            descriptors.data(), static_cast<nfds_t>(descriptors.size()),
            static_cast<int>(std::max<std::int64_t>(1, remaining.count())));
        if (ready < 0) {
          if (errno == EINTR) continue;
          FailErrno("poll Manager command socket");
        }
        if ((descriptors[kStop].revents & POLLIN) != 0) return;  // Stopping.
        if (ready == 0) continue;  // The reconcile is due.
        if ((descriptors[kListening].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
          Fail("Manager command socket became unavailable");
        if ((descriptors[kEngineListening].revents &
             (POLLERR | POLLHUP | POLLNVAL)) != 0)
          Fail("Manager engine-link socket became unavailable");
        if ((descriptors[kSceneFactWake].revents & POLLIN) != 0) {
          std::uint64_t count = 0U;
          [[maybe_unused]] const auto io_result =
              ::read(scene_fact_wake_fd_.get(), &count, sizeof(count));
        }
        SendReadinessAnswers();
        // 0. The pending replies' packets their clients now take; a reply
        //    that is whole, or whose client is gone, leaves the set.
        {
          std::size_t kept = 0U;
          for (std::size_t index = 0U; index < pending_replies_.size(); ++index) {
            const short events = descriptors[first_pending + index].revents;
            const bool ended =
                (events & (POLLERR | POLLHUP | POLLNVAL)) != 0 ||
                ((events & POLLOUT) != 0 && SendPendingPackets(pending_replies_[index]));
            if (ended) continue;
            if (kept != index)
              pending_replies_[kept] = std::move(pending_replies_[index]);
            ++kept;
          }
          pending_replies_.erase(
              pending_replies_.begin() + static_cast<std::ptrdiff_t>(kept),
              pending_replies_.end());
        }
        // 1. L2: every frame the engine sent, in arrival order.
        engine_link_.Serve(engine_socket.get(),
                           descriptors[kEngineListening].revents,
                           descriptors[kEngineConnection].revents);
        PushSceneRevisionFact();
        // 2. One one-shot request: the oldest client that sent one. A client
        //    that closed without a request is dropped.
        std::optional<FileDescriptor> requesting;
        std::size_t kept = 0U;
        for (std::size_t index = 0U; index < waiting.size(); ++index) {
          const short events = descriptors[kFirstClient + index].revents;
          if ((events & POLLIN) != 0 && !requesting.has_value()) {
            requesting = std::move(waiting[index]);
            continue;
          }
          if ((events & POLLIN) == 0 &&
              (events & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            continue;  // Closed without a request.
          if (kept != index) waiting[kept] = std::move(waiting[index]);
          ++kept;
        }
        waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(kept),
                      waiting.end());
        if (requesting.has_value()) {
          if (HandleOneClient(std::move(*requesting)))
            return;  // shutdown_runtime went to the main thread.
          PushSceneRevisionFact();
        }
        // 3. New clients join the waiting set; none is read here.
        if ((descriptors[kListening].revents & POLLIN) != 0)
          AcceptCommandClient(socket, waiting);
      }
    } catch (const std::exception &error) {
      HandOverCommandLaneFailure(error.what());
    } catch (...) {
      HandOverCommandLaneFailure("unknown error");
    }
  }

  /// Accepts one waiting connection into `waiting`; a client of another
  /// user is closed. Never waits (a non-blocking listening socket).
  static void AcceptCommandClient(const CommandSocket &socket,
                                  std::vector<FileDescriptor> &waiting) {
    FileDescriptor client(::accept4(socket.get(), nullptr, nullptr,
                                    SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (!client) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
          errno == ECONNABORTED)
        return;
      FailErrno("accept Manager command client");
    }
    ucred credentials{};
    socklen_t credentials_size = sizeof(credentials);
    if (::getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &credentials,
                     &credentials_size) != 0 ||
        credentials_size != sizeof(credentials) ||
        credentials.uid != ::geteuid())
      return;
    waiting.push_back(std::move(client));
  }

  /// F17 (contract §4, §5.6; R8) on the held L2 link: the scene revision
  /// whenever it differs from the one last pushed, read from the scene
  /// owner's memory (a commit in flight shows its predecessor, OD-376).
  /// An engine commit's revision is pushed before that request's result;
  /// every other change (a one-shot or pose-source commit on this lane, an
  /// Apply-lane commit, which wakes the lane through scene_fact_wake_fd_) at
  /// the lane's next turn. The fact is state only (OD-424): which revision a
  /// commit made is in its result. Command lane only, so one producer keeps
  /// the facts in revision order; memory only, never waits.
  void PushSceneRevisionFact() noexcept {
    if (engine_link_.connection() < 0) return;  // No held link (yet).
    try {
      // One owner read gives the revision and its snapshot's attachments
      // (memory, OD-421 conditions).
      const auto [current, snapshot] = detail::ReadSceneOwnerView(scene_owner_);
      static_cast<void>(scene_revision_fact_.Push(
          engine_link_, current, snapshot->carried_object_attachments));
    } catch (...) {
      // No live projection (the gate is closed, OD-385): nothing to push; the
      // revision is pushed at the first turn after it opens.
    }
  }

  void WakeMainThread() noexcept {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result = ::write(main_wake_fd_.get(), &one, sizeof(one));
  }

  void HandOverCommandLaneFailure(const char *what) noexcept {
    try {
      std::lock_guard lock(command_lane_mutex_);
      command_lane_failure_ = what;
    } catch (...) {
      // Allocation only; the main thread then ends on the next stop request.
    }
    WakeMainThread();
  }

  /// shutdown_runtime: the request is the first stop request; the main
  /// thread runs the stop sequence and answers the client (OD-298 (a)).
  void HandOverShutdown(FileDescriptor client) noexcept {
    g_stop_started_by_command.store(true, std::memory_order_relaxed);
    {
      std::lock_guard lock(command_lane_mutex_);
      shutdown_client_ = std::move(client);
    }
    WakeMainThread();
  }

  /// Any application process exit ends the application (OD-122 (1)). Runs
  /// on the main thread's observation tick; `waitpid(WNOHANG)`, atomic
  /// reads and the adapter's non-blocking reply reads under its leaf locks;
  /// no wait. Also starts the `after_baseline` entries
  /// once the first converged baseline is published (build spec 4.7 a).
  /// Returns true when the application must end.
  [[nodiscard]] bool SuperviseApplication() {
    if (const auto exit = execution_host_adapter_.HostExit()) {
      core::LogLine(core::LogSeverity::kError, core::LogText("execution_host exited with ",
                                      exit->signaled ? "signal " : "status ",
                                      exit->value));
      RecordApplicationEnd(
          "process_exit",
          ApplicationEndProcess{std::string(core::ApplicationRoleText(
                                    core::ApplicationRole::kExecutionHost)),
                                exit->pid, exit->signaled, exit->value,
                                exit->core_dumped});
      return true;
    }
    if (const auto exit = application_processes_.PollExit()) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText(core::ApplicationRoleText(exit->role),
                                  " exited with ",
                                  exit->signaled ? "signal " : "status ",
                                  exit->value));
      RecordApplicationEnd(
          "process_exit",
          ApplicationEndProcess{
              std::string(core::ApplicationRoleText(exit->role)), exit->pid,
              exit->signaled, exit->value, exit->core_dumped});
      return true;
    }
    LogExecutionHostLateReply();
    if (!application_processes_.after_baseline_started()) {
      bool converged = false;
      {
        std::lock_guard source_lock(manager_source_mutex_);
        converged = last_runtime_.has_value() &&
                    last_runtime_->state ==
                        component_manager::ManagerActiveRuntimeConvergenceState::
                            kConverged;
      }
      if (converged) {
        try {
          application_processes_.StartAfterBaseline();
        } catch (const std::exception &error) {
          core::LogLine(core::LogSeverity::kError, core::LogText("application process launch failed: ",
                                          error.what()));
          RecordApplicationEnd("manager_failure", std::nullopt);
          return true;
        }
      }
    }
    return false;
  }

  /// The one stop sequence: first the planned Halt, so the arm is at
  /// rest before any process ends (OD-121 (7), (19)); then the listed
  /// processes in reverse order, then the execution host's shutdown, then the
  /// Manager's lanes (build spec 3.3 item 5; contract 1.1). Used for
  /// shutdown_runtime, a stop signal and a component exit alike.
  /// No step has a time limit (OD-187 (1)): each waits for its completion or
  /// its own detector, and logs where it waits. A second stop request forces
  /// the remaining steps: the processes still running are killed; the
  /// Manager's own lanes and records still finish. A step that did not
  /// complete makes the stop incomplete (OD-187 (2)).
  void EndApplication() noexcept {
    g_stop_sequence_running.store(true, std::memory_order_release);
    // OD-270: first end every host exchange without a time limit (projection
    // preparation, process inspection, rebuild), so the Apply lane returns
    // and the host's stop below is not held behind it.
    execution_host_adapter_.AbandonExchanges();
    // OD-298 (a): the same signal ends the command lane's waits; it takes no
    // command during the stop.
    StopCommandLane();
    // With no execution host there is nothing to halt: an unreachable Stop
    // control is then not an incomplete Halt.
    if (!RequestPlannedStopAndWait() && execution_host_adapter_.HasHostChild())
      stop_incomplete_ = true;
    if (application_processes_.StopAll([this] {
          if (!StopForceRequested()) return false;
          LogStopForced("application_processes");
          return true;
        }))
      stop_incomplete_ = true;
    try {
      static_cast<void>(active_runtime_.Shutdown());
    } catch (const std::exception &error) {
      stop_incomplete_ = true;
      core::LogLine(core::LogSeverity::kError, core::LogText("execution host shutdown failed: ",
                                      error.what()));
    } catch (...) {
      stop_incomplete_ = true;
      core::LogLine(core::LogSeverity::kError, "execution host shutdown failed");
    }
    // The adapter's stop records the kill of the host (a second stop
    // request); the Manager prints its lines here.
    if (const auto killed = execution_host_adapter_.HostForceKilledPid()) {
      LogStopForced("execution_host");
      std::cerr << "{\"code\":\"application_process_killed\",\"role\":"
                   "\"execution_host\",\"pid\":"
                << *killed << "}\n";
      stop_incomplete_ = true;
    }
    if (const auto exit = execution_host_adapter_.HostExit();
        exit.has_value() && (exit->signaled || exit->value != 0))
      stop_incomplete_ = true;
    StopApplyProgressLane();
    StopNativeManagerLivenessLane();
    // Every step above is done (the Halt request, the processes, the
    // execution host, the Manager's lanes), so this write delays none of them
    // and holds no lock any other thread takes.
    WriteApplicationEnd();
  }

  /// Main thread, memory only: keeps the first application-ending event
  /// (OD-382). A later event, such as an exit during the stop, is not kept.
  void RecordApplicationEnd(const std::string_view ended_by,
                            std::optional<ApplicationEndProcess> process) {
    if (application_end_.has_value()) return;
    application_end_ = ApplicationEnd{
        ended_by, std::move(process),
        UtcWallText(std::chrono::system_clock::now())};
  }

  /// Main thread, once, at the end of the stop sequence: writes the kept
  /// application end to `<manager-run-root>/application-end.json`, atomically
  /// (a temporary file, then rename). Nothing when no end was kept. A failed
  /// write is logged once and ignored.
  void WriteApplicationEnd() noexcept {
    if (!application_end_.has_value()) return;
    const auto end = std::exchange(application_end_, std::nullopt);
    try {
      CanonicalValue process(nullptr);
      if (end->process.has_value()) {
        const auto &facts = *end->process;
        process = CanonicalValue(CanonicalValue::Object{
            {"core_dumped", CanonicalValue(facts.core_dumped)},
            {"exit_status",
             facts.signaled ? CanonicalValue(nullptr)
                            : CanonicalValue(static_cast<double>(facts.value))},
            {"pid", CanonicalValue(static_cast<double>(facts.pid))},
            {"role", CanonicalValue(facts.role)},
            {"signal",
             facts.signaled ? CanonicalValue(static_cast<double>(facts.value))
                            : CanonicalValue(nullptr)},
        });
      }
      const auto text =
          content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
              {"ended_at_wall", CanonicalValue(end->ended_at_wall)},
              {"ended_by", CanonicalValue(std::string(end->ended_by))},
              {"process", std::move(process)},
              {"schema_version", CanonicalValue("manyforge.application_end.v1")},
          })) +
          "\n";
      const auto path = config_.manager_run_root / kApplicationEndFileName;
      auto temporary = path;
      temporary.replace_filename("." + std::string(kApplicationEndFileName) +
                                 ".next");
      {
        const FileDescriptor file(
            ::open(temporary.c_str(),
                   O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!file) FailErrno("create " + temporary.string());
        std::size_t offset = 0U;
        while (offset < text.size()) {
          const auto count =
              ::write(file.get(), text.data() + offset, text.size() - offset);
          if (count < 0 && errno == EINTR) continue;
          if (count <= 0) FailErrno("write " + temporary.string());
          offset += static_cast<std::size_t>(count);
        }
      }
      if (::rename(temporary.c_str(), path.c_str()) != 0)
        FailErrno("rename " + temporary.string());
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("application end record not written: ",
                                  error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError,
                    "application end record not written");
    }
  }

  /// The Manager's status after an orderly stop: 0 when every step
  /// completed, otherwise kApplicationStopIncompleteExitStatus (OD-187 (2)).
  [[nodiscard]] int StoppedExitStatus() const noexcept {
    return stop_incomplete_ ? kApplicationStopIncompleteExitStatus : 0;
  }

  /// One typed line naming the step at which the second stop request forced
  /// the stop; printed once, on the main thread, with no lock held.
  void LogStopForced(const std::string_view step) noexcept {
    if (stop_forced_logged_) return;
    stop_forced_logged_ = true;
    std::cerr << "{\"code\":\"application_stop_forced\",\"step\":\"" << step
              << "\"}\n";
  }

private:
  /// The one shutdown point of the stores: write every queued record, then
  /// close the Apply journal, the publication store and the bootstrap
  /// journal. Called only once nothing posts any more. The drain has
  /// no time limit (OD-187 (1)): it ends when the queue is written; a second
  /// stop request does not cut it. A close failure is ignored, as the
  /// stores' destructors ignore it.
  void DrainAndCloseStores() noexcept {
    core::LogLine(core::LogSeverity::kInfo, "application stop: waiting at manager_records: the "
                      "queued store records to be written");
    record_writer_.DrainAndStop();
    core::LogLine(core::LogSeverity::kInfo, "application stop: manager_records written");
    const auto close_store = [](auto &store) noexcept {
      try {
        store.Close();
      } catch (...) {
      }
    };
    close_store(stores_.apply_journal());
    close_store(stores_.active_bundle_publication_store());
    close_store(stores_.bootstrap_journal());
  }

  struct PublicationGenerations final {
    std::uint64_t manager;
    std::uint64_t scene;
    std::uint64_t scene_runtime;
  };

  struct NativeManagerLivenessSnapshot final {
    component_manager::ManagerActiveRuntimeConvergenceResult runtime;
    std::shared_ptr<const deployment::RetainedBundle> active_bundle;
    std::uint32_t unsettled_effect_count{};
  };

  struct SuccessfulManagerRenewal final {
    NativeManagerLivenessSnapshot snapshot;
  };

  /// A Runner-lane step that failed (OD-295 (3)(a)); the host-liveness lane
  /// contains it.
  struct RunnerLivenessFailure final {
    std::string_view predicate;
    std::string_view scope;
    std::string runtime_unit;
    std::string cause;
    // A Program Runner fault: its typed error and the cycle it reported.
    std::optional<core::ErrorDTO> fault;
    std::optional<core::ProgramCycleStatusDTO> fault_cycle;
    // A non-standard exception.
    bool unknown{};
  };

  /// One Runner-lane attempt, handed to the host-liveness lane through a
  /// latest-value slot. It carries the snapshot it was made for, so both
  /// lanes use the same required set.
  struct RunnerLivenessAttempt final {
    std::optional<NativeManagerLivenessSnapshot> snapshot;
    bool forced_closed{};
    std::uint64_t readiness_barrier{};
    bool allow_native{};
    // The last Apply renewal request posted before this attempt started.
    std::uint64_t renewal_request{};
    bool ordinary_heartbeat{};
    // The Runner answered the probe.
    bool runner_probed{};
    std::optional<core::ProgramCycleStatusDTO> cycle_status;
    // Set when the Runner was renewed.
    std::optional<core::ManagerLivenessRequiredSetDTO> required_set;
    std::vector<core::RequiredManagerLivenessReceiverDTO> native_receivers;
    std::uint64_t heartbeat_sequence{};
    std::optional<core::ManagerLivenessObservationDTO> runner_observation;
    std::optional<RunnerLivenessFailure> failure;
    // The lane's stop ended a Runner exchange (OD-296 (a)).
    bool stopped{};
  };

  /// The reconciliation the host-liveness lane delivered to every native
  /// receiver of one required set; the Runner lane hands the same digest to
  /// an unreconciled Program Runner.
  struct ReconciledRequiredSet final {
    core::ContentDigest required_runtime_set_digest;
    core::ContentDigest reconciliation_evidence_digest;
  };

  /// What one host-liveness attempt achieved.
  struct HostLivenessOutcome final {
    // The whole renewal, readiness included, succeeded.
    bool renewed{};
  };

  struct PoseObserverSession final {
    SceneRuntimeIdentity runtime_identity;
    std::string source_epoch;
    std::uint64_t source_epoch_order{};
    std::vector<PoseObserverBinding> bindings;
  };

  struct PoseObservationReplay final {
    SceneRuntimeIdentity runtime_identity;
    std::uint64_t requested_lifetime_ns{};
    PoseSourceObservation observation;
    PoseObservationAcceptance acceptance;
    std::optional<SceneRuntimePoseApplicationResult> application;
    std::optional<std::uint64_t> publication_generation;
  };

  static DaemonConfig ValidateConfig(DaemonConfig config) {
    config.install_root =
        ExistingDirectory(std::move(config.install_root), "install root");
    std::error_code install_root_error;
    config.install_root =
        std::filesystem::canonical(config.install_root, install_root_error);
    Require(!install_root_error && config.install_root.is_absolute(),
            "install root could not be canonicalized");
    if (!config.activation_root.empty()) {
      config.activation_root = ExistingDirectory(
          std::move(config.activation_root),
          "activation root");
      std::error_code activation_root_error;
      config.activation_root = std::filesystem::canonical(
          config.activation_root, activation_root_error);
      Require(!activation_root_error &&
                  config.activation_root.is_absolute(),
              "activation root could not be canonicalized");
      RequireDisjointDirectories(config.install_root,
                                 config.activation_root,
                                 "installed/activation capabilities");
    }
    config.manager_state_root = ExistingPrivateDirectory(
        std::move(config.manager_state_root), "Manager state root");
    config.manager_run_root = ExistingPrivateDirectory(
        std::move(config.manager_run_root), "Manager run root");
    config.execution_state_root = ExistingPrivateDirectory(
        std::move(config.execution_state_root), "execution state root");
    config.execution_run_root = ExistingPrivateDirectory(
        std::move(config.execution_run_root), "execution run root");
    const std::array<const std::filesystem::path *, 4U> typed_roots{
        &config.manager_state_root, &config.manager_run_root,
        &config.execution_state_root, &config.execution_run_root};
    for (std::size_t left = 0U; left < typed_roots.size(); ++left) {
      for (std::size_t right = left + 1U; right < typed_roots.size(); ++right) {
        RequireDisjointDirectories(*typed_roots[left], *typed_roots[right],
                                   "Manager state/run capabilities");
      }
    }
    for (const auto *typed_root : typed_roots) {
      RequireDisjointDirectories(config.install_root, *typed_root,
                                 "install/runtime capabilities");
      if (!config.activation_root.empty()) {
        RequireDisjointDirectories(config.activation_root, *typed_root,
                                   "candidate/runtime capabilities");
      }
    }
    if (!config.program_runner_liveness_socket.empty()) {
      Require(config.program_runner_liveness_socket.is_absolute() &&
                  config.program_runner_liveness_socket.has_filename(),
              "Program Runner liveness socket path must be absolute");
      static_cast<void>(
          ExistingDirectory(config.program_runner_liveness_socket.parent_path(),
                            "Program Runner liveness socket parent"));
      std::error_code error;
      Require(std::filesystem::equivalent(
                  config.program_runner_liveness_socket.parent_path(),
                  config.manager_run_root, error) &&
                  !error,
              "Program Runner liveness socket must belong to the Manager run "
              "capability");
    }
    const bool projection = !config.artifact_root.empty();
    Require(projection == !config.node_catalog_path.empty() &&
                projection == !config.node_environment_manifest_path.empty(),
            "--artifact-root, --node-catalog-path and "
            "--node-environment-manifest-path are given together");
    if (!config.historian_directory.empty())
      config.historian_directory = ExistingDirectory(
          std::move(config.historian_directory), "History directory");
    if (projection) {
      config.artifact_root = ExistingDirectory(std::move(config.artifact_root),
                                               "run-start artifact root");
      Require(config.node_catalog_path.is_absolute() &&
                  config.node_environment_manifest_path.is_absolute(),
              "the node catalog and node-environment manifest paths must be "
              "absolute");
    }
    Require(config.reconciliation_period >= std::chrono::milliseconds(10) &&
                config.reconciliation_period <= std::chrono::seconds(60),
            "reconciliation period must be between 10 ms and 60 s");
    return config;
  }

  std::uint64_t ElapsedNs() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - started_at_)
                             .count();
    Require(elapsed >= 0, "monotonic clock moved backwards");
    return static_cast<std::uint64_t>(elapsed);
  }

  /// Scene observation freshness crosses the Manager/native process boundary
  /// on one Linux host. Both receivers therefore use that host's shared
  /// CLOCK_MONOTONIC boot epoch; raw ROS/simulation stamps remain diagnostic
  /// evidence and are never compared with this value.
  static std::int64_t HostMonotonicNs() {
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    Require(now >= 0, "host monotonic clock returned a negative timestamp");
    return now;
  }

  // A Manager state that already holds a bootstrap, a publication or an
  // Apply belongs to a previous run: every start begins from an empty
  // current/ directory (OD-122 (2), (8)), so it is refused with a typed
  // start-up error, never recovered. Empty here is exactly what the
  // canonical-empty bootstrap's Begin requires (OD-242, OD-378).
  void RefuseAPreviousRun() {
    const auto inventory = stores_.StartupInventory();
    if (inventory.bootstrap_journal.phase ==
            component_manager::ManagerBootstrapJournalPhase::kEmpty &&
        inventory.active_bundle_publication.receipt_count == 0 &&
        inventory.active_bundle_publication.current_generation.value() == 0U &&
        stores_.apply_journal().ReadStatusInventory().empty()) {
      return;
    }
    throw ManagerPreviousRunError(core::ErrorDTO{
        "manager_run_folder_holds_previous_run",
        "The Manager was started on a run folder that already holds a run. "
        "Every application start begins from an empty run folder. Start "
        "ManyForge with its launcher, which prepares one.",
        {{"retryable", "false"}}});
  }

  // Bootstraps the canonical-empty cell into the fresh stores
  // (RefuseAPreviousRun has checked that they hold no previous run).
  void EnsureBootstrap() {
    component_manager::CanonicalEmptyBootstrapCoordinator bootstrap(
        stores_, scene_owner_);
    static_cast<void>(bootstrap.BeginOrRecover(admission_));
    for (int attempt = 0; attempt < kMaximumBootstrapAdvances; ++attempt) {
      const auto status = bootstrap.AdvanceOrRecover(admission_);
      if (status.state == core::ProjectionBootstrapStatusState::kFinalized) {
        return;
      }
    }
    Fail("canonical-empty bootstrap did not finalize within its bounded steps");
  }

  struct FinalizedSceneRuntimeSelection final {
    core::ProjectionRevisionDTO projection_revision;
    core::ActiveBundlePublicationGeneration publication_generation;
  };

  [[nodiscard]] FinalizedSceneRuntimeSelection SelectFinalizedSceneRuntime(
      const core::ActiveBundlePublicationReceiptDTO &active_publication) {
    Require(active_publication.valid(),
            "scene-runtime selection received an invalid active pointer");
    const auto *named = std::get_if<core::NamedApplyPublicationTransactionDTO>(
        &active_publication.request.transaction_ref);
    if (named == nullptr) {
      Require(std::holds_alternative<core::BootstrapPublicationTransactionDTO>(
                  active_publication.request.transaction_ref),
              "scene-runtime active pointer has an unknown transaction");
      return {active_publication.request.candidate_projection_revision,
              active_publication.publication_generation};
    }

    const auto maintenance = scene_owner_.ReadMaintenanceInitialization(
        {named->apply_id, named->apply_generation});
    Require(
        maintenance.has_value() && maintenance->valid() &&
            core::SameProjectionIdentity(
                maintenance->target_projection_revision,
                active_publication.request.candidate_projection_revision) &&
            maintenance->target_projection_revision.retained_bundle_id ==
                active_publication.request.candidate_retained_bundle_id &&
            maintenance->target_projection_revision.graph_revision ==
                active_publication.request.candidate_graph_revision &&
            active_publication.request.expected_previous_publication_generation
                .has_value(),
        "scene-runtime publication lacks its exact Scene-owned operation");

    if (maintenance->state ==
        core::ProjectionMaintenanceInitializationState::kCompleted) {
      Require(
          core::SamePublicationIdentity(maintenance->publication_receipt,
                                        active_publication),
          "Scene completion differs from the active publication");
      return {maintenance->target_projection_revision,
              active_publication.publication_generation};
    }

    Require(
        maintenance->state ==
            core::ProjectionMaintenanceInitializationState::kInitialized,
        "scene-runtime publication belongs to a failed or interrupted "
        "initialization");
    return {
        maintenance->predecessor_projection_revision,
        *active_publication.request.expected_previous_publication_generation};
  }
  /// Observation-only convergence and publication. Used by periodic runtime
  /// observation. The liveness lanes
  /// consume the resulting snapshot; they do not call this method. A
  /// missing required Manager-managed unit is reported as non-converged fault
  /// evidence that closes readiness; this surface never starts or replaces a
  /// process.
  PublicationGenerations ObserveRuntimeAndPublish() {
    RequireCurrentPackageGeneration();
    auto runtime = active_runtime_.Observe();
    if (!ManagerRuntimeAccountsForCommittedApplies(
            runtime, stores_.apply_journal().ReadStatusInventory())) {
      // An Apply published after this observation read the durable pointer.
      // Its pointer is written before its journal receipt, so observing again
      // reads a publication that accounts for every receipt just seen.
      runtime = active_runtime_.Observe();
    }
    return PublishActiveRuntime(std::move(runtime));
  }

  /// The one effect-permitted convergence: at Manager start, it launches the
  /// empty cell's execution host and publishes. Nothing else starts a
  /// managed runtime unit (Q1, OD-122 (1)).
  PublicationGenerations LaunchEmptyRuntimeAndPublish() {
    RequireCurrentPackageGeneration();
    return PublishActiveRuntime(active_runtime_.Initialize());
  }

  [[nodiscard]] CanonicalValue ApplyErrorResponseFromJournalEvidence(
      const ManagerCommand &command, const std::exception &error,
      const std::string_view fallback_code) {
    const auto cause = ManagerCauseOf(error, fallback_code);
    try {
      const auto accepted =
          stores_.apply_journal().ReadRequest(*command.request_key);
      if (!accepted.has_value()) {
        return WithReferenceDiagnostics(
            ApplyKnownNoEffectDetailedErrorResponse(command, cause.error,
                                                    cause.producer), error);
      }
    } catch (...) {
      // A failed journal observation cannot prove whether acceptance happened.
    }
    return WithReferenceDiagnostics(
        ApplyDetailedErrorResponse(command, cause.error, cause.producer), error);
  }

  // An owned replay copy may outlive a transport call. Never write its result
  // back to a session retired or replaced by the Apply progression lane.
  [[nodiscard]] bool PoseReplayIsCurrentLocked(
      const PoseObservationReplay &record) const {
    const auto runtime = scene_runtime_owner_.Snapshot();
    if (!runtime.runtime_identity ||
        *runtime.runtime_identity != record.runtime_identity)
      return false;
    const auto &observation = record.observation;
    const auto session = pose_observer_sessions_.find(observation.key.source_id);
    const auto replay = pose_observation_replays_.find(observation.key);
    return session != pose_observer_sessions_.end() &&
           session->second.runtime_identity == record.runtime_identity &&
           session->second.source_epoch == observation.source_epoch &&
           session->second.source_epoch_order == observation.source_epoch_order &&
           replay != pose_observation_replays_.end() &&
           replay->second.runtime_identity == record.runtime_identity &&
           replay->second.observation == observation;
  }

  // Only the active bundle's configured bindings, updated after actual pose
  // commits.
  void
  RetainConfiguredPoseProviderOrigin(const PoseSourceObservation &observation) {
    const auto object = scene_owner_.GetObjectState(
        core::SceneResourceId(observation.key.object_id));
    if (!object.provider_evidence || object.attached ||
        object.provider_evidence->provider_source_epoch !=
            SceneRuntimePoseProviderSourceEpoch(observation))
      return;
    std::lock_guard lock(manager_source_mutex_);
    if (IsConfiguredPoseBinding(configured_pose_sources_, observation.key,
                                observation.eligible))
      pose_provider_origins_.insert_or_assign(observation.key,
                                              *object.provider_evidence);
  }

  PublicationGenerations PublishActiveRuntime(
      component_manager::ManagerActiveRuntimeConvergenceResult runtime) {
    RefreshActiveSceneMeshes(runtime.plan.active_publication);
    const bool kernel_apply_available = HasConvergedKernelApplyOwner(runtime);
    {
      // The Apply progression lane publishes transitions from these.
      std::lock_guard source_lock(manager_source_mutex_);
      last_runtime_ = runtime;
      kernel_apply_available_ = kernel_apply_available;
    }
    if (kernel_apply_available && !scene_admission_reconciled_.exchange(
                                       true, std::memory_order_acq_rel)) {
      // Consume before I/O: a concurrent failed Commit may mark it dirty
      // again, and must not be overwritten by this successful reconciliation.
      const auto reconciled =
          scene_owner_.ReconcileAuthoredSceneAdmissionClaims();
      if (!reconciled.ok()) {
        scene_admission_reconciled_.store(false, std::memory_order_release);
        const auto warning = reconciled.error().code + ": " +
                             reconciled.error().message.substr(0U, 1024U);
        if (scene_admission_last_warning_ != warning) {
          core::LogLine(core::LogSeverity::kWarning,
                        "Scene admission reconciliation remains closed: " +
                            warning,
                        reconciled.error().code);
          scene_admission_last_warning_ = warning;
        }
      } else {
        scene_admission_last_warning_.reset();
      }
    }
    const auto bundle_id =
        runtime.plan.active_publication.request.candidate_retained_bundle_id;
    const auto active_bundle = verified_package_.get_verified(bundle_id);
    Require(active_bundle != nullptr,
            "active publication has no independently verified retained bundle");
    {
      std::lock_guard source_lock(manager_source_mutex_);
      if (last_active_bundle_ == nullptr ||
          last_active_bundle_->retained_bundle_id() !=
              active_bundle->retained_bundle_id()) {
        configured_pose_sources_ = ConfiguredPoseSources(*active_bundle);
        std::erase_if(pose_provider_origins_, [&](const auto &origin) {
          return !IsConfiguredPoseBinding(configured_pose_sources_,
                                          origin.first, true);
        });
      }
      last_active_bundle_ = active_bundle;
    }
    const bool all_runtime_processes_present = std::all_of(
        runtime.observations.observations().begin(),
        runtime.observations.observations().end(), [](const auto &observation) {
          return observation.process_presence() ==
                     component_manager::ProcessPresenceState::kPresent &&
                 !observation.runtime_epoch().empty();
        });
    // Runtime observation is deliberately non-creative. A missing or replaced
    // native owner is surfaced by Scene health; it never triggers projection
    // rebuild/recovery outside an explicitly admitted maintenance operation.
    static_cast<void>(all_runtime_processes_present);
    const auto observed_at = static_cast<std::int64_t>(ElapsedNs());
    const auto finalized_scene_runtime =
        SelectFinalizedSceneRuntime(runtime.plan.active_publication);
    const auto finalized_bundle =
        finalized_scene_runtime.projection_revision.retained_bundle_id ==
                bundle_id
            ? active_bundle
            : verified_package_.get_verified(
                  finalized_scene_runtime.projection_revision
                      .retained_bundle_id);
    Require(finalized_bundle != nullptr &&
                finalized_bundle->value().cell_graph.graph_revision ==
                    finalized_scene_runtime.projection_revision.graph_revision,
            "finalized scene-runtime identity has no exact verified bundle");
    const auto publication_generation =
        finalized_scene_runtime.publication_generation.value();
    const SceneRuntimeIdentity desired_scene_runtime{
        finalized_bundle->retained_bundle_id().value(),
        finalized_bundle->value().cell_graph.graph_revision.value(),
        publication_generation,
        0U,
        publication_generation,
    };
    std::optional<std::string> viewer_pose_failure;
    {
      std::lock_guard source_lock(manager_source_mutex_);
      if (scene_runtime_owner_.Snapshot().initialization_generation == 0U) {
        scene_runtime_owner_.EstablishOpenRuntime(
            desired_scene_runtime, publication_generation,
            "durable_finalized_active_projection");
        viewer_pose_failure = TryPublishViewerPoseSessionsLocked();
      } else {
        const auto changed = scene_runtime_owner_.AdoptFinalizedOpenRuntime(
            desired_scene_runtime, publication_generation,
            "durable_finalized_active_projection");
        if (changed) {
          pose_observer_sessions_.clear();
          pose_observation_replays_.clear();
          viewer_pose_failure = TryPublishViewerPoseSessionsLocked();
        }
      }
    }
    LogViewerPoseSessionFailure(viewer_pose_failure);
    const auto manager_generation = [&] {
      // One lock spans the journal read, the build and the board swap, so
      // every Manager source value pairs one active publication with the
      // Apply history read after it, and values are stored in journal order.
      std::lock_guard source_lock(manager_source_mutex_);
      const auto apply_inventory = stores_.apply_journal().ReadStatusInventory();
      return PublishManagerSectionLocked(
          observed_at,
          BuildManagerSourcePayload(
              *active_bundle, admission_, runtime, stores_.apply_journal(),
              apply_inventory,
              kernel_apply_available
                  ? ManagerApplyMutationAvailability::kAvailable
                  : ManagerApplyMutationAvailability::kKernelOwnerUnavailable,
              // Lock-free, read after the journal (OD-387).
              named_apply_.SuccessSettlementPendingApply()));
    }();

    const auto scene_generation = PublishLogicalScene(observed_at);
    const auto scene_runtime_generation = PublishSceneRuntime(observed_at);
    const auto apply_inventory = stores_.apply_journal().ReadStatusInventory();
    const auto unsettled = static_cast<std::size_t>(std::count_if(
        apply_inventory.begin(), apply_inventory.end(), [](const auto &status) {
          return !status.terminal_outcome.has_value();
        }));
    Require(unsettled <= std::numeric_limits<std::uint32_t>::max(),
            "unsettled Manager effect count exceeds readiness capacity");
    PublishNativeManagerLivenessSnapshot(
        {runtime, active_bundle, static_cast<std::uint32_t>(unsettled)});
    return {manager_generation, scene_generation, scene_runtime_generation};
  }

  core::CellAdmissionReadinessSnapshotDTO BuildCellAdmissionReadiness(
      const component_manager::ManagerActiveRuntimeConvergenceResult &runtime,
      const core::ProgramCycleStatusDTO &program_cycle_status,
      const std::uint32_t unsettled_effect_count, const bool forced_closed) {
    // These counts describe runtime-service convergence, not component
    // activation or provider command readiness. Keep the public DTO unchanged.
    const auto runtime_unit_total = runtime.plan.runtime_units.size();
    Require(runtime_unit_total <= std::numeric_limits<std::uint32_t>::max(),
            "required runtime-unit count exceeds readiness capacity");
    std::uint32_t converged_runtime_units = 0U;
    std::uint32_t faulted_runtime_units = 0U;
    for (const auto &row : runtime.plan.runtime_units) {
      const auto *observation =
          runtime.observations.observation(row.runtime_unit_id.value());
      Require(observation != nullptr,
              "required runtime-unit observation is absent");
      if (observation->converged()) {
        ++converged_runtime_units;
      }
      if (observation->source_phase() ==
              component_manager::RuntimeSourcePhase::kFaulted ||
          observation->source_health() ==
              component_manager::RuntimeSourceHealth::kFaulted) {
        ++faulted_runtime_units;
      }
    }
    return ReduceManagerCellAdmissionReadiness({
        !forced_closed,
        program_cycle_status,
        !forced_closed,
        static_cast<std::uint32_t>(runtime_unit_total),
        converged_runtime_units,
        !forced_closed,
        runtime.state ==
            component_manager::ManagerActiveRuntimeConvergenceState::kConverged,
        faulted_runtime_units,
        scene_admission_reconciled_.load(std::memory_order_acquire) ? 0U : 1U,
        unsettled_effect_count,
    });
  }

  [[nodiscard]] component_manager::ManagementIdleState
  ReadPlannedMaintenanceState() const noexcept {
    if (config_.program_runner_liveness_socket.empty()) {
      return component_manager::ManagementIdleState::kUnavailable;
    }
    try {
      // OD-296 (a): no time limit; ends on the reply, the Runner gone or the
      // application stop (the adapter's abandon signal).
      const auto status = ProbeProgramRunnerLiveness(
                              config_.program_runner_liveness_socket,
                              admission_.cell_id(),
                              {execution_host_adapter_.AbandonSignalFd(),
                               &runner_exchanges_, nullptr})
                              .program_cycle_status;
      switch (status.state) {
      case core::ProgramCycleStateDTO::kIdleAfterReset:
        return component_manager::ManagementIdleState::kIdle;
      case core::ProgramCycleStateDTO::kStarting:
        return component_manager::ManagementIdleState::kStarting;
      case core::ProgramCycleStateDTO::kRunning:
        return component_manager::ManagementIdleState::kActive;
      case core::ProgramCycleStateDTO::kStopping:
        return component_manager::ManagementIdleState::kStopping;
      case core::ProgramCycleStateDTO::kTerminalAwaitingReset:
        return component_manager::ManagementIdleState::kTerminalAwaitingReset;
      case core::ProgramCycleStateDTO::kInterventionOrRecovery:
        return component_manager::ManagementIdleState::kInterventionOrRecovery;
      case core::ProgramCycleStateDTO::kResetting:
        return component_manager::ManagementIdleState::kResetting;
      case core::ProgramCycleStateDTO::kRecoveryRequired:
        return component_manager::ManagementIdleState::kRecoveryRequired;
      }
    } catch (...) {
    }
    return component_manager::ManagementIdleState::kUnavailable;
  }

  /// Apply lane (planned maintenance). OD-295 (3)(a): the close is posted to
  /// the host-liveness lane, which owns the readiness it publishes, and its
  /// result observed as an event: no wait on another lane. The first call
  /// posts a new close and answers pending; when the host-liveness lane has
  /// done it, that lane requests the next Apply pass, whose call
  /// (`continue_posted`) picks up the result. Memory only, under the leaf
  /// lock.
  [[nodiscard]] component_manager::AdmissionCloseState
  ClosePlannedMaintenanceAdmission(const bool continue_posted) noexcept {
    using component_manager::AdmissionCloseState;
    if (config_.program_runner_liveness_socket.empty()) {
      return AdmissionCloseState::kNotClosed;
    }
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      if (manager_liveness_lane_stop_) return AdmissionCloseState::kNotClosed;
      if (continue_posted && manager_liveness_apply_close_request_ != 0U) {
        if (manager_liveness_close_completed_ <
            manager_liveness_apply_close_request_)
          return AdmissionCloseState::kPending;
        manager_liveness_apply_close_request_ = 0U;
        return manager_liveness_close_result_ ? AdmissionCloseState::kClosed
                                              : AdmissionCloseState::kNotClosed;
      }
      manager_liveness_apply_close_request_ =
          ++manager_liveness_close_requested_;
    }
    manager_host_liveness_condition_.notify_one();
    return AdmissionCloseState::kPending;
  }

  /// Host-liveness lane: close readiness for planned maintenance.
  [[nodiscard]] bool CloseReadinessForMaintenance() noexcept {
    if (!last_submitted_readiness_.has_value()) {
      return false;
    }
    SubmitFailClosedReadiness(last_submitted_readiness_->program_cycle_status);
    return last_submitted_readiness_.has_value() &&
           !last_submitted_readiness_->program_cycle_status_current &&
           !last_submitted_readiness_->required_component_status_current &&
           !last_submitted_readiness_->deployment_status_current;
  }

  void SubmitCellAdmissionReadiness(
      const core::CellAdmissionReadinessSnapshotDTO &snapshot) {
    const auto updated =
        execution_host_adapter_.UpdateCellAdmissionReadiness(snapshot);
    if (!updated.ok()) {
      throw std::runtime_error(
          "Kernel rejected Manager-owned cell-admission readiness: " +
          updated.error().message);
    }
    last_submitted_readiness_ = snapshot;
    if (snapshot.program_cycle_status_current && snapshot.program_cycle_status)
      established_program_cycle_status_ = snapshot.program_cycle_status;
    ClearCarriedObjectLostOnReset(snapshot);
  }

  void RetainRunnerContactFailure(
      const std::string_view predicate, const std::string_view message,
      const std::optional<std::string_view> fault_code = std::nullopt) noexcept {
    try {
      if (program_runner_contact_loss_ || !established_program_cycle_status_)
        return;
      program_runner_contact_loss_ = MakeProgramRunnerContactLoss(
          established_program_cycle_status_, predicate, message, fault_code);
    } catch (...) {
      // Failure reporting cannot terminate the host-liveness lane.
    }
  }

  void SubmitFailClosedReadiness(
      const std::optional<core::ProgramCycleStatusDTO> &status =
          std::nullopt) noexcept {
    try {
      const auto current =
          status.has_value()
              ? status
              : (last_submitted_readiness_.has_value()
                     ? last_submitted_readiness_->program_cycle_status
                     : std::nullopt);
      if (!current.has_value()) {
        return;
      }
      auto closed = last_submitted_readiness_.value_or(
          core::CellAdmissionReadinessSnapshotDTO{});
      closed.program_cycle_status_current = false;
      closed.program_cycle_status = *current;
      closed.required_component_status_current = false;
      closed.deployment_status_current = false;
      closed.program_runner_loss = program_runner_contact_loss_;
      SubmitCellAdmissionReadiness(closed);
    } catch (...) {
      // Kernel readiness remains unavailable. Independent Runner presence
      // renewal must continue even when this publication cannot be delivered.
    }
  }

  [[nodiscard]] static bool SameNativeManagerLivenessIdentity(
      const NativeManagerLivenessSnapshot &left,
      const NativeManagerLivenessSnapshot &right) {
    if (left.active_bundle == nullptr || right.active_bundle == nullptr ||
        left.runtime.plan.active_publication !=
            right.runtime.plan.active_publication ||
        left.active_bundle->retained_bundle_id() !=
            right.active_bundle->retained_bundle_id() ||
        left.runtime.state != right.runtime.state ||
        left.runtime.plan.runtime_units.size() !=
            right.runtime.plan.runtime_units.size()) {
      return false;
    }
    for (const auto &row : left.runtime.plan.runtime_units) {
      const auto right_row = std::find_if(
          right.runtime.plan.runtime_units.begin(),
          right.runtime.plan.runtime_units.end(), [&](const auto &candidate) {
            return candidate.runtime_unit_id == row.runtime_unit_id &&
                   candidate.process_adapter_contract_id ==
                       row.process_adapter_contract_id &&
                   candidate.product_identity == row.product_identity;
          });
      const auto *left_observation =
          left.runtime.observations.observation(row.runtime_unit_id.value());
      const auto *right_observation =
          right.runtime.observations.observation(row.runtime_unit_id.value());
      if (right_row == right.runtime.plan.runtime_units.end() ||
          left_observation == nullptr || right_observation == nullptr ||
          left_observation->runtime_epoch() !=
              right_observation->runtime_epoch()) {
        return false;
      }
    }
    return true;
  }

  void
  PublishNativeManagerLivenessSnapshot(NativeManagerLivenessSnapshot snapshot) {
    if (config_.program_runner_liveness_socket.empty()) {
      return;
    }
    bool wake = false;
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      wake = !manager_liveness_snapshot_.has_value() ||
             !SameNativeManagerLivenessIdentity(*manager_liveness_snapshot_,
                                                snapshot);
      manager_liveness_snapshot_ = std::move(snapshot);
      manager_liveness_force_closed_ = false;
      if (manager_liveness_superseded_publication_.has_value() &&
          manager_liveness_snapshot_->runtime.plan.active_publication !=
              *manager_liveness_superseded_publication_) {
        manager_liveness_superseded_publication_.reset();
      }
      if (wake) {
        ++manager_liveness_wake_generation_;
      }
    }
    if (wake) {
      manager_liveness_lane_condition_.notify_one();
    }
  }

  void TrySubmitFailClosedReadiness() noexcept {
    if (config_.program_runner_liveness_socket.empty()) {
      return;
    }
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      manager_liveness_force_closed_ = true;
      ++manager_liveness_readiness_barrier_;
      ++manager_liveness_wake_generation_;
    }
    manager_liveness_lane_condition_.notify_one();
  }

  [[nodiscard]] static bool IsApplyPublication(
      const NativeManagerLivenessSnapshot &snapshot,
      const component_manager::ManagerApplyIntentDTO &expected) {
    const auto &publication = snapshot.runtime.plan.active_publication;
    return publication.request.transaction_ref ==
               core::ActiveBundlePublicationTransactionRefDTO{
                   core::NamedApplyPublicationTransactionDTO{
                       expected.apply_id, expected.apply_generation}} &&
           publication.request.candidate_retained_bundle_id ==
               expected.candidate_retained_bundle_id &&
           publication.request.candidate_graph_revision ==
               expected.candidate_graph_revision;
  }

  /// OD-418 (3): a liveness answer's progress, judged where it arrives (the
  /// runner lane; no timer). A change is logged once.
  void ObserveEngineProgress(const ProgramEngineProgress &progress) noexcept {
    try {
      switch (engine_silence_.Observe(progress.counter, progress.work_pending,
                                      detail::EngineSilence::Clock::now())) {
        case detail::EngineSilence::Change::kSilent:
          core::LogLine(core::LogSeverity::kError,
                        "the Program engine has work waiting but made no progress for 5 s; "
                        "new run commands are refused until a Reset",
                        detail::kEngineSilentCode);
          break;
        case detail::EngineSilence::Change::kAnswering:
          core::LogLine(core::LogSeverity::kInfo,
                        "the Program engine makes progress again; a Reset clears the refusal",
                        detail::kEngineSilentCode);
          break;
        case detail::EngineSilence::Change::kNone:
        case detail::EngineSilence::Change::kCleared:
          break;
      }
      if (engine_silence_.TakeCleared())
        core::LogLine(core::LogSeverity::kInfo, "a Reset cleared the Program engine's silence",
                      detail::kEngineSilentCode);
    } catch (...) {
      // Logging availability never changes the judged state.
    }
  }

  /// Runner lane (OD-295 (3)(a)): probe the Program Runner, mint the exact
  /// required set from the snapshot's observed epochs and renew the Runner.
  /// An unreconciled Runner is renewed again with the reconciliation the
  /// host-liveness lane delivered to every native receiver of this same
  /// required set. No execution host call. Each Runner exchange ends on its
  /// reply, on the Runner refusing or closing the connection (a lost contact)
  /// or on this lane's stop (OD-296 (a)); a slow Runner holds only this lane.
  void RenewProgramRunner(
      RunnerLivenessAttempt &attempt,
      const std::optional<ReconciledRequiredSet> &reconciled) noexcept {
    const auto &snapshot = *attempt.snapshot;
    const auto &runtime = snapshot.runtime;
    const auto &active_bundle = *snapshot.active_bundle;
    std::string_view predicate = "program_runner_liveness_probe";
    std::string_view scope = "cell-role:program_runner";
    std::string runtime_unit;
    const auto track = [&](const std::string_view next_predicate,
                           const std::string_view next_scope,
                           const std::string_view next_runtime_unit = {}) {
      predicate = next_predicate;
      scope = next_scope;
      runtime_unit = next_runtime_unit;
    };
    const auto fail = [&](std::string cause) {
      attempt.failure = RunnerLivenessFailure{
          predicate, scope, std::move(runtime_unit), std::move(cause),
          std::nullopt, std::nullopt, false};
    };
    try {
      const LocalExchangeEnd end{runner_lane_stop_fd_.get(),
                                 &runner_exchanges_, nullptr};
      const auto runner = ProbeProgramRunnerLiveness(
          config_.program_runner_liveness_socket, admission_.cell_id(), end);
      attempt.runner_probed = true;
      attempt.cycle_status = runner.program_cycle_status;
      ObserveEngineProgress(runner.progress);
      // S1.10b: the engine of this epoch answers; its records socket is
      // subscribed now if it is not yet (an event, never a timer).
      if (records_reader_ != nullptr)
        records_reader_->Ready(runner.runtime_epoch.value());
      std::vector<core::RequiredManagerLivenessReceiverDTO> native_receivers;
      native_receivers.reserve(runtime.plan.runtime_units.size());
      const auto &retained_policy = deployment::
          execution_runtime_contract::manager_liveness_policy();
      for (const auto &row : runtime.plan.runtime_units) {
        if (row.process_adapter_contract_id !=
            deployment::execution_runtime_contract::
                kProcessAdapterContractId) {
          continue;
        }
        track("required_native_receiver_observable", "execution_host_unit",
              row.runtime_unit_id.value());
        const auto *observation =
            runtime.observations.observation(row.runtime_unit_id.value());
        if (observation == nullptr || observation->runtime_epoch().empty()) {
          throw std::runtime_error(
              "required native liveness receiver is not observable");
        }
        native_receivers.push_back(core::RequiredManagerLivenessReceiverDTO{
            row.runtime_unit_id,
            core::RuntimeEpoch(observation->runtime_epoch()),
            retained_policy.runtime_policy_id,
            retained_policy.runtime_policy_revision});
      }
      auto receivers = native_receivers;
      receivers.push_back(core::RequiredManagerLivenessReceiverDTO{
          runner.runtime_unit_id, runner.runtime_epoch,
          core::RuntimePolicyId(std::string(kProgramRunnerLivenessPolicyId)),
          core::RuntimePolicyRevision(
              std::string(kProgramRunnerLivenessPolicyRevision))});
      std::sort(receivers.begin(), receivers.end(),
                [](const auto &left, const auto &right) {
                  return std::tie(left.runtime_unit_id, left.runtime_epoch,
                                  left.runtime_policy_id,
                                  left.runtime_policy_revision) <
                         std::tie(right.runtime_unit_id, right.runtime_epoch,
                                  right.runtime_policy_id,
                                  right.runtime_policy_revision);
                });
      track("required_runtime_set_valid", "cell");
      const auto digest = core::ComputeRequiredRuntimeSetDigest(receivers);
      core::ManagerLivenessRequiredSetDTO required_set{
          admission_.cell_id(),
          active_bundle.retained_bundle_id(),
          digest,
          core::RuntimeUnitId(std::string(
              core::ApplicationRoleText(core::ApplicationRole::kManager))),
          receivers};
      if (!core::ValidateManagerLivenessRequiredSet(required_set).ok() ||
          manager_heartbeat_sequence_ >= core::kMaximumManagerLivenessCounter) {
        throw std::runtime_error(
            "Manager cannot mint the exact native liveness required set");
      }
      const auto heartbeat_sequence = ++manager_heartbeat_sequence_;
      // Renew the independent Runner before any native or readiness work.
      // Apply may deliberately retire a native receiver; that is not
      // evidence that this Manager process has disappeared.
      track("program_runner_liveness_renewal", "cell-role:program_runner",
            runner.runtime_unit_id.value());
      auto renewal = RenewProgramRunnerLiveness(
          config_.program_runner_liveness_socket, runner, required_set,
          heartbeat_sequence, std::nullopt, end);
      attempt.cycle_status = renewal.program_cycle_status;
      ObserveEngineProgress(renewal.progress);
      if (renewal.observation.status.state !=
              core::ManagerLivenessStateDTO::kCurrent &&
          reconciled.has_value() &&
          reconciled->required_runtime_set_digest == digest) {
        track("program_runner_reconciliation_sequence_available",
              "cell-role:program_runner", runner.runtime_unit_id.value());
        Require(manager_heartbeat_sequence_ <
                    core::kMaximumManagerLivenessCounter,
                "Manager heartbeat sequence is exhausted");
        track("program_runner_reconciliation_renewal",
              "cell-role:program_runner", runner.runtime_unit_id.value());
        renewal = RenewProgramRunnerLiveness(
            config_.program_runner_liveness_socket, runner, required_set,
            ++manager_heartbeat_sequence_,
            reconciled->reconciliation_evidence_digest, end);
        attempt.cycle_status = renewal.program_cycle_status;
      }
      attempt.required_set = std::move(required_set);
      attempt.native_receivers = std::move(native_receivers);
      attempt.heartbeat_sequence = heartbeat_sequence;
      attempt.runner_observation = std::move(renewal.observation);
    } catch (const detail::ProgramRunnerFault &error) {
      fail(error.what());
      attempt.failure->fault = error.error();
      attempt.failure->fault_cycle = error.cycle();
    } catch (const LocalExchangeStopped &) {
      // The lane is stopping: not a lost contact; nothing is handed over.
      attempt.stopped = true;
    } catch (const std::exception &error) {
      fail(error.what());
    } catch (...) {
      fail("unknown exception");
      attempt.failure->unknown = true;
    }
  }

  /// Host-liveness lane (OD-295 (3)(a)): from the latest Runner-lane attempt,
  /// renew every required native receiver, publish the Runner's observation
  /// to the Kernel and reduce one cell-admission readiness snapshot.
  ///
  /// Traced path: RetainedExecutionHostAdapter RenewManagerLivenessBatch ->
  /// Kernel liveness publication -> BuildCellAdmissionReadiness. This lane
  /// performs no process lifecycle call: it never reaches the active-runtime
  /// coordinator's Observe/Initialize and therefore never starts a managed
  /// unit. Its host waits end on reply, host exit or application stop
  /// (OD-290 (a)); meanwhile the Runner lane renews the Runner on.
  ///
  /// A required owner that is missing, foreign or stale makes the observation
  /// lane report non-converged evidence and makes this renewal throw; every
  /// throw path above calls SubmitFailClosedReadiness, which publishes
  /// `required_component_status_current=false` and
  /// `deployment_status_current=false` before returning. Reports never expire:
  /// a late or missing report closes nothing by itself and stops nothing.
  /// The Runner observations reach the Kernel in the Runner lane's order, so
  /// their status sequence stays strictly increasing; readiness is published
  /// only after the Runner observation was.
  HostLivenessOutcome
  RenewNativeManagerLiveness(const RunnerLivenessAttempt &attempt) noexcept {
    HostLivenessOutcome outcome;
    const auto &snapshot = *attempt.snapshot;
    const auto &runtime = snapshot.runtime;
    const auto &active_bundle = *snapshot.active_bundle;
    const auto probed_cycle_status = attempt.cycle_status;
    std::string_view failure_predicate = "program_runner_liveness_probe";
    std::string_view failure_scope = "cell-role:program_runner";
    std::array<char, 256U> failure_runtime_unit{};
    std::size_t failure_runtime_unit_size{};
    const auto track_failure = [&](const std::string_view predicate,
                                   const std::string_view scope,
                                   const std::string_view runtime_unit = {}) noexcept {
      failure_predicate = predicate;
      failure_scope = scope;
      failure_runtime_unit_size =
          std::min(runtime_unit.size(), failure_runtime_unit.size());
      if (failure_runtime_unit_size != 0U)
        std::copy_n(runtime_unit.data(), failure_runtime_unit_size,
                    failure_runtime_unit.data());
    };
    const auto warn_failure = [&](const std::string_view cause) noexcept {
      // Diagnostic identity only, owned by the host-liveness lane. Lease
      // counters and retry decisions never consult it. Diagnostic allocation
      // or stream failure must not escape into renewal or terminate its lane.
      const std::string_view runtime_unit(failure_runtime_unit.data(),
                                          failure_runtime_unit_size);
      try {
        std::string warning =
            "Manager native liveness renewal remains fail-closed: cell=";
        warning.append(admission_.cell_id().value().substr(0U, 256U));
        warning.append(" bundle=")
            .append(active_bundle.retained_bundle_id().value().substr(0U, 256U));
        warning.append(" predicate=").append(failure_predicate);
        warning.append(" scope=").append(failure_scope);
        if (!runtime_unit.empty())
          warning.append(" runtime_unit=").append(runtime_unit);
        warning.append(" cause=").append(cause.substr(0U, 512U));
        if (manager_liveness_last_warning_.has_value() &&
            *manager_liveness_last_warning_ == warning)
          return;
        manager_liveness_last_warning_ = std::move(warning);
        core::LogLine(core::LogSeverity::kWarning, *manager_liveness_last_warning_);
      } catch (...) {
        try {
          core::LogLine(
              core::LogSeverity::kWarning,
              core::LogText(
                  "Manager native liveness renewal remains fail-closed: ",
                  "predicate=", failure_predicate, " scope=", failure_scope,
                  " runtime_unit=", runtime_unit,
                  " cause=", cause.substr(0U, 512U)));
        } catch (...) {
          // Logging availability never changes the already recorded failure.
        }
      }
    };
    const auto snapshot_replaced = [&] {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      return manager_liveness_snapshot_.has_value() &&
             !SameNativeManagerLivenessIdentity(snapshot,
                                                *manager_liveness_snapshot_);
    };
    // Runner contact loss counts only while it lasts (OD-188 P3): a good
    // probe ends it. The Stop it caused stays until the operator releases
    // it; that Stop is the Kernel's, not this mark.
    if (attempt.runner_probed) program_runner_contact_loss_.reset();
    if (attempt.failure.has_value()) {
      const auto &failure = *attempt.failure;
      track_failure(failure.predicate, failure.scope, failure.runtime_unit);
      if (failure.fault.has_value()) {
        // A responding Runner is present. Its BB key publisher or its tick
        // worker has failed; reuse required-owner containment without
        // manufacturing process death.
        track_failure("program_runner_fault", "cell-role:program_runner");
        const auto &cycle = *failure.fault_cycle;
        if (established_program_cycle_status_ &&
            cycle.program_run_id ==
                established_program_cycle_status_->program_run_id &&
            cycle.cycle_claim_generation ==
                established_program_cycle_status_->cycle_claim_generation) {
          RetainRunnerContactFailure(failure_predicate, failure.fault->message,
                                     failure.fault->code);
        }
        SubmitFailClosedReadiness(probed_cycle_status);
        warn_failure(failure.cause);
        return outcome;
      }
      if (failure_predicate == "program_runner_liveness_probe" ||
          failure_predicate == "program_runner_liveness_renewal" ||
          failure_predicate == "program_runner_reconciliation_renewal")
        RetainRunnerContactFailure(failure_predicate,
                                   failure.unknown
                                       ? "Program Runner contact failed"
                                       : std::string_view(failure.cause));
      SubmitFailClosedReadiness(probed_cycle_status);
      if (!snapshot_replaced()) warn_failure(failure.cause);
      return outcome;
    }
    try {
      const auto &required_set = *attempt.required_set;
      const auto &runner_observation = *attempt.runner_observation;
      const auto &retained_policy = deployment::
          execution_runtime_contract::manager_liveness_policy();
      track_failure("cell_admission_readiness_reduction", "cell");
      if (!attempt.allow_native) {
        SubmitFailClosedReadiness(probed_cycle_status);
        return outcome;
      }
      {
        const auto probed_readiness = BuildCellAdmissionReadiness(
            runtime, *probed_cycle_status, snapshot.unsettled_effect_count,
            attempt.forced_closed);
        if (last_submitted_readiness_.has_value() &&
            *last_submitted_readiness_ != probed_readiness &&
            !IsSameProgramAdmissionProgress(*last_submitted_readiness_,
                                            probed_readiness)) {
          SubmitFailClosedReadiness(probed_cycle_status);
          Require(last_submitted_readiness_.has_value() &&
                      !last_submitted_readiness_->program_cycle_status_current,
                  "Kernel could not be closed before a readiness transition");
        }
      }
      const core::ManagerHeartbeatDTO heartbeat{
          required_set.cell_id,
          required_set.manager_runtime_unit_id,
          attempt.heartbeat_sequence,
          retained_policy.runtime_policy_id,
          retained_policy.runtime_policy_revision};
      std::optional<core::ManagerLivenessReconciliationAck> reconciliation;
      if (runtime.state ==
          component_manager::ManagerActiveRuntimeConvergenceState::kConverged) {
        std::string material("manyforge.manager-liveness-reconciliation.v1");
        material.push_back('\0');
        material.append(active_bundle.retained_bundle_id().value());
        material.push_back('\0');
        material.append(required_set.required_runtime_set_digest.value());
        material.push_back('\0');
        material.append(application_start_text_);
        for (const auto &observation : runtime.observations.observations()) {
          material.push_back('\0');
          material.append(observation.runtime_unit_id());
          material.push_back('\0');
          material.append(observation.runtime_epoch());
          material.push_back('\0');
          material.append(
              std::to_string(observation.source_report_sequence().value_or(0)));
        }
        reconciliation = core::ManagerLivenessReconciliationAck{
            required_set.cell_id,
            required_set.manager_runtime_unit_id,
            required_set.active_bundle_id,
            required_set.required_runtime_set_digest,
            core::ContentDigest(content_identity::sha256_digest(material))};
      }
      std::vector<component_manager::ManagerLivenessTransportRequestDTO>
          requests;
      requests.reserve(attempt.native_receivers.size());
      for (const auto &receiver : attempt.native_receivers) {
        requests.push_back(
            {receiver.runtime_unit_id, runtime.plan.active_publication,
             required_set, retained_policy, heartbeat, reconciliation});
      }
      track_failure("native_liveness_batch", "required_native_receiver_batch");
      const auto responses =
          requests.empty()
              ? std::vector<core::ManagerLivenessObservationDTO>{}
              : execution_host_adapter_.RenewManagerLivenessBatch(requests);
      if (responses.size() != attempt.native_receivers.size()) {
        throw std::runtime_error(
            "native liveness batch returned the wrong receiver count");
      }
      for (std::size_t index = 0U; index < attempt.native_receivers.size();
           ++index) {
        const auto &receiver = attempt.native_receivers[index];
        const auto &response = responses[index];
        track_failure("native_receiver_reconciliation_identity",
                      "execution_host_unit",
                      receiver.runtime_unit_id.value());
        if (reconciliation.has_value() &&
            (response.status.state !=
                 core::ManagerLivenessStateDTO::kCurrent ||
             response.status.command_fenced)) {
          throw std::runtime_error(
              "native liveness receiver returned foreign reconciliation "
              "evidence");
        }
      }
      track_failure("runtime_reconciliation_converged", "cell");
      if (!reconciliation.has_value()) {
        throw std::runtime_error(
            "Execution readiness requires converged reconciliation");
      }
      if (runner_observation.status.state !=
          core::ManagerLivenessStateDTO::kCurrent) {
        // Every native receiver of this required set is reconciled: the
        // Runner lane now hands the same reconciliation to the Runner, and
        // its next attempt is published.
        {
          std::lock_guard lock(manager_liveness_lane_mutex_);
          manager_liveness_reconciled_set_ = ReconciledRequiredSet{
              required_set.required_runtime_set_digest,
              reconciliation->reconciliation_evidence_digest};
          ++manager_liveness_wake_generation_;
        }
        manager_liveness_lane_condition_.notify_one();
        return outcome;
      }
      // The Program Runner owns cycle progression. A Start or terminal event
      // may legitimately occur between the preflight probe and this renewal;
      // require the private receiver's exact process identity and publish the
      // newer owner-issued status instead of treating ordinary progress as a
      // liveness failure.
      track_failure("kernel_program_runner_liveness_publication",
                    "cell-role:program_runner",
                    runner_observation.status.receiver_runtime_unit_id.value());
      const auto published_runner =
          execution_host_adapter_.Publish(runner_observation);
      if (!published_runner.ok()) {
        throw std::runtime_error(
            "Kernel rejected Program Runner liveness observation: " +
            published_runner.error().message);
      }
      // The native rows and this actual Runner row now make the exact
      // successor renewal available to the existing Kernel owner guard.
      // Subsequent readiness reduction/publication is not a settlement gate.
      outcome.renewed = true;
      track_failure("cell_admission_readiness_reduction", "cell");
      const auto readiness = BuildCellAdmissionReadiness(
          runtime, *probed_cycle_status, snapshot.unsettled_effect_count,
          attempt.forced_closed);
      // Renewal and owner identity are now validated. Publish the complete
      // reduction atomically; an artificial close/reopen here would expose a
      // false outage to already-running Program children.
      if (!last_submitted_readiness_.has_value() ||
          *last_submitted_readiness_ != readiness) {
        track_failure("readiness_snapshot_current", "cell");
        {
          std::lock_guard lock(manager_liveness_lane_mutex_);
          Require(attempt.forced_closed ||
                      (attempt.readiness_barrier ==
                           manager_liveness_readiness_barrier_ &&
                       !manager_liveness_force_closed_),
                  "Manager liveness snapshot changed during renewal");
        }
        track_failure("kernel_cell_readiness_publication", "cell");
        SubmitCellAdmissionReadiness(readiness);
      }
      manager_liveness_last_warning_.reset();
    } catch (const component_manager::ManagerLivenessPublicationSuperseded &) {
      outcome.renewed = false;
      SubmitFailClosedReadiness(probed_cycle_status);
      {
        std::lock_guard lock(manager_liveness_lane_mutex_);
        if (!manager_liveness_snapshot_.has_value() ||
            !SameNativeManagerLivenessIdentity(snapshot,
                                               *manager_liveness_snapshot_)) {
          return outcome;
        }
        manager_liveness_superseded_publication_ =
            snapshot.runtime.plan.active_publication;
      }
      // Every native receiver rejected before renewal and the adapter drained
      // the complete batch: an expected publication race. Readiness stays
      // fail-closed until the next exact snapshot.
    } catch (const std::exception &error) {
      outcome.renewed = false;
      SubmitFailClosedReadiness(probed_cycle_status);
      if (!snapshot_replaced()) warn_failure(error.what());
    } catch (...) {
      outcome.renewed = false;
      SubmitFailClosedReadiness(probed_cycle_status);
      if (!snapshot_replaced()) warn_failure("unknown exception");
    }
    return outcome;
  }

  /// Under manager_liveness_lane_mutex_. The latest host-liveness attempt
  /// succeeded for this exact snapshot (every failed attempt clears it). The
  /// final Kernel guard remains the authority for actual health.
  bool SuccessfulRenewalIsCurrentLocked(
      const NativeManagerLivenessSnapshot &snapshot) const {
    return successful_manager_renewal_ && !manager_liveness_runner_contact_lost_ &&
           SameNativeManagerLivenessIdentity(successful_manager_renewal_->snapshot, snapshot);
  }

  /// Apply lane. True when a renewal of this Apply's snapshot is already
  /// current. Otherwise, with `renew`, a new attempt is posted to the
  /// liveness lanes and false returned (OD-295 (3)(a)): no wait on another
  /// lane. The release then stays a pending settlement; when the attempt that
  /// answers the request is done, the host-liveness lane requests the
  /// settlement retry, which picks up its result here.
  bool ManagerLivenessRenewedFor(
      const component_manager::ManagerApplyIntentDTO &expected,
      const bool renew) {
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      if (manager_liveness_snapshot_) {
        if (!IsApplyPublication(*manager_liveness_snapshot_, expected))
          return false;
        if (SuccessfulRenewalIsCurrentLocked(*manager_liveness_snapshot_))
          return true;
      }
      if (!renew || manager_liveness_lane_stop_) return false;
      ++manager_liveness_renewal_requested_;
      ++manager_liveness_wake_generation_;
    }
    manager_liveness_lane_condition_.notify_one();
    return false;
  }

  bool PrepareSuccessfulApplySettlement(
      const component_manager::ManagerApplyIntentDTO &intent,
      const component_manager::ManagerApplySettlementAttempt attempt) {
    if (config_.program_runner_liveness_socket.empty()) return true;
    if (ManagerLivenessRenewedFor(intent, false)) return true;
    if (attempt == component_manager::ManagerApplySettlementAttempt::kOrdinaryHeartbeat)
      return false;  // No second attempt: use only this ordinary heartbeat.
    try {
      // I/O stays outside the liveness lanes' lock and all host/Core locks.
      // The renewal is posted; its result settles on the retry the
      // host-liveness lane requests (OD-295 (3)(a)).
      static_cast<void>(ObserveRuntimeAndPublish());
      return ManagerLivenessRenewedFor(intent, true);
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kWarning,
                    core::LogText("Manager Apply successor observation "
                                  "remains pending: ",
                                  error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kWarning, "Manager Apply successor observation remains "
                        "pending after an unknown error");
    }
    return false;
  }

  void StartNativeManagerLivenessLane() {
    if (config_.program_runner_liveness_socket.empty()) {
      return;
    }
    Require(!manager_liveness_lane_.joinable() &&
                !manager_host_liveness_lane_.joinable(),
            "Manager liveness renewal lane is already running");
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      manager_liveness_lane_stop_ = false;
    }
    runner_lane_stop_fd_ =
        FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!runner_lane_stop_fd_) FailErrno("create the Runner lane stop signal");
    manager_host_liveness_lane_ =
        std::thread([this] { RunHostLivenessLane(); });
    manager_liveness_lane_ =
        std::thread([this] { RunNativeManagerLivenessLane(); });
  }

  void StopNativeManagerLivenessLane() noexcept {
    if (!manager_liveness_lane_.joinable()) {
      return;
    }
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      manager_liveness_lane_stop_ = true;
    }
    // Ends a Runner exchange the Runner lane waits on (OD-296 (a)).
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result = ::write(runner_lane_stop_fd_.get(), &one, sizeof(one));
    manager_liveness_lane_condition_.notify_one();
    manager_host_liveness_condition_.notify_one();
    manager_liveness_lane_.join();
    manager_host_liveness_lane_.join();
  }

  /// The Runner lane (OD-295 (3)(a)): renews the Program Runner on the
  /// heartbeat period and on every wake, whatever the execution host does,
  /// and hands each attempt to the host-liveness lane.
  void RunNativeManagerLivenessLane() noexcept {
    const auto heartbeat_period = std::chrono::nanoseconds(
        deployment::execution_runtime_contract::manager_liveness_policy().heartbeat_period_ns);
    std::unique_lock lock(manager_liveness_lane_mutex_);
    bool ordinary_heartbeat = true;
    auto next_heartbeat = std::chrono::steady_clock::now() + heartbeat_period;
    while (!manager_liveness_lane_stop_) {
      if (ordinary_heartbeat)
        next_heartbeat = std::chrono::steady_clock::now() + heartbeat_period;
      const auto wake_generation = manager_liveness_wake_generation_;
      RunnerLivenessAttempt attempt;
      attempt.snapshot = manager_liveness_snapshot_;
      attempt.forced_closed = manager_liveness_force_closed_;
      attempt.readiness_barrier = manager_liveness_readiness_barrier_;
      attempt.allow_native =
          attempt.snapshot &&
          (!manager_liveness_superseded_publication_ ||
           attempt.snapshot->runtime.plan.active_publication !=
               *manager_liveness_superseded_publication_);
      attempt.renewal_request = manager_liveness_renewal_requested_;
      attempt.ordinary_heartbeat = ordinary_heartbeat;
      const auto reconciled = manager_liveness_reconciled_set_;
      lock.unlock();
      if (attempt.snapshot) RenewProgramRunner(attempt, reconciled);
      lock.lock();
      if (attempt.stopped) break;
      // Latest value: an attempt the host-liveness lane has not taken yet is
      // replaced; its ordinary heartbeat is kept.
      if (manager_liveness_runner_attempt_ &&
          manager_liveness_runner_attempt_->ordinary_heartbeat)
        attempt.ordinary_heartbeat = true;
      manager_liveness_runner_attempt_ = std::move(attempt);
      manager_host_liveness_condition_.notify_one();
      const bool woken = manager_liveness_lane_condition_.wait_until(
          lock, next_heartbeat, [&] {
            return manager_liveness_lane_stop_ ||
                   manager_liveness_wake_generation_ != wake_generation;
          });
      // Keep this SAME ordinary deadline through extra publication/control
      // wakes: they may report early, but cannot starve the timed report.
      ordinary_heartbeat = !woken;
    }
  }

  /// The host-liveness lane (OD-295 (3)(a)): the only lane that publishes
  /// liveness and readiness to the Kernel. It takes the latest Runner-lane
  /// attempt and the Apply lane's close requests; no lock is held across
  /// its host I/O.
  void RunHostLivenessLane() noexcept {
    std::unique_lock lock(manager_liveness_lane_mutex_);
    while (true) {
      manager_host_liveness_condition_.wait(lock, [&] {
        return manager_liveness_lane_stop_ ||
               manager_liveness_runner_attempt_.has_value() ||
               manager_liveness_close_requested_ !=
                   manager_liveness_close_completed_;
      });
      if (manager_liveness_lane_stop_) break;
      const auto close_request = manager_liveness_close_requested_;
      const bool close = close_request != manager_liveness_close_completed_;
      auto attempt = std::move(manager_liveness_runner_attempt_);
      manager_liveness_runner_attempt_.reset();
      lock.unlock();
      if (close) {
        const bool closed = CloseReadinessForMaintenance();
        lock.lock();
        manager_liveness_close_completed_ = close_request;
        manager_liveness_close_result_ = closed;
        lock.unlock();
        // The Apply lane picks the result up on its next pass (OD-295 (3)(a)).
        RequestApplyProgress();
      }
      if (attempt) {
        HostLivenessOutcome outcome;
        if (attempt->snapshot)
          outcome = RenewNativeManagerLiveness(*attempt);
        else
          SubmitFailClosedReadiness();
        lock.lock();
        // Without a snapshot the last successful renewal stays as it is.
        if (outcome.renewed)
          successful_manager_renewal_ = SuccessfulManagerRenewal{*attempt->snapshot};
        else if (attempt->snapshot)
          successful_manager_renewal_.reset();
        manager_liveness_runner_contact_lost_ =
            program_runner_contact_loss_.has_value();
        // This attempt answers an Apply's renewal request (OD-295 (3)(a)).
        const bool answered_request =
            attempt->renewal_request != manager_liveness_renewal_completed_;
        manager_liveness_renewal_completed_ = attempt->renewal_request;
        lock.unlock();
        // Only tag the actual pending Apply with an ordinary heartbeat or the
        // attempt its renewal request asked for. The existing progress owner
        // performs release RPCs; this lane never waits behind that owner's
        // operation or transport.
        try {
          if (attempt->ordinary_heartbeat || answered_request) {
            if (const auto pending = named_apply_.PendingSettlementForHeartbeat())
              RequestApplySettlementProgress(*pending);
          }
          heartbeat_settlement_last_warning_.reset();
        } catch (const std::exception &error) {
          LogOnChange(heartbeat_settlement_last_warning_, core::LogSeverity::kError,
                      core::LogText("Manager Apply heartbeat settlement "
                                    "stopped fail-closed: ",
                                    error.what()));
        } catch (...) {
          LogOnChange(heartbeat_settlement_last_warning_, core::LogSeverity::kError,
                      "Manager Apply heartbeat settlement stopped fail-closed "
                      "after an unknown error");
        }
      }
      lock.lock();
    }
  }

  /// Under manager_source_mutex_. Every Manager section value goes through
  /// here: `payload` is kept as the last base value and published with the
  /// outstanding exchanges the main thread last read (information only).
  std::uint64_t PublishManagerSectionLocked(const std::int64_t observed_at,
                                            CanonicalValue payload) {
    last_manager_payload_ = std::move(payload);
    return PublishManagerValueLocked(observed_at);
  }

  /// Under manager_source_mutex_, with a last base value.
  std::uint64_t PublishManagerValueLocked(const std::int64_t observed_at) {
    if (outstanding_exchanges_.empty())
      return status_board_.Publish(ManagerStatusSection::kManager, observed_at,
                                   *last_manager_payload_);
    return status_board_.Publish(ManagerStatusSection::kManager, observed_at,
                                 WithOutstandingExchangesLocked());
  }

  /// Under manager_source_mutex_: the last base value with
  /// `runtime.outstanding_exchanges` when an exchange is outstanding
  /// (optional field, absent otherwise; OD-295 (1)(a), OD-296 (a),
  /// OD-298 (a)).
  [[nodiscard]] CanonicalValue WithOutstandingExchangesLocked() const {
    auto object = last_manager_payload_->as_object();
    for (auto &[key, value] : object) {
      if (key != "runtime" || !value.is_object()) continue;
      auto runtime = value.as_object();
      runtime.emplace_back("outstanding_exchanges",
                           CanonicalValue(outstanding_exchanges_));
      value = CanonicalValue(std::move(runtime));
    }
    return CanonicalValue(std::move(object));
  }

  /// Main thread, at each status tick: what the Manager waits for now, as
  /// information only; it never ends, halts or faults anything. An exchange
  /// with the execution host (the management channel; a command held by the
  /// host shows here as "waiting for execution host", OD-298 (a)) or with the
  /// Program Runner (OD-296 (a)) that is still outstanding at the next tick
  /// is published with its peer, channel, kind and start (`since_ns`, the
  /// clock of `observed_at_ns`); it goes when its reply is in. The rule is
  /// the late-reply log's (OD-290 (a)). Republishes the Manager section only
  /// when the set changes.
  void PublishOutstandingExchanges() noexcept {
    try {
      const auto now_ns = static_cast<std::int64_t>(ElapsedNs());
      CanonicalValue::Array rows;
      const auto row = [&](const char *peer, const char *channel,
                           const std::string &exchange,
                           const std::int64_t since_ns) {
        rows.emplace_back(CanonicalValue(CanonicalValue::Object{
            {"channel", CanonicalValue(channel)},
            {"exchange", CanonicalValue(exchange)},
            {"peer", CanonicalValue(peer)},
            {"since_ns", CanonicalValue(static_cast<double>(since_ns))},
        }));
      };
      // Seen at two ticks in a row: published, with the start it had at the
      // first one.
      const auto observe = [](OutstandingSeen &seen, const std::uint64_t episode,
                              const std::int64_t since_ns) {
        const bool again = episode != 0U && seen.episode == episode;
        if (!again) seen = OutstandingSeen{episode, since_ns};
        return again;
      };
      const auto host = execution_host_adapter_.HostReplyOutstanding();
      if (observe(host_outstanding_seen_, host ? host->episode : 0U,
                  host ? now_ns - static_cast<std::int64_t>(
                                      std::chrono::nanoseconds(host->waited)
                                          .count())
                       : 0))
        row("execution_host", "management", host->exchange,
            host_outstanding_seen_.since_ns);
      const auto runner = runner_exchanges_.Oldest();
      if (observe(runner_outstanding_seen_, runner ? runner->episode : 0U,
                  runner ? now_ns - static_cast<std::int64_t>(
                                        std::chrono::duration_cast<
                                            std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() -
                                            runner->since)
                                            .count())
                         : 0))
        row("program_runner", "liveness", runner->exchange,
            runner_outstanding_seen_.since_ns);
      std::lock_guard source_lock(manager_source_mutex_);
      if (rows == outstanding_exchanges_) {
        outstanding_exchange_last_warning_.reset();
        return;
      }
      outstanding_exchanges_ = std::move(rows);
      if (last_manager_payload_.has_value())
        static_cast<void>(PublishManagerValueLocked(now_ns));
      outstanding_exchange_last_warning_.reset();
    } catch (const std::exception &error) {
      LogOnChange(outstanding_exchange_last_warning_, core::LogSeverity::kError,
                  core::LogText("Manager outstanding-exchange publication "
                                "failed: ",
                                error.what()));
    } catch (...) {
      LogOnChange(outstanding_exchange_last_warning_, core::LogSeverity::kError,
                  "Manager outstanding-exchange publication failed");
    }
  }

  /// Command strand and Apply lane, with no lock held. One numbered read of
  /// the scene owner; the board keeps the value of the newest read (OD-302),
  /// so a slower caller's older value is refused and the generation returned
  /// is that of a value at least as new as this read.
  std::uint64_t PublishLogicalScene(const std::int64_t observed_at) {
    const auto read = scene_owner_.ReadPublication();
    Require(read.snapshot.has_value(),
            "Manager daemon cannot publish an absent post-bootstrap scene");
    const auto generation = status_board_.PublishOrdered(
        ManagerStatusSection::kLogicalScene, read.read_sequence, observed_at,
        BuildLogicalSceneSourcePayload(read.access, read.snapshot));
    // Also carries a Manager value stored just before under the source lock.
    status_board_.NotifyIfChanged();
    // The command lane pushes F17 if the revision changed (S1.8).
    if (scene_fact_wake_fd_) {
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto io_result =
          ::write(scene_fact_wake_fd_.get(), &one, sizeof(one));
    }
    return generation;
  }

  /// Command strand, with no lock held (OD-400): one scene commit outcome
  /// outside a Program node attempt (a node's change is in its node attempt
  /// event) into the `scene_changes` section, which History records. Memory
  /// only: the record, the section payload and the board's swap.
  void PublishSceneChange(const core::SceneTransactionRequestDTO &transaction,
                          const double duration_ms,
                          const std::string_view outcome,
                          const core::ErrorDTO *error,
                          const std::optional<std::uint64_t> scene_revision_id) noexcept {
    if (transaction.program_node_evidence.has_value())
      return;
    try {
      static_cast<void>(status_board_.PublishEncoded(
          ManagerStatusSection::kSceneChanges,
          static_cast<std::int64_t>(ElapsedNs()),
          scene_changes_.Add(detail::SceneChangeRecord(
              scene_changes_.next_sequence(), transaction, outcome, error,
              scene_revision_id, duration_ms))));
      status_board_.NotifyIfChanged();
    } catch (const std::exception &failure) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager scene change publication failed: ",
                                  failure.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError,
                    "Manager scene change publication failed");
    }
  }

  void TryPublishLogicalScene() noexcept {
    try {
      static_cast<void>(
          PublishLogicalScene(static_cast<std::int64_t>(ElapsedNs())));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager daemon scene publication failed "
                                  "after durable commit: ",
                                  error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError, "Manager daemon scene publication failed after "
                        "durable commit with an unknown error");
    }
  }

  /// Under manager_source_mutex_, memory only. A failure is returned as its
  /// log line, which the caller prints after it released the lock.
  [[nodiscard]] std::optional<std::string>
  TryPublishViewerPoseSessionsLocked() noexcept {
    try {
      const auto state = SceneRuntimeStateValue(scene_runtime_owner_.Snapshot());
      const auto *identity = state.find_object_member("runtime_identity");
      Require(identity != nullptr, "scene-runtime identity is missing");
      CanonicalValue::Array sessions;
      for (const auto &[source_id, session] : pose_observer_sessions_) {
        sessions.emplace_back(CanonicalValue::Object{
            {"source_id", CanonicalValue(source_id)},
            {"source_epoch", CanonicalValue(session.source_epoch)},
            {"source_epoch_order", Unsigned(session.source_epoch_order,
                                             "source_epoch_order")},
        });
      }
      // Under the source lock: memory only; the caller's next publication
      // or the status tick wakes the writers.
      static_cast<void>(status_board_.Publish(
          ManagerStatusSection::kViewerPoseSessions,
          static_cast<std::int64_t>(ElapsedNs()),
          CanonicalValue(CanonicalValue::Object{
              {"runtime_identity", *identity},
              {"sessions", CanonicalValue(std::move(sessions))},
          })));
      return std::nullopt;
    } catch (const std::exception &error) {
      return core::LogText("Manager viewer pose session publication failed: ",
                           error.what());
    } catch (...) {
      return "Manager viewer pose session publication failed with an unknown "
             "error";
    }
  }

  static void LogViewerPoseSessionFailure(
      const std::optional<std::string> &failure) noexcept {
    if (failure.has_value())
      core::LogLine(core::LogSeverity::kError, *failure);
  }

  /// Command strand and Apply lane, with no lock held. Every input of the
  /// value (the runtime owner's snapshot, the pose replays, the configured
  /// pose sources) is read in one manager_source_mutex_ hold, which numbers
  /// the read; the board keeps the value of the newest read (OD-302), so a
  /// slower caller's older value is refused and the generation returned is
  /// that of a value at least as new as this read.
  std::uint64_t PublishSceneRuntime(const std::int64_t observed_at) {
    CanonicalValue payload;
    std::uint64_t read_sequence = 0U;
    {
      std::lock_guard lock(manager_source_mutex_);
      read_sequence = ++scene_runtime_read_sequence_;
      const auto runtime_snapshot = scene_runtime_owner_.Snapshot();
      payload = BuildSceneRuntimeSourcePayload(admission_.cell_id().value(),
                                               runtime_snapshot);
      auto payload_object =
          std::get<CanonicalValue::Object>(payload.storage());
      const auto state = std::find_if(
          payload_object.begin(), payload_object.end(), [](const auto &field) {
            return field.first == "state";
          });
      if (state != payload_object.end() &&
          runtime_snapshot.runtime_identity) {
        auto state_object =
            std::get<CanonicalValue::Object>(state->second.storage());
        const auto sources = std::find_if(
            state_object.begin(), state_object.end(), [](const auto &field) {
              return field.first == "pose_sources";
            });
        if (sources != state_object.end()) {
          auto rows =
              std::get<CanonicalValue::Array>(sources->second.storage());
          const auto text_field = [](const CanonicalValue::Object &object,
                                     const std::string_view name)
              -> const std::string * {
            const auto field = std::find_if(
                object.begin(), object.end(), [&](const auto &entry) {
                  return entry.first == name;
                });
            return field != object.end() && field->second.is_string()
                       ? &field->second.as_string()
                       : nullptr;
          };
          const auto number_field = [](const CanonicalValue::Object &object,
                                       const std::string_view name)
              -> const double * {
            const auto field = std::find_if(
                object.begin(), object.end(), [&](const auto &entry) {
                  return entry.first == name;
                });
            return field == object.end()
                       ? nullptr
                       : std::get_if<double>(&field->second.storage());
          };
          for (auto &source : rows) {
            if (!source.is_object())
              continue;
            auto row = source.as_object();
            const auto *source_id = text_field(row, "source_id");
            const auto *object_id = text_field(row, "object_id");
            const auto *policy_id = text_field(row, "policy_id");
            const auto *source_epoch = text_field(row, "source_epoch");
            const auto *source_epoch_order =
                number_field(row, "source_epoch_order");
            const auto *source_sequence = number_field(row, "source_sequence");
            if (source_id == nullptr || object_id == nullptr ||
                policy_id == nullptr || source_epoch == nullptr ||
                source_epoch_order == nullptr || source_sequence == nullptr)
              continue;
            const PoseObservationKey key{*source_id, *object_id, *policy_id};
            const auto replay = pose_observation_replays_.find(key);
            if (replay == pose_observation_replays_.end())
              continue;
            const auto &observation = replay->second.observation;
            if (replay->second.runtime_identity !=
                    *runtime_snapshot.runtime_identity ||
                observation.source_epoch != *source_epoch ||
                static_cast<double>(observation.source_epoch_order) !=
                    *source_epoch_order ||
                static_cast<double>(observation.source_sequence) !=
                    *source_sequence ||
                !replay->second.application ||
                !replay->second.application->valid() ||
                !replay->second.application->pose_measurement)
              continue;
            AppendSceneRuntimePoseMeasurement(
                row, *replay->second.application->pose_measurement);
            source = CanonicalValue(std::move(row));
          }
          sources->second = CanonicalValue(std::move(rows));
        }
        state->second = CanonicalValue(std::move(state_object));
      }
      CanonicalValue::Array joint_states;
      for (const auto &source : configured_pose_sources_) {
        if (!source.joint_state)
          continue;
        joint_states.emplace_back(CanonicalValue::Object{
            {"object_id", CanonicalValue(source.joint_state->object_id)},
            {"policy_id", CanonicalValue(source.joint_state->policy_id)},
            {"source_id",
             CanonicalValue(source.controllable_component_id.value())},
            {"topic", CanonicalValue(source.joint_state->topic)},
        });
      }
      payload_object.emplace_back("configured_joint_states",
                                  CanonicalValue(std::move(joint_states)));
      payload = CanonicalValue(std::move(payload_object));
    }
    const auto generation = status_board_.PublishOrdered(
        ManagerStatusSection::kSceneRuntime, read_sequence, observed_at,
        payload);
    status_board_.NotifyIfChanged();
    return generation;
  }

  void TryPublishApplyTransition() noexcept {
    try {
      const auto observed_at = static_cast<std::int64_t>(ElapsedNs());
      {
        // Called from the command strand and the Apply progression lane.
        std::lock_guard source_lock(manager_source_mutex_);
        if (!last_runtime_.has_value() || last_active_bundle_ == nullptr) {
          return;
        }
        const auto apply_inventory =
            stores_.apply_journal().ReadStatusInventory();
        // The last observed runtime predates this Apply. Once the Apply has
        // published, pairing them would show its committed record beside the
        // predecessor publication. Keep the previous value (the Apply still
        // in progress) until the command strand publishes the next observed
        // runtime, which holds the new publication.
        if (ManagerRuntimeAccountsForCommittedApplies(*last_runtime_,
                                                      apply_inventory)) {
          static_cast<void>(PublishManagerSectionLocked(
              observed_at,
              BuildManagerSourcePayload(
                  *last_active_bundle_, admission_, *last_runtime_,
                  stores_.apply_journal(), apply_inventory,
                  kernel_apply_available_
                      ? ManagerApplyMutationAvailability::kAvailable
                      : ManagerApplyMutationAvailability::
                            kKernelOwnerUnavailable,
                  // Lock-free, read after the journal (OD-387).
                  named_apply_.SuccessSettlementPendingApply())));
        }
      }
      static_cast<void>(PublishLogicalScene(observed_at));
      static_cast<void>(PublishSceneRuntime(observed_at));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager daemon Apply-transition "
                                  "publication failed: ",
                                  error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError, "Manager daemon Apply-transition publication "
                        "failed with an unknown error");
    }
  }

  void TryPeriodicReconcile() noexcept {
    try {
      RequireCurrentPackageGeneration();
      // Apply progression has one dedicated owner so slow projection work
      // cannot occupy the command/status strand. While it remains open, keep
      // readiness closed and leave ordinary active reconciliation alone.
      if (HasIncompleteApply()) {
        TrySubmitFailClosedReadiness();
        TryPublishApplyTransition();
        RequestApplyProgress();
        return;
      }
      // Steady-state observation. A required managed unit that is absent is
      // contained fault evidence: it closes readiness and is never started or
      // replaced here. Only an explicit admitted maintenance operation may
      // initialize it again.
      static_cast<void>(ObserveRuntimeAndPublish());
      periodic_reconcile_last_warning_.reset();
    } catch (const ManagerPackageGenerationRestartRequired &error) {
      TrySubmitFailClosedReadiness();
      PublishPackageRestartRequired();
      LogOnChange(periodic_reconcile_last_warning_, core::LogSeverity::kError,
                  core::LogText("Manager daemon package generation changed: ",
                                error.what()));
    } catch (const std::exception &error) {
      TrySubmitFailClosedReadiness();
      LogOnChange(periodic_reconcile_last_warning_, core::LogSeverity::kError,
                  core::LogText("Manager daemon periodic reconciliation "
                                "failed: ",
                                error.what()));
    } catch (...) {
      TrySubmitFailClosedReadiness();
      LogOnChange(periodic_reconcile_last_warning_, core::LogSeverity::kError,
                  "Manager daemon periodic reconciliation failed with an "
                  "unknown error");
    }
  }

  [[nodiscard]] bool HasIncompleteApply() {
    for (const auto &status : stores_.apply_journal().ReadStatusInventory()) {
      if (!status.terminal_outcome.has_value()) {
        return true;
      }
    }
    return false;
  }

  void StartApplyProgressLane() {
    Require(!apply_progress_lane_.joinable(),
            "Manager Apply progression lane is already running");
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      apply_progress_lane_stop_ = false;
      // Nothing to resume: the Apply journal is fresh at every start (B1).
      apply_progress_requested_ = false;
      apply_settlement_retry_requested_.reset();
    }
    apply_progress_lane_ = std::thread([this] { RunApplyProgressLane(); });
  }

  void StopApplyProgressLane() noexcept {
    if (!apply_progress_lane_.joinable()) {
      return;
    }
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      apply_progress_lane_stop_ = true;
    }
    apply_progress_lane_condition_.notify_one();
    apply_progress_lane_.join();
  }

  void RequestApplyProgress() noexcept {
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      if (apply_progress_lane_stop_) {
        return;
      }
      apply_progress_requested_ = true;
    }
    apply_progress_lane_condition_.notify_one();
  }

  void RequestApplySettlementProgress(
      const core::NamedApplyPublicationTransactionDTO &expected) {
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      if (apply_progress_lane_stop_) return;
      // One coalesced scheduling reference, never a replacement journal fact.
      apply_settlement_retry_requested_ = expected;
    }
    apply_progress_lane_condition_.notify_one();
  }

  void RunApplyProgressLane() noexcept {
    CollectUnreferencedActivationContent();
    std::unique_lock lock(apply_progress_lane_mutex_);
    while (!apply_progress_lane_stop_) {
      apply_progress_lane_condition_.wait(lock, [&] {
        return apply_progress_lane_stop_ || apply_progress_requested_ ||
               apply_settlement_retry_requested_.has_value();
      });
      if (apply_progress_lane_stop_) {
        break;
      }
      const bool progress_requested = apply_progress_requested_;
      const auto settlement_requested = std::move(apply_settlement_retry_requested_);
      apply_progress_requested_ = false;
      apply_settlement_retry_requested_.reset();
      lock.unlock();

      bool pending = false;
      bool succeeded = false;
      const auto note_success =
          [&](const std::optional<component_manager::ManagerNamedApplyResult> &result) {
            succeeded = succeeded ||
                        (result.has_value() &&
                         result->state ==
                             component_manager::ManagerNamedApplyResultState::kSucceeded);
          };
      try {
        if (settlement_requested)
          note_success(named_apply_.RetryPendingSettlementOnHeartbeat(*settlement_requested));
        if (progress_requested) {
          const auto result = named_apply_.RecoverIncompleteApply();
          pending = result.has_value() &&
                    result->state ==
                        component_manager::ManagerNamedApplyResultState::kPending &&
                    !result->settlement_pending;
          note_success(result);
        }
        if (succeeded) {
          // The claim is released: republish so `succeeded` reaches the
          // source's subscribers now (OD-387). No lane lock is held here.
          TryPublishApplyTransition();
          CollectUnreferencedActivationContent();
        }
        apply_progression_last_warning_.reset();
      } catch (const std::exception &error) {
        // A nonterminal Apply's step failure is already its terminal outcome
        // (`apply_progression_failed`, in the coordinator) and a release after
        // a terminal outcome is a pending settlement, so this lane never parks
        // (OD-188 P1). What still escapes (a journal read or write) is logged;
        // the periodic tick requests the next pass while an Apply is open.
        LogOnChange(apply_progression_last_warning_, core::LogSeverity::kError,
                    core::LogText("Manager daemon Apply progression pass "
                                  "failed: ",
                                  error.what()));
        lock.lock();
        continue;
      } catch (...) {
        LogOnChange(apply_progression_last_warning_, core::LogSeverity::kError,
                    "Manager daemon Apply progression pass failed with an "
                    "unknown error");
        lock.lock();
        continue;
      }

      lock.lock();
      if (pending && !apply_progress_lane_stop_) {
        apply_progress_lane_condition_.wait_for(
            lock, config_.reconciliation_period,
            [&] {
              return apply_progress_lane_stop_ || apply_progress_requested_;
            });
        if (!apply_progress_lane_stop_) {
          apply_progress_requested_ = true;
        }
      }
    }
  }

  /// The durable intent of the Apply that installed `publication`; none for
  /// a bootstrap publication.
  [[nodiscard]] std::optional<component_manager::PersistedManagerApplyIntent>
  ActiveApplyIntent(const core::ActiveBundlePublicationReceiptDTO &publication) {
    const auto *named = std::get_if<core::NamedApplyPublicationTransactionDTO>(
        &publication.request.transaction_ref);
    if (named == nullptr)
      return std::nullopt;
    auto intent = stores_.apply_journal().ReadIntent(named->apply_id,
                                                     named->apply_generation);
    Require(intent.has_value(), "active publication has no durable Apply intent");
    return intent;
  }

  /// Keep the active Apply's captured scene meshes in memory for
  /// `publication`: the journal is read once per new publication (an Apply
  /// installed, or the publication found at start), never per scene commit.
  void RefreshActiveSceneMeshes(
      const core::ActiveBundlePublicationReceiptDTO &publication) {
    const auto generation = publication.publication_generation.value();
    if (active_scene_meshes_.load(std::memory_order_acquire)
            ->publication_generation >= generation)
      return;
    auto next = std::make_shared<ActiveSceneMeshes>();
    next->publication_generation = generation;
    if (const auto intent = ActiveApplyIntent(publication))
      next->table =
          ReceiptSceneMeshes(PreparedReceipt(intent->intent.prepared_activation));
    std::shared_ptr<const ActiveSceneMeshes> installed = std::move(next);
    auto current = active_scene_meshes_.load(std::memory_order_acquire);
    while (current->publication_generation < generation &&
           !active_scene_meshes_.compare_exchange_weak(
               current, installed, std::memory_order_acq_rel,
               std::memory_order_acquire)) {
    }
  }

  /// Give the mesh shape of an add_object/upsert_object request its captured
  /// content. Without a digest it is the active Apply's capture of that URI,
  /// read from memory; a supplied digest (a mesh captured when an API scene
  /// call added it) must name a stored blob.
  void ResolveSceneMeshContent(core::SceneTransactionRequestDTO &transaction) {
    core::CollisionShapeDTO *shape = nullptr;
    if (auto *add = std::get_if<core::AddObjectRequestDTO>(&transaction.operation))
      shape = &add->shape;
    else if (auto *upsert =
                 std::get_if<core::UpsertObjectRequestDTO>(&transaction.operation))
      shape = &upsert->shape;
    auto *mesh = shape == nullptr ? nullptr : std::get_if<core::MeshShapeDTO>(shape);
    if (mesh == nullptr)
      return;
    if (mesh->content_digest.empty()) {
      mesh->content_digest = CapturedSceneMeshDigest(
          active_scene_meshes_.load(std::memory_order_acquire)->table,
          mesh->resource_uri);
      return;
    }
    std::error_code error;
    if (config_.activation_root.empty() ||
        !core::IsExactLowercaseSha256Digest(mesh->content_digest) ||
        std::filesystem::symlink_status(
            config_.activation_root / "raw-artifacts" / "sha256" /
                (mesh->content_digest.substr(7U) + ".blob"),
            error)
                .type() != std::filesystem::file_type::regular) {
      throw core::TypedError(
          "scene_mesh_unavailable",
          "scene mesh " + mesh->resource_uri + " content " +
              mesh->content_digest + " is not stored in the activation",
          {{"content_digest", mesh->content_digest},
           {"resource_uri", mesh->resource_uri}});
    }
  }

  /// Delete activation-root content no live configuration references (its
  /// stores are bounded and refuse when full). Live are the current
  /// publication's bundle, Program and binding, the bundle it replaced and
  /// the scene meshes of the active Apply and the current logical Scene.
  /// Runs once when the Apply lane starts and after each successful Apply, on
  /// that lane: Applies progress one at a time there, so no publication
  /// changes underneath. A failure is logged; the content stays until the
  /// next collection.
  void CollectUnreferencedActivationContent() noexcept {
    if (config_.activation_root.empty())
      return;
    const auto started = std::chrono::steady_clock::now();
    const auto elapsed_ms = [&] {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - started)
          .count();
    };
    try {
      const auto publication = plan_source_.ReadCurrentPlan().active_publication;
      RefreshActiveSceneMeshes(publication);
      deployment::ActiveActivationContent configured{
          {publication.request.candidate_retained_bundle_id}, std::nullopt,
          std::nullopt, {}};
      if (const auto intent = ActiveApplyIntent(publication)) {
        configured.retained_bundle_ids.push_back(
            intent->intent.expected_active_projection_revision.retained_bundle_id);
        const auto &prepared = intent->intent.prepared_activation;
        configured.program_binding_id = prepared.program_binding_id;
        const auto receipt = PreparedReceipt(prepared);
        if (const auto *revision = receipt.find_object_member("program_revision");
            revision != nullptr && revision->is_string())
          configured.program_revision = core::ProgramRevision(revision->as_string());
      }
      // The scene meshes are read only once the collection holds the writer
      // lock exclusively: a mesh Headless stored and committed under its
      // shared hold is then already named by the logical Scene.
      const auto live = [&] {
        auto active = configured;
        for (const auto &[uri, digest] :
             active_scene_meshes_.load(std::memory_order_acquire)->table)
          active.scene_mesh_digests.emplace_back(digest);
        // A mesh an API scene call added is named only by the logical Scene.
        for (const auto &object : scene_owner_.LogicalSnapshot()->objects)
          for (const auto &shape : object.collision_shapes)
            if (const auto *mesh = std::get_if<core::MeshShapeDTO>(&shape))
              active.scene_mesh_digests.emplace_back(mesh->content_digest);
        return active;
      };
      const auto collected = deployment::collect_unreferenced_activation_content(
          config_.activation_root, live, activation_content_references_);
      // One line per run, also when nothing is removed or a preparation
      // deferred it: its duration is time this lane holds the writer lock.
      core::LogLine(
          core::LogSeverity::kInfo,
          core::LogText("Manager activation content collection: ",
                        collected.collected ? "collected" : "deferred",
                        " examined=", collected.examined_entries,
                        " removed=", collected.removed_entries,
                        " removed_bytes=", collected.removed_bytes,
                        " read_bytes=", collected.read_bytes,
                        " reused_documents=", collected.reused_documents,
                        " elapsed_ms=", elapsed_ms()));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kWarning,
                    core::LogText("Manager activation content collection "
                                  "skipped after ",
                                  elapsed_ms(), " ms: ", error.what()));
    }
  }

  void RequireCurrentPackageGeneration() {
    package_generation_.RequireCurrent();
  }

  void PublishPackageRestartRequired() noexcept {
    StorePackageRestartRequired();
    status_board_.NotifyIfChanged();
  }

  /// The Manager value of a required restart, stored under the source lock.

  void StorePackageRestartRequired() noexcept {
    std::lock_guard source_lock(manager_source_mutex_);
    kernel_apply_available_ = false;
    if (!last_runtime_.has_value() || last_active_bundle_ == nullptr) {
      return;
    }
    try {
      const auto apply_inventory =
          stores_.apply_journal().ReadStatusInventory();
      if (!ManagerRuntimeAccountsForCommittedApplies(*last_runtime_,
                                                     apply_inventory)) {
        // The last observed runtime predates a committed Apply; its value
        // would be inconsistent. Readers keep the previous value.
        return;
      }
      static_cast<void>(PublishManagerSectionLocked(
          static_cast<std::int64_t>(ElapsedNs()),
          BuildManagerSourcePayload(
              *last_active_bundle_, admission_, *last_runtime_, stores_.apply_journal(),
              apply_inventory,
              ManagerApplyMutationAvailability::kFullStackRestartRequired,
              named_apply_.SuccessSettlementPendingApply())));
    } catch (const std::exception &publication_error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager daemon could not publish "
                                  "package-generation failure: ",
                                  publication_error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError, "Manager daemon could not publish "
                        "package-generation failure");
    }
  }

  // The Deployment object link is the only policy; a binding without a link
  // row is not an object link and is never applied.
  static std::string_view
  EffectivePosePolicy(const deployment::RetainedBundle &bundle,
                      const PoseObservationKey &key) {
    const auto &bindings = bundle.value().scene_pose_sources;
    const auto selected =
        std::find_if(bindings.begin(), bindings.end(), [&](const auto &row) {
          return row.source_id == key.source_id &&
                 row.scene_resource_id == key.object_id;
        });
    return selected == bindings.end()
               ? std::string_view("observe_only")
               : std::string_view(selected->apply_policy);
  }

  static SceneRuntimePoseDeadband
  PoseDeadband(const deployment::RetainedBundle &bundle,
               const PoseObservationKey &key) {
    const auto &bindings = bundle.value().scene_pose_sources;
    const auto selected =
        std::find_if(bindings.begin(), bindings.end(), [&](const auto &row) {
          return row.source_id == key.source_id &&
                 row.scene_resource_id == key.object_id;
        });
    return selected == bindings.end()
               ? SceneRuntimePoseDeadband{}
               : SceneRuntimePoseDeadband{selected->deadband_translation_m,
                                          selected->deadband_rotation_rad};
  }

  /// A class 1 key of minter 1 (the Manager), sequence from 1 per start
  /// (contract 1.4). Memory only; no lock.
  [[nodiscard]] core::RequestKey MintRequestKey() noexcept {
    return core::RequestKey::Make(
        core::RequestKeyClass::kInternal, 0U,
        static_cast<std::uint64_t>(core::RequestKeyMinter::kManager),
        next_request_key_sequence_.fetch_add(1U, std::memory_order_relaxed) + 1U);
  }

  // Requests the normal operational Stop of the carrier's motion through the
  // Kernel's Stop control socket, as the public Stop route does.
  // It names the holder and every component it is mounted on, from the
  // active bundle's cell graph, so a loss during an arm move stops the arm.
  // A component with no running motion is a no-effect Stop. No time limit
  // (OD-306 (a)): the exchange ends on the host's reply, on the host closing
  // or refusing the connection (`carrier_stop_unavailable`), or on the
  // application stop (`application_stopping`).
  std::optional<core::ErrorDTO>
  RequestCarrierStop(const SceneRuntimeCarriedObjectLoss &loss) {
    constexpr std::string_view source = "manager.carried_object_lost";
    try {
      std::shared_ptr<const deployment::RetainedBundle> bundle;
      {
        std::lock_guard source_lock(manager_source_mutex_);
        bundle = last_active_bundle_;
      }
      Require(bundle != nullptr,
              "carried-object-lost Stop has no active bundle");
      CanonicalValue::Array components;
      for (const auto &component : SceneRuntimeCarrierStopComponents(
               bundle->value().cell_graph, loss.controllable_component_id))
        components.push_back(CanonicalValue(CanonicalValue::Object{
            {"controllable_component_id", CanonicalValue(component.value())},
            {"expected_component_lifecycle_generation", CanonicalValue(1.0)},
            {"expected_graph_revision",
             CanonicalValue(loss.graph_revision.value())}}));
      const auto response = ExchangeLocalPacket(
          config_.execution_run_root / "execution-control.sock",
          CanonicalValue(CanonicalValue::Object{
              {"api_version", CanonicalValue("manyforge.execution_command.v5")},
              {"attribution",
               CanonicalValue(CanonicalValue::Object{
                   {"assurance", CanonicalValue("unverified")},
                   {"principal_id", CanonicalValue(nullptr)},
                   {"transport", CanonicalValue("internal")}})},
              {"command", CanonicalValue("stop")},
              {"request",
               CanonicalValue(CanonicalValue::Object{
                   {"components", CanonicalValue(std::move(components))},
                   {"reason", CanonicalValue(std::string(
                                  core::kCarriedObjectLostReason))},
                   {"request_context",
                    CanonicalValue(CanonicalValue::Object{
                        {"request_key", RequestKeyValue(MintRequestKey())},
                        {"source_label", CanonicalValue(std::string(source))}})}})}}),
          "Kernel Stop control", {kMaximumKernelStopResponseBytes, 32U},
          {execution_host_adapter_.AbandonSignalFd()});
      const auto *ok = response.find_object_member("ok");
      if (ok != nullptr && std::get_if<bool>(&ok->storage()) != nullptr &&
          std::get<bool>(ok->storage())) {
        return std::nullopt;
      }
      const auto *error = response.find_object_member("error");
      const auto *code =
          error != nullptr ? error->find_object_member("code") : nullptr;
      return core::ErrorDTO{
          code != nullptr && code->is_string() ? code->as_string()
                                               : "carrier_stop_refused",
          "Kernel refused the carried-object-lost Stop", {}};
    } catch (const LocalExchangeStopped &error) {
      return core::ErrorDTO{
          std::string(component_manager::kApplicationStoppingCode),
          error.what(), {}};
    } catch (const std::exception &error) {
      return core::ErrorDTO{"carrier_stop_unavailable", error.what(), {}};
    }
  }

  /// A late execution host reply is information, never a trigger
  /// (OD-290 (a)): an exchange whose reply is still outstanding at the next
  /// observation tick gets one typed line, and one more when its reply
  /// arrives. Nothing is halted and the host unit does not count as faulted;
  /// new requests to the host meet the outstanding exchange and are answered
  /// `execution_host_late` at once. Main thread; non-blocking reads under the
  /// adapter's leaf locks only.
  void LogExecutionHostLateReply() noexcept {
    const auto outstanding = execution_host_adapter_.HostReplyOutstanding();
    if (late_reply_logged_.has_value() &&
        (!outstanding || outstanding->episode != late_reply_logged_->first)) {
      std::cerr << "{\"code\":\"execution_host_late_reply_settled\","
                   "\"exchange\":\""
                << late_reply_logged_->second << "\"}\n";
      late_reply_logged_.reset();
    }
    if (outstanding && outstanding->episode == late_reply_seen_episode_ &&
        !late_reply_logged_.has_value()) {
      std::cerr << "{\"code\":\"execution_host_late_reply\",\"exchange\":\""
                << outstanding->exchange
                << "\",\"waited_ms\":" << outstanding->waited.count() << "}\n";
      try {
        late_reply_logged_.emplace(outstanding->episode, outstanding->exchange);
      } catch (...) {
      }
    }
    late_reply_seen_episode_ = outstanding ? outstanding->episode : 0U;
  }

  /// Planned application stop (OD-121 (7), (19); stop state model S17): one
  /// Halt on the Kernel's existing Stop control socket (the channel
  /// RequestCarrierStop uses), then `read_stop` polls until its event is
  /// complete. No time limit (OD-187 (1), OD-306 (a)): the wait ends when the
  /// Stop is complete, when the host refuses, cannot be reached or closes the
  /// connection (the exchange fails), or when a second stop request forces
  /// the stop. The abandon signal is already written here, so each exchange
  /// re-checks the forced stop between short poll slices instead. Returns
  /// true only when the Stop completed.
  [[nodiscard]] bool RequestPlannedStopAndWait() noexcept {
    core::LogLine(core::LogSeverity::kInfo, "application stop: waiting at halt: the Stop to "
                      "complete");
    const auto socket = config_.execution_run_root / "execution-control.sock";
    const auto attribution = CanonicalValue(CanonicalValue::Object{
        {"assurance", CanonicalValue("unverified")},
        {"principal_id", CanonicalValue(nullptr)},
        {"transport", CanonicalValue("internal")}});
    const char *outcome = "not_settled";
    const LocalExchangeEnd forced_end{-1, nullptr, nullptr,
                                      &StopForceRequested};
    try {
      const auto response = ExchangeLocalPacket(
          socket,
          CanonicalValue(CanonicalValue::Object{
              {"api_version", CanonicalValue("manyforge.execution_command.v5")},
              {"attribution", attribution},
              {"command", CanonicalValue("halt")},
              {"request",
               CanonicalValue(CanonicalValue::Object{
                   {"request_context",
                    CanonicalValue(CanonicalValue::Object{
                        {"request_key", RequestKeyValue(MintRequestKey())},
                        {"source_label",
                         CanonicalValue("manager.planned_application_stop")}})}})}}),
          "Kernel Stop control", {kMaximumKernelStopResponseBytes, 32U},
          forced_end);
      const auto *accepted = response.find_object_member("accepted");
      const auto *event_id =
          accepted != nullptr ? accepted->find_object_member("event_id") : nullptr;
      if (event_id == nullptr) {
        outcome = "refused";
      }
      while (event_id != nullptr) {
        if (StopForceRequested()) {
          LogStopForced("halt");
          return false;
        }
        const auto read = ExchangeLocalPacket(
            socket,
            CanonicalValue(CanonicalValue::Object{
                {"api_version", CanonicalValue("manyforge.execution_command.v5")},
                {"attribution", attribution},
                {"command", CanonicalValue("read_stop")},
                {"event_id", *event_id}}),
            "Kernel Stop control", {kMaximumKernelStopResponseBytes, 32U},
            forced_end);
        const auto *status = read.find_object_member("stop_status");
        if (status == nullptr) {
          // The host answered the read with an error: the Stop's state
          // cannot be followed.
          outcome = "refused";
          break;
        }
        const auto *state = status->find_object_member("state");
        if (state != nullptr && state->is_string() && state->as_string() == "complete") {
          outcome = nullptr;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    } catch (const LocalExchangeStopped &) {
      LogStopForced("halt");
      return false;
    } catch (const std::exception &) {
      outcome = "unavailable";
    }
    if (outcome != nullptr) {
      constexpr std::string_view kPlannedStopOverrunCode = "manager_planned_stop_overrun";
      std::cerr << "{\"code\":\"" << kPlannedStopOverrunCode << "\",\"outcome\":\""
                << outcome << "\"}\n";
      return false;
    }
    core::LogLine(core::LogSeverity::kInfo, "application stop: halt complete");
    return true;
  }

  // Publishes one gripper's `carried_object_lost.<target>` system signal level
  // into the execution host's signal ingress, on the same control socket and
  // envelope as the loss Stop. `loss` (attachment, object,
  // loss event id, stored key) is present iff the level is `true`. The
  // host records the level even while no composition holds the signal. No
  // time limit (OD-306 (a)): ends on the reply, the host closing or refusing
  // the connection, or the application stop (`application_stopping`).
  std::optional<core::ErrorDTO> PublishCarriedObjectLostLevel(
      const core::ControllableComponentId &component,
      const core::CommandTargetId &target,
      const std::optional<SceneRuntimeCarriedObjectLoss> &loss) {
    try {
      const auto response = ExchangeLocalPacket(
          config_.execution_run_root / "execution-control.sock",
          CanonicalValue(CanonicalValue::Object{
              {"api_version", CanonicalValue("manyforge.execution_command.v5")},
              {"attribution",
               CanonicalValue(CanonicalValue::Object{
                   {"assurance", CanonicalValue("unverified")},
                   {"principal_id", CanonicalValue(nullptr)},
                   {"transport", CanonicalValue("internal")}})},
              {"command", CanonicalValue("set_carried_object_lost")},
              {"request",
               CanonicalValue(CanonicalValue::Object{
                   {"carried_object_attachment_id",
                    loss ? CanonicalValue(loss->carried_object_attachment_id.value())
                         : CanonicalValue(nullptr)},
                   {"command_target_id", CanonicalValue(target.value())},
                   {"controllable_component_id",
                    CanonicalValue(component.value())},
                   {"level", CanonicalValue(loss.has_value())},
                   {"loss_event_id", loss ? CanonicalValue(loss->loss_event_id)
                                          : CanonicalValue(nullptr)},
                   {"scene_resource_id",
                    loss ? CanonicalValue(loss->scene_resource_id.value())
                         : CanonicalValue(nullptr)},
                   {"set_key", loss && loss->set_key
                                   ? CanonicalValue(*loss->set_key)
                                   : CanonicalValue(nullptr)}})}}),
          "Kernel carried-object-lost signal",
          {kMaximumKernelStopResponseBytes, 32U},
          {execution_host_adapter_.AbandonSignalFd()});
      const auto *ok = response.find_object_member("ok");
      if (ok == nullptr || !ok->is_bool() || !ok->as_bool()) {
        const auto *error = response.find_object_member("error");
        const auto *code =
            error != nullptr ? error->find_object_member("code") : nullptr;
        return core::ErrorDTO{code != nullptr && code->is_string()
                                  ? code->as_string()
                                  : "carried_object_lost_signal_refused",
                              "execution host refused the signal level",
                              {}};
      }
      // Recorded; a composition that does not hold the signal yet reports it.
      const auto *publication = response.find_object_member("publication_error");
      const auto *code = publication != nullptr && publication->is_object()
                             ? publication->find_object_member("code")
                             : nullptr;
      if (code != nullptr && code->is_string())
        return core::ErrorDTO{code->as_string(),
                              "signal level recorded but not yet delivered",
                              {}};
      return std::nullopt;
    } catch (const LocalExchangeStopped &error) {
      return core::ErrorDTO{
          std::string(component_manager::kApplicationStoppingCode),
          error.what(), {}};
    } catch (const std::exception &error) {
      return core::ErrorDTO{"carried_object_lost_signal_unavailable",
                            error.what(), {}};
    }
  }

  // `false` for one gripper: its next attach, a Program detach, or Reset.
  // Best effort; a refusal is logged (the host keeps the last level).
  void ClearCarriedObjectLost(const core::ControllableComponentId &component,
                              const core::CommandTargetId &target) noexcept {
    try {
      if (const auto refused =
              PublishCarriedObjectLostLevel(component, target, std::nullopt);
          refused && refused->code != "io_signal_service_unavailable")
        core::LogLine(core::LogSeverity::kWarning,
                      core::LogText("carried-object-lost signal was not "
                                    "cleared for ",
                                    component.value(), "/", target.value(),
                                    ": ", refused->code),
                      refused->code);
    } catch (...) {
    }
  }

  // Program scene commits that replace a gripper's attachment clear its
  // signal: an attach by that gripper, a Program detach.
  void ClearCarriedObjectLostAfterCommit(
      const core::SceneTransactionRequestDTO &transaction,
      const std::optional<std::pair<core::ControllableComponentId,
                                    core::CommandTargetId>> &detached) {
    if (const auto *attach = std::get_if<core::AttachCarriedObjectRequestDTO>(
            &transaction.operation)) {
      ClearCarriedObjectLost(attach->controllable_component_id,
                             attach->command_target_id);
    } else if (detached) {
      ClearCarriedObjectLost(detached->first, detached->second);
    }
  }

  // The holder of the attachment a detach request names, read before commit.
  std::optional<std::pair<core::ControllableComponentId, core::CommandTargetId>>
  DetachedHolder(const core::SceneTransactionRequestDTO &transaction) {
    std::optional<core::CarriedObjectAttachmentId> id;
    if (const auto *detach = std::get_if<core::DetachCarriedObjectRequestDTO>(
            &transaction.operation))
      id = detach->carried_object_attachment_id;
    else if (const auto *here =
                 std::get_if<core::DetachCarriedObjectAtCurrentPoseRequestDTO>(
                     &transaction.operation))
      id = here->carried_object_attachment_id;
    if (!id)
      return std::nullopt;
    const auto snapshot = scene_owner_.LogicalSnapshot();
    if (!snapshot)
      return std::nullopt;
    for (const auto &row : snapshot->carried_object_attachments)
      if (row.carried_object_attachment_id == *id)
        return std::pair{row.controllable_component_id, row.command_target_id};
    return std::nullopt;
  }

  // Cell Reset clears every gripper's signal of the active bundle.
  void ClearCarriedObjectLostOnReset(
      const core::CellAdmissionReadinessSnapshotDTO &snapshot) noexcept {
    try {
      if (!snapshot.program_cycle_status_current ||
          !snapshot.program_cycle_status ||
          !snapshot.program_cycle_status->accepted_reset)
        return;
      const auto &reset = *snapshot.program_cycle_status->accepted_reset;
      if (cleared_reset_request_key_ == reset.request_key)
        return;
      cleared_reset_request_key_ = reset.request_key;
      const auto bundle = verified_package_.get_verified(
          scene_owner_.CurrentProjectionRevision().retained_bundle_id);
      if (bundle == nullptr)
        return;
      const auto catalog =
          deployment::ResolveCompiledIoSignalCatalog(bundle->value().cell_graph);
      if (!catalog.ok())
        return;
      for (const auto &row : catalog.value())
        if (row.provider.profile == deployment::kSystemCarriedObjectProfile)
          ClearCarriedObjectLost(row.descriptor.signal_id.controllable_component_id,
                                 row.command_target_id);
    } catch (...) {
    }
  }

  core::Result<SceneRuntimePoseApplicationResult>
  ResolvePoseApplication(const SceneRuntimeIdentity &runtime_identity,
                         const PoseSourceObservation &observation,
                         const PoseObservationAcceptance &acceptance) {
    const auto no_application =
        [](const SceneRuntimePoseApplicationStatus status) {
          return core::Result<SceneRuntimePoseApplicationResult>::Ok(
              SceneRuntimePoseApplicationResult{status, std::nullopt,
                                                std::nullopt, std::nullopt,
                                                std::nullopt});
        };
    if (!observation.eligible ||
        observation.payload_quality != PoseSourceQuality::kGood || !acceptance.fresh) {
      return no_application(SceneRuntimePoseApplicationStatus::kNotRequested);
    }
    std::shared_ptr<const deployment::RetainedBundle> bundle;
    try {
      bundle = verified_package_.get_verified(
          core::RetainedBundleId(runtime_identity.retained_bundle_id));
    } catch (const std::exception &error) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          SceneRuntimeFailureFromException("scene_runtime_pose_bundle_unavailable", error));
    }
    if (bundle == nullptr ||
        bundle->retained_bundle_id().value() !=
            runtime_identity.retained_bundle_id ||
        bundle->value().cell_graph.graph_revision.value() !=
            runtime_identity.graph_revision ||
        bundle->value().cell_graph.cell_id != admission_.cell_id()) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::ErrorDTO{
              "scene_runtime_pose_bundle_unavailable",
              "scene-runtime identity has no exact verified active bundle",
              {}});
    }
    const auto policy = EffectivePosePolicy(*bundle, observation.key);
    if (policy == "observe_only")
      return no_application(SceneRuntimePoseApplicationStatus::kNotRequested);
    if (policy == "before_planning" || policy == "between_nodes") {
      return no_application(
          policy == "between_nodes"
              ? SceneRuntimePoseApplicationStatus::kDeferredBetweenNodes
              : SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning);
    }
    if (acceptance.disposition == PoseObservationDisposition::kBuffered ||
        acceptance.disposition ==
            PoseObservationDisposition::kReplacedBuffered) {
      return no_application(SceneRuntimePoseApplicationStatus::kBuffered);
    }
    if (policy != "continuous_unattached" && policy != "continuous" &&
        policy != "continuous_relative_to_attached") {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::ErrorDTO{"scene_runtime_pose_policy_unsupported",
                         "eligible pose observation uses an unsupported "
                         "application policy",
                         {{"policy_id", std::string(policy)}}});
    }
    // A link to an object the Program does not declare (orphan) is ignored.
    if (!scene_owner_
             .GetObjectState(core::SceneResourceId(observation.key.object_id))
             .exists)
      return no_application(SceneRuntimePoseApplicationStatus::kNotRequested);
    const auto owner = scene_runtime_owner_.Snapshot();
    if (owner.state != SceneInitializationState::kOpen ||
        (acceptance.disposition != PoseObservationDisposition::kApplyNow &&
         acceptance.disposition != PoseObservationDisposition::kDuplicate)) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::ErrorDTO{
              "scene_runtime_pose_owner_not_open",
              "scene-runtime owner is not open for continuous pose "
              "application",
              {{"initialization_state", std::string(ToString(owner.state))}}});
    }

    auto application = scene_runtime_pose_projector_.Apply(
        bundle->value().capability_provider_bindings,
        bundle->retained_bundle_id(), bundle->value().cell_graph.graph_revision,
        observation, std::nullopt, policy,
        PoseDeadband(*bundle, observation.key));
    RecordCarriedObjectLoss(application, observation.key.object_id);
    return application;
  }

  void RecordCarriedObjectLoss(
      const core::Result<SceneRuntimePoseApplicationResult> &application,
      const std::string &object_id) {
    if (application.ok() ||
        application.error().code != core::kCarriedObjectLostReason)
      return;
    // Handled by the projector per `on_grasp_lost`; publish the scene and the
    // event for the operator alarm (`raise_alarm`).
    const auto &details = application.error().details;
    const auto set_key = details.find("set_key");
    const auto signal_error = details.find("signal_error");
    scene_runtime_owner_.RecordCarriedObjectLoss(
        {details.at("event_id"), object_id, application.error().message,
         details.at("carried_object_attachment_id"),
         details.at("controllable_component_id"),
         details.at("command_target_id"),
         core::GraspLostResponseDTO{
             details.at("raise_alarm") == "true",
             details.at("stop_motion") == "true",
             set_key == details.end() ? std::nullopt
                                      : std::optional(set_key->second),
             details.at("detach") == "true"},
         signal_error == details.end() ? std::nullopt
                                       : std::optional(signal_error->second)});
    TryPublishLogicalScene();
  }

  core::Result<BeforePlanningLatchResult> LatchBeforePlanningObservations(
      const SceneRuntimeIdentity &runtime_identity,
      const core::ProjectionRevisionDTO &expected_projection,
      const std::string_view latch_policy = "before_planning",
      const std::vector<core::SceneResourceId> &resources = {}) {
    const auto selected_resource = [&](const std::string &id) {
      return resources.empty() ||
             std::binary_search(resources.begin(), resources.end(),
                                core::SceneResourceId(id));
    };
    const auto failure = [](std::string code, std::string message,
                            std::map<std::string, std::string> details = {}) {
      return core::Result<BeforePlanningLatchResult>::Err(core::ErrorDTO{
          std::move(code), std::move(message), std::move(details)});
    };
    auto owner = scene_runtime_owner_.Snapshot();
    if (owner.state != SceneInitializationState::kOpen ||
        !owner.runtime_identity.has_value() ||
        *owner.runtime_identity != runtime_identity) {
      return failure(
          "scene_runtime_pose_owner_not_open",
          "scene-runtime owner is not open for before-planning pose latching",
          {{"initialization_state", std::string(ToString(owner.state))}});
    }
    const auto initial_projection = scene_owner_.CurrentProjectionRevision();
    if (initial_projection != expected_projection ||
        initial_projection.retained_bundle_id.value() !=
            runtime_identity.retained_bundle_id ||
        initial_projection.graph_revision.value() !=
            runtime_identity.graph_revision) {
      return failure("scene_runtime_pose_projection_changed",
                     "logical-scene projection changed before pose latching");
    }

    std::shared_ptr<const deployment::RetainedBundle> bundle;
    try {
      bundle = verified_package_.get_verified(
          core::RetainedBundleId(runtime_identity.retained_bundle_id));
    } catch (const std::exception &error) {
      return core::Result<BeforePlanningLatchResult>::Err(
          SceneRuntimeFailureFromException("scene_runtime_pose_bundle_unavailable", error));
    }
    if (bundle == nullptr ||
        bundle->retained_bundle_id().value() !=
            runtime_identity.retained_bundle_id ||
        bundle->value().cell_graph.graph_revision.value() !=
            runtime_identity.graph_revision ||
        bundle->value().cell_graph.cell_id != admission_.cell_id()) {
      return failure(
          "scene_runtime_pose_bundle_unavailable",
          "scene-runtime identity has no exact verified active bundle");
    }

    std::vector<ConfiguredPoseSource> configured_sources;
    try {
      configured_sources = ConfiguredPoseSources(*bundle);
    } catch (const std::exception &error) {
      return core::Result<BeforePlanningLatchResult>::Err(
          SceneRuntimeFailureFromException("scene_runtime_pose_bundle_unavailable", error));
    }
    struct LatchCandidate final {
      PoseObservationReplay *replay{};
      PoseSourceObservation observation;
      std::string apply_policy;
    };
    std::vector<LatchCandidate> candidates;
    std::map<std::string, PoseObserverSession> sessions;
    std::map<PoseObservationKey, PoseObservationReplay> replays;
    std::map<PoseObservationKey, core::SceneObjectProviderEvidenceDTO>
        provider_origins;
    {
      std::lock_guard lock(manager_source_mutex_);
      sessions = pose_observer_sessions_;
      replays = pose_observation_replays_;
      provider_origins = pose_provider_origins_;
    }
    for (const auto &source : configured_sources) {
      for (const auto &binding : source.bindings) {
        if (!binding.eligible || !selected_resource(binding.object_id))
          continue;
        core::SceneObjectStateDTO object{
            core::SceneResourceId(binding.object_id), false, false,
            std::nullopt, std::nullopt};
        try {
          object = scene_owner_.GetObjectState(
              core::SceneResourceId(binding.object_id));
        } catch (const std::exception &error) {
          return core::Result<BeforePlanningLatchResult>::Err(
              SceneRuntimeFailureFromException("scene_runtime_pose_scene_unavailable", error));
        }
        if (!object.exists ||
            (object.attached && latch_policy == "before_planning"))
          continue;
        const PoseObservationKey key{source.controllable_component_id.value(),
                                     binding.object_id, binding.policy_id};
        const auto policy = EffectivePosePolicy(*bundle, key);
        bool depends_on_source = policy == latch_policy;
        if ((policy == "continuous_unattached" || policy == "continuous" ||
             policy == "continuous_relative_to_attached") &&
            object.provider_evidence) {
          const auto origin = provider_origins.find(key);
          depends_on_source =
              origin != provider_origins.end() &&
              object.provider_evidence->provider_instance_id ==
                  origin->second.provider_instance_id &&
              object.provider_evidence->provider_manifest_id ==
                  origin->second.provider_manifest_id &&
              object.provider_evidence->provider_manifest_revision ==
                  origin->second.provider_manifest_revision &&
              object.provider_evidence->provider_source_epoch ==
                  origin->second.provider_source_epoch;
        }
        if (!depends_on_source)
          continue;
        const auto session = sessions.find(key.source_id);
        if (session == sessions.end() ||
            session->second.runtime_identity != runtime_identity)
          return failure(
              "scene_runtime_pose_observation_missing",
              "required configured binding has no current observer session",
              {{"source_id", key.source_id}, {"object_id", key.object_id}});
        const auto observation =
            std::find_if(owner.pose_sources.begin(), owner.pose_sources.end(),
                         [&](const PoseSourceLifetimeSnapshot &pose) {
                           return pose.observation.key == key;
                         });
        if (observation == owner.pose_sources.end() || !observation->fresh ||
            observation->buffered || !observation->observation.eligible ||
            observation->observation.payload_quality != PoseSourceQuality::kGood ||
            observation->observation.source_epoch !=
                session->second.source_epoch ||
            observation->observation.source_epoch_order !=
                session->second.source_epoch_order)
          return failure(
              "scene_runtime_pose_observation_stale",
              "source-dependent planning requires a fresh current-runtime "
              "observation",
              {{"source_id", key.source_id}, {"object_id", key.object_id}});
        if (policy == "continuous_unattached" || policy == "continuous" ||
            policy == "continuous_relative_to_attached") {
          const auto replay = replays.find(key);
          // The current fresh sample whose application did not complete (for
          // example a carried-object loss that detached the object at this
          // observed pose) is applied now, so planning sees it.
          if (replay != replays.end() &&
              replay->second.runtime_identity == runtime_identity &&
              replay->second.observation == observation->observation &&
              !replay->second.application) {
            candidates.push_back(LatchCandidate{
                &replay->second, observation->observation, std::string(policy)});
            continue;
          }
          if (replay == replays.end() ||
              replay->second.runtime_identity != runtime_identity ||
              replay->second.observation != observation->observation ||
              !replay->second.application ||
              !object.provider_evidence ||
              !SceneRuntimePoseApplicationRetainsPlanningEvidence(
                  replay->second.application->status))
            return failure(
                "scene_runtime_pose_observation_unretained",
                "continuous planning evidence has no successful exact pose "
                "application",
                {{"source_id", key.source_id}, {"object_id", key.object_id}});
        }
      }
    }

    for (const auto &[source_id, session] : sessions) {
      if (session.runtime_identity != runtime_identity) {
        continue;
      }
      for (const auto &binding : session.bindings) {
        if (!binding.eligible || !selected_resource(binding.object_id) ||
            EffectivePosePolicy(*bundle, {source_id, binding.object_id,
                                          binding.policy_id}) != latch_policy) {
          continue;
        }
        if (std::any_of(configured_sources.begin(), configured_sources.end(),
                        [&](const auto &source) {
                          return source.controllable_component_id.value() ==
                                 source_id;
                        })) {
          const auto object = scene_owner_.GetObjectState(
              core::SceneResourceId(binding.object_id));
          if (!object.exists ||
              (object.attached && latch_policy == "before_planning"))
            continue;
        }
        const PoseObservationKey key{source_id, binding.object_id,
                                     binding.policy_id};
        const auto observed =
            std::find_if(owner.pose_sources.begin(), owner.pose_sources.end(),
                         [&](const PoseSourceLifetimeSnapshot &candidate) {
                           return candidate.observation.key == key;
                         });
        if (observed == owner.pose_sources.end() ||
            observed->observation.source_epoch != session.source_epoch ||
            observed->observation.source_epoch_order !=
                session.source_epoch_order) {
          return failure(
              "scene_runtime_pose_observation_missing",
              "before-planning pose source has no observation for its active "
              "epoch",
              {{"object_id", binding.object_id}, {"source_id", source_id}});
        }
        if (!observed->fresh || observed->buffered ||
            !observed->observation.eligible ||
            observed->observation.payload_quality != PoseSourceQuality::kGood) {
          return failure(
              "scene_runtime_pose_observation_stale",
              "before-planning pose source has no fresh eligible observation",
              {{"object_id", binding.object_id}, {"source_id", source_id}});
        }
        const auto replay = replays.find(key);
        if (replay == replays.end() ||
            replay->second.runtime_identity != runtime_identity ||
            replay->second.observation != observed->observation) {
          return failure(
              "scene_runtime_pose_observation_unretained",
              "before-planning pose observation has no exact replay record",
              {{"object_id", binding.object_id}, {"source_id", source_id}});
        }
        candidates.push_back(LatchCandidate{
            &replay->second, observed->observation, std::string(latch_policy)});
      }
    }

    BeforePlanningLatchResult result{
        initial_projection, initial_projection, 0U, 0U, 0U, 0U, 0U};
    std::vector<PoseObservationReplay *> applied_records;
    const auto publish_results = [&] {
      if (result.committed_observation_count != 0U) {
        TryPublishLogicalScene();
      }
      const auto generation =
          PublishSceneRuntime(static_cast<std::int64_t>(ElapsedNs()));
      result.scene_runtime_source_generation = generation;
      std::lock_guard lock(manager_source_mutex_);
      for (auto *const record : applied_records) {
        record->publication_generation = generation;
        if (PoseReplayIsCurrentLocked(*record))
          pose_observation_replays_.at(record->observation.key) = *record;
      }
    };
    for (auto &candidate : candidates) {
      {
        std::lock_guard lock(manager_source_mutex_);
        if (!PoseReplayIsCurrentLocked(*candidate.replay))
          return failure("scene_runtime_observer_session_stale",
                         "observer session changed before pose latching");
      }
      // The retained application lets an already confirmed exact
      // observation be reported again without a second confirmation.
      auto application = scene_runtime_pose_projector_.Apply(
          bundle->value().capability_provider_bindings,
          bundle->retained_bundle_id(),
          bundle->value().cell_graph.graph_revision, candidate.observation,
          candidate.replay->application, candidate.apply_policy,
          PoseDeadband(*bundle, candidate.observation.key));
      RecordCarriedObjectLoss(application, candidate.observation.key.object_id);
      if (!application.ok()) {
        try {
          publish_results();
        } catch (...) {
          // The durable logical-scene result remains authoritative. Periodic
          // publication recovery is independent of the latch rejection.
        }
        return failure(application.error().code, application.error().message,
                       application.error().details);
      }
      switch (application.value().status) {
      case SceneRuntimePoseApplicationStatus::kCommitted:
        ++result.committed_observation_count;
        break;
      case SceneRuntimePoseApplicationStatus::kAlreadyApplied:
      case SceneRuntimePoseApplicationStatus::kUnchanged:
        // An unchanged sample keeps the exact current projection, so the
        // planner synchronizes against the unchanged revision.
        ++result.already_applied_observation_count;
        break;
      case SceneRuntimePoseApplicationStatus::kSkippedAttached:
        ++result.skipped_attached_observation_count;
        break;
      case SceneRuntimePoseApplicationStatus::kNotRequested:
      case SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning:
      case SceneRuntimePoseApplicationStatus::kDeferredBetweenNodes:
      case SceneRuntimePoseApplicationStatus::kBuffered:
        try {
          publish_results();
        } catch (...) {
        }
        return failure(
            "scene_runtime_pose_latch_result_invalid",
            "before-planning pose projector returned a non-latched status");
      }
      {
        std::lock_guard lock(manager_source_mutex_);
        if (!PoseReplayIsCurrentLocked(*candidate.replay))
          return failure("scene_runtime_observer_session_stale",
                         "observer session changed during pose latching");
        candidate.replay->application = application.value();
        candidate.replay->publication_generation.reset();
        pose_observation_replays_.at(candidate.observation.key) =
            *candidate.replay;
      }
      if (application.value().status !=
          SceneRuntimePoseApplicationStatus::kSkippedAttached)
        RetainConfiguredPoseProviderOrigin(candidate.observation);
      candidate.replay->publication_generation.reset();
      applied_records.push_back(candidate.replay);
      ++result.latched_observation_count;
      result.projection_revision = *application.value().projection_revision;
    }
    publish_results();
    const auto final_projection = scene_owner_.CurrentProjectionRevision();
    if (final_projection != result.projection_revision) {
      return failure(
          "scene_runtime_pose_projection_changed",
          "logical-scene projection changed while pose latching completed");
    }
    {
      std::lock_guard lock(manager_source_mutex_);
      const auto current = scene_runtime_owner_.Snapshot();
      if (!current.runtime_identity ||
          *current.runtime_identity != runtime_identity)
        return failure("scene_runtime_observer_session_stale",
                       "runtime changed during pose latching");
    }
    return core::Result<BeforePlanningLatchResult>::Ok(std::move(result));
  }

  /// One one-shot client that sent its request (the lane polled it
  /// readable): reads it without waiting and runs it. True when it was
  /// shutdown_runtime, handed to the main thread.
  bool HandleOneClient(FileDescriptor client) {
    const auto packet = ReceiveCommand(client.get());
    if (!packet.has_value()) {
      return false;
    }
    CommandReply reply(std::move(client), pending_replies_);
    return HandleCommand(*packet, reply);
  }

  /// One Manager command, from a one-shot client or the engine's L2 link
  /// (RouteEngineRequest), answered through `reply`. Command lane only.
  bool HandleCommand(const std::string_view packet, CommandReply &reply) {
    try {
      // A command that does not decode is one request-validation refusal.
      const auto command = [&] {
        try {
          return DecodeCommand(packet);
        } catch (const core::TypedError &) {
          throw;
        } catch (const std::exception &error) {
          throw core::RequestInvalid("command", "invalid", error.what());
        }
      }();
      if (RequiresCurrentPackageGeneration(command.kind)) {
        try {
          RequireCurrentPackageGeneration();
        } catch (const ManagerPackageGenerationRestartRequired &error) {
          PublishPackageRestartRequired();
          if (command.kind == CommandKind::kSceneCommit &&
              command.scene_transaction.has_value())
            PublishSceneChange(*command.scene_transaction, 0.0, "refused",
                               &error.error(), std::nullopt);
          if (command.kind == CommandKind::kApply &&
              command.request_key.has_value()) {
            reply.Send(ApplyDetailedErrorResponse(command, error.error()));
          } else {
            reply.Send(DetailedErrorResponse(error.error().code,
                                                  error.error().message,
                                                  error.error().details));
          }
          return false;
        }
      }
      switch (command.kind) {
      case CommandKind::kDeploymentCandidatePreview: {
        Require(command.deployment_revision.has_value() &&
                    command.candidate_retained_bundle_id.has_value() &&
                    command.candidate_graph_revision.has_value() &&
                    command.prepared_activation_id.has_value() &&
                    command.expected_current_retained_bundle_id.has_value() &&
                    command.expected_current_graph_revision.has_value() &&
                    command.expected_admission_generation.has_value(),
                "decoded candidate preview lacks its exact selection");
        try {
          const auto active = plan_source_.ReadCurrentPlan();
          const auto &current_pointer = active.active_publication.request;
          if (current_pointer.candidate_retained_bundle_id !=
                  *command.expected_current_retained_bundle_id ||
              current_pointer.candidate_graph_revision !=
                  *command.expected_current_graph_revision) {
            reply.Send(ErrorResponse(
                    "deployment_candidate_current_changed",
                    "Manager current Deployment changed before preview"));
            return false;
          }
          const auto current_bundle = verified_package_.get_verified(
              current_pointer.candidate_retained_bundle_id);
          const auto candidate_bundle =
              verified_package_.get_verified(
                  *command.candidate_retained_bundle_id);
          Require(
              current_bundle != nullptr && candidate_bundle != nullptr &&
                  current_bundle->retained_bundle_id() ==
                      current_pointer.candidate_retained_bundle_id &&
                  current_bundle->value().cell_graph.graph_revision ==
                      current_pointer.candidate_graph_revision &&
                  candidate_bundle->retained_bundle_id() ==
                      *command.candidate_retained_bundle_id &&
                  candidate_bundle->value().cell_graph.graph_revision ==
                      *command.candidate_graph_revision,
              "candidate preview could not resolve exact compatible graphs");
          if (candidate_bundle->value().cell_graph.cell_id !=
              current_bundle->value().cell_graph.cell_id) {
            reply.Send(ErrorResponse(
                    "deployment_candidate_cell_mismatch",
                    "The compiled Deployment targets runtime '" +
                        candidate_bundle->value().cell_graph.cell_id.value() +
                        "', but this runtime owns cell '" +
                        current_bundle->value().cell_graph.cell_id.value() +
                        "'. Prepare the portable Scenario for this runtime; "
                        "foreign-runtime compiled artifacts cannot be installed."));
            return false;
          }
          const auto host_continuity =
              component_manager::VerifyExecutionHostContinuity(
                  *current_bundle, *candidate_bundle, verified_package_);
          if (!host_continuity.ok()) {
            const auto &error = host_continuity.error();
            reply.Send(DetailedErrorResponse(
                                               error.code, error.message,
                                               error.details));
            return false;
          }
          auto collision_rules = verified_package_.CellCollisionRuleChanges(
              *current_bundle, *candidate_bundle);
          if (!collision_rules.ok()) {
            const auto &error = collision_rules.error();
            reply.Send(DetailedErrorResponse(
                                               error.code, error.message,
                                               error.details));
            return false;
          }
          auto impact = DeploymentApplyImpact(
              *current_bundle, *candidate_bundle, config_.activation_root,
              *command.prepared_activation_id, site_facts_,
              std::move(collision_rules.value()),
              [&](const deployment::PreparedActivationInput &prepared) {
                return verified_package_.CellMeshDepthReports(*candidate_bundle,
                                                              prepared);
              });
          DeploymentCandidateReceipt receipt{
              *command.deployment_revision,
              *command.prepared_activation_id,
              *command.candidate_retained_bundle_id,
              *command.candidate_graph_revision,
              *command.expected_current_retained_bundle_id,
              *command.expected_current_graph_revision,
              *command.expected_admission_generation,
              DeploymentApplyImpactDigest(impact),
              RequiredBool(impact, "destructive"),
              core::ContentDigest(""),
          };
          receipt.receipt_digest = DeploymentCandidateReceiptDigest(receipt);
          const auto retained =
              std::find(deployment_candidate_receipts_.begin(),
                        deployment_candidate_receipts_.end(), receipt);
          if (retained == deployment_candidate_receipts_.end()) {
            if (deployment_candidate_receipts_.size() >=
                kMaximumDeploymentCandidateReceipts) {
              deployment_candidate_receipts_.erase(
                  deployment_candidate_receipts_.begin());
            }
            deployment_candidate_receipts_.push_back(receipt);
          }
          reply.Send(DeploymentCandidatePreviewResponse(
                  receipt, current_bundle->value().cell_graph,
                  candidate_bundle->value().cell_graph, std::move(impact)));
        } catch (const std::exception &error) {
          reply.Send(CaughtErrorResponse(error, "deployment_candidate_rejected"));
        }
        return false;
      }
      case CommandKind::kApply: {
        Require(command.deployment_revision.has_value() &&
                    command.expected_current_retained_bundle_id.has_value() &&
                    command.expected_current_graph_revision.has_value() &&
                    command.request_key.has_value() &&
                    command.source_label.has_value() &&
                    command.deployment_candidate_receipt.has_value() &&
                    command.prepared_activation.has_value(),
                "decoded Apply command lacks its exact selection");
        try {
          // Exact replay by request key (contract 1.4) reaches the journal
          // first; the start identity is checked at Headless only (1.6).
          const auto existing =
              stores_.apply_journal().ReadRequest(*command.request_key);
          const auto &candidate_receipt =
              *command.deployment_candidate_receipt;
          const auto receipt_admission_generation =
              command.expected_admission_generation.has_value()
                  ? *command.expected_admission_generation
                  : command.parent_authoring_claim->intent
                        .expected_admission_generation;
          if (!existing.has_value() &&
              (candidate_receipt.deployment_revision !=
                   *command.deployment_revision ||
               candidate_receipt.expected_current_retained_bundle_id !=
                   *command.expected_current_retained_bundle_id ||
               candidate_receipt.expected_current_graph_revision !=
                   *command.expected_current_graph_revision ||
               candidate_receipt.expected_admission_generation !=
                   receipt_admission_generation ||
               candidate_receipt.prepared_activation_id !=
                   command.prepared_activation->prepared_activation_id ||
               command.prepared_activation->deployment_revision !=
                   *command.deployment_revision)) {
            reply.Send(ApplyKnownNoEffectErrorResponse(
                    command, "deployment_candidate_receipt_mismatch",
                    "Apply does not match its exact candidate preview"));
            return false;
          }
          if (!existing.has_value()) {
            RequireCurrentPackageGeneration();
          }
          if (!existing.has_value() && !kernel_apply_available_) {
            reply.Send(ApplyUnavailableResponse(command));
            return false;
          }
          if (!existing.has_value() &&
              !PreparedActivationIsStoredExactly(config_.activation_root,
                                                 *command.prepared_activation)) {
            reply.Send(ApplyKnownNoEffectErrorResponse(
                    command, "prepared_activation_unverified",
                    "Apply names no stored, reverified prepared activation "
                    "equal to its summary"));
            return false;
          }
          if (!existing.has_value()) {
            if (std::find(deployment_candidate_receipts_.begin(),
                          deployment_candidate_receipts_.end(),
                          candidate_receipt) ==
                deployment_candidate_receipts_.end()) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                      command, "deployment_candidate_receipt_unknown",
                      "Apply receipt was not issued by this Manager owner"));
              return false;
            }
            const auto active = plan_source_.ReadCurrentPlan();
            const auto &current_pointer = active.active_publication.request;
            // The accepted operation carries the exact candidate identity that
            // preview resolved. Recheck the versioned public pointer here; the
            // named-Apply coordinator performs the one authoritative verified
            // predecessor/candidate capture while accepting the operation.
            if (current_pointer.candidate_retained_bundle_id !=
                    candidate_receipt.expected_current_retained_bundle_id ||
                current_pointer.candidate_graph_revision !=
                    candidate_receipt.expected_current_graph_revision) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                                  command, "deployment_candidate_receipt_stale",
                                  "Deployment candidate or current graph "
                                  "changed after preview"));
              return false;
            }
            // The previewed impact is revalidated at acceptance for every
            // caller, not only the GUI: a changed impact is a stale
            // confirmation, and a destructive one must be explicitly
            // accepted by its exact digest. Both refuse before effects.
            const auto current_bundle =
                verified_package_.get_verified(current_pointer.candidate_retained_bundle_id);
            const auto candidate_bundle = verified_package_.get_verified(
                candidate_receipt.candidate_retained_bundle_id);
            Require(current_bundle != nullptr && candidate_bundle != nullptr,
                    "Apply could not resolve its exact previewed graphs");
            const auto host_continuity =
                component_manager::VerifyExecutionHostContinuity(
                    *current_bundle, *candidate_bundle, verified_package_);
            if (!host_continuity.ok()) {
              reply.Send(ApplyKnownNoEffectDetailedErrorResponse(
                      command, host_continuity.error()));
              return false;
            }
            // Two cell rules holding one pair are refused at Apply too.
            auto collision_rules = verified_package_.CellCollisionRuleChanges(
                *current_bundle, *candidate_bundle);
            if (!collision_rules.ok()) {
              reply.Send(ApplyKnownNoEffectDetailedErrorResponse(
                      command, collision_rules.error()));
              return false;
            }
            auto impact = DeploymentApplyImpact(
                *current_bundle, *candidate_bundle, config_.activation_root,
                candidate_receipt.prepared_activation_id, site_facts_,
                std::move(collision_rules.value()),
                [&](const deployment::PreparedActivationInput &prepared) {
                  return verified_package_.CellMeshDepthReports(*candidate_bundle,
                                                                prepared);
                });
            if (DeploymentApplyImpactDigest(impact) !=
                candidate_receipt.impact_digest) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                      command, "confirmation_stale",
                      "Deployment Apply impact changed after preview; preview "
                      "and confirm again"));
              return false;
            }
            if (candidate_receipt.destructive_impact &&
                command.accepted_impact_digest != candidate_receipt.impact_digest) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                      command, "confirmation_required",
                      "Deployment Apply impact requires acknowledgment of its "
                      "exact preview digest"));
              return false;
            }
          }
          const auto candidate_retained_bundle_id =
              existing.has_value()
                  ? existing->intent.candidate_retained_bundle_id
                  : candidate_receipt.candidate_retained_bundle_id;
          const auto result = named_apply_.AcceptOrReplay(
              {
                  core::PublicRequestContextDTO{*command.request_key,
                                                *command.source_label},
                  *command.deployment_revision,
                  *command.expected_current_retained_bundle_id,
                  *command.expected_current_graph_revision,
                  candidate_retained_bundle_id,
                  *command.prepared_activation,
                  command.expected_admission_generation,
                  command.parent_authoring_claim,
                  command.scene_initialization,
              },
              {});
          reply.Send(ApplyResponse(command, result));
          if (result.state ==
                  component_manager::ManagerNamedApplyResultState::kPending &&
              !result.settlement_pending) {
            TrySubmitFailClosedReadiness();
            RequestApplyProgress();
            return false;
          }
          // A terminal replay is a read. Ordinary periodic reconciliation
          // publishes current runtime/source state without extending this
          // command or repeating an Apply effect.
        } catch (const component_manager::ManagerNamedApplyBusyError &error) {
          reply.Send(ApplyErrorResponseFromJournalEvidence(command, error, "apply_busy"));
        } catch (const ManagerPackageGenerationRestartRequired &error) {
          PublishPackageRestartRequired();
          // Publishing the package-generation fault is itself externally
          // visible, even when this Apply was never accepted into its journal.
          reply.Send(ApplyDetailedErrorResponse(command, error.error()));
        } catch (const std::exception &error) {
          reply.Send(ApplyErrorResponseFromJournalEvidence(command, error,
                                                    "apply_rejected"));
        }
        return false;
      }
      case CommandKind::kApplyReleaseForNew: {
        // New: release whatever failed Apply still holds the cell.
        Require(command.request_key.has_value() && command.source_label.has_value(),
                "decoded Apply release for New lacks its request context");
        const auto released = named_apply_.ReleaseFailedApplyForNew(
            *command.request_key, *command.source_label);
        reply.Send(CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
            {"error", CanonicalValue(nullptr)},
            {"ok", CanonicalValue(true)},
            {"released", released.has_value()
                             ? CanonicalValue(CanonicalValue::Object{
                                   {"apply_generation", Unsigned(released->apply_generation.value(),
                                                                 "Apply generation")},
                                   {"apply_id", Unsigned(released->apply_id.value(), "Apply number")},
                               })
                             : CanonicalValue(nullptr)},
        }));
        return false;
      }
      case CommandKind::kApplyStatus:
      case CommandKind::kApplyAcknowledge: {
        Require(command.apply_id.has_value() &&
                    command.apply_generation.has_value(),
                "decoded Apply status command lacks its durable identity");
        const auto status = [&] {
          try {
            return stores_.apply_journal().ReadStatus(
                *command.apply_id, *command.apply_generation);
          } catch (const std::exception &error) {
            if (command.kind != CommandKind::kApplyAcknowledge) throw;
            auto cause = core::CauseOf(error, "manager_command_rejected", kManagerProducer);
            cause.error.details["effect"] = "none";
            throw core::TypedError(cause.error, std::move(cause.producer));
          }
        }();
        if (!status.has_value()) {
          reply.Send(DetailedErrorResponse(
                              "apply_status_not_found", "Manager Apply identity is unknown",
                              command.kind == CommandKind::kApplyAcknowledge
                                  ? std::map<std::string, std::string>{{"effect", "none"}}
                                  : std::map<std::string, std::string>{}));
          return false;
        }
        if (command.kind == CommandKind::kApplyAcknowledge) {
          Require(command.request_key.has_value() && command.source_label.has_value(),
                  "decoded Apply acknowledgement lacks its request context");
          named_apply_.AcknowledgeFailedApply(*command.apply_id,
                                              *command.apply_generation,
                                              *command.request_key,
                                              *command.source_label);
        }
        reply.Send(ApplyStatusResponse(
            *status, named_apply_.FailedApplyAcknowledgementStatus(
                         *command.apply_id, *command.apply_generation),
            // Lock-free, read after the journal (OD-387).
            named_apply_.SuccessSettlementPending(*command.apply_id)));
        return false;
      }
      case CommandKind::kSceneCommit: {
        Require(command.scene_transaction.has_value(),
                "decoded scene command lacks its transaction");
        auto transaction = *command.scene_transaction;
        // The Manager's commit time (mesh resolution and the owner commit).
        const auto started = std::chrono::steady_clock::now();
        const auto elapsed_ms = [&started] {
          return std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - started)
              .count();
        };
        decltype(DetachedHolder(transaction)) detached;
        std::optional<core::SceneCommitResultDTO> committed;
        double duration_ms = 0.0;
        try {
          ResolveSceneMeshContent(transaction);
          detached = DetachedHolder(transaction);
          committed = detail::CommitSceneWithAdmissionObservation(
              scene_owner_, transaction, scene_admission_reconciled_);
          duration_ms = elapsed_ms();
        } catch (const std::exception &error) {
          // The refusal its reply carries (this command's catch below).
          const auto cause = ManagerCauseOf(error, "manager_command_rejected");
          PublishSceneChange(transaction, elapsed_ms(), "refused",
                             &cause.error, std::nullopt);
          throw;
        }
        const auto &result = *committed;
        if (result.success) {
          ClearCarriedObjectLostAfterCommit(transaction, detached);
          // The durable scene result remains authoritative if this projection
          // write fails. Periodic reconciliation republishes it, and exact
          // request replay returns the same owner result without a second
          // native scene effect.
          TryPublishLogicalScene();
        }
        // After the scene it names, so the stream carries that first.
        if (result.replay_status != core::RequestReplayStatusDTO::kReplayedExact)
          PublishSceneChange(
              transaction, duration_ms,
              result.success ? "succeeded"
              : result.projection_status ==
                      core::SceneProjectionCommitStatusDTO::kFailedProjectionUncertain
                  ? "unknown"
                  : "refused",
              result.error.has_value() ? &*result.error : nullptr,
              result.success && result.committed_projection_revision.has_value()
                  ? std::optional<std::uint64_t>(
                        result.committed_projection_revision->scene_revision
                            .revision_id)
                  : std::nullopt);
        // R8: F17 with this commit (or a later revision) precedes its result.
        if (result.success && result.committed_projection_revision.has_value())
          PushSceneRevisionFact();
        reply.Send(SceneCommitResponse(command, result));
        return false;
      }
      case CommandKind::kSceneOwnerRead: {
        const auto [projection, snapshot] =
            detail::ReadSceneOwnerView(scene_owner_);
        Require(snapshot != nullptr &&
                    snapshot->revision == projection.scene_revision,
                "logical-scene read crossed a projection revision");
        reply.Send(command.scene_resource_ids.empty()
                ? SceneOwnerReadResponse(projection, *snapshot)
                : SceneOwnerReadResponse(
                      projection, detail::SelectSceneResources(
                                      *snapshot, command.scene_resource_ids)));
        return false;
      }
      case CommandKind::kSceneCandidatePreview: {
        Require(command.scene_candidate_preview.has_value(),
                "decoded scene candidate command lacks its request");
        reply.Send(SceneCandidatePreviewResponse(
                            scene_owner_.PreviewResolvedSceneCandidate(
                                *command.scene_candidate_preview)));
        return false;
      }
      case CommandKind::kScenePoseQuery: {
        Require(command.expected_scene_projection.has_value() &&
                    !command.scene_resource_ids.empty(),
                "decoded scene pose query lacks its exact selection");
        // Resolve against the current projection. A newer revision of the
        // same Scene is the latest truth; only a lineage change refuses.
        const auto current = scene_owner_.CurrentProjectionRevision();
        if (!core::ProjectionIsSameOrForwardInLineage(
                current, *command.expected_scene_projection)) {
          reply.Send(ErrorResponse(
                  "scene_projection_changed",
                  "logical-scene projection changed before pose resolution"));
          return false;
        }
        std::vector<std::pair<core::SceneResourceId, core::Pose3DTO>> poses;
        poses.reserve(command.scene_resource_ids.size());
        for (const auto &scene_resource_id : command.scene_resource_ids) {
          const auto pose = scene_owner_.GetObjectPose(scene_resource_id);
          if (!pose.ok()) {
            const auto &error = pose.error();
            reply.Send(DetailedErrorResponse(
                    error.code.empty() ? "scene_pose_unavailable" : error.code,
                    error.message.empty()
                        ? "logical-scene object pose is unavailable"
                        : error.message,
                    error.details));
            return false;
          }
          poses.emplace_back(scene_resource_id, pose.value());
        }
        reply.Send(ScenePoseResponse(current, poses));
        return false;
      }
      case CommandKind::kSceneRuntimeOwnerRead: {
        const auto snapshot = scene_runtime_owner_.Snapshot();
        if (!snapshot.runtime_identity.has_value()) {
          reply.Send(ErrorResponse("scene_runtime_owner_unavailable",
                            "scene-runtime owner has no active identity"));
          return false;
        }
        reply.Send(SceneRuntimeOwnerReadResponse(
                            admission_.cell_id().value(), snapshot));
        return false;
      }
      case CommandKind::kSceneRuntimeObserverOpen: {
        Require(command.expected_scene_runtime_identity.has_value() &&
                    command.pose_source_id.has_value() &&
                    command.pose_source_epoch.has_value() &&
                    !command.pose_observer_bindings.empty(),
                "decoded scene-runtime observer open lacks identity");
        std::unique_lock source_lock(manager_source_mutex_);
        const auto snapshot = scene_runtime_owner_.Snapshot();
        if (!snapshot.runtime_identity.has_value() ||
            *snapshot.runtime_identity !=
                *command.expected_scene_runtime_identity) {
          source_lock.unlock();
          reply.Send(ErrorResponse(
                  "scene_runtime_identity_changed",
                  "scene-runtime observer targets an inactive runtime"));
          return false;
        }
        auto found = pose_observer_sessions_.find(*command.pose_source_id);
        if (found == pose_observer_sessions_.end() &&
            pose_observer_sessions_.size() >= kMaximumPoseObserverSessions) {
          source_lock.unlock();
          reply.Send(ErrorResponse("scene_runtime_observer_capacity_exhausted",
                            "pose observer session capacity is exhausted"));
          return false;
        }
        std::uint64_t source_epoch_order = 1U;
        if (found != pose_observer_sessions_.end()) {
          if (found->second.runtime_identity == *snapshot.runtime_identity &&
              found->second.source_epoch == *command.pose_source_epoch) {
            if (found->second.bindings != command.pose_observer_bindings) {
              source_lock.unlock();
              reply.Send(ErrorResponse(
                      "scene_runtime_observer_request_conflict",
                      "observer epoch identity was reused with changed "
                      "bindings"));
              return false;
            }
            source_epoch_order = found->second.source_epoch_order;
          } else {
            if (found->second.source_epoch_order >= 9007199254740991ULL) {
              source_lock.unlock();
              reply.Send(ErrorResponse("scene_runtime_observer_epoch_exhausted",
                                "pose observer epoch order is exhausted"));
              return false;
            }
            source_epoch_order = found->second.source_epoch_order + 1U;
          }
        }
        for (const auto &binding : command.pose_observer_bindings) {
          if (!binding.eligible) {
            continue;
          }
          for (const auto &[other_source_id, other_session] :
               pose_observer_sessions_) {
            if (other_source_id == *command.pose_source_id ||
                other_session.runtime_identity != *snapshot.runtime_identity) {
              continue;
            }
            const auto conflict = std::find_if(
                other_session.bindings.begin(), other_session.bindings.end(),
                [&](const PoseObserverBinding &other) {
                  return other.eligible && other.object_id == binding.object_id;
                });
            if (conflict != other_session.bindings.end()) {
              source_lock.unlock();
              reply.Send(ErrorResponse(
                      "scene_runtime_pose_writer_conflict",
                      "another observer session already declares the object "
                      "as collision-scene writable"));
              return false;
            }
          }
        }
        pose_observer_sessions_.insert_or_assign(
            *command.pose_source_id,
            PoseObserverSession{*snapshot.runtime_identity,
                                *command.pose_source_epoch, source_epoch_order,
                                command.pose_observer_bindings});
        const auto viewer_pose_failure = TryPublishViewerPoseSessionsLocked();
        source_lock.unlock();
        LogViewerPoseSessionFailure(viewer_pose_failure);
        status_board_.NotifyIfChanged();
        reply.Send(SceneRuntimeObserverOpenResponse(
                            admission_.cell_id().value(),
                            *snapshot.runtime_identity, *command.pose_source_id,
                            *command.pose_source_epoch, source_epoch_order,
                            command.pose_observer_bindings));
        return false;
      }
      case CommandKind::kSceneRuntimeObserve: {
        Require(command.expected_scene_runtime_identity.has_value() &&
                    command.pose_source_id.has_value() &&
                    command.pose_source_epoch.has_value() &&
                    command.pose_source_sequence.has_value() &&
                    command.pose_object_id.has_value() &&
                    command.pose_policy_id.has_value() &&
                    command.pose_lifetime_ns.has_value() &&
                    command.pose_payload_quality.has_value() &&
                    command.pose_eligible.has_value() &&
                    command.pose_payload.has_value(),
                "decoded scene-runtime observation is incomplete");
        std::unique_lock source_lock(manager_source_mutex_);
        const auto snapshot = scene_runtime_owner_.Snapshot();
        if (!snapshot.runtime_identity.has_value() ||
            *snapshot.runtime_identity !=
                *command.expected_scene_runtime_identity) {
          source_lock.unlock();
          reply.Send(ErrorResponse(
                  "scene_runtime_identity_changed",
                  "pose observation targets an inactive scene runtime"));
          return false;
        }
        const auto session =
            pose_observer_sessions_.find(*command.pose_source_id);
        if (session == pose_observer_sessions_.end() ||
            session->second.runtime_identity != *snapshot.runtime_identity ||
            session->second.source_epoch != *command.pose_source_epoch) {
          source_lock.unlock();
          reply.Send(ErrorResponse("scene_runtime_observer_session_stale",
                                        "pose observation does not match the "
                                        "active observer session"));
          return false;
        }
        const auto declared = std::lower_bound(
            session->second.bindings.begin(), session->second.bindings.end(),
            PoseObserverBinding{*command.pose_object_id,
                                *command.pose_policy_id, false});
        if (declared == session->second.bindings.end() ||
            declared->object_id != *command.pose_object_id ||
            declared->policy_id != *command.pose_policy_id ||
            (*command.pose_eligible && !declared->eligible) ||
            (*command.pose_eligible &&
             *command.pose_payload_quality != PoseSourceQuality::kGood)) {
          source_lock.unlock();
          reply.Send(ErrorResponse(
                  "scene_runtime_observation_not_declared",
                  "pose observation does not match its registered binding"));
          return false;
        }
        const PoseObservationKey observation_key{*command.pose_source_id,
                                                 *command.pose_object_id,
                                                 *command.pose_policy_id};
        auto replay = pose_observation_replays_.find(observation_key);
        std::optional<PoseObservationReplay> retained;
        if (replay != pose_observation_replays_.end() &&
            replay->second.observation.source_epoch_order ==
                session->second.source_epoch_order &&
            replay->second.observation.source_sequence ==
                *command.pose_source_sequence) {
          const auto &exact_record = replay->second;
          const bool exact =
              exact_record.runtime_identity == *snapshot.runtime_identity &&
              exact_record.requested_lifetime_ns == *command.pose_lifetime_ns &&
              exact_record.observation.source_epoch ==
                  *command.pose_source_epoch &&
              exact_record.observation.payload_quality == *command.pose_payload_quality &&
              exact_record.observation.eligible == *command.pose_eligible &&
              exact_record.observation.payload == *command.pose_payload;
          if (!exact) {
            source_lock.unlock();
            reply.Send(ErrorResponse("scene_runtime_observation_request_conflict",
                              "pose observation identity was reused with "
                              "changed intent"));
            return false;
          }
          retained = replay->second;
        } else {
          const auto observed_at = HostMonotonicNs();
          if (observed_at < 0 || *command.pose_lifetime_ns > static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max() - observed_at)) {
            source_lock.unlock();
            reply.Send(ErrorResponse(
                    "scene_runtime_observation_expiry_invalid",
                    "pose observation expiry exceeds the int64 clock range"));
            return false;
          }
          PoseSourceObservation observation{
              observation_key,
              *command.pose_source_epoch,
              session->second.source_epoch_order,
              *command.pose_source_sequence,
              observed_at,
              observed_at + static_cast<std::int64_t>(*command.pose_lifetime_ns),
              *command.pose_payload_quality,
              *command.pose_eligible,
              *command.pose_payload,
          };
          Require(last_active_bundle_ &&
                      last_active_bundle_->retained_bundle_id().value() ==
                          snapshot.runtime_identity->retained_bundle_id &&
                      last_active_bundle_->value()
                              .cell_graph.graph_revision.value() ==
                          snapshot.runtime_identity->graph_revision,
                  "pose observation has no exact current policy bundle");
          const auto acceptance = scene_runtime_owner_.ObservePose(
              observation,
              EffectivePosePolicy(*last_active_bundle_, observation.key));
          auto [stored, inserted] = pose_observation_replays_.insert_or_assign(
              observation_key,
              PoseObservationReplay{*snapshot.runtime_identity,
                                    *command.pose_lifetime_ns, observation,
                                    acceptance, std::nullopt, std::nullopt});
          static_cast<void>(inserted);
          retained = stored->second;
        }
        Require(retained.has_value(),
                "pose observation replay record was not retained");
        source_lock.unlock();
        auto &record = *retained;
        const bool applied_now = !record.application;
        if (!record.application) {
          const auto application = ResolvePoseApplication(
              record.runtime_identity, record.observation, record.acceptance);
          if (application.ok())
            record.application = application.value();
          {
            std::lock_guard lock(manager_source_mutex_);
            if (PoseReplayIsCurrentLocked(record)) {
              pose_observation_replays_.at(record.observation.key) = record;
            }
          }
          if (!application.ok()) {
            if (!record.publication_generation)
              record.publication_generation = PublishSceneRuntime(
                  static_cast<std::int64_t>(ElapsedNs()));
            {
              std::lock_guard lock(manager_source_mutex_);
              if (PoseReplayIsCurrentLocked(record))
                pose_observation_replays_.at(record.observation.key) = record;
            }
            reply.Send(ErrorResponse(application.error().code,
                                          application.error().message));
            return false;
          }
        }
        bool current = false;
        {
          std::lock_guard lock(manager_source_mutex_);
          current = PoseReplayIsCurrentLocked(record);
        }
        if (!current) {
          reply.Send(ErrorResponse("scene_runtime_observer_session_stale",
                                        "observer session changed during pose application"));
          return false;
        }
        if (applied_now && (record.application->status ==
                SceneRuntimePoseApplicationStatus::kCommitted ||
            record.application->status ==
                SceneRuntimePoseApplicationStatus::kAlreadyApplied ||
            record.application->status ==
                SceneRuntimePoseApplicationStatus::kUnchanged))
          RetainConfiguredPoseProviderOrigin(record.observation);
        if (applied_now && record.application->status ==
            SceneRuntimePoseApplicationStatus::kCommitted)
          TryPublishLogicalScene();
        if (!record.publication_generation)
          record.publication_generation =
              PublishSceneRuntime(static_cast<std::int64_t>(ElapsedNs()));
        {
          std::lock_guard lock(manager_source_mutex_);
          current = PoseReplayIsCurrentLocked(record);
          if (current)
            pose_observation_replays_.at(record.observation.key) = record;
        }
        if (!current) {
          reply.Send(ErrorResponse("scene_runtime_observer_session_stale",
                                        "observer session changed during pose publication"));
          return false;
        }
        reply.Send(SceneRuntimeObserveResponse(record.observation, record.acceptance,
                                        *record.application,
                                        *record.publication_generation));
        return false;
      }
      case CommandKind::kSceneRuntimeLatchBeforePlanning:
      case CommandKind::kSceneRuntimeLatchBetweenNodes: {
        const bool between_nodes =
            command.kind == CommandKind::kSceneRuntimeLatchBetweenNodes;
        Require(command.expected_scene_runtime_identity.has_value(),
                "decoded scene-runtime latch is incomplete");
        const auto owner = scene_runtime_owner_.Snapshot();
        if (!owner.runtime_identity.has_value() ||
            *owner.runtime_identity !=
                *command.expected_scene_runtime_identity) {
          reply.Send(ErrorResponse(
                  "scene_runtime_identity_changed",
                  "before-planning pose latch targets an inactive runtime"));
          return false;
        }
        const auto result = LatchBeforePlanningObservations(
            *command.expected_scene_runtime_identity,
            scene_owner_.CurrentProjectionRevision(),
            between_nodes ? "between_nodes" : "before_planning",
            command.scene_resource_ids);
        if (!result.ok()) {
          reply.Send(ErrorResponse(result.error().code,
                                                      result.error().message));
          return false;
        }
        reply.Send(SceneRuntimeBeforePlanningLatchResponse(
                *command.expected_scene_runtime_identity, result.value()));
        return false;
      }
      case CommandKind::kRunStartRead:
        if (command.run_start_read == "run_readiness") {
          // It reads the host, whose scene lane reads this command lane:
          // served off the lane, so the lane can answer the host meanwhile.
          QueueReadiness(std::move(reply), command.run_start_members);
          return false;
        }
        reply.Send(RunStartReadResponse(
            command.run_start_read,
            RunStartRead(command.run_start_read, command.run_start_members)));
        return false;
      case CommandKind::kShutdownRuntime:
        // The request is the first stop request; a later signal forces. The
        // stop sequence runs on the main thread, which answers the client
        // once it ended (OD-298 (a)).
        HandOverShutdown(reply.TakeClient());
        return true;
      }
    } catch (const ManagerPackageGenerationRestartRequired &error) {
      PublishPackageRestartRequired();
      reply.Send(DetailedErrorResponse(error.error().code,
                                            error.error().message,
                                            error.error().details));
    } catch (const std::exception &error) {
      reply.Send(CaughtErrorResponse(error, "manager_command_rejected"));
    } catch (...) {
      reply.Send(ErrorResponse("manager_command_rejected",
                                    "unknown Manager command failure"));
    }
    return false;
  }

  DaemonConfig config_;
  // Own the exact validated site document before constructing child adapters.
  std::optional<std::string> site_settings_document_;
  // Its device addresses: every component spec is derived with them.
  deployment::SiteFacts site_facts_;
  std::chrono::steady_clock::time_point started_at_;
  ManagerPackageGeneration package_generation_;
  DaemonLock daemon_lock_;
  // Minted once at Manager start, which is application start (OD-122 (1)).
  core::ApplicationStartId application_start_id_;
  std::string application_start_text_;
  // Counters minted per start (contracts 1.4, 1.16.1); memory only, no lock.
  std::atomic<std::uint64_t> next_apply_number_{0U};
  std::atomic<std::uint64_t> next_request_key_sequence_{0U};
  deployment::CanonicalEmptyRetainedBundleAdmission admission_;
  ManagerVerifiedPackageView verified_package_;
  component_manager::RetainedExecutionHostUnitAdapter execution_host_adapter_;
  // The one writer of the Manager's store files; declared before the stores,
  // which register their connections with it.
  manyforge::persistence::SqliteRecordWriter record_writer_;
  component_manager::ExternallyProvisionedManagerStores stores_;
  manyforge::scene::LogicalSceneOwner scene_owner_;
  OriginalManagerSceneMaintenanceAdapter original_manager_scene_maintenance_;
  SceneRuntimePoseProjector scene_runtime_pose_projector_;
  component_manager::DurableManagerActiveRuntimePlanSource plan_source_;
  component_manager::ManagerActiveRuntimeCoordinator active_runtime_;
  DaemonPlannedMaintenanceGate planned_maintenance_gate_;
  component_manager::ManagerPlannedMaintenanceCoordinator
      planned_maintenance_;
  // Guards retained runtime/source facts and observer session/replay maps
  // shared with the Apply progression lane. Never spans child transport IO.
  std::mutex manager_source_mutex_;
  bool kernel_apply_available_{};
  std::atomic<bool> scene_admission_reconciled_{false};
  std::optional<std::string> scene_admission_last_warning_;
  // The last line of a repeating failure, printed once per change or episode
  // (LogOnChange); each is used by one thread only: the command lane, the
  // main thread and the Apply progress lane.
  std::optional<std::string> periodic_reconcile_last_warning_;
  std::optional<std::string> outstanding_exchange_last_warning_;
  std::optional<std::string> apply_progression_last_warning_;
  std::optional<component_manager::ManagerActiveRuntimeConvergenceResult>
      last_runtime_;
  // The last Manager section value as built (without the outstanding
  // exchanges), and the outstanding exchanges the main thread last read.
  std::optional<CanonicalValue> last_manager_payload_;
  CanonicalValue::Array outstanding_exchanges_;
  std::shared_ptr<const deployment::RetainedBundle> last_active_bundle_;
  component_manager::ManagerNamedApplyCoordinator named_apply_;
  // Guarded by manager_source_mutex_. The active bundle's pose-source rows
  // and the provider origins of their configured bindings, updated after
  // actual pose commits.
  std::vector<ConfiguredPoseSource> configured_pose_sources_;
  std::map<PoseObservationKey, core::SceneObjectProviderEvidenceDTO>
      pose_provider_origins_;
  // Guarded by manager_source_mutex_: numbers each scene_runtime read, the
  // section's order key on the status board (OD-302).
  std::uint64_t scene_runtime_read_sequence_{};
  SceneRuntimeStateOwner scene_runtime_owner_;
  // OD-216: the four status sections in memory, served on the status
  // stream's own socket and threads; no file is written.
  core::ExecutionEventChangeSignal status_signal_;
  ManagerStatusBoard status_board_;
  ManagerStatusStream status_stream_;
  // The engine's link L2: one link per Manager lifetime, served by the
  // command lane (RunCommandLane).
  engine_link::EngineLinkReceiver engine_link_{
      engine_link::kManagerReceiver, application_start_text_,
      [this](engine_link::Request request) {
        RouteEngineRequest(std::move(request));
      }};
  // Command lane only: F17 on the held link (PushSceneRevisionFact).
  detail::SceneRevisionFact scene_revision_fact_;
  // Written by PublishLogicalScene (any thread, after a scene change) so the
  // command lane pushes F17 for a change it did not make; created in Run
  // before the lanes start.
  FileDescriptor scene_fact_wake_fd_;

  /// The scene element on L2 (contract §2, §3.1, §5.6), on the command lane:
  /// each request is the Manager command of the same name, its `members`
  /// the command's members, served by HandleCommand in arrival order, one at
  /// a time, as the one-shot socket's commands are. The element serves the
  /// scene commit (every scene node, attach with the holder frame the engine
  /// resolved, O14) and the scene reads; anything else is refused as the
  /// Manager refuses a command it does not decode.
  // ---- S1.10b: History (OD-416 D4) ----

  /// Opens the store in --historian-directory, its writer (OD-210) and
  /// `manager-history.sock` (history_link.hpp). Without the directory there
  /// is no History.
  void StartHistory() {
    if (config_.historian_directory.empty()) return;
    history_store_ = std::make_shared<SqliteEventHistoryStore>(
        config_.historian_directory, application_start_text_);
    history_losses_ = std::make_shared<ManagerHistoryStore>(history_store_);
    historian_ = std::make_unique<AsyncEventHistorian>(history_losses_);
    history_socket_ = std::make_unique<CommandSocket>(config_.manager_run_root,
                                                      kManagerHistorySocketName);
    history_server_ = std::make_unique<HistoryServer>(
        history_socket_->get(), history_store_, *historian_, history_losses_);
    history_server_->Start();
    // P4: the engine's records, read into the historian (S1.10b).
    records_reader_ = std::make_unique<detail::ProgramRecordsReader>(
        config_.manager_run_root, kRunRelayConnectLimit, application_start_text_,
        *historian_);
    records_reader_->Start();
  }

  /// After Headless stopped (EndApplication): the server ends its
  /// connections, the writer writes what is queued, the store closes.
  void CloseHistory() noexcept {
    if (records_reader_ != nullptr) records_reader_->Close();
    records_reader_.reset();
    if (history_server_ != nullptr) history_server_->Close();
    history_server_.reset();
    history_socket_.reset();
    if (historian_ != nullptr) historian_->Shutdown();
    historian_.reset();
    history_losses_.reset();
    if (history_store_ != nullptr) {
      try {
        history_store_->Close();
      } catch (...) {
        // Closing a store that cannot close: the process ends next.
      }
    }
    history_store_.reset();
  }

  // ---- S1.10: the run-start reads and the run-start check (OD-416) ----

  /// The projections' configuration, or nullopt when the Manager was
  /// started without the node environment (DaemonConfig::artifact_root).
  [[nodiscard]] std::optional<AppliedProgramProjectionConfig>
  RunStartProjectionConfig() const {
    if (config_.artifact_root.empty()) return std::nullopt;
    return AppliedProgramProjectionConfig{
        package_generation_.descriptor_bound_root(), config_.artifact_root,
        config_.node_catalog_path, config_.node_environment_manifest_path,
        admission_.cell_id().value(), "manager", application_start_text_};
  }

  [[noreturn]] static void RunStartProjectionUnavailable() {
    throw OperatorAlarmError(
        "node_environment_projection_unavailable",
        "the Manager was started without the node environment");
  }

  /// The runtime root of the Manager's own sections, as Headless's mirror
  /// carries them (OwnerRuntimeRoot): any thread; the board is one atomic
  /// view.
  [[nodiscard]] CanonicalValue OwnRuntimeRoot() const {
    const auto view = status_board_.Load();
    constexpr std::array<ManagerStatusSection, 3U> kSections{
        ManagerStatusSection::kManager, ManagerStatusSection::kLogicalScene,
        ManagerStatusSection::kSceneRuntime};
    std::array<std::optional<OwnedSectionValue>, 3U> sections;
    for (std::size_t slot = 0U; slot < kSections.size(); ++slot) {
      const auto &section =
          view->sections[static_cast<std::size_t>(kSections[slot])];
      if (section.generation == 0U || section.payload == nullptr) continue;
      sections[slot] = OwnedSectionValue{
          section.generation, section.observed_at_ns,
          content_identity::parse_canonical_json(
              *section.payload,
              content_identity::CanonicalJsonParseLimits{
                  content_identity::kMaximumCanonicalJsonBytes,
                  content_identity::kMaximumCanonicalJsonDepth,
                  content_identity::kMaximumCanonicalJsonNodes})};
    }
    const auto generation =
        view->sections[static_cast<std::size_t>(ManagerStatusSection::kManager)]
            .generation;
    return OwnerRuntimeRoot(std::max<std::uint64_t>(generation, 1U), sections);
  }

  /// One host read on its request socket (no attribution); a transport
  /// failure keeps its code.
  [[nodiscard]] CanonicalValue HostRead(const std::string_view command) const {
    try {
      return host_reads_.Host(command, {});
    } catch (const gateway::GatewayError &error) {
      throw core::TypedError(error.code(), error.what(), {}, error.producer());
    }
  }

  /// The host's component model, refused with the host's code when it
  /// cannot be read (as Headless read it).
  [[nodiscard]] CanonicalValue HostComponentModel() const {
    auto reply = HostRead("read_component_model");
    const auto *ok = reply.find_object_member("ok");
    if (ok != nullptr && ok->is_bool() && ok->as_bool()) return reply;
    std::string code = "execution_command_response_invalid";
    std::string message = "component model is unavailable";
    if (const auto *error = reply.find_object_member("error");
        error != nullptr && error->is_object()) {
      if (const auto *value = error->find_object_member("code");
          value != nullptr && value->is_string() && !value->as_string().empty())
        code = value->as_string();
      if (const auto *value = error->find_object_member("message");
          value != nullptr && value->is_string() && !value->as_string().empty())
        message = value->as_string();
    }
    throw OperatorAlarmError(code, message);
  }

  /// RunReadiness (D3) from the host's component model and control state,
  /// the applied status and the cycle facts: the reader's own (the engine,
  /// G2) or the newest relayed Program cycle.
  [[nodiscard]] CanonicalValue
  RunReadinessRead(const std::optional<CanonicalValue> &run_cycle) {
    const auto model = HostComponentModel();
    RunReadinessCycle cycle = RunCycleUnknown{"program_control_source_unavailable"};
    if (run_cycle.has_value()) {
      cycle = RunCycleFacts{
          run_cycle->find_object_member("state")->as_string(),
          run_cycle->find_object_member("resume_halt_allowed")->as_bool()};
    } else if (run_status_relay_ != nullptr) {
      const auto newest = run_status_relay_->Load();
      if (newest.program_cycle != nullptr) {
        cycle = RunCycleFactsOf(
            deployment::parse_strict_json_model_yaml(*newest.program_cycle).root());
      } else {
        // None held: ask for one; this read answers why there is none.
        run_status_relay_->RequestRead();
        cycle = RunCycleUnknown{newest.ever_received
                                    ? "program_control_source_unavailable"
                                    : "program_control_state_synchronizing"};
      }
    }
    CanonicalValue status(nullptr);
    if (relay_projections_ != nullptr) {
      try {
        status = relay_projections_->Take()->Status(OwnRuntimeRoot());
      } catch (const OperatorAlarmError &) {
        // Unknown applied status: no binding reason.
      }
    }
    const bool manual = ManualOperationResident(HostRead("control_state"));
    return RunReadiness(model, cycle, status, manual);
  }

  /// One run-start read (command lane only: lane_projection_ is its own).
  [[nodiscard]] CanonicalValue
  RunStartRead(const std::string &kind, const std::optional<CanonicalValue> &members) {
    if (kind == "cell_latch") {
      const auto model = HostComponentModel();
      const auto *latch = model.find_object_member("cell_latch");
      const auto *latched = latch != nullptr ? latch->find_object_member("latched")
                                             : nullptr;
      if (latched == nullptr || !latched->is_bool())
        throw OperatorAlarmError("execution_command_response_invalid",
                                 "component model cell_latch is invalid");
      return *latch;
    }
    if (kind == "run_readiness") return RunReadinessRead(members);
    const auto root = OwnRuntimeRoot();
    if (kind == "manager_status") return ManagerStatusProjection(root);
    if (kind == "manager_graph") return ManagerGraphProjection(root);
    if (lane_projection_ == nullptr) RunStartProjectionUnavailable();
    if (kind == "applied_selection") return lane_projection_->Selection(root, false);
    if (kind == "applied_status") return lane_projection_->Status(root, false);
    if (kind == "committed_activation")
      return lane_projection_->CommittedActivation(root, false);
    if (kind == "applied_program")
      return lane_projection_->Program(
          root, members->find_object_member("program_revision")->as_string());
    if (kind == "applied_binding")
      return lane_projection_->Binding(
          root, members->find_object_member("program_binding_id")->as_string());
    if (kind == "component_frame_lookup")
      return lane_projection_->ComponentFrameLookup(root, *members);
    if (kind == "retained_model_map")
      return lane_projection_->RetainedModelMap(
          root, members->find_object_member("retained_bundle_id")->as_string());
    return lane_projection_->NodeEnvironment(root);
  }

  /// The run-start check (D5) on a relay worker: what Headless checked before
  /// it sent a run start, in the same order and with the same refusals
  /// (producer detail::kRunStartRefusalProducer). Nullopt: relay it.
  [[nodiscard]] std::optional<std::string>
  CheckRunStart(const std::string_view request_bytes,
                const gateway::ProgramRunnerLink &engine) {
    const auto refusal = [](const std::string_view code, const std::string_view message,
                            CanonicalValue::Object details = {}) {
      return std::optional(detail::ProgramCommandRefusal(
          code, message, std::move(details), detail::kRunStartRefusalProducer));
    };
    try {
      if (relay_projections_ == nullptr) RunStartProjectionUnavailable();
      const auto envelope =
          deployment::parse_strict_json_model_yaml(request_bytes).root();
      const auto *request = envelope.find_object_member("request");
      const auto field = [&](const std::string_view name) {
        const auto *value =
            request != nullptr ? request->find_object_member(name) : nullptr;
        return value != nullptr ? *value : CanonicalValue(nullptr);
      };
      const auto get = [](const CanonicalValue &object, const std::string_view name) {
        const auto *value = object.is_object() ? object.find_object_member(name) : nullptr;
        return value != nullptr ? *value : CanonicalValue(nullptr);
      };
      auto projection = relay_projections_->Take();
      const auto root = OwnRuntimeRoot();
      const auto applied = projection->Selection(root);
      const auto source = get(applied, "source");
      if (!source.is_object() ||
          get(source, "record_digest") != field("expected_applied_record_digest") ||
          get(applied, "scenario_id") != field("scenario_id") ||
          get(applied, "source_document_digest") != field("source_document_digest"))
        return refusal("program_run_applied_selection_stale",
                       "Applied Program changed before Run admission");
      if (get(applied, "program_revision") != field("draft_program_revision"))
        return refusal("program_run_draft_applied_mismatch",
                       "authoritative Draft and Applied Program revisions differ");
      // Verify the exact Applied/engine/environment join before the effect.
      // A transition may leave a well-formed older engine offer briefly
      // visible; refusing it here keeps a retry entirely pre-admission.
      const auto environment = projection->NodeEnvironment(root);
      std::optional<CanonicalValue> availability;
      try {
        const auto reply = deployment::parse_strict_json_model_yaml(engine.Call(
            content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
                {"api_version",
                 CanonicalValue(std::string(gateway::kProgramCommandApiVersion))},
                {"command", CanonicalValue("node_availability")},
                {"request", NodeAvailabilityRequest(applied)},
            })))).root();
        const auto *ok = reply.find_object_member("ok");
        const auto *value = reply.find_object_member("value");
        if (ok != nullptr && ok->is_bool() && ok->as_bool() && value != nullptr &&
            value->is_object())
          availability = *value;
      } catch (const std::exception &) {
        // An absent or refusing engine offers nothing to join; the run
        // start itself then meets it (as Headless did).
      }
      if (availability.has_value())
        static_cast<void>(JoinNodeAvailability(environment, *availability, applied,
                                               projection->InstalledEnvironmentDigest()));
      return std::nullopt;
    } catch (const NodeAvailabilityRefusal &error) {
      return refusal(error.code(), error.what(), error.details());
    } catch (const OperatorAlarmError &error) {
      return refusal(error.code(), error.what());
    } catch (const std::exception &error) {
      return refusal("manager_command_rejected", error.what());
    }
  }

  // The `manager` element (S1.10, G1) serves the run-start reads of
  // manager_command v5 (O21) the same way: memory reads of the Manager's own
  // state (run readiness also reads the host's component model), with the
  // engine's own cycle facts as `run_readiness`'s members (G2).
  void RouteEngineRequest(engine_link::Request request) {
    // The revision now precedes every answer, the first one included (the
    // link may have been accepted in the same serving step).
    PushSceneRevisionFact();
    const auto refuse = [&](const std::string_view field, std::string message) {
      static_cast<void>(engine_link_.SendRefusal(
          request.request_id,
          engine_link::LinkError{
              std::string(core::kErrorRequestInvalidCode), std::move(message),
              {{std::string(field), CanonicalValue(std::string("invalid"))}},
              std::string(engine_link::kManagerReceiver.producer)}));
    };
    const auto *kind = request.element.size() == 1U &&
                               request.element.front().first == "kind" &&
                               request.element.front().second.is_string()
                           ? &request.element.front().second.as_string()
                           : nullptr;
    if (kind == nullptr || (*kind != "scene" && *kind != "manager"))
      return refuse("element",
                    "the Manager serves only the scene and manager elements");
    // Contract §3.2: `close_run` releases everything of the run at each
    // receiver. The scene element holds nothing run-scoped today, so it
    // checks the run and answers success (the cycle Reset waits for it).
    if (*kind == "scene" && request.command == "close_run") {
      const auto *run = request.members.size() == 1U &&
                                request.members.front().first == "program_run_id" &&
                                request.members.front().second.is_number()
                            ? &request.members.front().second
                            : nullptr;
      if (run == nullptr || run->as_number() < 1.0 ||
          run->as_number() != static_cast<double>(static_cast<std::uint64_t>(run->as_number())))
        return refuse("members", "close_run names exactly one program_run_id");
      static_cast<void>(engine_link_.SendResult(request.request_id, {}));
      return;
    }
    // OD-427: a known simulation reset's between-nodes latch (the runner's
    // `latch_between_nodes`: the runtime identity, then the fenced latch).
    if (*kind == "scene" && request.command != "scene_commit" &&
        request.command != "scene_owner_read" &&
        request.command != "scene_pose_query" &&
        request.command != "scene_runtime_owner_read" &&
        request.command != "scene_runtime_latch_between_nodes")
      return refuse("command", "the scene element does not serve this command");
    if (*kind == "manager" &&
        std::find(kRunStartReads.begin(), kRunStartReads.end(),
                  request.command) == kRunStartReads.end())
      return refuse("command", "the manager element serves the run-start reads");
    for (const auto &[name, value] : request.members)
      if (name == "api_version" || name == "command")
        return refuse("members", "members repeat the envelope");
    CanonicalValue::Object root = std::move(request.members);
    root.emplace_back("api_version",
                      CanonicalValue(std::string(kManagerCommandApiVersion)));
    root.emplace_back("command", CanonicalValue(request.command));
    std::string packet;
    try {
      packet = content_identity::canonical_json(CanonicalValue(std::move(root)));
    } catch (const std::exception &error) {
      return refuse("members", error.what());
    }
    if (packet.size() > kMaximumCommandBytes) {
      static_cast<void>(engine_link_.SendRefusal(
          request.request_id,
          engine_link::LinkError{
              "manager_command_oversized",
              "the scene request exceeds the Manager command bound", {},
              std::string(engine_link::kManagerReceiver.producer)}));
      return;
    }
    CommandReply reply(engine_link_, request.request_id);
    static_cast<void>(HandleCommand(packet, reply));
  }
  // OD-400: the `scene_changes` section's records; command strand only. The
  // whole section always fits one status frame (1 KiB for its envelope).
  static_assert(detail::kSceneChangesPayloadMaximumBytes + 1024U <=
                ManagerStatusStream::kMaximumFrameBytes);
  detail::SceneChangeRing scene_changes_;
  // OD-295 (3)(a): two liveness lanes. The Runner lane renews the Program
  // Runner; the host-liveness lane renews the native receivers and is the
  // only one to publish liveness and readiness to the Kernel. They meet only
  // in the fields below, under manager_liveness_lane_mutex_: a leaf lock,
  // held for memory-only work and never across I/O or another lock.
  std::mutex manager_liveness_lane_mutex_;
  // Wakes the Runner lane.
  std::condition_variable manager_liveness_lane_condition_;
  // Wakes the host-liveness lane.
  std::condition_variable manager_host_liveness_condition_;
  std::optional<NativeManagerLivenessSnapshot> manager_liveness_snapshot_;
  std::uint64_t manager_liveness_readiness_barrier_{};
  std::uint64_t manager_liveness_wake_generation_{};
  bool manager_liveness_force_closed_{true};
  bool manager_liveness_lane_stop_{};
  std::optional<core::ActiveBundlePublicationReceiptDTO>
      manager_liveness_superseded_publication_;
  // Runner lane -> host-liveness lane: the latest attempt not yet taken.
  std::optional<RunnerLivenessAttempt> manager_liveness_runner_attempt_;
  // Host-liveness lane -> Runner lane.
  std::optional<ReconciledRequiredSet> manager_liveness_reconciled_set_;
  // Apply-lane requests and the host-liveness lane's results, observed by
  // the Apply lane as events (OD-295 (3)(a)).
  std::uint64_t manager_liveness_renewal_requested_{};
  std::uint64_t manager_liveness_renewal_completed_{};
  std::uint64_t manager_liveness_close_requested_{};
  std::uint64_t manager_liveness_close_completed_{};
  bool manager_liveness_close_result_{};
  // The close the Apply lane posted and has not picked up yet; 0 = none.
  std::uint64_t manager_liveness_apply_close_request_{};
  std::optional<SuccessfulManagerRenewal> successful_manager_renewal_;
  bool manager_liveness_runner_contact_lost_{};
  std::thread manager_liveness_lane_;
  std::thread manager_host_liveness_lane_;
  // Runner lane only.
  std::uint64_t manager_heartbeat_sequence_{};
  // Readable once the Runner lane stops: ends its Runner exchange (OD-296 (a)).
  FileDescriptor runner_lane_stop_fd_;
  // The Program Runner exchanges outstanding now; information only (OD-296).
  mutable ProgramRunnerExchangeBoard runner_exchanges_;
  // Host-liveness lane only, from here to program_runner_contact_loss_.
  // Log-only.
  std::optional<std::string> manager_liveness_last_warning_;
  std::optional<std::string> heartbeat_settlement_last_warning_;
  std::optional<core::CellAdmissionReadinessSnapshotDTO>
      last_submitted_readiness_;
  // Alarm evidence only. It does not alter readiness selection.
  std::optional<core::ProgramCycleStatusDTO> established_program_cycle_status_;
  /// The accepted Reset whose carried-object-lost signals were cleared.
  std::optional<core::RequestKey> cleared_reset_request_key_;
  std::optional<core::ProgramRunnerContactLossDTO> program_runner_contact_loss_;
  /// OD-418 (3): the silent-engine judgement (runner lane) and its M1 gate.
  detail::EngineSilence engine_silence_;
  std::mutex apply_progress_lane_mutex_;
  std::condition_variable apply_progress_lane_condition_;
  bool apply_progress_lane_stop_{};
  bool apply_progress_requested_{};
  std::optional<core::NamedApplyPublicationTransactionDTO> apply_settlement_retry_requested_;
  // Apply progression lane only: the references the activation content
  // collection already read (empty at start, so the first one reads all).
  deployment::ActivationContentReferences activation_content_references_;
  /// The active Apply's captured scene meshes (URI to content digest), kept
  /// in memory: set when a publication is installed or found at start, read
  /// by scene commits and content collection without touching the journal
  /// (OD-118). Replaced whole, never mutated; a newer publication generation
  /// always wins.
  struct ActiveSceneMeshes final {
    std::uint64_t publication_generation{0U};
    SceneMeshTable table;
  };
  std::atomic<std::shared_ptr<const ActiveSceneMeshes>> active_scene_meshes_{
      std::make_shared<const ActiveSceneMeshes>()};
  // Main thread only: the last late-host episode that got its Stop.
  // LogExecutionHostLateReply: the outstanding exchange seen at the last
  // tick, and the one logged (main thread only).
  std::uint64_t late_reply_seen_episode_{};
  // PublishOutstandingExchanges (main thread only): the exchange seen at the
  // last tick per peer and the start published for it.
  struct OutstandingSeen final {
    std::uint64_t episode{};
    std::int64_t since_ns{};
  };
  OutstandingSeen host_outstanding_seen_;
  OutstandingSeen runner_outstanding_seen_;
  std::optional<std::pair<std::uint64_t, std::string>> late_reply_logged_;
  // Main thread only (OD-187): a stop step did not complete (a process
  // killed, the host's exit not clean, the Halt not complete), and whether
  // the forced step was logged.
  bool stop_incomplete_{};
  bool stop_forced_logged_{};
  // Main thread only: the first application-ending event, until
  // WriteApplicationEnd writes it.
  std::optional<ApplicationEnd> application_end_;
  std::thread apply_progress_lane_;
  // OD-298 (a): the command lane, and what it hands to the main thread under
  // command_lane_mutex_ (a leaf lock, memory only). main_wake_fd_ wakes the
  // main thread for a hand-over.
  std::thread command_lane_;
  FileDescriptor main_wake_fd_;
  std::mutex command_lane_mutex_;
  std::optional<std::string> command_lane_failure_;
  std::optional<FileDescriptor> shutdown_client_;
  std::map<std::string, PoseObserverSession> pose_observer_sessions_;
  std::vector<DeploymentCandidateReceipt> deployment_candidate_receipts_;
  std::map<PoseObservationKey, PoseObservationReplay> pose_observation_replays_;
  // S1.10: the run-start reads. host_reads_ reads the host's component
  // model and control state (no attribution, one request per connection);
  // lane_projection_ is the command lane's own; relay_projections_ serve
  // the run relay's workers. run_status_relay_ lives in Run's frame while
  // the lanes run (set before they start, cleared after they stop).
  gateway::Gateway host_reads_{gateway::GatewayConfig{
      config_.execution_run_root, std::nullopt,
      gateway::AttributionTransport::kInternal}};
  std::unique_ptr<AppliedProgramProjection> lane_projection_{
      RunStartProjectionConfig().has_value()
          ? std::make_unique<AppliedProgramProjection>(*RunStartProjectionConfig())
          : nullptr};
  std::unique_ptr<AppliedProjectionPool> relay_projections_{
      RunStartProjectionConfig().has_value()
          ? std::make_unique<AppliedProjectionPool>(*RunStartProjectionConfig())
          : nullptr};
  detail::ManagerRunStatusRelay *run_status_relay_{};
  CommandSocket *command_socket_{};
  CommandSocket *engine_socket_{};
  // Run readiness (D3) reads the host, and the host's scene-read lane reads
  // the command lane: the readiness worker serves it, never the lane. The
  // lane queues the read with its reply and sends the answer once the worker
  // handed it back (it wakes the lane through scene_fact_wake_fd_). A leaf
  // lock, held for the queues only.
  struct ReadinessRead {
    CommandReply reply;
    std::optional<CanonicalValue> members;
  };
  struct ReadinessAnswer {
    CommandReply reply;
    CanonicalValue response;
  };
  std::mutex readiness_mutex_;
  std::condition_variable_any readiness_wake_;
  std::deque<ReadinessRead> readiness_reads_;
  std::vector<ReadinessAnswer> readiness_answers_;

  void QueueReadiness(CommandReply reply, std::optional<CanonicalValue> members) {
    {
      const std::lock_guard lock(readiness_mutex_);
      readiness_reads_.push_back(ReadinessRead{std::move(reply), std::move(members)});
    }
    readiness_wake_.notify_one();
  }

  void RunReadinessWorker(const std::stop_token stop) {
    for (;;) {
      std::optional<ReadinessRead> read;
      {
        std::unique_lock lock(readiness_mutex_);
        if (!readiness_wake_.wait(lock, stop, [this] { return !readiness_reads_.empty(); }))
          return;
        read.emplace(std::move(readiness_reads_.front()));
        readiness_reads_.pop_front();
      }
      CanonicalValue response(nullptr);
      try {
        response = RunStartReadResponse("run_readiness", RunReadinessRead(read->members));
      } catch (const std::exception &error) {
        response = CaughtErrorResponse(error, "manager_command_rejected");
      } catch (...) {
        response = ErrorResponse("manager_command_rejected", "unknown Manager command failure");
      }
      {
        const std::lock_guard lock(readiness_mutex_);
        readiness_answers_.push_back(ReadinessAnswer{std::move(read->reply), std::move(response)});
      }
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto io_result = ::write(scene_fact_wake_fd_.get(), &one, sizeof(one));
    }
  }

  /// Command lane: the answers the worker handed back.
  void SendReadinessAnswers() noexcept {
    std::vector<ReadinessAnswer> answers;
    {
      const std::lock_guard lock(readiness_mutex_);
      answers.swap(readiness_answers_);
    }
    for (auto &answer : answers)
      answer.reply.Send(answer.response);
  }
  // Command lane only (S1.10): one-shot replies whose continuation packets
  // wait for their client.
  std::vector<PendingReply> pending_replies_;
  // S1.10b: History's store, its writer and its server (main thread only:
  // opened in the constructor, closed in the destructor).
  std::shared_ptr<SqliteEventHistoryStore> history_store_;
  // The historian's store: both writers' losses mark the coverage.
  std::shared_ptr<ManagerHistoryStore> history_losses_;
  std::unique_ptr<AsyncEventHistorian> historian_;
  std::unique_ptr<CommandSocket> history_socket_;
  std::unique_ptr<HistoryServer> history_server_;
  // P4's reader (S1.10b); Ready() is called by the Runner liveness lane.
  std::unique_ptr<detail::ProgramRecordsReader> records_reader_;
  // Declared last, so it is destroyed first: its children stop before the
  // execution host (build spec 3.3 item 5).
  ApplicationProcessSupervisor application_processes_;
};

std::uint64_t ParsePeriod(const std::string_view value) {
  Require(!value.empty(), "reconciliation period cannot be empty");
  std::uint64_t result = 0U;
  for (const char digit : value) {
    Require(digit >= '0' && digit <= '9',
            "reconciliation period must be decimal");
    const auto next = static_cast<std::uint64_t>(digit - '0');
    Require(result <= (std::numeric_limits<std::uint64_t>::max() - next) / 10U,
            "reconciliation period overflows");
    result = result * 10U + next;
  }
  return result;
}

DaemonConfig ParseArguments(const int argc, char **argv) {
  DaemonConfig config;
  bool install = false;
  bool activation = false;
  bool admission = false;
  bool manager = false;
  bool manager_run = false;
  bool execution_state = false;
  bool execution_run = false;
  bool program_runner_liveness = false;
  bool period = false;
  bool site_settings = false;
  bool processes = false;
  bool artifact = false;
  bool catalog = false;
  bool manifest = false;
  bool historian = false;
  for (int index = 1; index < argc; index += 2) {
    Require(index + 1 < argc, "every option requires one value");
    const std::string_view option(argv[index]);
    const std::string value(argv[index + 1]);
    if (option == "--install-root" && !install) {
      config.install_root = value;
      install = true;
    } else if (option == "--activation-root" && !activation) {
      config.activation_root = value;
      activation = true;
    } else if (option == "--canonical-empty-admission-filename" && !admission) {
      config.canonical_empty_admission_filename = value;
      admission = true;
    } else if (option == "--manager-state-root" && !manager) {
      config.manager_state_root = value;
      manager = true;
    } else if (option == "--manager-run-root" && !manager_run) {
      config.manager_run_root = value;
      manager_run = true;
    } else if (option == "--execution-state-root" && !execution_state) {
      config.execution_state_root = value;
      execution_state = true;
    } else if (option == "--execution-run-root" && !execution_run) {
      config.execution_run_root = value;
      execution_run = true;
    } else if (option == "--program-runner-liveness-socket" &&
               !program_runner_liveness) {
      config.program_runner_liveness_socket = value;
      program_runner_liveness = true;
    } else if (option == "--site-settings" && !site_settings) {
      Require(!value.empty(), "--site-settings requires one explicit path");
      config.site_settings_path = value;
      site_settings = true;
    } else if (option == "--historian-directory" && !historian) {
      config.historian_directory = value;
      historian = true;
    } else if (option == "--artifact-root" && !artifact) {
      config.artifact_root = value;
      artifact = true;
    } else if (option == "--node-catalog-path" && !catalog) {
      config.node_catalog_path = value;
      catalog = true;
    } else if (option == "--node-environment-manifest-path" && !manifest) {
      config.node_environment_manifest_path = value;
      manifest = true;
    } else if (option == "--application-processes" && !processes) {
      config.application_processes_path = value;
      processes = true;
    } else if (option == "--reconciliation-period-ms" && !period) {
      config.reconciliation_period =
          std::chrono::milliseconds(ParsePeriod(value));
      period = true;
    } else {
      Fail("unknown or duplicate option " + std::string(option));
    }
  }
  Require(
      install && manager && manager_run && execution_state && execution_run &&
          processes,
      "--install-root, --manager-state-root, --manager-run-root, "
      "--execution-state-root, --execution-run-root and "
      "--application-processes are required");
  return config;
}

void InstallSignalHandlers() {
  struct sigaction action {};
  action.sa_handler = HandleStopSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  if (::sigaction(SIGINT, &action, nullptr) != 0 ||
      ::sigaction(SIGTERM, &action, nullptr) != 0) {
    FailErrno("install Manager daemon stop signal handlers");
  }
  struct sigaction ignore {};
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  if (::sigaction(SIGPIPE, &ignore, nullptr) != 0) {
    FailErrno("ignore SIGPIPE in Manager daemon");
  }
}

} // namespace

std::string EncodeManagerStartupError(const manyforge::core::ErrorDTO &error) {
  manyforge::content_identity::CanonicalValue::Object details;
  details.reserve(error.details.size());
  for (const auto &[key, value] : error.details) {
    details.emplace_back(key,
                         manyforge::content_identity::CanonicalValue(value));
  }
  return manyforge::content_identity::canonical_json(
      manyforge::content_identity::CanonicalValue(
          manyforge::content_identity::CanonicalValue::Object{
              {"code", manyforge::content_identity::CanonicalValue(error.code)},
              {"details",
               manyforge::content_identity::CanonicalValue(std::move(details))},
              {"message",
               manyforge::content_identity::CanonicalValue(error.message)},
          }));
}

} // namespace manyforge::headless

int main(int argc, char **argv) {
  manyforge::core::SetProcessRole("manager");
  manyforge::core::InstallCrashEvidence();
  try {
    manyforge::headless::InstallSignalHandlers();
    manyforge::headless::ManagerDaemon daemon(
        manyforge::headless::ParseArguments(argc, argv));
    return daemon.Run();
  } catch (const manyforge::component_manager::ManagerStateMarkerError &error) {
    std::cerr << manyforge::headless::EncodeManagerStartupError(error.error())
              << '\n';
    return 70;
  } catch (const manyforge::headless::ManagerPreviousRunError &error) {
    std::cerr << manyforge::headless::EncodeManagerStartupError(error.error())
              << '\n';
    return 70;
  } catch (const std::exception &error) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             error.what());
    return 70;
  } catch (...) {
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             "Manager daemon failed with an unknown error");
    return 71;
  }
}
