#include "application_process_supervisor.hpp"
#include "manyforge_headless/cell_admission_readiness_reducer.hpp"
#include "manyforge_headless/manager_package_generation.hpp"
#include "manyforge_headless/owner_publication.hpp"
#include "manyforge_headless/scene_runtime_pose_projector.hpp"
#include "manyforge_headless/scene_runtime_state_owner.hpp"
#include "manager_local_exchange_internal.hpp"
#include "manager_records_reader_internal.hpp"
#include "engine_silence_internal.hpp"
#include "manager_program_state_internal.hpp"
#include "manager_run_relay_internal.hpp"
#include "manyforge_headless/applied_program_projection.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/gateway_events.hpp"
#include "manyforge_headless/history_link.hpp"
#include "manyforge_headless/manager_change_records.hpp"
#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/run_readiness.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"
#include "manager_status_stream.hpp"
#include "program_runner_publisher_fault_internal.hpp"
#include "command_lane_schedule_internal.hpp"
#include "scene_admission_reconciliation_internal.hpp"
#include "scene_change_record_internal.hpp"
#include "scene_revision_fact_internal.hpp"
#include "scene_transaction_link_decode.hpp"
#include "manager_link_refusal_internal.hpp"
#include "manager_candidate_receipts_internal.hpp"
#include "manager_command_clients.hpp"
#include "manager_urgent_link.hpp"
#include <manyforge_deployment/execution_runtime_contract.hpp>

#include <manyforge_component_manager/canonical_empty_bootstrap_coordinator.hpp>
#include <manyforge_component_manager/manager_problem.hpp>
#include <manyforge_component_manager/durable_store_set.hpp>
#include <manyforge_component_manager/execution_host_exit.hpp>
#include <manyforge_component_manager/manager_active_runtime_coordinator.hpp>
#include <manyforge_component_manager/manager_liveness_transport.hpp>
#include <manyforge_component_manager/manager_named_apply_coordinator.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/cell_collision_rule_members.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/perception_component.hpp>
#include <manyforge_collision/mesh_file_topology.hpp>
#include <manyforge_deployment/activation_content_collection.hpp>
#include <manyforge_deployment/prepared_activation_repository.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>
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
#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/execution_command_encode.generated.hpp>
#include <manyforge_link_schema/execution_events_encode.generated.hpp>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/l2_link_generated.h>
#include <manyforge_link_schema/p3_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>

#include <flatbuffers/flatbuffers.h>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <manyforge_scene/logical_scene_owner.hpp>
#include <manyforge_scene/logical_scene_value_codec.hpp>
#include <manyforge_scene/scene_transaction_codec.hpp>
#include <manyforge_scene/scene_transaction_rules.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/resource.h>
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
#include <cmath>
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
    "manyforge.manager_command.v6";

constexpr std::string_view kManagerCommandResponseApiVersion =
    "manyforge.manager_command_response.v3";
// The owner named by a Manager response error unless a typed cause names
// another producer (for example a forwarded Kernel refusal).
constexpr std::string_view kManagerProducer = "component_manager";

/// The scene-runtime operation's refusal (its code and arm, built by the
/// caller) with the caught lower-level failure as its typed cause (C18). A
/// scene-owner refusal carries its typed problem, which the Manager's command
/// boundary names `manager_command_rejected`; a typed inner error crosses
/// whole, as itself.
core::ErrorDTO SceneRuntimeFailureFromException(core::ErrorDTO error,
                                                const std::exception &caught) {
  if (const auto *scene = dynamic_cast<const SceneRuntimeStateError *>(&caught)) {
    core::SetCause(error,
                   core::ProblemError(scene->problem())
                       .AsError<link::ErrorDetailsComponentActionT>(
                           "manager_command_rejected", std::nullopt,
                           kManagerProducer));
    return error;
  }
  core::SetCause(
      error, component_manager::ManagerCauseOf<link::ErrorDetailsComponentActionT>(
                 caught, "manager_command_rejected", kManagerProducer));
  return error;
}
/// A deployment verification read under a Manager boundary's own code: a
/// typed deployment refusal becomes `code` with it as cause (C18), as the
/// boundary re-coded the former text refusals. Other failures pass as they are.
template <class Read>
decltype(auto) UnderBoundaryCode(const std::string_view code, Read &&read) {
  try {
    return std::forward<Read>(read)();
  } catch (const core::TypedError &inner) {
    auto outer = core::MakeError(code);
    outer.producer = std::string(kManagerProducer);
    core::SetCause(outer, inner.error());
    throw core::TypedError(std::move(outer));
  }
}

/// The typed error of one caught failure at a Manager boundary: a deployment
/// contract refusal keeps its own code and typed members; a scene-owner
/// refusal carries its typed problem; everything else is `ManagerCauseOf` (a
/// typed error whole, a problem as `fallback_code`'s `problem` member, any
/// other exception's text as marked external text).
template <class Arm = link::ErrorDetailsValidationProblemT>
[[nodiscard]] core::ErrorDTO BoundaryErrorOf(
    const std::exception &error, const std::string_view fallback_code,
    const std::string_view producer = kManagerProducer) {
  // OD-549 (3): the kept diagnostics (at most the record's bound, first of
  // each (code, component) first) and the total; carriers cut it lean.
  if (const auto *refusal =
          dynamic_cast<const deployment::ProgramReferenceValidationRefusal *>(&error);
      refusal != nullptr)
    return deployment::program_reference_refusal_error(
        refusal->diagnostics(), detail::kRecordedReferenceDiagnosticsLimit, producer);
  if (const auto *program =
          dynamic_cast<const deployment::ProgramContractError *>(&error);
      program != nullptr && !program->code().empty()) {
    if (const auto &format = program->unsupported_format();
        format.has_value()) {
      link::ErrorDetailsLinkVersionT details;
      details.actual_api_version = format->actual_api_version;
      details.supported_api_version = format->supported_api_version;
      auto out = core::MakeError(program->code(), std::move(details));
      out.producer = std::string(producer);
      return out;
    }
    if (const auto &timing = program->node_timing_unsupported();
        timing.has_value()) {
      link::ErrorDetailsProgramNodeT details;
      details.node_id = timing->node_id;
      details.instance_id = timing->instance_id;
      details.timing = timing->timing;
      details.accepted = timing->accepted;
      auto out = core::MakeError(program->code(), std::move(details));
      out.producer = std::string(producer);
      return out;
    }
    auto out = core::MakeError(program->code());
    out.producer = std::string(producer);
    return out;
  }
  if (const auto *gateway_error =
          dynamic_cast<const gateway::GatewayError *>(&error))
    return gateway_error->error();
  if (const auto *scene = dynamic_cast<const SceneRuntimeStateError *>(&error)) {
    return core::ProblemError(scene->problem())
        .AsError<Arm>(fallback_code, std::nullopt, producer);
  }
  return component_manager::ManagerCauseOf<Arm>(error, fallback_code,
                                                producer);
}

constexpr std::string_view kManagerSocketFileName = "manager-command.sock";
constexpr std::string_view kManagerDaemonLockFileName = ".manager-daemon.lock";
// The P3 policy's identity (p3.fbs P3PolicyId / P3PolicyRevision, their JSON
// names), as the Kernel's liveness DTOs carry it.
constexpr std::string_view kProgramRunnerLivenessPolicyId =
    "manyforge.program-runner.manager-presence.v1";
constexpr std::string_view kProgramRunnerLivenessPolicyRevision = "1";
constexpr std::size_t kMaximumKernelStopResponseBytes = 1024U * 1024U;
// A scene request packet plus its envelope.
constexpr std::size_t kMaximumCommandBytes = 264U * 1024U;
// The largest scene the owner commits plus its response envelope.
constexpr std::size_t kMaximumResponseBytes =
    scene::kMaximumLogicalSceneSnapshotBytes + 16U * 1024U;
// One identity bound with the links (OD-487 item 27; OD-507 (P7)): the
// Manager command's identity members are `capacity: "identity"`.
constexpr std::size_t kMaximumCommandIdentityBytes =
    static_cast<std::size_t>(link::TextCapacity::identity);
// The run relays' connect limit to the engine's sockets (S1.10): only the
// connect is limited (OD-214), as Headless's link limited it.
constexpr std::chrono::milliseconds kRunRelayConnectLimit{10000};
constexpr std::size_t kMaximumScenePoseQueryResources = 128U;
constexpr std::uint64_t kMaximumPoseObservationLifetimeNs =
    60ULL * 1000ULL * 1000ULL * 1000ULL;
constexpr std::size_t kRandomTokenBytes = 16U;
constexpr std::size_t kSocketBacklog = 16U;
/// The main loop's status tick (OD-216): each one shows the status stream's
/// readers that the loop runs. Fixed, independent of the reconcile retry
/// period, so a long one never reads as a Manager that does not answer.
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
/// The Manager's forced-stop eventfd while the daemon lives, -1 otherwise
/// (OD-497 (20) M15): written once the stop is forced (StopForceRequested),
/// so the stop's waits that outlive the abandon signal (the Halt, the
/// processes' exits) end on it at once.
std::atomic<int> g_stop_forced_fd{-1};

void SignalStopForcedIfDue() noexcept;

void HandleStopSignal(int) {
  const int saved_errno = errno;
  g_stop_requested = 1;
  g_stop_signal_count.fetch_add(1U);
  // One eventfd write: async-signal-safe. A later signal only adds to the
  // counter; the waits see it as already written.
  if (const int fd = g_abandon_signal_fd.load(std::memory_order_acquire);
      fd >= 0) {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result = ::write(fd, &one, sizeof(one));
  }
  SignalStopForcedIfDue();
  errno = saved_errno;
}

/// True once a second stop request came while the stop sequence runs: the
/// remaining processes are then ended (OD-187 (1)). Memory reads only.
[[nodiscard]] bool StopForceRequested() noexcept {
  if (!g_stop_sequence_running.load()) return false;
  const auto requests =
      g_stop_signal_count.load() + (g_stop_started_by_command.load() ? 1U : 0U);
  return requests >= 2U;
}

/// Writes the forced-stop eventfd once the stop is forced: from the signal
/// handler (async-signal-safe: atomic loads and one eventfd write) and when
/// the stop sequence starts (requests that came before it). Sequentially
/// consistent with the handler's count, so neither side misses the other.
void SignalStopForcedIfDue() noexcept {
  if (!StopForceRequested()) return;
  if (const int fd = g_stop_forced_fd.load(); fd >= 0) {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result = ::write(fd, &one, sizeof(one));
  }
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
/// (`manyforge.application_end.v2`): how the application ended, written once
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

/// OD-589 (e): the first typed failure of the stop step `history_delivery`
/// (the clean shutdown's delivery of the final operation records to
/// History). `peer_exit`: a required peer ended first (its role and the
/// actual link error); `chain_break`: a written operation record whose
/// predecessor is not W (the expected and the received predecessor at the
/// record's position); `writer_loss`: an operation record the writer could
/// not write (its position and the historian's cause); `forced`: a second
/// stop request (the step it forced); `host_final_export_failed`: the
/// execution host sealed its journal but its final export through the seal
/// did not succeed (its exit status 86; role `execution_host` and the typed
/// exit error, OD-598 (3)).
struct HistoryDeliveryFailure final {
  enum class Cause { kPeerExit, kChainBreak, kWriterLoss, kForced, kHostFinalExportFailed };
  explicit HistoryDeliveryFailure(const Cause cause_in,
                                  std::optional<std::string> role_in = std::nullopt) noexcept
      : cause(cause_in), role(std::move(role_in)) {}
  Cause cause;
  std::optional<std::string> role;
  std::optional<core::ErrorDTO> error;
  std::optional<std::uint64_t> position;
  std::optional<std::uint64_t> expected_predecessor;
  std::optional<std::uint64_t> received_predecessor;
  std::optional<std::string> forced_step;
};

[[nodiscard]] std::string_view HistoryDeliveryCauseText(
    const HistoryDeliveryFailure::Cause cause) noexcept {
  switch (cause) {
    case HistoryDeliveryFailure::Cause::kPeerExit: return "peer_exit";
    case HistoryDeliveryFailure::Cause::kChainBreak: return "chain_break";
    case HistoryDeliveryFailure::Cause::kWriterLoss: return "writer_loss";
    case HistoryDeliveryFailure::Cause::kForced: return "forced";
    case HistoryDeliveryFailure::Cause::kHostFinalExportFailed: return "host_final_export_failed";
  }
  return "forced";
}

/// The first application-ending event, held in memory until it is written.
struct ApplicationEnd final {
  /// "process_exit", "stop_signal", "shutdown_runtime", "manager_failure",
  /// "execution_host_stream_lost" (OD-470 (bk) 134) or "urgent_link_lost"
  /// (OD-541 (5)).
  std::string_view ended_by;
  std::optional<ApplicationEndProcess> process;
  /// Why, when no process exit says it: the typed failure, for its History
  /// record (`application_end_cause`).
  std::optional<core::ErrorDTO> cause;
  /// UTC, ISO-8601 with milliseconds and `Z` (the launcher reads the
  /// marker file's text and converts it).
  std::string ended_at_wall;
};

/// The application-end marker's time: UTC, milliseconds
/// (`2026-12-08T10:00:00.000Z`).
std::string MarkerUtcText(const std::chrono::system_clock::time_point time) {
  const auto milliseconds =
      std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
  const auto seconds = static_cast<std::time_t>(milliseconds / 1000);
  std::tm value{};
  static_cast<void>(::gmtime_r(&seconds, &value));
  std::array<char, 32> output{};
  const auto count = std::snprintf(output.data(), output.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                                   value.tm_year + 1900, value.tm_mon + 1, value.tm_mday, value.tm_hour,
                                   value.tm_min, value.tm_sec, static_cast<int>(milliseconds % 1000));
  return std::string(output.data(), static_cast<std::size_t>(count));
}

class FileDescriptor final {
public:
  explicit FileDescriptor(const int value = -1) noexcept : value_(value) {}
  /// A one-shot command client with its slot (SX-3021), released once the
  /// descriptor is closed.
  FileDescriptor(const int value, detail::CommandClientSlots::Slot slot) noexcept
      : value_(value), slot_(std::move(slot)) {}
  ~FileDescriptor() {
    if (value_ >= 0) {
      static_cast<void>(::close(value_));
    }
  }
  FileDescriptor(const FileDescriptor &) = delete;
  FileDescriptor &operator=(const FileDescriptor &) = delete;
  FileDescriptor(FileDescriptor &&other) noexcept
      : value_(std::exchange(other.value_, -1)), slot_(std::move(other.slot_)) {}
  FileDescriptor &operator=(FileDescriptor &&other) noexcept {
    if (this != &other) {
      if (value_ >= 0) {
        static_cast<void>(::close(value_));
      }
      value_ = std::exchange(other.value_, -1);
      slot_ = std::move(other.slot_);
    }
    return *this;
  }
  [[nodiscard]] int get() const noexcept { return value_; }
  [[nodiscard]] explicit operator bool() const noexcept { return value_ >= 0; }

private:
  int value_;
  detail::CommandClientSlots::Slot slot_;
};

/// One Manager-daemon check or runtime condition (OD-516 (3.1)): its typed
/// problem, with no code. The boundary that catches it names the code it has
/// always reported (`ManagerCauseOf`); `reason` names a runtime condition and
/// `external_text` is text from outside ManyForge (the operating system),
/// kept whole here and cut once at that boundary.
class ManagerDaemonError final : public component_manager::ManagerProblemError {
public:
  using ManagerProblemError::ManagerProblemError;
};

[[noreturn]] void Fail(const std::string_view path, const core::ProblemKind kind,
                       const std::optional<core::ErrorReason> reason = std::nullopt,
                       std::string external_text = {}) {
  throw ManagerDaemonError(std::string(path), kind, reason,
                           std::move(external_text));
}

void Require(const bool condition, const std::string_view path,
             const core::ProblemKind kind,
             const std::optional<core::ErrorReason> reason = std::nullopt) {
  if (!condition) {
    Fail(path, kind, reason);
  }
}

/// An operating-system call `path` names failed: its `errno` text is outside
/// text.
[[noreturn]] void FailErrno(const std::string_view path) {
  const int saved_errno = errno;
  throw ManagerDaemonError(
      std::string(path), core::ProblemKind::invalid_value, std::nullopt,
      std::system_error(saved_errno, std::generic_category()).what());
}

/// Scene observation freshness crosses the Manager/native process boundary
/// on one Linux host. Both receivers therefore use that host's shared
/// CLOCK_MONOTONIC boot epoch; raw ROS/simulation stamps remain diagnostic
/// evidence and are never compared with this value.
std::int64_t HostMonotonicNs() {
  const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  Require(now >= 0,
          "clock.monotonic", core::ProblemKind::invalid_value);
  return now;
}

std::filesystem::path ExistingDirectory(std::filesystem::path path,
                                        const std::string_view label) {
  Require(!path.empty(),
          std::string(label), core::ProblemKind::empty);
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  Require(!error && !std::filesystem::is_symlink(status) &&
              std::filesystem::is_directory(status),
          std::string(label), core::ProblemKind::not_allowed);
  return path;
}

std::filesystem::path ExistingPrivateDirectory(std::filesystem::path path,
                                               const std::string_view label) {
  Require(path.is_absolute(),
          std::string(label), core::ProblemKind::not_allowed);
  Require(path.lexically_normal() == path,
          std::string(label), core::ProblemKind::not_canonical);
  std::error_code error;
  Require(std::filesystem::canonical(path, error) == path && !error,
          std::string(label), core::ProblemKind::not_canonical);
  struct stat before {};
  Require(::lstat(path.c_str(), &before) == 0 && S_ISDIR(before.st_mode) &&
              !S_ISLNK(before.st_mode),
          std::string(label), core::ProblemKind::not_allowed);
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
  Require(valid,
          std::string(label), core::ProblemKind::not_allowed);
  return path;
}

void RequireDisjointDirectories(const std::filesystem::path &left,
                                const std::filesystem::path &right,
                                const std::string_view labels) {
  std::error_code error;
  const auto canonical_left = std::filesystem::canonical(left, error);
  Require(!error,
          std::string(labels) + ".left", core::ProblemKind::missing);
  const auto canonical_right = std::filesystem::canonical(right, error);
  Require(!error,
          std::string(labels) + ".right", core::ProblemKind::missing);
  const auto mismatch =
      std::mismatch(canonical_left.begin(), canonical_left.end(),
                    canonical_right.begin(), canonical_right.end());
  Require(mismatch.first != canonical_left.end() &&
              mismatch.second != canonical_right.end(),
          std::string(labels), core::ProblemKind::invalid_value);
}

std::filesystem::path InstalledTargetRoot() {
  std::error_code error;
  const auto executable = std::filesystem::canonical("/proc/self/exe", error);
  Require(!error && executable.is_absolute() && executable.has_parent_path(),
          "config.installed_target_root", core::ProblemKind::invalid_value);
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
      FailErrno("manager.owner_token");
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
      if (count <= 0) FailErrno("manager.application_start_id");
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
      : std::runtime_error(core::ErrorJson(error)), error_(std::move(error)) {}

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
      FailErrno("manager.daemon_lock.open");
    }
    struct stat status {};
    if (::fstat(descriptor_.get(), &status) != 0) {
      FailErrno("manager.daemon_lock.fstat");
    }
    Require(S_ISREG(status.st_mode),
          "manager.daemon_lock", core::ProblemKind::not_allowed);
    if (::flock(descriptor_.get(), LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK || errno == EAGAIN) {
        Fail("manager.daemon_lock", core::ProblemKind::not_allowed);
      }
      FailErrno("manager.daemon_lock.acquire");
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
          "manager.command_socket.path", core::ProblemKind::too_large);

    struct stat existing {};
    if (::lstat(path_.c_str(), &existing) == 0) {
      Require(S_ISSOCK(existing.st_mode),
          "manager.command_socket", core::ProblemKind::not_allowed);
      if (::unlink(path_.c_str()) != 0) {
        FailErrno("manager.command_socket.unlink");
      }
    } else if (errno != ENOENT) {
      FailErrno("manager.command_socket.lstat");
    }

    descriptor_ = FileDescriptor(
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!descriptor_) {
      FailErrno("manager.command_socket.socket");
    }
    const int receive_buffer_bytes = static_cast<int>(kMaximumCommandBytes);
    if (::setsockopt(descriptor_.get(), SOL_SOCKET, SO_RCVBUF,
                     &receive_buffer_bytes,
                     sizeof(receive_buffer_bytes)) != 0) {
      FailErrno("manager.command_socket.setsockopt");
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, spelling.c_str(), spelling.size() + 1U);
    if (::bind(descriptor_.get(), reinterpret_cast<sockaddr *>(&address),
               sizeof(address)) != 0) {
      FailErrno("manager.command_socket.bind");
    }
    if (::chmod(path_.c_str(), S_IRUSR | S_IWUSR) != 0) {
      FailErrno("manager.command_socket.chmod");
    }
    if (::lstat(path_.c_str(), &bound_status_) != 0 ||
        !S_ISSOCK(bound_status_.st_mode)) {
      Fail("manager.command_socket", core::ProblemKind::not_allowed);
    }
    if (::listen(descriptor_.get(), static_cast<int>(kSocketBacklog)) != 0) {
      FailErrno("manager.command_socket.listen");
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
  /// Audit R2: reconcile passes run on events; this is only the wait
  /// before a pass that failed (or left the scene admission unreconciled)
  /// runs again.
  std::chrono::milliseconds reconciliation_period{500};
};

/// Reads one caller-written startup document; `label` names it in failures.
[[nodiscard]] std::string ReadStartupDocument(const std::filesystem::path &path,
                                              const std::string &label) {
  FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (file.get() < 0) FailErrno(std::string(label) + ".open");
  struct stat status {};
  if (::fstat(file.get(), &status) != 0)
    FailErrno(std::string(label) + ".fstat");
  Require(S_ISREG(status.st_mode),
          std::string(label), core::ProblemKind::not_allowed);
  std::string document;
  std::array<char, 4096U> buffer{};
  while (true) {
    const auto count = ::read(file.get(), buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) FailErrno(std::string(label) + ".read");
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

/// The command's name in its refusal's record (a run-start read is named by
/// its own kind).
[[nodiscard]] constexpr std::string_view CommandName(const CommandKind kind) noexcept {
  switch (kind) {
    case CommandKind::kDeploymentCandidatePreview: return "deployment_candidate_preview";
    case CommandKind::kApply: return "apply";
    case CommandKind::kApplyStatus: return "apply_status";
    case CommandKind::kApplyAcknowledge: return "apply_acknowledge";
    case CommandKind::kApplyReleaseForNew: return "apply_release_for_new";
    case CommandKind::kSceneCommit: return "scene_commit";
    case CommandKind::kSceneOwnerRead: return "scene_owner_read";
    case CommandKind::kSceneCandidatePreview: return "scene_candidate_preview";
    case CommandKind::kScenePoseQuery: return "scene_pose_query";
    case CommandKind::kSceneRuntimeOwnerRead: return "scene_runtime_owner_read";
    case CommandKind::kSceneRuntimeObserverOpen: return "scene_runtime_observer_open";
    case CommandKind::kSceneRuntimeObserve: return "scene_runtime_observe";
    case CommandKind::kSceneRuntimeLatchBeforePlanning:
      return "scene_runtime_latch_before_planning";
    case CommandKind::kSceneRuntimeLatchBetweenNodes:
      return "scene_runtime_latch_between_nodes";
    case CommandKind::kRunStartRead: return "run_start_read";
    case CommandKind::kShutdownRuntime: return "shutdown_runtime";
  }
  return {};
}

/// The run-start read kinds of manager_command v5 (contract §7, O21), on
/// manager-command.sock and on the engine link's `manager` element.
/// The applied selection, status and committed activation carry the
/// identities of the Program and its binding, each read on its own
/// (`applied_program`, `applied_binding`) within its declared artifact bound;
/// the engine reads the frame facts the Manager computes for the Applied
/// identities (`program_frame_facts`, OD-470 (x)).
/// `component_frame_lookup` (S2.6): whether a component frame exists in
/// the active retained model, for the model receiver's check of a pose
/// output (Headless's LookupComponentFrame, the same implementation).
constexpr std::array<std::string_view, 13U> kRunStartReads{
    "applied_binding",   "applied_program", "applied_selection",
    "applied_status",    "cell_latch",      "committed_activation",
    "component_frame_lookup", "manager_graph", "manager_status",
    "node_environment",  "program_frame_facts", "run_readiness", "site_settings"};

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
  std::optional<component_manager::ManagerApplyKind> apply_kind{};
  /// The Apply's caller (g4-Q1), kept in its intent and its History record.
  std::optional<core::RequestAttributionDTO> request_attribution{};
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
  Require(member != nullptr,
          std::string(name), core::ProblemKind::missing);
  return *member;
}

std::string RequiredString(const CanonicalValue &root,
                           const std::string_view name,
                           const std::size_t maximum_bytes = kMaximumCommandIdentityBytes) {
  const auto *value =
      std::get_if<std::string>(&RequiredMember(root, name).storage());
  Require(value != nullptr && !value->empty() &&
              value->size() <= maximum_bytes,
          std::string(name), core::ProblemKind::invalid_value);
  return *value;
}

bool RequiredBool(const CanonicalValue &root, const std::string_view name) {
  const auto *value = std::get_if<bool>(&RequiredMember(root, name).storage());
  Require(value != nullptr,
          std::string(name), core::ProblemKind::wrong_type);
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
          "deployment_candidate_receipt.schema_version", core::ProblemKind::version_unsupported);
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
  Require(core::IsExactLowercaseSha256Digest(receipt.impact_digest.value()) &&
      core::IsExactLowercaseSha256Digest(receipt.deployment_revision.value()) &&
          core::IsExactLowercaseSha256Digest(
              receipt.prepared_activation_id.value()) &&
          core::IsExactLowercaseSha256Digest(receipt.receipt_digest.value()) &&
          content_identity::digest_equal(
              receipt.receipt_digest.value(),
              DeploymentCandidateReceiptDigest(receipt).value()),
          "deployment_candidate_receipt", core::ProblemKind::mismatch);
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
          "prepared_activation.schema_version", core::ProblemKind::version_unsupported);
  RequireExactObjectSize(value, 12U, "Apply prepared activation");
  const auto captured_input_digest =
      RequiredString(value, "captured_input_digest");
  const auto deployment_revision = RequiredString(value, "deployment_revision");
  const auto prepared_activation_id =
      RequiredString(value, "prepared_activation_id");
  Require(core::IsExactLowercaseSha256Digest(captured_input_digest),
          "prepared_activation.captured_input_digest", core::ProblemKind::not_canonical);
  Require(core::IsExactLowercaseSha256Digest(deployment_revision),
          "prepared_activation.deployment_revision", core::ProblemKind::not_canonical);
  Require(core::IsExactLowercaseSha256Digest(prepared_activation_id),
          "prepared_activation.prepared_activation_id", core::ProblemKind::not_canonical);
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
          "prepared_activation.program_outcome", core::ProblemKind::invalid_value);
  } else if (outcome_kind == "bound") {
    RequireExactObjectSize(program_outcome, 2U, "Apply Program outcome");
    const auto binding_id = RequiredString(program_outcome, "program_binding_id");
    Require(core::IsExactLowercaseSha256Digest(binding_id),
          "prepared_activation.program_binding_id", core::ProblemKind::not_canonical);
    program_binding_id = core::ProgramBindingId(binding_id);
  } else {
    Require(outcome_kind == "non_executable",
          "prepared_activation.program_outcome.kind", core::ProblemKind::unsupported);
    RequireExactObjectSize(program_outcome, 2U, "Apply Program outcome");
    const auto outcome = [&]() {
      try {
        return deployment::DecodeProgramNonExecutableOutcome(
            content_identity::canonical_json(
                RequiredMember(program_outcome, "outcome")));
      } catch (const core::ProblemError &error) {
        // The decoder's own typed problem, one level out.
        throw ManagerDaemonError(
            error.Within("prepared_activation.program_outcome").problem());
      }
    }();
    Require(outcome.program_revision.value() ==
                    RequiredString(value, "program_revision") &&
                outcome.retained_bundle_id.value() ==
                    RequiredString(value, "retained_bundle_id") &&
                outcome.graph_revision.value() ==
                    RequiredString(value, "graph_revision"),
          "prepared_activation.program_outcome", core::ProblemKind::mismatch);
  }
  for (const auto field : {"retained_bundle_id",
                           "graph_revision",
                           "node_environment_digest"}) {
    Require(core::IsExactLowercaseSha256Digest(RequiredString(value, field)),
          std::string(field), core::ProblemKind::not_canonical);
  }
  const auto assistant_mode = RequiredString(value, "assistant_mode");
  Require(assistant_mode == "required" || assistant_mode == "optional",
          "prepared_activation.assistant_mode", core::ProblemKind::unsupported);
  static_cast<void>(deployment::parse_prepared_activation_origin(
      RequiredMember(value, "origin")));
  if (!no_program) {
    Require(core::IsExactLowercaseSha256Digest(RequiredString(value, "program_revision")),
          "prepared_activation.program_revision", core::ProblemKind::not_canonical);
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
  const auto stored = UnderBoundaryCode("apply_rejected", [&] {
    return deployment::FilesystemPreparedActivationRepository(activation_root)
        .get_verified(activation.prepared_activation_id);
  });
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
  Require(rows.is_array(),
          "prepared_activation.receipt.scene_meshes", core::ProblemKind::wrong_type);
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
    link::ErrorDetailsSceneMeshT details;
    details.resource_uri = resource_uri;
    throw core::TypedError(
        core::MakeError("scene_mesh_unavailable", std::move(details)));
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
          std::string(name), core::ProblemKind::invalid_value);
  return *value;
}

void RequireExactObjectSize(const CanonicalValue &value, const std::size_t size,
                            const std::string_view label) {
  Require(value.is_object() && value.as_object().size() == size,
          std::string(label), core::ProblemKind::unknown_member);
}

/// A request key (contract 1.4): exactly 32 hex characters.
core::RequestKey RequiredRequestKey(const CanonicalValue &root,
                                    const std::string_view name) {
  const auto *text = std::get_if<std::string>(&RequiredMember(root, name).storage());
  const auto key = text != nullptr ? core::ParseRequestKey(*text) : std::nullopt;
  Require(key.has_value(),
          std::string(name), core::ProblemKind::invalid_identifier);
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
  ProgramEngineProgress progress;
};

struct ProgramRunnerLivenessRenewal final {
  core::ManagerLivenessObservationDTO observation;
  ProgramEngineProgress progress;
};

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

  /// The exchanges outstanding at once: the Runner lane, the Apply lane and
  /// the command lane at most.
  static constexpr std::size_t kSlots = 4U;

private:
  mutable std::mutex mutex_;
  std::uint64_t next_episode_{};
  std::array<Row, kSlots> slots_{};
};

/// How a local exchange ends besides its reply (OD-296 (a), OD-306 (a)):
/// the peer refusing or closing the connection (a lost contact), or its
/// caller's application stop (`LocalExchangeStopped`). There is no time
/// limit: a slow Program Runner or execution host is waited for.
struct LocalExchangeEnd final {
  /// An eventfd that stays readable once the caller's stop came: the Runner
  /// lane's own stop, the execution host adapter's abandon signal (the
  /// application stop) for the other lanes, or the forced-stop signal for
  /// the application-stop Halt (the abandon signal is then already written).
  int stop_fd{-1};
  /// Program Runner exchanges only: the outstanding-exchange board.
  ProgramRunnerExchangeBoard *board{};
  const char *exchange{};
};

// A non-blocking SEQPACKET connection to the exact same-user socket `path`,
// its connect started (a full backlog fails it).
FileDescriptor ConnectLocalPeer(const std::filesystem::path &path, const std::string &label) {
  const auto spelling = path.string();
  Require(!spelling.empty() && spelling.size() < sizeof(sockaddr_un::sun_path),
          std::string(label) + ".socket", core::ProblemKind::invalid_value);
  struct stat path_status {};
  const bool present = ::lstat(path.c_str(), &path_status) == 0;
  Require(present || errno != ENOENT,
          std::string(label) + ".socket", core::ProblemKind::missing);
  Require(present && S_ISSOCK(path_status.st_mode) &&
              path_status.st_uid == ::geteuid(),
          std::string(label) + ".socket", core::ProblemKind::unavailable);
  FileDescriptor connection(
      ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!connection) {
    FailErrno(std::string(label) + ".connect.socket");
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, spelling.c_str(), spelling.size() + 1U);
  if (::connect(connection.get(), reinterpret_cast<sockaddr *>(&address),
                sizeof(address)) != 0 &&
      errno != EINPROGRESS) {
    FailErrno(std::string(label) + ".connect");
  }
  return connection;
}

/// The same-user peer of `connection` (SO_PEERCRED), else it fails.
void RequireSameUserPeer(const int connection, const std::string &label) {
  struct ucred peer {};
  socklen_t peer_size = sizeof(peer);
  Require(::getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) == 0 &&
              peer_size == sizeof(peer) && peer.uid == ::geteuid(),
          std::string(label) + ".peer", core::ProblemKind::unavailable);
}

// One request over an exact same-user SEQPACKET socket sent without any wait
// (OD-498 (i): the carried-object-lost Stop): a connection that is not
// writable at once or a full socket fails it. The connection is returned for
// its reply, read by the caller's event loop.
FileDescriptor SendLocalPacketWithoutWaiting(const std::filesystem::path &path,
                                             const std::string_view request,
                                             const std::string_view peer_name,
                                             const std::size_t maximum_bytes) {
  const std::string label(peer_name);
  Require(!request.empty() && request.size() <= maximum_bytes,
          std::string(label) + ".request", core::ProblemKind::too_large);
  FileDescriptor connection = ConnectLocalPeer(path, label);
  pollfd ready{connection.get(), POLLOUT, 0};
  int polled = -1;
  do {
    polled = ::poll(&ready, 1U, 0);
  } while (polled < 0 && errno == EINTR);
  // Closed at once (the host's busy answer, OD-470 (bf) 110): read as a reply.
  if ((ready.revents & POLLHUP) != 0) return connection;
  Require(polled == 1 && (ready.revents & POLLOUT) != 0,
          std::string(label) + ".connection", core::ProblemKind::invalid_value);
  int socket_error = 0;
  socklen_t socket_error_size = sizeof(socket_error);
  Require(::getsockopt(connection.get(), SOL_SOCKET, SO_ERROR, &socket_error,
                       &socket_error_size) == 0 &&
              socket_error == 0,
          std::string(label) + ".connection", core::ProblemKind::unavailable);
  RequireSameUserPeer(connection.get(), label);
  static_cast<void>(detail::SendLocalRequest(connection.get(), request, label, maximum_bytes,
                                     [&]() -> bool {
                                       Fail(std::string(label) + ".connection", core::ProblemKind::too_large);
                                       return false;
                                     }));
  return connection;
}

// One request and one reply over an exact same-user SEQPACKET socket, with no
// time limit (OD-296 (a), OD-306 (a)): each wait ends on its event, on the
// peer refusing or closing the connection, or on `end`'s stop, which throws
// LocalExchangeStopped. `request` is one encoded message (one packet); the
// reply's bytes (one packet of at most `maximum_bytes`) are returned for the
// caller to verify against its root. With `held` (link transport contract
// §8.1: one ordered connection, OD-497 (21) M3), the exchange uses the held
// connection, or connects and keeps it; any failure drops it, so the next
// exchange connects again.
std::string ExchangeLocalPacket(const std::filesystem::path &path,
                                const std::string_view request,
                                const std::string_view peer_name,
                                const std::size_t maximum_bytes,
                                const LocalExchangeEnd &end,
                                FileDescriptor *const held = nullptr) {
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
        detail::WaitForLocalPeer(fd, events, end.stop_fd);
    if (ended == detail::LocalPeerWaitEnd::kStopped)
      throw LocalExchangeStopped(label);
    return ended == detail::LocalPeerWaitEnd::kReady;
  };
  // A held connection is dropped unless the exchange completes.
  struct DropUnlessDone final {
    FileDescriptor *held;
    bool done{};
    ~DropUnlessDone() {
      if (held != nullptr && !done) *held = FileDescriptor();
    }
  } drop{held};
  const bool reused = held != nullptr && held->get() >= 0;
  FileDescriptor fresh;
  bool writable = true;
  if (!reused) {
    fresh = ConnectLocalPeer(path, label);
    // OD-470 (bf) 110: a host lane at its client capacity answers
    // `execution_command_lane_busy` before reading the request and closes.
    // Its answer is read even when the connection was closed before or
    // during the send, so the caller gets that typed answer, not a
    // transport failure.
    writable = wait(fresh.get(), POLLOUT);
    if (writable) {
      int socket_error = 0;
      socklen_t socket_error_size = sizeof(socket_error);
      Require(::getsockopt(fresh.get(), SOL_SOCKET, SO_ERROR, &socket_error,
                           &socket_error_size) == 0 &&
                  socket_error == 0,
              std::string(label) + ".connection", core::ProblemKind::unavailable);
    }
    RequireSameUserPeer(fresh.get(), label);
  }
  const FileDescriptor &connection = reused ? *held : fresh;
  Require(!request.empty() && request.size() <= maximum_bytes,
          std::string(label) + ".request", core::ProblemKind::too_large);
  const bool sent_whole =
      writable && detail::SendLocalRequest(connection.get(), request, label, maximum_bytes,
                                   [&] { return wait(connection.get(), POLLOUT); });
  // Closed before the send completed: an answer, if any, is already queued.
  std::string response;
  for (bool started = false;; started = true) {
    if (sent_whole || started)
      Require(wait(connection.get(), POLLIN),
          std::string(label) + ".acknowledgement", core::ProblemKind::missing);
    const auto read = detail::ReadLocalReply(connection.get(), maximum_bytes, response);
    if (read == detail::LocalReplyRead::kReply) break;
    if (read == detail::LocalReplyRead::kNotYet) continue;
    if (!sent_whole && !started)
      Require(false,
          std::string(label) + ".request", core::ProblemKind::invalid_value);
    Require(false,
          std::string(label) + ".acknowledgement", core::ProblemKind::invalid_value);
  }
  if (held != nullptr && !reused) *held = std::move(fresh);
  drop.done = true;
  return response;
}

/// A reply of root `Root` that verifies with the root's generated options
/// and file identifier, else the exchange fails as an invalid
/// acknowledgement (a lost contact, as an unparsable JSON reply was).
template <class Root>
const Root &VerifiedReply(const std::string &bytes, const std::string_view label,
                          const std::uint32_t max_depth, const std::uint32_t max_tables,
                          bool (*verify)(flatbuffers::Verifier &),
                          const Root *(*root)(const void *)) {
  flatbuffers::Verifier::Options options;
  options.max_depth = max_depth;
  options.max_tables = max_tables;
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                 bytes.size(), options);
  Require(verify(verifier),
          std::string(label) + ".acknowledgement", core::ProblemKind::integrity_failed);
  return *root(bytes.data());
}

/// The encoded bytes of one cold message (`encode` builds the root into the
/// encoder and returns its offset); a refusal of the encoder is a defect of
/// the request's producer here (every member is bounded by its source).
template <class Encode>
std::string EncodeColdMessage(const std::size_t maximum_bytes, const std::size_t offsets,
                              const char *identifier, Encode &&encode) {
  link::Encoder encoder(maximum_bytes, offsets, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(encode(encoder), identifier);
  Require(!encoder.failed() && !bytes.empty(),
          "link.request", core::ProblemKind::too_large);
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

/// One Program Runner liveness exchange (OD-296 (a)): it ends on the reply,
/// on the Runner refusing or closing the connection (a lost contact) or on
/// `end`'s stop; no time limit on either side. Wire: one P3Frame each way
/// (p3.fbs "MFP3"), the root's schema version first (OD-470 (j)); a reply of
/// another version, or the engine's `link_schema_version_mismatch` error
/// frame, fails the exchange with that code (OD-470 (v)).
const link::P3Frame &
ExchangeProgramRunnerLivenessPacket(const std::filesystem::path &path,
                                    const std::string &request,
                                    std::string &reply,
                                    LocalExchangeEnd end,
                                    const char *exchange,
                                    const link::P3Message expected,
                                    FileDescriptor *const held) {
  end.exchange = exchange;
  namespace cat = link::catalog;
  reply = ExchangeLocalPacket(path, request, "Program Runner liveness",
                              cat::kP3FrameAnswerBytes, end, held);
  const auto &frame = VerifiedReply<link::P3Frame>(
      reply, "Program Runner liveness", cat::kP3FrameVerifierMaxDepth,
      cat::kP3FrameVerifierMaxTables, &link::VerifyP3FrameBuffer, &link::GetP3Frame);
  if (frame.message_type() == link::P3Message::error) {
    const auto *error = frame.message_as_error()->error();
    throw core::TypedError(detail::Unpacked(*error));
  }
  if (frame.schema_version() != cat::kP3FrameSchemaVersion)
    throw core::TypedError(detail::ErrorOf(
        engine_link::kSchemaVersionMismatchCode, std::nullopt,
        "component_manager"));
  Require(frame.message_type() == expected,
          "program_runner.liveness.acknowledgement", core::ProblemKind::mismatch);
  return frame;
}

/// A P3 request: `message` (the union value) in a P3Frame.
template <class In>
std::string EncodeP3(const link::P3Message type, const In &message) {
  namespace cat = link::catalog;
  return EncodeColdMessage(cat::kP3FrameRequestBytes, cat::kP3FrameRequestOffsets,
                           link::P3FrameIdentifier(), [&](link::Encoder &encoder) {
                             link::P3FrameIn root;
                             root.schema_version = cat::kP3FrameSchemaVersion;
                             root.message = {type, &message};
                             return link::Encode(encoder, root);
                           });
}

ProgramEngineProgress EngineProgressOf(const link::P3EngineProgress &progress) {
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  Require(progress.counter() <= kMaximumSafeInteger,
          "program_engine.progress.counter", core::ProblemKind::out_of_range);
  return {progress.counter(), progress.work_pending()};
}

ProgramRunnerLivenessIdentity
ProbeProgramRunnerLiveness(const std::filesystem::path &path,
                           const core::CellId &cell_id,
                           const LocalExchangeEnd &end,
                           FileDescriptor *const held = nullptr) {
  link::P3ProbeIn probe;
  probe.cell_id = cell_id.value();
  const std::string request = EncodeP3(link::P3Message::probe, probe);
  std::string reply;
  const auto &frame = ExchangeProgramRunnerLivenessPacket(
      path, request, reply, end, "probe", link::P3Message::probe_ack, held);
  const auto &ack = *frame.message_as_probe_ack();
  return {core::RuntimeUnitId(ack.receiver_runtime_unit_id()->str()),
          core::RuntimeEpoch(ack.receiver_runtime_epoch()->str()),
          EngineProgressOf(*ack.engine_progress())};
}

ProgramRunnerLivenessRenewal RenewProgramRunnerLiveness(
    const std::filesystem::path &path,
    const ProgramRunnerLivenessIdentity &receiver,
    const core::ManagerLivenessRequiredSetDTO &required_set,
    const std::uint64_t sequence,
    const std::optional<core::ContentDigest> &reconciliation_digest,
    const core::ProgramCycleStatusDTO &cycle,
    const LocalExchangeEnd &end,
    FileDescriptor *const held) {
  link::P3HeartbeatIn heartbeat;
  heartbeat.active_bundle_id = required_set.active_bundle_id.value();
  heartbeat.cell_id = required_set.cell_id.value();
  heartbeat.heartbeat_sequence = sequence;
  heartbeat.manager_runtime_unit_id = required_set.manager_runtime_unit_id.value();
  heartbeat.receiver_runtime_epoch = receiver.runtime_epoch.value();
  heartbeat.receiver_runtime_unit_id = receiver.runtime_unit_id.value();
  if (reconciliation_digest.has_value())
    heartbeat.reconciliation_digest = reconciliation_digest->value();
  heartbeat.required_runtime_set_digest = required_set.required_runtime_set_digest.value();
  heartbeat.runtime_policy_id = link::P3PolicyId::manager_presence_v1;
  heartbeat.runtime_policy_revision = link::P3PolicyRevision::r1;
  const std::string request = EncodeP3(link::P3Message::heartbeat, heartbeat);
  std::string reply;
  const auto &frame = ExchangeProgramRunnerLivenessPacket(
      path, request, reply, end, "heartbeat", link::P3Message::heartbeat_ack, held);
  const auto &ack = *frame.message_as_heartbeat_ack();
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  const auto receiver_status_sequence = ack.receiver_status_sequence();
  Require(receiver_status_sequence >= 1U && receiver_status_sequence <= kMaximumSafeInteger,
          "program_runner.liveness.receiver_status_sequence", core::ProblemKind::out_of_range);
  const auto fault_reference =
      ack.fault_reference() != nullptr
          ? std::optional<std::string>(ack.fault_reference()->str())
          : std::nullopt;
  const auto fenced = ack.command_fenced();
  // The closed sets (the verifier does not check enum ranges).
  Require(ack.schema_version() == link::P3StatusSchema::v4,
          "program_runner.liveness.acknowledgement.schema_version", core::ProblemKind::version_unsupported);
  Require(ack.state() == link::P3PresenceState::current ||
              ack.state() == link::P3PresenceState::unreconciled,
          "program_runner.liveness.state", core::ProblemKind::unsupported);
  const bool unreconciled = ack.state() == link::P3PresenceState::unreconciled;
  const auto current = !unreconciled && !fenced;
  Require(!fault_reference.has_value() ||
              (fault_reference->starts_with("sha256:") && fault_reference->size() == 71U),
          "program_runner.liveness.fault_reference", core::ProblemKind::invalid_value);
  const auto parsed_state = unreconciled ? core::ManagerLivenessStateDTO::kUnreconciled
                                         : core::ManagerLivenessStateDTO::kCurrent;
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
          "program_runner.liveness.observation", core::ProblemKind::invalid_value);
  detail::CheckProgramRunnerHealth(ack.runner_fault(), cycle, fenced);
  Require(current || (!reconciliation_digest.has_value() && unreconciled && fenced),
          "program_runner.liveness.acknowledgement", core::ProblemKind::mismatch);
  return {std::move(observation), EngineProgressOf(*ack.engine_progress())};
}

std::uint64_t RequiredUnsigned(const CanonicalValue &value,
                               const std::string_view label) {
  constexpr auto kMaximumSafeInteger = 9007199254740991ULL;
  const auto *number = std::get_if<double>(&value.storage());
  Require(number != nullptr && *number >= 1.0 &&
              *number <= static_cast<double>(kMaximumSafeInteger),
          std::string(label), core::ProblemKind::out_of_range);
  const auto result = static_cast<std::uint64_t>(*number);
  Require(static_cast<double>(result) == *number,
          std::string(label), core::ProblemKind::invalid_value);
  return result;
}

std::uint64_t RequiredNonnegativeUnsigned(const CanonicalValue &value,
                                          const std::string_view label) {
  constexpr auto kMaximumSafeInteger = 9007199254740991ULL;
  const auto *number = std::get_if<double>(&value.storage());
  Require(number != nullptr && *number >= 0.0 &&
              *number <= static_cast<double>(kMaximumSafeInteger),
          std::string(label), core::ProblemKind::out_of_range);
  const auto result = static_cast<std::uint64_t>(*number);
  Require(static_cast<double>(result) == *number,
          std::string(label), core::ProblemKind::invalid_value);
  return result;
}

std::int64_t RequiredNonnegativeInt64(const CanonicalValue &value,
                                      const std::string_view label) {
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const content_identity::CanonicalValueError &) {
    Fail(label, core::ProblemKind::invalid_value);
  }
}

core::CellAdmissionClaimDTO
RequiredParentAuthoringClaim(const CanonicalValue &value) {
  RequireExactObjectSize(value, 4U, "parent authoring claim");
  const auto &intent_value = RequiredMember(value, "intent");
  RequireExactObjectSize(intent_value, 8U, "parent authoring claim intent");
  Require(RequiredString(intent_value, "claim_kind") == "authoring_mutation" &&
              RequiredString(intent_value, "owner_role") == "authoring_owner",
          "admission_context.parent_authoring_claim.intent", core::ProblemKind::mismatch);
  const auto &program_cycle =
      RequiredMember(intent_value, "program_cycle_evidence");
  const auto &intervention =
      RequiredMember(intent_value, "intervention_evidence");
  Require(program_cycle.is_null() && intervention.is_null(),
          "admission_context.parent_authoring_claim.intent", core::ProblemKind::unsupported);
  const auto &scope = RequiredMember(intent_value, "scope");
  RequireExactObjectSize(scope, 2U, "parent authoring claim scope");
  const auto *resources = std::get_if<CanonicalValue::Array>(
      &RequiredMember(scope, "resources").storage());
  const auto *configurations = std::get_if<CanonicalValue::Array>(
      &RequiredMember(scope, "configurations").storage());
  Require(resources != nullptr && resources->empty() &&
              configurations != nullptr && configurations->empty(),
          "admission_context.parent_authoring_claim.intent.scope", core::ProblemKind::invalid_value);
  // An authoring claim carries no owner transaction number.
  Require(RequiredMember(intent_value, "owner_transaction_id").is_null(),
          "admission_context.parent_authoring_claim.intent.owner_transaction_id", core::ProblemKind::not_allowed);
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
  const auto accepted_at = RequiredNonnegativeInt64(
      RequiredMember(value, "accepted_at_ns"),
      "admission_context.parent_authoring_claim.accepted_at_ns");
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
          "admission_context.parent_authoring_claim.intent", core::ProblemKind::invalid_value);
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
  Require(result.valid(),
          "scene_runtime.identity", core::ProblemKind::invalid_value);
  return result;
}

/// The checks of a projection revision, for its JSON and its typed (L2)
/// form alike.
core::ProjectionRevisionDTO CheckedProjectionRevision(
    const std::string &retained_bundle_id, const std::string &graph_revision,
    const std::string &scene_id, const std::uint64_t revision_id,
    const std::string &content_hash) {
  Require(core::IsExactLowercaseSha256Digest(retained_bundle_id) &&
              core::IsExactLowercaseSha256Digest(graph_revision),
          "projection", core::ProblemKind::not_canonical);
  Require(core::IsExactLowercaseSha256Digest(scene_id) &&
              core::IsExactLowercaseSha256Digest(content_hash),
          "projection", core::ProblemKind::not_canonical);
  core::ProjectionRevisionDTO result{
      core::RetainedBundleId(retained_bundle_id),
      core::GraphRevision(graph_revision),
      core::SceneRevision{
          core::SceneId(scene_id),
          revision_id,
          core::ContentDigest(content_hash),
      },
  };
  Require(result.valid(),
          "projection", core::ProblemKind::invalid_value);
  return result;
}

core::ProjectionRevisionDTO
RequiredProjectionRevision(const CanonicalValue &value) {
  RequireExactObjectSize(value, 3U, "projection revision");
  const auto retained_bundle_id = RequiredString(value, "retained_bundle_id");
  const auto graph_revision = RequiredString(value, "graph_revision");
  const auto &scene = RequiredMember(value, "scene_revision");
  RequireExactObjectSize(scene, 3U, "scene revision");
  const auto scene_id = RequiredString(scene, "scene_id");
  const auto content_hash = RequiredString(scene, "content_hash");
  return CheckedProjectionRevision(
      retained_bundle_id, graph_revision, scene_id,
      RequiredUnsigned(RequiredMember(scene, "revision_id"), "scene revision_id"),
      content_hash);
}

/// The checks of a `scene_resource_ids` list, for its JSON and its typed
/// (L2) form alike: `count` rows, `row(i)` each identity or null for a row
/// that is no string.
template <class Row>
std::vector<core::SceneResourceId>
CheckedSceneResourceIds(const std::size_t count, Row &&row) {
  Require(count != 0U && count <= kMaximumScenePoseQueryResources,
          "command.scene_resource_ids", core::ProblemKind::cardinality);
  std::vector<core::SceneResourceId> result;
  result.reserve(count);
  std::string_view previous;
  for (std::size_t index = 0U; index < count; ++index) {
    const std::optional<std::string_view> identity = row(index);
    Require(identity.has_value() && !identity->empty() &&
                identity->size() <= kMaximumCommandIdentityBytes &&
                std::all_of(identity->begin(), identity->end(),
                            [](const char character) {
                              const auto byte =
                                  static_cast<unsigned char>(character);
                              return byte >= 0x21U && byte <= 0x7EU;
                            }) &&
                (previous.empty() || previous < *identity),
          "command.scene_resource_ids", core::ProblemKind::not_canonical);
    previous = *identity;
    result.emplace_back(std::string(*identity));
  }
  return result;
}

std::vector<core::SceneResourceId>
RequiredSceneResourceIds(const CanonicalValue &value) {
  const auto *rows = std::get_if<CanonicalValue::Array>(&value.storage());
  Require(rows != nullptr,
          "command.scene_resource_ids", core::ProblemKind::wrong_type);
  return CheckedSceneResourceIds(
      rows->size(), [&](const std::size_t index) -> std::optional<std::string_view> {
        const auto *identity = std::get_if<std::string>(&(*rows)[index].storage());
        if (identity == nullptr) return std::nullopt;
        return std::string_view(*identity);
      });
}

std::vector<PoseObserverBinding>
RequiredPoseObserverBindings(const CanonicalValue &value) {
  const auto *rows = std::get_if<CanonicalValue::Array>(&value.storage());
  Require(rows != nullptr && !rows->empty() &&
              rows->size() <= kMaximumPoseObserverSessions,
          "command.pose_observer_bindings", core::ProblemKind::cardinality);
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
          "command.pose_observer_bindings.policy_id", core::ProblemKind::unsupported);
      Require(!writable_object_id.has_value() ||
                  *writable_object_id != binding.object_id,
          "command.pose_observer_bindings", core::ProblemKind::duplicate);
      writable_object_id = binding.object_id;
    }
    Require(result.empty() || result.back() < binding,
          "command.pose_observer_bindings", core::ProblemKind::not_canonical);
    result.push_back(std::move(binding));
  }
  return result;
}

/// The Apply's `attribution` (the request's caller as its edge stamped it,
/// RequestAttribution in shared.fbs): {assurance, principal_id (null or
/// text), transport, client_address (omittable)}. The principal is present
/// exactly when the caller is authenticated (the journal keeps it so).
core::RequestAttributionDTO RequiredApplyAttribution(const CanonicalValue &value) {
  Require(value.is_object(), "command.attribution", core::ProblemKind::wrong_type);
  const bool with_address = value.find_object_member("client_address") != nullptr;
  RequireExactObjectSize(value, with_address ? 4U : 3U, "Apply attribution");
  try {
    auto attribution = scene::transaction_rules::CheckedAttribution(
        RequiredString(value, "transport"), RequiredString(value, "assurance"),
        OptionalString(value, "principal_id"),
        with_address ? std::optional(RequiredString(value, "client_address"))
                     : std::nullopt);
    Require(attribution.principal_id.has_value() ==
                (attribution.assurance ==
                 core::RequestAssuranceDTO::kExternallyAuthenticated),
            "attribution.principal_id", core::ProblemKind::mismatch);
    return attribution;
  } catch (const core::ProblemError &error) {
    throw core::ProblemError(error.problem()).Within("command");
  }
}

ManagerCommand DecodeCommand(const std::string_view bytes) {
  Require(!bytes.empty() && bytes.size() <= kMaximumCommandBytes,
          "command", core::ProblemKind::too_large);
  CanonicalValue root;
  try {
    root = deployment::parse_strict_json_model_yaml(bytes).root();
  } catch (const std::exception &error) {
    Fail("command", core::ProblemKind::syntax, std::nullopt, error.what());
  }
  Require(content_identity::canonical_json(root) == bytes,
          "command", core::ProblemKind::not_canonical);
  Require(root.is_object(),
          "command", core::ProblemKind::wrong_type);
  Require(RequiredString(root, "api_version") == kManagerCommandApiVersion,
          "command.api_version", core::ProblemKind::version_unsupported);
  const auto command = RequiredString(root, "command");
  if (command == "deployment_candidate_preview") {
    RequireExactObjectSize(root, 8U, "deployment candidate preview command");
    const auto deployment_revision =
        RequiredString(root, "deployment_revision");
    Require(core::IsExactLowercaseSha256Digest(deployment_revision),
          "command.deployment_revision", core::ProblemKind::not_canonical);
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
          "command.prepared_activation", core::ProblemKind::invalid_value);
    return result;
  }
  if (command == "shutdown_runtime") {
    RequireExactObjectSize(root, 2U, "shutdown command");
    return ManagerCommand{.kind = CommandKind::kShutdownRuntime};
  }
  if (command == "scene_commit") {
    RequireExactObjectSize(root, 3U, "scene commit command");
    // The parsed member as it is (OD-497 (20) M12): no second encode/parse.
    auto transaction =
        scene::DecodeSceneTransactionRequest(RequiredMember(root, "transaction"));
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
            RequiredMember(root, "candidate_request"));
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
          "command.lifetime_ns", core::ProblemKind::out_of_range);
    const auto quality = RequiredString(root, "payload_quality");
    Require(quality == "good" || quality == "unknown",
          "command.payload_quality", core::ProblemKind::unsupported);
    result.pose_payload_quality = quality == "good" ? PoseSourceQuality::kGood
                                            : PoseSourceQuality::kUnknown;
    result.pose_eligible = RequiredBool(root, "eligible");
    const auto &payload = RequiredMember(root, "payload");
    Require(payload.is_object(),
          "command.payload", core::ProblemKind::wrong_type);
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
      auto cause = BoundaryErrorOf<link::ErrorDetailsInvalidRequestT>(
          error, "invalid_request");
      if (auto *details =
              core::DetailsOf<link::ErrorDetailsInvalidRequestT>(cause)) {
        if (dynamic_cast<const core::TypedError *>(&error) == nullptr)
          details->command = "invalid";
        details->effect = link::ErrorDetailsControllerCallEffect::none;
      }
      throw core::TypedError(std::move(cause));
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
    } else if (command == "program_frame_facts") {
      // The Applied identities the facts are captured for (OD-470 (x)):
      // {record_digest, program_binding_id, program_revision,
      // retained_bundle_id, graph_revision}.
      RequireExactObjectSize(root, 7U, "program frame facts read command");
      CanonicalValue::Object identities;
      for (const auto name : {"graph_revision", "program_binding_id", "program_revision",
                              "record_digest", "retained_bundle_id"})
        identities.emplace_back(name, CanonicalValue(RequiredString(root, name)));
      result.run_start_members = CanonicalValue(std::move(identities));
    } else if (command == "applied_program" || command == "applied_binding") {
      // The artifact of the identity the selection named (content-addressed).
      RequireExactObjectSize(root, 3U, "run-start artifact read command");
      const std::string_view member =
          command == "applied_program" ? "program_revision" : "program_binding_id";
      const auto identity = RequiredString(root, member);
      Require(!identity.empty(),
          "command.run_start_read", core::ProblemKind::missing);
      result.run_start_members = CanonicalValue(CanonicalValue::Object{
          {std::string(member), CanonicalValue(std::string(identity))}});
    } else {
      RequireExactObjectSize(root, 2U, "run-start read command");
    }
    return result;
  }
  Require(command == "apply",
          "command.command", core::ProblemKind::unsupported);
  RequireExactObjectSize(root, 14U, "Apply command");
  const auto request_key = RequiredRequestKey(root, "request_key");
  auto source_label = RequiredString(root, "source_label");
  const auto deployment_revision = RequiredString(root, "deployment_revision");
  Require(core::IsExactLowercaseSha256Digest(deployment_revision),
          "command.deployment_revision", core::ProblemKind::not_canonical);
  const auto &expected = RequiredMember(root, "expected_current");
  RequireExactObjectSize(expected, 2U, "Apply expected_current");
  const auto expected_graph_revision =
      RequiredString(expected, "graph_revision");
  const auto expected_retained_bundle_id =
      RequiredString(expected, "retained_bundle_id");
  Require(RequiredBool(root, "reject_if_affected_busy"),
          "command.reject_if_affected_busy", core::ProblemKind::invalid_value);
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
          "command.accepted_impact_digest", core::ProblemKind::not_canonical);
    result.accepted_impact_digest = core::ContentDigest(*accepted);
  }
  result.deployment_candidate_receipt = RequiredDeploymentCandidateReceipt(
      RequiredMember(root, "candidate_receipt"));
  result.prepared_activation =
      RequiredPreparedActivation(RequiredMember(root, "prepared_activation"));
  result.apply_kind = component_manager::ParseManagerApplyKind(
      RequiredString(root, "apply_kind"));
  Require(result.apply_kind.has_value(), "command.apply_kind",
          core::ProblemKind::unsupported);
  result.request_attribution =
      RequiredApplyAttribution(RequiredMember(root, "attribution"));
  const auto initialization = RequiredString(root, "scene_initialization");
  Require(initialization == "preserve" || initialization == "initialize",
          "command.scene_initialization", core::ProblemKind::unsupported);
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
          "command.admission_context.kind", core::ProblemKind::unsupported);
    RequireExactObjectSize(admission_context, 2U, "parent admission context");
    result.parent_authoring_claim = RequiredParentAuthoringClaim(
        RequiredMember(admission_context, "claim"));
  }
  return result;
}

/// A typed L2 member's checks (the JSON decoder's RequiredString,
/// RequiredUnsigned and RequiredNonnegativeUnsigned): one bounded
/// non-empty string; one positive or nonnegative safe integer.
std::string L2Text(const flatbuffers::String *value, const std::string_view name) {
  Require(value != nullptr && value->size() != 0U &&
              value->size() <= kMaximumCommandIdentityBytes,
          std::string(name), core::ProblemKind::invalid_value);
  return value->str();
}
std::uint64_t L2Counter(const std::uint64_t value, const std::string_view label,
                        const std::uint64_t minimum = 1U) {
  constexpr auto kMaximumSafeInteger = 9007199254740991ULL;
  Require(value >= minimum && value <= kMaximumSafeInteger,
          std::string(label), core::ProblemKind::out_of_range);
  return value;
}

SceneRuntimeIdentity L2SceneRuntimeIdentity(const link::SceneRuntimeIdentity *value) {
  Require(value != nullptr,
          "command.expected_runtime_identity", core::ProblemKind::missing);
  SceneRuntimeIdentity result{
      L2Text(value->retained_bundle_id(), "retained_bundle_id"),
      L2Text(value->graph_revision(), "graph_revision"),
      L2Counter(value->deployment_generation(), "deployment_generation", 0U),
      L2Counter(value->program_generation(), "program_generation", 0U),
      L2Counter(value->runtime_generation(), "runtime_generation"),
  };
  Require(result.valid(),
          "command.expected_runtime_identity", core::ProblemKind::invalid_value);
  return result;
}

std::vector<core::SceneResourceId> L2SceneResourceIds(
    const flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>> &ids) {
  return CheckedSceneResourceIds(
      ids.size(), [&](const std::size_t index) -> std::optional<std::string_view> {
        return ids.Get(static_cast<flatbuffers::uoffset_t>(index))->string_view();
      });
}

/// The catalog row of an L2 request's body (element, command, run-start
/// read): generated from l2.fbs (C7); null for a body type the catalog does
/// not have.
const link::catalog::L2Row *L2RowOf(const link::L2Request body) noexcept {
  for (const auto &row : link::catalog::kL2Rows)
    if (row.body == body) return &row;
  return nullptr;
}

/// One engine request on L2 (OD-497 (20) M2), decoded from its verified
/// typed frame straight into the command its handler serves: the same
/// commands and checks as DecodeCommand's JSON form, without a text round
/// trip. The scene transaction is decoded straight from the typed table
/// (scene_transaction_link_decode.cpp) with the scene's shared request rules
/// (OD-497 (23), OD-499 (47)).
ManagerCommand DecodeL2Command(const link::L2RequestFrame &frame,
                               const link::catalog::L2Row &row) {
  switch (frame.body_type()) {
  case link::L2Request::scene_scene_commit: {
    const auto *body = frame.body_as_scene_scene_commit();
    auto transaction = detail::DecodeSceneTransactionRequest(*body->transaction());
    ManagerCommand result{
        .kind = CommandKind::kSceneCommit,
        .request_key = transaction.request_context.request_key,
        .source_label = transaction.request_context.source_label};
    result.scene_transaction = std::move(transaction);
    return result;
  }
  case link::L2Request::scene_scene_owner_read: {
    ManagerCommand result{.kind = CommandKind::kSceneOwnerRead};
    if (const auto *ids = frame.body_as_scene_scene_owner_read()->scene_resource_ids())
      result.scene_resource_ids = L2SceneResourceIds(*ids);
    return result;
  }
  case link::L2Request::scene_scene_pose_query: {
    const auto *body = frame.body_as_scene_scene_pose_query();
    const auto *revision = body->expected_projection_revision();
    ManagerCommand result{.kind = CommandKind::kScenePoseQuery};
    result.expected_scene_projection = CheckedProjectionRevision(
        L2Text(revision->retained_bundle_id(), "retained_bundle_id"),
        L2Text(revision->graph_revision(), "graph_revision"),
        L2Text(revision->scene_revision()->scene_id(), "scene_id"),
        L2Counter(revision->scene_revision()->revision_id(), "scene revision_id"),
        L2Text(revision->scene_revision()->content_hash(), "content_hash"));
    result.scene_resource_ids = L2SceneResourceIds(*body->scene_resource_ids());
    return result;
  }
  case link::L2Request::scene_scene_runtime_owner_read:
    return ManagerCommand{.kind = CommandKind::kSceneRuntimeOwnerRead};
  case link::L2Request::scene_scene_runtime_latch_between_nodes: {
    const auto *body = frame.body_as_scene_scene_runtime_latch_between_nodes();
    ManagerCommand result{.kind = CommandKind::kSceneRuntimeLatchBetweenNodes};
    if (const auto *ids = body->scene_resource_ids())
      result.scene_resource_ids = L2SceneResourceIds(*ids);
    result.expected_scene_runtime_identity =
        L2SceneRuntimeIdentity(body->expected_runtime_identity());
    return result;
  }
  default:
    break;
  }
  Require(row.run_start_read,
          "command.command", core::ProblemKind::unsupported);
  ManagerCommand result{.kind = CommandKind::kRunStartRead};
  result.run_start_read = std::string(row.command);
  switch (frame.body_type()) {
  case link::L2Request::manager_run_readiness:
    // The reader's own cycle facts: {state, resume_halt_allowed}.
    if (const auto *cycle = frame.body_as_manager_run_readiness()->program_cycle()) {
      Require(!std::string_view(link::EnumNameProgramCycleState(cycle->state())).empty(),
          "command.state", core::ProblemKind::invalid_value);
      result.run_start_members = CanonicalValue(CanonicalValue::Object{
          {"resume_halt_allowed", CanonicalValue(cycle->resume_halt_allowed())},
          {"state", CanonicalValue(std::string(link::EnumNameProgramCycleState(cycle->state())))},
      });
    }
    break;
  case link::L2Request::manager_component_frame_lookup: {
    // Its members as sent; ComponentFrameLookup checks them.
    const auto *body = frame.body_as_manager_component_frame_lookup();
    result.run_start_members = CanonicalValue(CanonicalValue::Object{
        {"frame", CanonicalValue(CanonicalValue::Object{
                      {"component_id", CanonicalValue(body->frame()->component_id()->str())},
                      {"frame_id", CanonicalValue(body->frame()->frame_id()->str())},
                  })},
        {"graph_revision", CanonicalValue(body->graph_revision()->str())},
        {"retained_bundle_id", CanonicalValue(body->retained_bundle_id()->str())},
        {"schema_version", CanonicalValue(body->schema_version()->str())},
    });
    break;
  }
  case link::L2Request::manager_program_frame_facts: {
    // The Applied identities the facts are captured for (OD-470 (x)).
    const auto *body = frame.body_as_manager_program_frame_facts();
    result.run_start_members = CanonicalValue(CanonicalValue::Object{
        {"graph_revision", CanonicalValue(L2Text(body->graph_revision(), "graph_revision"))},
        {"program_binding_id",
         CanonicalValue(L2Text(body->program_binding_id(), "program_binding_id"))},
        {"program_revision",
         CanonicalValue(L2Text(body->program_revision(), "program_revision"))},
        {"record_digest", CanonicalValue(L2Text(body->record_digest(), "record_digest"))},
        {"retained_bundle_id",
         CanonicalValue(L2Text(body->retained_bundle_id(), "retained_bundle_id"))},
    });
    break;
  }
  case link::L2Request::manager_applied_program:
    // The artifact of the identity the selection named (content-addressed).
    result.run_start_members = CanonicalValue(CanonicalValue::Object{
        {"program_revision",
         CanonicalValue(L2Text(frame.body_as_manager_applied_program()->program_revision(),
                               "program_revision"))}});
    break;
  case link::L2Request::manager_applied_binding:
    result.run_start_members = CanonicalValue(CanonicalValue::Object{
        {"program_binding_id",
         CanonicalValue(L2Text(frame.body_as_manager_applied_binding()->program_binding_id(),
                               "program_binding_id"))}});
    break;
  default:
    break;
  }
  return result;
}

CanonicalValue Unsigned(const std::uint64_t value,
                        const std::string_view label) {
  constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;
  Require(value <= kMaximumSafeInteger,
          std::string(label), core::ProblemKind::out_of_range);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue ProjectionRevision(const core::ProjectionRevisionDTO &value) {
  Require(value.valid(),
          "scene.projection_revision", core::ProblemKind::invalid_value);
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
  Require(identity.valid(),
          "scene_runtime.identity", core::ProblemKind::invalid_value);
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
          "scene_runtime.owner_read", core::ProblemKind::incomplete);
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

/// The active bundle's pose sources as the scene-runtime owner keeps them:
/// every binding with its eligibility, and the joint-state rows.
[[nodiscard]] ConfiguredPoseSourceSet
OwnerPoseSources(const deployment::RetainedBundle &bundle) {
  ConfiguredPoseSourceSet result;
  for (const auto &source : ConfiguredPoseSources(bundle)) {
    const auto &source_id = source.controllable_component_id.value();
    for (const auto &binding : source.bindings)
      result.bindings.push_back(
          {PoseObservationKey{source_id, binding.object_id, binding.policy_id},
           binding.eligible});
    if (source.joint_state)
      result.joint_states.push_back({source_id, source.joint_state->object_id,
                                     source.joint_state->policy_id,
                                     source.joint_state->topic});
  }
  return result;
}

/// Whether the bundle's pose configuration is within the process ceilings
/// (OD-526 (2)): the owner's session and observation-key capacity is that
/// configuration.
[[nodiscard]] bool
PoseConfigurationWithinCeilings(const deployment::RetainedBundle &bundle) {
  const auto sources = ConfiguredPoseSources(bundle);
  std::size_t bindings = 0U;
  for (const auto &source : sources)
    bindings += source.bindings.size();
  return sources.size() <= kMaximumPoseObserverSessions &&
         bindings <= kDefaultMaximumPoseObservationKeys;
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
          "scene_runtime.observation", core::ProblemKind::invalid_value);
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
          "scene_runtime.latch", core::ProblemKind::invalid_value);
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
          std::string(label), core::ProblemKind::not_canonical);
  return parsed.root();
}

CanonicalValue
SceneOwnerReadResponse(const core::ProjectionRevisionDTO &projection_revision,
                       const core::LogicalSceneSnapshotDTO &snapshot) {
  Require(projection_revision.valid() &&
              snapshot.locally_valid() &&
              snapshot.revision == projection_revision.scene_revision,
          "logical_scene.owner_read", core::ProblemKind::mismatch);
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

/// An error as a reply carries it (OD-547 (2)): lean (core::ErrorLeanCanonicalValue:
/// a lean_cut list keeps its first item and its total), in its canonical
/// form; whole only in its writer's record (CommandReply::Keep). A member
/// past its schema capacity is a producer defect: the reply's oversized
/// refusal, as a reply past its bound. Cold path.
CanonicalValue CarriedErrorValue(const core::ErrorDTO &error) {
  try {
    return core::ErrorLeanCanonicalValue(error);
  } catch (const std::length_error &) {
    auto oversized = core::MakeError("manager_command_response_oversized",
                                     link::ErrorReason::member_over_capacity);
    oversized.producer = std::string(kManagerProducer);
    return core::ErrorCanonicalValue(oversized);
  }
}

/// The error of a refused Manager response: its one carried form (the
/// reply's `ManagerCommandError.error`).
CanonicalValue ResponseErrorValue(const core::ErrorDTO &error,
                                  const std::string_view producer = kManagerProducer) {
  Require(!error.code.empty(),
          "response.error.code", core::ProblemKind::empty);
  auto named = error;
  if (named.producer.empty()) named.producer = std::string(producer);
  return CarriedErrorValue(named);
}

/// `reply` keeps the error before it leaves (CommandReply::Keep, OD-547 (1)).
template <class Reply>
CanonicalValue SceneCandidatePreviewResponse(
    const Reply &reply, const core::Result<core::SceneCandidatePreviewDTO> &result) {
  if (!result.ok()) {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version",
         CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
        {"error", ResponseErrorValue(reply.Keep(result.error()))},
        {"ok", CanonicalValue(false)},
    });
  }
  const auto encoded = scene::EncodeSceneCandidatePreview(result.value());
  if (encoded.size() > kMaximumResponseBytes - 1024U) {
    return CanonicalValue(CanonicalValue::Object{
        {"api_version",
         CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
        {"error",
         ResponseErrorValue(reply.Keep(core::MakeError("scene_candidate_preview_oversized")))},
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
          "command.scene_transaction", core::ProblemKind::missing);
  Require(result.presence_valid() &&
              result.request_key == *command.request_key,
          "scene.commit_result", core::ProblemKind::mismatch);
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

CanonicalValue DetailedErrorResponse(
    const core::ErrorDTO &error,
    const std::string_view producer = kManagerProducer) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"error", ResponseErrorValue(error, producer)},
      {"ok", CanonicalValue(false)},
  });
}

CanonicalValue ErrorResponse(const core::ErrorDTO &error) {
  return DetailedErrorResponse(error);
}

/// An Apply refusal: `error`, kept by `reply` before it leaves
/// (CommandReply::Keep, OD-547 (1)).
template <class Reply>
CanonicalValue ApplyDetailedErrorResponse(
    const Reply &reply, const ManagerCommand &command, const core::ErrorDTO &error) {
  Require(command.request_key.has_value(),
          "command.request_key", core::ProblemKind::missing);
  return CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string(kManagerCommandResponseApiVersion))},
      {"error", ResponseErrorValue(reply.Keep(error))},
      {"ok", CanonicalValue(false)},
      {"request_key", RequestKeyValue(*command.request_key)},
  });
}

template <class Reply>
CanonicalValue ApplyKnownNoEffectDetailedErrorResponse(
    const Reply &reply, const ManagerCommand &command, const core::ErrorDTO &error) {
  auto marked = error;
  core::SetEffectNone(marked);
  return ApplyDetailedErrorResponse(reply, command, marked);
}

template <class Reply>
CanonicalValue ApplyKnownNoEffectErrorResponse(
    const Reply &reply, const ManagerCommand &command, const std::string_view code) {
  return ApplyKnownNoEffectDetailedErrorResponse(
      reply, command, core::MakeError(code));
}

template <class Reply>
CanonicalValue ApplyUnavailableResponse(const Reply &reply, const ManagerCommand &command) {
  return ApplyKnownNoEffectErrorResponse(
      reply, command, kKernelOwnerUnavailableReasonCode);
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
          "deployment_impact.activation_root", core::ProblemKind::missing);
  const auto prepared = UnderBoundaryCode("deployment_candidate_rejected", [&] {
    return deployment::FilesystemPreparedActivationRepository(activation_root)
        .get_verified(prepared_activation_id);
  });
  Require(prepared != nullptr &&
              prepared->retained_bundle_id() == candidate.retained_bundle_id(),
          "deployment_impact.prepared_activation", core::ProblemKind::unknown_reference);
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
          "command.request_key", core::ProblemKind::missing);
  const auto succeeded =
      result.state ==
      component_manager::ManagerNamedApplyResultState::kSucceeded;
  Require(succeeded ==
              (result.terminal_outcome.has_value() &&
               result.terminal_outcome->succeeded()),
          "manager.apply_result", core::ProblemKind::mismatch);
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
    failure = CanonicalValue(CanonicalValue::Object{
        {"effect_boundary",
         CanonicalValue(std::string(
             component_manager::ToString(retained.effect_boundary)))},
        {"effect_disposition",
         CanonicalValue(std::string(
             component_manager::ToString(retained.effect_disposition)))},
        {"error", CarriedErrorValue(retained.error)},
        {"phase", CanonicalValue(
                      std::string(component_manager::ToString(retained.phase)))},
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

void TrySendResponse(int client, const CanonicalValue &response) noexcept;

/// One command client's request, read without waiting: the lane polled the
/// client readable (S1.8, F2). nullopt when it closed, sent nothing whole or
/// sent more than a command's bound; the oversized one is first answered with
/// one typed error, never waiting (C21), the others closed themselves.
std::optional<std::string> ReceiveCommand(const int client) {
  std::array<char, kMaximumCommandBytes + 1U> bytes{};
  ssize_t count = -1;
  do {
    count = ::recv(client, bytes.data(), bytes.size(), MSG_TRUNC | MSG_DONTWAIT);
  } while (count < 0 && errno == EINTR);
  if (count <= 0) return std::nullopt;
  if (static_cast<std::size_t>(count) > kMaximumCommandBytes) {
    TrySendResponse(client, ErrorResponse(core::MakeError("manager_command_oversized",
                                                          link::ErrorReason::member_over_capacity)));
    return std::nullopt;
  }
  return std::string(bytes.data(), static_cast<std::size_t>(count));
}

/// One reply already encoded (`bytes`, its canonical JSON) in one packet
/// (OD-497 (20) M12: encoded once by its caller).
void TrySendEncodedResponse(const int client, std::string bytes) noexcept {
  try {
    if (bytes.empty()) {
      return;
    }
    // One packet: the marker byte (packet_framing.hpp) and the reply.
    if (bytes.size() + 1U >
        private_stream::AtomicResponseCapacity(client, kMaximumResponseBytes)) {
      bytes = content_identity::canonical_json(ErrorResponse(core::MakeError(
          "manager_command_response_oversized",
          link::ErrorReason::member_over_capacity)));
    }
    // Never waits (S1.8, F2): one reply to a client that sent one request
    // fits its socket by AtomicResponseCapacity, so a full socket is a client
    // that is not reading.
    ssize_t count = -1;
    do {
      count = private_stream::SendPacket(client, private_stream::kLastPacket, bytes,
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

void TrySendResponse(const int client,
                     const CanonicalValue &response) noexcept {
  try {
    TrySendEncodedResponse(client, content_identity::canonical_json(response));
  } catch (...) {
    // As TrySendEncodedResponse: a client that may be gone loses only its
    // reply.
  }
}

/// A one-shot reply larger than one packet (S1.10, E5): its marked packets
/// (packet_framing.hpp) not yet sent, sent by the lane that owns it as the client takes them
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

/// One one-shot reply (S1.10): one last-marked packet when it fits the
/// client's socket; else marked packets up to kMaximumManagerMessageBytes
/// (a run-start read's applied Program), the packets the socket does not take
/// now left in `pending` for the lane. Never waits.
void SendOneShotResponse(FileDescriptor client, const CanonicalValue &response,
                         std::vector<PendingReply> &pending) noexcept {
  try {
    auto bytes = content_identity::canonical_json(response);
    if (bytes.size() > gateway::kMaximumManagerMessageBytes)
      bytes = content_identity::canonical_json(ErrorResponse(core::MakeError(
          "manager_command_response_oversized",
          link::ErrorReason::member_over_capacity)));
    const auto capacity =
        private_stream::AtomicResponseCapacity(client.get(), kMaximumResponseBytes);
    if (capacity == 0U) return;
    if (bytes.size() + 1U <= capacity) {
      TrySendEncodedResponse(client.get(), std::move(bytes));
      return;
    }
    PendingReply reply{std::move(client), {}, 0U};
    static_cast<void>(private_stream::ForEachPacket(
        bytes, private_stream::PacketSize(capacity),
        [&](const char marker, const std::string_view part) {
          std::string packet(1U, marker);
          packet.append(part);
          reply.packets.push_back(std::move(packet));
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
/// value, typed by the descriptor-driven converter as the request's L2Result
/// arm (document_converter.hpp, OD-493 G-cat2: one path for every answer and
/// document), `ok:false` its typed refusal. The lane that runs the command;
/// never waits.
class CommandReply final {
public:
  /// `errors`: the Manager's writer of the errors it sends (OD-547 (1)).
  CommandReply(FileDescriptor client, std::vector<PendingReply> &pending,
               const detail::ManagerErrorWriter errors) noexcept
      : client_(std::move(client)), pending_(&pending), errors_(errors) {}
  /// `element` and `command`: the request's (its L2Request catalog row).
  CommandReply(engine_link::EngineLinkReceiver &link, const std::uint64_t request_id,
               const std::string_view element, std::string command,
               const detail::ManagerErrorWriter errors) noexcept
      : link_(&link), request_id_(request_id), element_(element), command_(std::move(command)),
        errors_(errors) {}

  /// `error` recorded whole once in the Manager's History, as it leaves
  /// (OD-547 (1)): the copy to send, naming its record (an error that names
  /// a reference already passes through). Every error a reply carries is
  /// kept here first; Refuse and SendSceneCommit keep theirs themselves.
  [[nodiscard]] core::ErrorDTO Keep(const core::ErrorDTO &error) const {
    auto named = error;
    if (named.producer.empty()) named.producer = std::string(kManagerProducer);
    // A state read answered "nothing applied" is an answer, no failure: it
    // has no record of its own.
    if (detail::IsNothingAppliedAnswer(command_, named.code)) return named;
    return errors_.Keep(named, link_ != nullptr
                                   ? detail::RefusedRequest{request_id_, element_, command_}
                                   : detail::RefusedRequest{std::nullopt, {}, command_});
  }

  /// The one-shot request's command, known once it is decoded.
  void NameCommand(const std::string_view command) {
    if (link_ == nullptr) command_ = command;
  }

  /// The engine request this reply answers; nullopt for a one-shot client.
  [[nodiscard]] std::optional<std::uint64_t> engine_request_id() const noexcept {
    return link_ != nullptr ? std::optional(request_id_) : std::nullopt;
  }

  /// A one-shot client's connection, for the shutdown hand-over; the
  /// engine link never sends `shutdown_runtime` (RouteEngineRequest).
  [[nodiscard]] FileDescriptor TakeClient() noexcept { return std::move(client_); }

  /// An answer (`ok:true`); on the one-shot socket any reply value.
  /// Refusals on the link go through Refuse (typed, never read back from a
  /// JSON reply).
  void Send(const CanonicalValue &response) noexcept {
    if (link_ == nullptr) {
      SendOneShotResponse(std::move(client_), response, *pending_);
      return;
    }
    try {
      CanonicalValue::Object value;
      for (const auto &[name, member] : response.as_object())
        if (name != "api_version" && name != "ok" && name != "command")
          value.emplace_back(name, member);
      // A cold encoder (the run-start reads and scene answers are cold
      // paths): bounded by the Manager's frame bound, grown as built.
      link::Encoder encoder(link::catalog::kL2FrameAnswerBytes,
                            link::catalog::kL2FrameAnswerOffsets, false);
      const auto frame = link::document::EncodeL2Result(
          encoder, request_id_, element_, command_, CanonicalValue(std::move(value)));
      if (frame.ok()) {
        static_cast<void>(link_->Send(std::string(
            reinterpret_cast<const char *>(frame.bytes.data()), frame.bytes.size())));
        return;
      }
      // A reply the link's schema cannot carry (OD-493 G-cat2): the
      // Manager's typed refusal with the converter's account
      // (detail::SchemaRefusedReplyError), recorded whole once and carried
      // with its reference (SendRefusal keeps it, OD-547 (1)).
      SendRefusal(detail::SchemaRefusedReplyError(frame.refusal, kManagerProducer));
    } catch (...) {
      // Allocation only: the engine records the request as unanswered when
      // the link closes; nothing else can be reported on it.
    }
  }

  /// A refusal: one typed error (the one-shot reply's `error` member; the
  /// link's typed LinkError).
  void Refuse(const core::ErrorDTO &error) noexcept {
    try {
      if (link_ == nullptr) {
        SendOneShotResponse(std::move(client_), ErrorResponse(Keep(error)), *pending_);
        return;
      }
      SendRefusal(error);
    } catch (...) {
      // Allocation only, as Send.
    }
  }

  /// A scene commit's reply (`response`, SceneCommitResponse of `result`,
  /// whose error the caller kept first, Keep): on the link the typed
  /// SceneSceneCommitResult, a failed commit included (OD-499 (47)): its
  /// typed `projection_status` tells a proven no-effect failure from an
  /// unknown outcome, its `error` is the scene owner's.
  void SendSceneCommit(const CanonicalValue &response,
                       const core::SceneCommitResultDTO &result) noexcept {
    if (link_ == nullptr) {
      Send(response);
      return;
    }
    try {
      const auto request_key = core::RequestKeyText(result.request_key);
      std::optional<core::ErrorDTO> error;
      if (result.error.has_value())
        error = Keep(*result.error);
      link::Encoder encoder(link::catalog::kL2FrameAnswerBytes,
                            link::catalog::kL2FrameAnswerOffsets, false);
      encoder.Begin();
      link::LinkErrorIn error_in;
      if (error.has_value())
        error_in.built = core::LinkErrorOffset(encoder, *error);
      link::SceneRevisionIn scene;
      link::ProjectionRevisionIn projection;
      link::SceneSceneCommitResultIn value;
      if (result.committed_projection_revision.has_value()) {
        const auto &revision = *result.committed_projection_revision;
        scene.content_hash = revision.scene_revision.content_hash.value();
        scene.revision_id = revision.scene_revision.revision_id;
        scene.scene_id = revision.scene_revision.scene_id.value();
        projection.graph_revision = revision.graph_revision.value();
        projection.retained_bundle_id = revision.retained_bundle_id.value();
        projection.scene_revision = &scene;
        value.committed_projection_revision = &projection;
      }
      if (error.has_value()) value.error = &error_in;
      value.projection_status = LinkProjectionStatus(result.projection_status);
      value.replay_status = LinkReplayStatus(result.replay_status);
      value.request_key = request_key;
      value.transaction_sequence = result.transaction_sequence;
      if (result.update_status.has_value())
        value.update_status = LinkUpdateStatus(*result.update_status);
      link::L2ResultFrameIn frame;
      frame.request_id = request_id_;
      frame.value = {link::L2Result::scene_scene_commit, &value};
      link::L2FrameIn root;
      root.message = {link::L2Message::result, &frame};
      const auto bytes =
          encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
      if (!encoder.failed() && !bytes.empty()) {
        static_cast<void>(link_->Send(
            std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
        return;
      }
      // Every member is bounded by its schema capacity (identities, the
      // scene owner's error cut at its entry), so this is a defect between
      // the Manager and the schema: the Manager's generic refusal.
      auto refusal = core::MakeError("manager_command_rejected");
      refusal.producer = std::string(kManagerProducer);
      SendRefusal(refusal);
    } catch (...) {
      // Allocation only, as Send.
    }
  }

private:
  static link::SceneProjectionCommitStatus
  LinkProjectionStatus(const core::SceneProjectionCommitStatusDTO status) noexcept {
    switch (status) {
      case core::SceneProjectionCommitStatusDTO::kNotAttempted:
        return link::SceneProjectionCommitStatus::not_attempted;
      case core::SceneProjectionCommitStatusDTO::kCommitted:
        return link::SceneProjectionCommitStatus::committed;
      case core::SceneProjectionCommitStatusDTO::kRejectedRollbackProven:
        return link::SceneProjectionCommitStatus::rejected_rollback_proven;
      case core::SceneProjectionCommitStatusDTO::kFailedProjectionUncertain:
        break;
    }
    return link::SceneProjectionCommitStatus::failed_projection_uncertain;
  }
  static link::RequestReplayStatus
  LinkReplayStatus(const core::RequestReplayStatusDTO status) noexcept {
    switch (status) {
      case core::RequestReplayStatusDTO::kAcceptedNew:
        return link::RequestReplayStatus::accepted_new;
      case core::RequestReplayStatusDTO::kReplayedExact:
        return link::RequestReplayStatus::replayed_exact;
      case core::RequestReplayStatusDTO::kRequestResultExpired:
        return link::RequestReplayStatus::request_result_expired;
      case core::RequestReplayStatusDTO::kRequestIdConflict:
        return link::RequestReplayStatus::request_id_conflict;
      case core::RequestReplayStatusDTO::kRequestLedgerFull:
        break;
    }
    return link::RequestReplayStatus::request_ledger_full;
  }
  static link::SceneUpdateStatus LinkUpdateStatus(const core::SceneUpdateStatusDTO status) noexcept {
    switch (status) {
      case core::SceneUpdateStatusDTO::kGeometryChanged:
        return link::SceneUpdateStatus::geometry_changed;
      case core::SceneUpdateStatusDTO::kFreshnessOnly:
        return link::SceneUpdateStatus::freshness_only;
      case core::SceneUpdateStatusDTO::kNoOp:
        break;
    }
    return link::SceneUpdateStatus::no_op;
  }

  /// One typed error, kept (Keep), as the link's typed refusal
  /// (detail::EncodeL2Refusal: lean).
  void SendRefusal(const core::ErrorDTO &error) {
    const auto wire = Keep(error);
    link::Encoder encoder(link::catalog::kL2FrameAnswerBytes,
                          link::catalog::kL2FrameAnswerOffsets, false);
    static_cast<void>(
        link_->Send(detail::EncodeL2Refusal(encoder, request_id_, wire)));
  }

  FileDescriptor client_;
  std::vector<PendingReply> *pending_{};
  engine_link::EngineLinkReceiver *link_{};
  std::uint64_t request_id_{};
  std::string_view element_;
  std::string command_;
  detail::ManagerErrorWriter errors_;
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

  [[nodiscard]] std::shared_ptr<const deployment::RetainedBundle> get_verified(
      const core::RetainedBundleId &retained_bundle_id) const override {
    // Under the lock only the lookup and the insert (memory work); the
    // file read and the verification run outside it, so a cold
    // verification on one lane holds no other lane's lookup (OD-497 (20)
    // M6). Bundles are content-addressed and immutable: two concurrent
    // verifications of one id reach the same value, the first insert stays.
    {
      std::lock_guard lock(mutex_);
      const auto cached = bundles_by_id_.find(retained_bundle_id.value());
      if (cached != bundles_by_id_.end()) {
        return cached->second;
      }
    }
    auto verified = bundles_.get_verified(retained_bundle_id);
    if (verified == nullptr) {
      return nullptr;
    }
    std::lock_guard lock(mutex_);
    return bundles_by_id_
        .emplace(retained_bundle_id.value(), std::move(verified))
        .first->second;
  }

  [[nodiscard]] std::optional<deployment::VerifiedRetainedProductArtifact>
  get_verified(
      const deployment::RetainedProductArtifactQuery &query) const override {
    // As the bundles: verified outside the lock (M6).
    const auto find = [&] {
      return std::find_if(product_artifacts_.begin(), product_artifacts_.end(),
                          [&](const auto &entry) { return entry.first == query; });
    };
    {
      std::lock_guard lock(mutex_);
      if (const auto cached = find(); cached != product_artifacts_.end())
        return cached->second;
    }
    auto verified = artifacts_.get_verified(query);
    if (!verified.has_value()) {
      return std::nullopt;
    }
    std::lock_guard lock(mutex_);
    if (const auto cached = find(); cached != product_artifacts_.end())
      return cached->second;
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
    const auto unresolved = [&] {
      link::ErrorDetailsScenePoseT details;
      details.reference_link = reference_link;
      details.frame_role_id = carrier.frame_role_id.value();
      details.model_instance_id = carrier.model_instance_id.value();
      return core::MakeError("scene_runtime_pose_reference_unresolved",
                             std::move(details));
    };
    const auto link_unknown = [&] {
      link::ErrorDetailsScenePoseT details;
      details.reference_link = reference_link;
      return core::MakeError("scene_runtime_pose_reference_link_unknown",
                             std::move(details));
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
      if (bundle == nullptr) return Reply::Err(unresolved());
      const auto &maps = bundle->value().compiled_products.symbol_role_maps;
      if (maps.size() != 1U) return Reply::Err(unresolved());
      const auto model_map =
          deployment::FilesystemVerifiedRetainedModelMapSource(package_root_,
                                                               activation_root_)
              .get_verified({retained_bundle_id, maps.front().product_id});
      if (!model_map.has_value()) return Reply::Err(unresolved());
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
        return Reply::Err(link_unknown());
      const auto &planning = bundle->value().compiled_products.planning_collision_model;
      const auto urdf = get_verified(deployment::RetainedProductArtifactQuery{
          retained_bundle_id, planning.product_id, planning.product_kind,
          core::ArtifactRoleId("urdf")});
      if (!urdf.has_value()) return Reply::Err(unresolved());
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
      return Reply::Err(SceneRuntimeFailureFromException(unresolved(), error));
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
          "deployment_impact.model_map", core::ProblemKind::unknown_reference);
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
    Require(io_signals.ok(),
          "deployment_impact.io_signals", core::ProblemKind::unknown_reference);
    deployment::CellCollisionFacts facts;
    std::optional<deployment::VerifiedRetainedPlanningModel> model;
    const auto &products = candidate.value().compiled_products;
    if (products.symbol_role_maps.size() == 1U) {
      const auto model_map =
          deployment::FilesystemVerifiedRetainedModelMapSource(package_root_, activation_root_)
              .get_verified({candidate.retained_bundle_id(),
                             products.symbol_role_maps.front().product_id});
      Require(model_map.has_value(),
          "deployment_impact.model_map", core::ProblemKind::unknown_reference);
      facts = deployment::cell_collision_facts(*model_map);
      // The installed package wins; a previewed candidate is read from the
      // activation store (as for the model map).
      model = deployment::FilesystemVerifiedRetainedPlanningModelSource(package_root_,
                                                                        activation_root_)
                  .get_verified(deployment::RetainedPlanningModelQuery{
                      candidate.retained_bundle_id(),
                      products.planning_collision_model.product_id});
      Require(model.has_value(),
          "deployment_impact.planning_model", core::ProblemKind::unknown_reference);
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
              if (!head.ok()) {
                auto err = head.error();
                if (err.producer.empty()) err.producer = "component_manager";
                throw core::TypedError(std::move(err));
              }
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
              return SendCarriedObjectLostSignal(loss);
            }),
        plan_source_(stores_.active_bundle_publication_store(),
                     stores_.apply_journal(),
                     BuildBootstrapRuntimePlan(admission_, verified_package_)),
        active_runtime_(
            plan_source_, execution_host_adapter_, execution_host_adapter_,
            [this] { return ElapsedNs(); }),
        planned_maintenance_gate_(
            [this] { return ReadPlannedMaintenanceState(); },
            [this](const bool continue_posted) {
              return ClosePlannedMaintenanceAdmission(continue_posted);
            }),
        planned_maintenance_(plan_source_, planned_maintenance_gate_),
        named_apply_(
            stores_.apply_journal(), plan_source_, verified_package_,
            verified_package_, stores_.active_bundle_publication_store(),
            original_manager_scene_maintenance_, execution_host_adapter_,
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
            [this](const component_manager::ManagerApplyIntentDTO &) {
              TryPublishApplyTransition();
            },
            [this](const auto &intent, const auto attempt) {
              return PrepareSuccessfulApplySettlement(intent, attempt);
            },
            site_facts_,
            // OD-547 (1): the Manager records a terminal Apply failure whole
            // once; the retained failure carries the reference.
            [this](const core::ErrorDTO &error, const std::string_view event_type) {
              // Each Apply's failure is its own, never a repeat.
              return detail::ManagerErrorWriter(error_references_, historian_.get())
                  .Keep(error, {}, event_type);
            }),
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
    // G slice 2: the Manager writes each Apply's terminal record itself: the
    // journal observes the committed terminal, the Apply progress lane
    // writes the record.
    stores_.apply_journal().SetTerminalObserver(
        [this](const component_manager::PersistedManagerApplyStatus &status) {
          PostApplyRecord(status);
        });
    // Audit R2: every Apply journal change (progress, terminal, a new
    // publication's receipt) asks for a reconcile pass, which publishes it.
    stores_.apply_journal().SetChangeObserver([this] { RequestReconcile(); });
    g_abandon_signal_fd.store(execution_host_adapter_.AbandonSignalFd(),
                              std::memory_order_release);
    if (!stop_forced_fd_) FailErrno("manager.stop_forced_signal");
    g_stop_forced_fd.store(stop_forced_fd_.get());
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
      // OD-541 (1): the urgent-control links exist before any child does.
      StartUrgentControlLinks();
      application_processes_.StartImmediate();
      EnsureBootstrap();
      // Every application start begins with an empty cell (B1, OD-122 (8)):
      // the stores are fresh, so the current plan is the canonical-empty
      // bootstrap. This launches its execution host, once, on the main
      // thread, which lives as long as the Manager (build spec 3.2, 3.4).
      // Nothing from a previous run is recreated or resumed.
      static_cast<void>(LaunchEmptyRuntimeAndPublish());
    } catch (...) {
      g_abandon_signal_fd.store(-1, std::memory_order_release);
      g_stop_forced_fd.store(-1);
      // Why this start failed, while History is open (a stop request during
      // the start is no failure); main prints it as well.
      if (historian_ != nullptr && g_stop_requested == 0)
        RecordFailure(CaughtFailure(), "application_start_failed");
      CloseRecords();
      throw;
    }
  }

  /// Runs after Run has returned or thrown: every lane is joined, so nothing
  /// posts any more.
  ~ManagerDaemon() {
    g_abandon_signal_fd.store(-1, std::memory_order_release);
    g_stop_forced_fd.store(-1);
    CloseRecords();
  }

  /// OD-298 (a): the main thread only ticks and supervises. It keeps the
  /// status tick, the signals, the outstanding-exchange information and the
  /// supervision of the application's processes, and runs the stop
  /// sequence. Commands and the reconcile passes run on the command lane, the scene
  /// element and `scene_runtime_observe` on the scene lane (OD-498 (i)),
  /// in today's order. The main thread waits for its next tick, a stop
  /// request (the abandon signal the stop signal writes), a hand-over from
  /// the command lane or an application process's exit (its pidfd, OD-497
  /// (20) M15); it never waits on the execution host, the Program Runner or
  /// a client.
  int Run() {
    CommandSocket command_socket(config_.manager_run_root);
    // OD-216: the status stream's own socket and accepting thread. Declared
    // after the socket: on return the thread stops (ending every
    // subscription) before the socket closes.
    CommandSocket status_socket(config_.manager_run_root,
                                kManagerStatusSocketFileName);
    // The engine's link L2 (contract §1), served by its link thread and the scene lane.
    CommandSocket engine_socket(config_.manager_run_root,
                                engine_link::kManagerEngineSocketName);
    // S1.10 (OD-416, M1 and M2; OD-470 (aw) N8, (bd) 95/96): Headless's run
    // path to the Program engine and the Manager's P1/P2 link with its P2
    // state. Destroyed after EndApplication: the command lane and the
    // run-start worker (which read the P2 state) have stopped, and the
    // engine's exit ends every relayed exchange.
    detail::ManagerRunRelay run_relay(config_.manager_run_root, kRunRelayConnectLimit,
                                      application_start_text_, &engine_silence_,
                                      [this] { WakeManagerLiveness(); });
    run_relay.Start();
    program_link_ = &run_relay;
    program_state_ = &run_relay.status();
    command_socket_ = &command_socket;
    engine_socket_ = &engine_socket;
    struct ClearRunHandles final {
      detail::ManagerRunRelay *&link;
      const detail::ProgramStatus *&state;
      CommandSocket *&command_sock;
      CommandSocket *&engine_sock;
      ~ClearRunHandles() {
        link = nullptr;
        state = nullptr;
        command_sock = nullptr;
        engine_sock = nullptr;
      }
    } const clear_run_handles{program_link_, program_state_, command_socket_, engine_socket_};
    const std::jthread status_acceptor(
        [this, socket = status_socket.get()](const std::stop_token stop) {
          status_stream_.Run(socket, stop);
        });
    main_wake_fd_ = FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!main_wake_fd_) FailErrno("manager.main_wake");
    scene_lane_wake_fd_ =
        FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!scene_lane_wake_fd_) FailErrno("manager.scene_lane_wake");
    command_lane_wake_fd_ =
        FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!command_lane_wake_fd_) FailErrno("manager.command_lane_wake");
    // SX-3021, OD-529 (C16): the one-shot client capacity from the Manager's
    // descriptor ceiling, its standing descriptors and the declared bounds
    // of every descriptor user opened after this point; none left refuses
    // the start.
    rlimit descriptor_limit{};
    if (::getrlimit(RLIMIT_NOFILE, &descriptor_limit) != 0)
      FailErrno("manager.descriptor_limit");
    command_clients_.emplace(detail::CommandClientCapacity(
        descriptor_limit.rlim_cur, detail::OpenDescriptorCount(),
        DeclaredDescriptorBound()));
    // Before the lanes. Every exit from here runs EndApplication (the try
    // below and its catch), whose StopCommandLane stops it before
    // run_status_relay ends (it reads its P2 state).
    run_start_worker_ = std::jthread(
        [this](const std::stop_token stop) { RunRunStartWorker(stop); });
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    auto next_status_tick = std::chrono::steady_clock::now();
    std::string_view ended_by = "stop_signal";
    try {
      StartNativeManagerLivenessLane();
      StartApplyProgressLane();
      StartHostEventStream();
      StartEngineLinkThread(engine_socket);
      StartCommandLane();
      StartSceneLane(command_socket);
      while (g_stop_requested == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_status_tick) {
          status_board_.AdvanceTick();
          PublishOutstandingExchanges();
          status_board_.NotifyIfChanged();
          if (historian_ != nullptr)
            refusal_episodes_.Flush(*historian_, HostHistorianRecordTime());
          if (SuperviseApplication()) {
            EndApplication();
            return kApplicationComponentExitStatus;
          }
          next_status_tick = now + kStatusTickPeriod;
        }
        std::optional<core::ErrorDTO> host_event_stream_lost;
        std::optional<core::ErrorDTO> urgent_link_lost;
        {
          std::lock_guard lock(command_lane_mutex_);
          if (command_lane_failure_.has_value())
            // A lane's internal error (the command lane, the engine link
            // thread or the Apply progress lane, OD-470 (bk) 133): the
            // manager-failure end below (the catch).
            Fail("manager.command_lane", core::ProblemKind::invalid_value,
                 std::nullopt, *command_lane_failure_);
          if (shutdown_client_.has_value()) {
            // shutdown_runtime (the first stop request): the stop sequence
            // runs here; its client is answered once it ended.
            ended_by = "shutdown_runtime";
            break;
          }
          host_event_stream_lost = host_event_stream_lost_;
          urgent_link_lost = urgent_link_lost_;
        }
        // OD-470 (bj) 127: the host's event stream lost while the host lives
        // ends the application the same way a host exit does. A host that
        // did exit is recorded with its exit: its pidfd is read first
        // (readable once it exited, even before it was reaped; no wait).
        if (host_event_stream_lost.has_value()) {
          static_cast<void>(execution_host_adapter_.ObserveHostExit());
          if (!SuperviseApplication()) {
            core::LogLine(core::LogSeverity::kError,
                          core::LogText("execution_host event stream lost: ",
                                        core::ErrorJson(*host_event_stream_lost)),
                          host_event_stream_lost->code);
            RecordApplicationEnd("execution_host_stream_lost", std::nullopt,
                                 host_event_stream_lost);
          }
          EndApplication();
          return kApplicationComponentExitStatus;
        }
        // OD-541 (5): the urgent-control link lost while the host lives is a
        // component fault that ends the application (no reattach,
        // OD-122 (1)); a host that did exit is recorded with its exit, as
        // above.
        if (urgent_link_lost.has_value()) {
          static_cast<void>(execution_host_adapter_.ObserveHostExit());
          if (!SuperviseApplication()) {
            core::LogLine(core::LogSeverity::kError,
                          core::LogText("urgent-control link lost: ",
                                        core::ErrorJson(*urgent_link_lost)),
                          urgent_link_lost->code);
            RecordApplicationEnd("urgent_link_lost", std::nullopt, urgent_link_lost);
          }
          EndApplication();
          return kApplicationComponentExitStatus;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                next_status_tick - std::chrono::steady_clock::now());
        std::array<pollfd, 3U> descriptors{
            {{main_wake_fd_.get(), POLLIN, 0},
             {stop_fd, POLLIN, 0},
             {application_processes_.ExitFd(), POLLIN, 0}}};
        const int ready = ::poll(
            descriptors.data(), descriptors.size(),
            static_cast<int>(std::max<std::int64_t>(1, remaining.count())));
        if (ready < 0 && errno != EINTR) FailErrno("manager.main_thread.poll");
        if (ready > 0 && (descriptors[0].revents & POLLIN) != 0) {
          std::uint64_t count = 0U;
          [[maybe_unused]] const auto io_result = ::read(main_wake_fd_.get(), &count, sizeof(count));
        }
        // An application process exited: seen at once, not at the next tick.
        if (ready > 0 && (descriptors[2].revents & POLLIN) != 0 && SuperviseApplication()) {
          EndApplication();
          return kApplicationComponentExitStatus;
        }
      }
      RecordApplicationEnd(ended_by, std::nullopt);
    } catch (...) {
      // A Manager-internal failure (memory only; the stop sequence's last
      // step writes it).
      RecordApplicationEnd("manager_failure", std::nullopt, CaughtFailure());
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

  /// The command lane (OD-298 (a)): the Manager's one-shot commands that are
  /// not the scene lane's, one at a time, in arrival order, with the
  /// reconcile passes events ask for. The scene lane reads every one-shot
  /// request and hands the lane the others with their client
  /// (QueueOneShotRequest, its wake). Each turn sends the replies' waiting
  /// packets and the run-start answers the worker handed back, then runs one
  /// handed request. Its waits are inside a command (the host or Runner
  /// exchanges, the report's audit); its reconcile passes and scene-runtime
  /// publications run on events (audit R2). It ends on the application stop (the adapter's abandon
  /// signal) or after handing a shutdown_runtime request to the main thread.
  /// A failure is handed to the main thread, which ends the application.
  void StartCommandLane() {
    Require(!command_lane_.joinable(),
          "manager.command_lane", core::ProblemKind::duplicate);
    command_lane_ = std::thread([this] { RunCommandLane(); });
  }

  /// The scene lane (OD-498 (i), OD-497 (20) M8): the scene element's one
  /// line (contract §1, §5.6) and the one-shot intake, so no scene request
  /// and no carried-object-lost Stop waits behind a command-lane command.
  /// Rebuilt in S1.8 (OD-411 (6), F2, JR-37): the lane polls the listening
  /// socket, every accepted one-shot client that has not sent its request
  /// yet, its wake, its replies' waiting packets and the carried-object-lost
  /// Stops whose reply is outstanding. A client waits for its turn without a
  /// time limit and holds up no other: only a client that sent its request
  /// is read, and a reply is sent without waiting. Each turn pushes F17 when
  /// the revision changed, serves the engine's scene-element requests the L2
  /// link thread handed over (every one, in arrival order), then reads every
  /// client that sent its request (oldest first): `scene_runtime_observe` is
  /// served here, every other command goes to the command lane in that
  /// order; then accepts. The engine link itself is read on its own thread
  /// (OD-470 (bh) 113). Its waits are the scene commands' own (none on
  /// another lane). It ends on the application stop (the adapter's abandon
  /// signal); a failure is handed to the main thread, which ends the
  /// application.
  void StartSceneLane(const CommandSocket &socket) {
    Require(!scene_lane_.joinable(),
          "manager.scene_lane", core::ProblemKind::duplicate);
    scene_lane_ = std::thread([this, &socket] { RunSceneLane(socket); });
  }


  /// The engine's link L2 on its own thread (OD-470 (bh) 113): the
  /// receiver's serving loop (EngineLinkReceiver::Run). Its handler answers
  /// the manager element there, in arrival order (RouteEngineRequest), and
  /// hands scene-element requests to the scene lane. A listening-socket
  /// failure ends the loop: handed to the main thread, which ends the
  /// application (as the lane did).
  void StartEngineLinkThread(const CommandSocket &engine_socket) {
    Require(!engine_link_thread_.joinable(),
          "manager.engine_link_thread", core::ProblemKind::duplicate);
    engine_link_thread_ = std::jthread(
        [this, listening = engine_socket.get()](const std::stop_token stop) {
          engine_link_.Run(listening, stop);
          if (!stop.stop_requested())
            HandOverCommandLaneFailure("Manager engine-link socket became unavailable");
        });
  }

  /// OD-470 (bj) 127: the Manager's subscription to the execution host's
  /// event stream (`execution-events.sock`), one thread and one private
  /// stream connection, for the facts the Apply lane waits on: a rise of
  /// `state.staging_projection.health_revision` requests the next Apply pass
  /// (the lane then reads the projection health through its exchange). The
  /// Manager reads no journal rows: it subscribes after the largest cursor.
  /// Started only with a host child (none: nothing to observe). The stream
  /// lost while the host lives is link lost (OD-499 (48)): its typed error
  /// is handed to the main thread, which ends the application as on a host
  /// exit (OD-470 (bj) 127). While the application stops it carries the
  /// host's seal (OD-589 (c)) and ends with the host (EndApplication joins
  /// it after the host's reap; a second stop request ends it at once).
  void StartHostEventStream() {
    if (!execution_host_adapter_.HasHostChild()) return;
    Require(!host_event_stream_.joinable(),
          "manager.host_event_stream", core::ProblemKind::duplicate);
    host_event_stream_end_fd_ = FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!host_event_stream_end_fd_) FailErrno("manager.host_event_stream_wake");
    host_event_stream_ = std::jthread([this] { RunHostEventStream(); });
  }

  void RunHostEventStream() noexcept {
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    const int end_fd = host_event_stream_end_fd_.get();
    namespace codes = core::error_codes;
    // Its end is a fact for the stop sequence's History delivery step
    // (OD-589 (c)): latched, then the main thread is woken.
    struct Ended final {
      ManagerDaemon &daemon;
      ~Ended() {
        {
          const std::lock_guard lock(daemon.command_lane_mutex_);
          daemon.host_event_stream_ended_ = true;
        }
        daemon.WakeMainThread();
      }
    } const ended{*this};
    // The link lost (OD-499 (48)): one typed error (the stream's catalog
    // code, or the host's own error frame), handed to the main thread. While
    // the application stops, a loss before the host's seal is the History
    // delivery step's failure (OD-589: no longer suppressed); after the seal
    // the host's end is its normal end.
    const auto lost = [&](const core::ErrorDTO &error) noexcept {
      pollfd stopping{stop_fd, POLLIN, 0};
      const bool application_stops = ::poll(&stopping, 1, 0) == 1;
      try {
        const std::lock_guard lock(command_lane_mutex_);
        if (application_stops) {
          if (!host_event_stream_sealed_.has_value() &&
              !host_event_stream_final_failure_.has_value())
            host_event_stream_final_failure_ = error;
        } else if (!host_event_stream_lost_.has_value()) {
          host_event_stream_lost_ = error;
        }
      } catch (...) {
        // Allocation only.
      }
      WakeMainThread();
    };
    try {
      namespace cat = link::catalog;
      const gateway::PinnedRunRoot root(config_.execution_run_root);
      const FileDescriptor stream(root.Connect(
          gateway::kExecutionEventsSocketFile, gateway::GatewayConfig{}.connect_limit,
          static_cast<int>(cat::kExecutionEventFrameAnswerBytes)));
      // OD-470 (j): a Hello first each way, then the subscribe (the stream's
      // shared client opening, gateway_events.hpp). After the largest
      // cursor: the Manager reads no journal rows.
      for (const auto &request :
           {gateway::EncodeEventStreamHello(link::Role::manager, application_start_text_),
            gateway::EncodeEventStreamSubscribe(9007199254740991ULL)}) {
        // Marked packets (OD-470 (bl) 139); the stream's end signal ends the wait.
        const auto sent = private_stream::SendMessage(stream.get(), end_fd, request,
                                                      cat::kExecutionEventFrameRequestBytes,
                                                      std::nullopt);
        if (sent == private_stream::MessageSent::kStopped) return;  // The stream ends.
        if (sent != private_stream::MessageSent::kSent)
          return lost(core::MakeError(
              codes::kExecutionEventStreamFailed,
              link::ErrorReason::subscribe_request_not_sent));
      }
      std::string buffer;
      buffer.reserve(cat::kExecutionEventFrameAnswerBytes);
      std::optional<std::uint64_t> revision;
      bool held = false;
      for (;;) {
        buffer.clear();
        bool over = false;
        const auto read = private_stream::ReadMessage(stream.get(), end_fd, buffer,
                                                      cat::kExecutionEventFrameAnswerBytes, over,
                                                      std::nullopt);
        if (read == private_stream::PacketRead::kStopped) return;  // The stream ends.
        if (read == private_stream::PacketRead::kEnd)
          return lost(core::MakeError(
              codes::kExecutionEventStreamFailed,
              link::ErrorReason::host_closed_stream));
        if (read != private_stream::PacketRead::kLast)
          return lost(core::MakeError(
              codes::kExecutionEventStreamFailed,
              link::ErrorReason::read_failed));
        if (over)
          return lost(core::MakeError(
              codes::kExecutionEventStreamInvalid,
              link::ErrorReason::oversized));
        // Verified, then read zero-copy in the buffer (no JSON walk).
        const auto *verified = gateway::VerifiedEventFrame(buffer);
        if (verified == nullptr)
          return lost(core::MakeError(
              codes::kExecutionEventStreamInvalid,
              link::ErrorReason::stream_message_invalid));
        const auto &message = *verified;
        const auto type = message.message_type();
        if (type == link::ExecutionEventMessage::error) {
          // The host's own typed error (C18).
          return lost(detail::Unpacked(*message.message_as_error()->error()));
        }
        if (!held) {
          // The host's Hello first, of this schema version (OD-470 (j), (v)).
          const auto *host = message.message_as_hello();
          if (host == nullptr)
            return lost(core::MakeError(
                codes::kExecutionEventStreamInvalid,
                link::ErrorReason::no_hello));
          if (host->schema_version() != cat::kExecutionEventFrameSchemaVersion) {
            link::ErrorDetailsLinkVersionT details;
            details.link = "execution_events";
            details.expected_version = cat::kExecutionEventFrameSchemaVersion;
            details.received_version = host->schema_version();
            return lost(core::MakeError(codes::kLinkSchemaVersionMismatch,
                                        std::move(details)));
          }
          held = true;
          continue;
        }
        if (type == link::ExecutionEventMessage::sealed) {
          // OD-589 (c): the host's seal with T, the tail of the remaining
          // journal rows History must hold; the stream then ends with the
          // host.
          {
            const std::lock_guard lock(command_lane_mutex_);
            host_event_stream_sealed_ = message.message_as_sealed()->tail();
          }
          WakeMainThread();
          continue;
        }
        const link::ExecutionEventState *state = nullptr;
        if (type == link::ExecutionEventMessage::snapshot)
          state = message.message_as_snapshot()->state();
        else if (type == link::ExecutionEventMessage::state)
          state = message.message_as_state()->state();
        else
          continue;
        UpdateLostGrips(*state);
        const auto health = state->staging_projection()->health_revision();
        if (revision.has_value() && health > *revision) RequestApplyProgress();
        revision = health;
        // Audit R2 (OD-497 (20) M5): the host's status (its notice-drop
        // counters) arrives here, not by a status exchange; a change is
        // observed at once.
        if (execution_host_adapter_.RecordHostNoticeDrops(state->dropped_host_notice_lines(),
                                                          state->dropped_host_notice_bytes()))
          RequestReconcile();
      }
    } catch (const std::exception &error) {
      lost(BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
          error, codes::kExecutionEventStreamFailed));
    } catch (...) {
      lost(core::MakeError(codes::kExecutionEventStreamFailed));
    }
  }

  void StopHostEventStream() noexcept {
    // Its end signal ends its wait and it returns.
    if (host_event_stream_end_fd_) {
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto io_result =
          ::write(host_event_stream_end_fd_.get(), &one, sizeof(one));
    }
    if (host_event_stream_.joinable()) host_event_stream_.join();
  }

  void StopCommandLane() noexcept {
    // The abandon signal is written: the lanes' waits end and they return;
    // the link thread's host reads end on it too (V-M2).
    if (scene_lane_.joinable()) scene_lane_.join();
    if (command_lane_.joinable()) command_lane_.join();
    if (engine_link_thread_.joinable()) {
      engine_link_thread_.request_stop();
      engine_link_thread_.join();
    }
    // C11: the scene-element requests handed over and not served are
    // answered `application_stopping` (the lane that served them stopped).
    std::deque<engine_link::ReceivedRequest> unserved;
    {
      const std::lock_guard lock(scene_requests_mutex_);
      unserved.swap(scene_requests_);
    }
    const auto stopping = engine_link::CodeError(
        component_manager::kApplicationStoppingCode, std::nullopt,
        engine_link::kManagerReceiver.producer);
    for (const auto &request : unserved)
      static_cast<void>(engine_link_.SendRefusal(request.request_id(), stopping));
    // C11: so are the one-shot requests the scene lane handed the command
    // lane and it did not run.
    std::deque<OneShotRequest> unrun;
    {
      const std::lock_guard lock(one_shot_requests_mutex_);
      unrun.swap(one_shot_requests_);
    }
    for (auto &request : unrun) {
      CommandReply reply(std::move(request.client), pending_replies_, ErrorWriter());
      reply.Refuse(core::MakeError(component_manager::kApplicationStoppingCode));
    }
    // The carried-object-lost Stops are in the Kernel's record; their and
    // the gripper signals' outstanding replies are not followed further.
    {
      const std::lock_guard lock(carrier_stops_mutex_);
      carrier_stops_sent_.clear();
    }
    carrier_stops_outstanding_.clear();
    // V-M1: the run-start reads still queued are answered (the lane that
    // sent the one-shot answers has stopped).
    StopRunStartWorker();
    // DX-4322: close the command/engine listening sockets right after the
    // lanes stop so new clients (e.g. Headless during application stop) fail
    // fast instead of blocking forever in ReceiveManagerReply() against an
    // unserviced kernel listen backlog.
    if (command_socket_ != nullptr) command_socket_->Close();
    if (engine_socket_ != nullptr) engine_socket_->Close();
    FinishPendingReplies(scene_pending_replies_);
    FinishPendingReplies(pending_replies_);
  }

  /// A reply is whole or its client gone: it leaves `pending`. `polled`
  /// holds one POLLOUT result per pending reply, in order. The lane that
  /// owns `pending`, or the main thread once the lanes stopped.
  static void SettlePendingReplies(std::vector<PendingReply> &pending,
                                   const pollfd *const polled) noexcept {
    std::size_t kept = 0U;
    for (std::size_t index = 0U; index < pending.size(); ++index) {
      const short events = polled[index].revents;
      const bool ended =
          (events & (POLLERR | POLLHUP | POLLNVAL)) != 0 ||
          ((events & POLLOUT) != 0 && SendPendingPackets(pending[index]));
      if (ended) continue;
      if (kept != index) pending[kept] = std::move(pending[index]);
      ++kept;
    }
    pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(kept), pending.end());
  }

  /// Main thread, at the stop: the replies of `pending` whose packets still
  /// wait for their client (the stop's own run-start answers included) are
  /// completed; the client that sent the request reads them. A reply ends
  /// when whole or when its client closes. A second stop request drops the
  /// rest (OD-187 (1)), checked once per status tick.
  void FinishPendingReplies(std::vector<PendingReply> &pending) noexcept {
    std::vector<pollfd> descriptors;
    while (!pending.empty() && !StopForceRequested()) {
      descriptors.clear();
      for (const auto &reply : pending)
        descriptors.push_back({reply.client.get(), POLLOUT, 0});
      const int ready = ::poll(
          descriptors.data(), static_cast<nfds_t>(descriptors.size()),
          static_cast<int>(
              std::chrono::duration_cast<std::chrono::milliseconds>(kStatusTickPeriod)
                  .count()));
      if (ready < 0 && errno != EINTR) break;
      if (ready > 0) SettlePendingReplies(pending, descriptors.data());
    }
    pending.clear();
  }

  void RunCommandLane() noexcept {
    // Fixed slots of the poll set; the pending replies follow them.
    enum : std::size_t {
      kStop,
      kWake,
      kFirstPending,
    };
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    // Audit R2 (OD-497 (20) M5): no period; two independent schedules
    // (command_lane_schedule_internal.hpp). A reconcile pass runs when an
    // event asks for one (RequestReconcile) and retries after
    // `reconciliation_period` while it fails or leaves the scene admission
    // unreconciled. The scene runtime is published when a change asks for
    // it (RequestSceneRuntimePublication) or its earliest fresh source's
    // expiry passes, whatever the runtime pass does; only a failed scene
    // read waits for its own retry.
    detail::CommandLaneSchedule schedule(config_.reconciliation_period);
    struct DueWork final {
      ManagerDaemon &daemon;
      bool TakeReconcileRequest() {
        return daemon.reconcile_requested_.exchange(false, std::memory_order_acq_rel);
      }
      bool Reconcile() { return daemon.TryReconcile(); }
      // F17 for whatever the pass changed, on the scene lane.
      void ReconcileEnded() { daemon.WakeSceneLane(); }
      bool TakeSceneRequest() {
        return daemon.scene_runtime_publication_requested_.exchange(false,
                                                                    std::memory_order_acq_rel);
      }
      void ClearSceneRequest() {
        daemon.scene_runtime_publication_requested_.store(false, std::memory_order_release);
      }
      bool SceneExpiryPassed() { return daemon.SceneRuntimeExpiryPassed(); }
      bool PublishScene() { return daemon.TryPublishSceneRuntimeIfChanged(); }
      static std::chrono::steady_clock::time_point Now() {
        return std::chrono::steady_clock::now();
      }
    } due_work{*this};
    std::vector<pollfd> descriptors;
    try {
      for (;;) {
        detail::RunDueWork(schedule, due_work);
        bool handed = false;
        {
          const std::lock_guard lock(one_shot_requests_mutex_);
          handed = !one_shot_requests_.empty();
        }
        descriptors.clear();
        descriptors.push_back({stop_fd, POLLIN, 0});
        descriptors.push_back({command_lane_wake_fd_.get(), POLLIN, 0});
        // S1.10: replies whose continuation packets wait for their client.
        for (const auto &reply : pending_replies_)
          descriptors.push_back({reply.client.get(), POLLOUT, 0});
        // A handed request or a pending event runs at once; the poll then
        // only collects.
        const int ready = ::poll(
            descriptors.data(), static_cast<nfds_t>(descriptors.size()),
            handed || reconcile_requested_.load(std::memory_order_acquire) ||
                    (!schedule.SceneRetryPending() &&
                     scene_runtime_publication_requested_.load(std::memory_order_acquire))
                ? 0
                : schedule.WaitMs(std::chrono::steady_clock::now(), SceneRuntimeExpiryInNs()));
        if (ready < 0) {
          if (errno == EINTR) continue;
          FailErrno("manager.command_lane.poll");
        }
        // Stopping: StopCommandLane answers the handed requests.
        if ((descriptors[kStop].revents & POLLIN) != 0) return;
        if ((descriptors[kWake].revents & POLLIN) != 0) {
          std::uint64_t count = 0U;
          [[maybe_unused]] const auto io_result =
              ::read(command_lane_wake_fd_.get(), &count, sizeof(count));
        }
        // 0. The pending replies' packets their clients now take; then the
        //    one-shot run-start answers the worker handed back (after the
        //    settle: they may add pending replies the poll did not cover).
        SettlePendingReplies(pending_replies_, descriptors.data() + kFirstPending);
        SendRunStartAnswers();
        // 1. One handed one-shot request, in arrival order.
        std::optional<OneShotRequest> request;
        {
          const std::lock_guard lock(one_shot_requests_mutex_);
          if (!one_shot_requests_.empty()) {
            request.emplace(std::move(one_shot_requests_.front()));
            one_shot_requests_.pop_front();
          }
        }
        if (request.has_value() && HandleOneShotRequest(std::move(*request), pending_replies_))
          return;  // shutdown_runtime went to the main thread.
      }
    } catch (const std::exception &error) {
      HandOverCommandLaneFailure(error.what());
    } catch (...) {
      HandOverCommandLaneFailure("unknown error");
    }
  }

  void RunSceneLane(const CommandSocket &socket) noexcept {
    // Fixed slots of the poll set; the waiting clients, the pending replies
    // and the outstanding carried-object-lost Stops follow them.
    enum : std::size_t {
      kListening,
      kStop,
      kWake,
      kReleased,
      kFirstClient,
    };
    const int stop_fd = execution_host_adapter_.AbandonSignalFd();
    // Accepted one-shot clients without their request yet, in accept order.
    std::vector<FileDescriptor> waiting;
    std::vector<pollfd> descriptors;
    // OD-529: false once the descriptor table was full (the Manager's fault
    // is raised): the listening socket is never polled again; its
    // connections wait in the backlog. Neither a released slot nor a wake
    // resumes it.
    bool accepting = true;
    try {
      for (;;) {
        TakeSentCarrierStops();
        descriptors.clear();
        descriptors.push_back({socket.get(), static_cast<short>(accepting ? POLLIN : 0), 0});
        descriptors.push_back({stop_fd, POLLIN, 0});
        descriptors.push_back({scene_lane_wake_fd_.get(), POLLIN, 0});
        descriptors.push_back({command_clients_->released_fd(), POLLIN, 0});
        for (const auto &client : waiting)
          descriptors.push_back({client.get(), POLLIN, 0});
        const std::size_t first_pending = descriptors.size();
        for (const auto &reply : scene_pending_replies_)
          descriptors.push_back({reply.client.get(), POLLOUT, 0});
        const std::size_t first_stop = descriptors.size();
        for (const auto &stop : carrier_stops_outstanding_)
          descriptors.push_back({stop.connection.get(), POLLIN, 0});
        const int ready = ::poll(
            descriptors.data(), static_cast<nfds_t>(descriptors.size()), -1);
        if (ready < 0) {
          if (errno == EINTR) continue;
          FailErrno("manager.command_socket.poll");
        }
        if ((descriptors[kStop].revents & POLLIN) != 0) return;  // Stopping.
        if ((descriptors[kListening].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
          Fail("manager.command_socket", core::ProblemKind::missing);
        if ((descriptors[kWake].revents & POLLIN) != 0) {
          std::uint64_t count = 0U;
          [[maybe_unused]] const auto io_result =
              ::read(scene_lane_wake_fd_.get(), &count, sizeof(count));
        }
        if ((descriptors[kReleased].revents & POLLIN) != 0) command_clients_->TakeReleased();
        // 0. The pending replies' packets their clients now take; the
        //    carried-object-lost Stops whose reply came.
        SettlePendingReplies(scene_pending_replies_, descriptors.data() + first_pending);
        SettleCarrierStops(descriptors.data() + first_stop);
        CheckLostGrips();
        // 1. L2's scene element: every request the link thread handed over,
        //    in arrival order (the revision precedes each answer).
        PushSceneRevisionFact();
        ServeSceneRequests();
        // 2. Every client that sent its request, oldest first: an
        //    observation is served here, any other command is handed to the
        //    command lane in this order. A client that closed without a
        //    request is dropped.
        std::size_t kept = 0U;
        for (std::size_t index = 0U; index < waiting.size(); ++index) {
          const short events = descriptors[kFirstClient + index].revents;
          if ((events & POLLIN) != 0) {
            TakeOneShotRequest(std::move(waiting[index]));
            continue;
          }
          if ((events & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            continue;  // Closed without a request.
          if (kept != index) waiting[kept] = std::move(waiting[index]);
          ++kept;
        }
        waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(kept),
                      waiting.end());
        // 3. New clients join the waiting set; none is read here.
        if ((descriptors[kListening].revents & POLLIN) != 0)
          accepting = AcceptCommandClient(socket, waiting);
      }
    } catch (const std::exception &error) {
      HandOverCommandLaneFailure(error.what());
    } catch (...) {
      HandOverCommandLaneFailure("unknown error");
    }
  }

  /// One one-shot request read off its client, decoded once; the decode's
  /// refusal is answered by whichever lane runs it (HandleDecodedCommand).
  struct OneShotRequest final {
    FileDescriptor client;
    std::optional<ManagerCommand> command;
    std::exception_ptr decode_failure;
  };

  /// Scene lane: one client the lane polled readable. Reads its request
  /// without waiting and decodes it; `scene_runtime_observe` is served here,
  /// any other command is handed to the command lane.
  void TakeOneShotRequest(FileDescriptor client) {
    const auto packet = ReceiveCommand(client.get());
    if (!packet.has_value()) return;
    OneShotRequest request{std::move(client), std::nullopt, nullptr};
    try {
      request.command.emplace(DecodeCommand(*packet));
    } catch (...) {
      request.decode_failure = std::current_exception();
    }
    if (request.command.has_value() &&
        request.command->kind == CommandKind::kSceneRuntimeObserve) {
      static_cast<void>(HandleOneShotRequest(std::move(request), scene_pending_replies_));
      PushSceneRevisionFact();
      return;
    }
    {
      const std::lock_guard lock(one_shot_requests_mutex_);
      one_shot_requests_.push_back(std::move(request));
    }
    WakeCommandLane();
  }

  /// One decoded one-shot request, answered through `pending`, the running
  /// lane's reply set. True when it was shutdown_runtime, handed to the main
  /// thread.
  bool HandleOneShotRequest(OneShotRequest request, std::vector<PendingReply> &pending) {
    CommandReply reply(std::move(request.client), pending, ErrorWriter());
    return HandleDecodedCommand(
        [&]() -> ManagerCommand {
          if (request.decode_failure) std::rethrow_exception(request.decode_failure);
          return std::move(*request.command);
        },
        reply);
  }

  /// Accepts one waiting connection into `waiting` (SX-3021): it holds a
  /// client slot until its descriptor closes. One beyond the slots is
  /// answered `manager_command_lane_busy` and closed at once; a client of
  /// another user is closed. False when the descriptor table is full: the
  /// connection waits in the backlog and accepting pauses. Never waits (a
  /// non-blocking listening socket).
  bool AcceptCommandClient(const CommandSocket &socket, std::vector<FileDescriptor> &waiting) {
    auto accepted = detail::AcceptCommandClient(socket.get(), *command_clients_, [](const int client) {
      TrySendEncodedResponse(
          client, content_identity::canonical_json(ErrorResponse(core::MakeError(
                      "manager_command_lane_busy", core::ErrorReason::client_lane_full))));
    });
    if (accepted.end == detail::CommandAcceptEnd::kOutOfDescriptors) {
      RaiseDescriptorsExhausted(accepted.error);
      return false;
    }
    if (accepted.end == detail::CommandAcceptEnd::kAdmitted)
      waiting.push_back(FileDescriptor(accepted.client, std::move(accepted.slot)));
    return true;
  }

  /// OD-529 (C16): the descriptors the Manager's users opened after its
  /// configuration hold at most, each from its own fixed capacity.
  [[nodiscard]] std::size_t DeclaredDescriptorBound() const {
    return
        // The status stream's subscribers (manager_status_stream.hpp).
        ManagerStatusStream::kMaximumSubscribers +
        // History's connections (history_link.hpp).
        kMaximumHistoryConnections +
        // The run relay (manager_run_relay_internal.hpp): M2 subscribers, M1
        // arriving requests, the requests in flight and its P1 and P2
        // connections to the engine.
        gateway::kMaximumProgramStatusSubscribers + gateway::kMaximumQueuedProgramCommands +
        detail::kMaximumRelayedRequests + 2U +
        // L2 (engine_link_connection.cpp): its wake, the link and one
        // connection being taken over.
        3U +
        // The host event stream (StartHostEventStream): its end signal and
        // connection.
        2U +
        // The processes started after the baseline: their exit descriptors,
        // and one launch's status pipe (launches run one at a time).
        application_processes_.AfterBaselineCount() + 2U +
        // The command clients' release signal (CommandClientSlots), created
        // after the count.
        1U +
        // The Runner lane (StartNativeManagerLivenessLane): its stop signal,
        // its held liveness connection and one connection per outstanding
        // Runner exchange (ProgramRunnerExchangeBoard).
        2U + ProgramRunnerExchangeBoard::kSlots +
        // History's read connections (opened before the count): each one's
        // write-ahead log, opened at its first read.
        kMaximumHistoryConnections;
  }

  /// OD-529: a full descriptor table at the command listener is a defect
  /// (another descriptor user broke its bound). Raised once, as the Manager
  /// section's `fault` (the Headless API's alarm); accepting stays paused.
  /// Memory work under the source lock; the log line after it. Called once
  /// (the scene lane's accepting latch).
  void RaiseDescriptorsExhausted(const int error) {
    {
      std::lock_guard source_lock(manager_source_mutex_);
      manager_fault_ = detail::ManagerDescriptorsExhaustedFault(error);
      if (last_manager_payload_ != nullptr)
        static_cast<void>(PublishManagerValueLocked(static_cast<std::int64_t>(ElapsedNs())));
    }
    core::LogLine(core::LogSeverity::kError,
                  core::LogText("Manager command listener: descriptor table full (",
                                error == ENFILE ? "ENFILE" : "EMFILE",
                                "); accepting paused"));
  }

  /// F17 (contract §4, §5.6; R8) on the held L2 link: the scene revision
  /// whenever it differs from the one last pushed, read from the scene
  /// owner's memory (a commit in flight shows its predecessor, OD-376).
  /// An engine commit's revision is pushed before that request's result;
  /// every other change (a pose-source commit on this lane, a one-shot
  /// commit on the command lane or an Apply-lane commit, which wake the lane
  /// through scene_lane_wake_fd_) at the lane's next turn. The fact is state
  /// only (OD-424): which revision a commit made is in its result. Scene
  /// lane only, so one producer with one encoder keeps the facts in revision
  /// order; memory only, never waits. A link not held (yet) takes nothing and
  /// the revision is pushed again at the lane's next turn; the link thread
  /// wakes the lane once the link is held (engine_link_'s held handler).
  void PushSceneRevisionFact() noexcept {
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

  /// OD-541 (1): the three urgent-control links (Manager, Headless and Program
  /// engine, each with the execution host), created before any child starts:
  /// anonymous SOCK_SEQPACKET socketpairs, close-on-exec. Each end goes to
  /// one process only, and every hand-off takes ownership, so the Manager
  /// keeps no copy besides its own end: the host's three ends go to the
  /// adapter (the host's one launch, fds 10-12), the Headless and engine ends
  /// to the supervisor (their launches, `--urgent-control-fd`). Main thread,
  /// startup only.
  void StartUrgentControlLinks() {
    // [0] the producer's end, [1] the host's: Manager, Headless, engine.
    std::array<std::array<int, 2U>, 3U> pairs{};
    for (std::size_t made = 0U; made < pairs.size(); ++made) {
      if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pairs[made].data()) == 0)
        continue;
      const int error = errno;
      for (std::size_t index = 0U; index < made; ++index)
        for (const int fd : pairs[index]) ::close(fd);
      errno = error;
      FailErrno("manager.urgent_control.socketpair");
    }
    execution_host_adapter_.HandOverUrgentControl(
        {pairs[0][1], pairs[1][1], pairs[2][1]});
    application_processes_.HandOverUrgentControlFd(core::ApplicationRole::kHeadless,
                                                   pairs[1][0]);
    application_processes_.HandOverUrgentControlFd(core::ApplicationRole::kProgramRunner,
                                                   pairs[2][0]);
    urgent_link_ = std::make_unique<ManagerUrgentLink>(
        pairs[0][0],
        [this](const ManagerUrgentLink::Settlement &settled) {
          if (settled.sender == ManagerUrgentLink::kHaltSender)
            SettlePlannedHalt(settled);
          else
            SettleUrgentCarrierStop(settled);
        },
        [this](const core::ErrorDTO &error) {
          {
            std::lock_guard lock(command_lane_mutex_);
            if (!urgent_link_lost_.has_value()) urgent_link_lost_ = error;
          }
          WakeMainThread();
        });
    // The bootstrap cell holds no attached object: only the Halt's sender
    // until an Apply configures the carrier-loss senders.
    urgent_link_->Start();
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
          RecordApplicationEnd("manager_failure", std::nullopt,
                               BoundaryErrorOf(error, "manager_startup_failed"));
          return true;
        }
      }
    }
    return false;
  }

  /// The one stop sequence: first the planned Halt, so the arm is at
  /// rest before any process ends (OD-121 (7), (19)); then the listed
  /// processes but the managed Headless, stopped in parallel (OD-470 (z) W4
  /// as changed by OD-589 (a)), then the execution host's shutdown, in which
  /// the host seals its journal; then History delivery is confirmed (OD-589
  /// (c)): the host observer's `sealed {T}` and this Manager's own written
  /// watermark W >= T. Only then is the managed Headless stopped, then the
  /// Manager's lanes (build spec 3.3 item 5; contract 1.1). Used for
  /// shutdown_runtime, a stop signal and a component exit alike.
  /// No step has a time limit (OD-187 (1)): each waits for its completion or
  /// its own detector, and logs where it waits. A second stop request forces
  /// the remaining steps: the processes still running are killed; the
  /// Manager's own lanes and records still finish. A step that did not
  /// complete makes the stop incomplete (OD-187 (2)); the History delivery
  /// step names its first typed failure (OD-589 (e)).
  void EndApplication() noexcept {
    g_stop_sequence_running.store(true);
    // Requests that came before the sequence ran may already force it.
    SignalStopForcedIfDue();
    // OD-270: first end every host exchange without a time limit (projection
    // preparation, process inspection, rebuild), so the Apply lane returns
    // and the host's stop below is not held behind it.
    execution_host_adapter_.AbandonExchanges();
    // OD-298 (a): the same signal ends the command lane's waits; it takes no
    // command during the stop.
    StopCommandLane();
    // OD-589: History delivery is judged only with a History and a host
    // (no host and no journal: ordinary W4).
    const bool delivers = historian_ != nullptr && execution_host_adapter_.HasHostChild();
    // Q-9: a recording whose header commits after this mark was saved during
    // the stop (the host's open window, saved truncated at its shutdown).
    const auto recordings_mark = delivers ? history_store_->LastCommittedSequence() : 0U;
    // With no execution host there is nothing to halt: an unreachable Stop
    // control is then not an incomplete Halt. The Halt's held `read_stop`
    // answers on the Stop's change (OD-499 (48)).
    if (!RequestPlannedStopAndWait() && execution_host_adapter_.HasHostChild())
      stop_incomplete_ = true;
    // After the Halt, which it must not delay.
    if (application_end_.has_value() && application_end_->cause.has_value())
      RecordFailure(*application_end_->cause, "application_end_cause");
    // OD-541: the urgent-control link's reader ends after the Halt, before
    // the processes and the host stop (their closes are then no loss).
    if (urgent_link_ != nullptr) urgent_link_->Stop();
    // OD-589 (a): the managed Headless keeps delivering History; the other
    // processes stop now, in parallel. The host event stream stays open: it
    // carries the host's seal (its loss before the seal is the delivery
    // step's failure, no longer suppressed).
    if (application_processes_.StopAll(stop_forced_fd_.get(), [this] {
          LogStopForced("application_processes");
        }, core::ApplicationRole::kHeadless))
      stop_incomplete_ = true;
    for (const auto &[role, pid] : application_processes_.TakeKilled())
      RecordKilledProcess(role, pid);
    try {
      static_cast<void>(active_runtime_.Shutdown());
    } catch (const std::exception &error) {
      stop_incomplete_ = true;
      core::LogLine(core::LogSeverity::kError, core::LogText("execution host shutdown failed: ",
                                      error.what()));
      RecordFailure(CaughtFailure(), "application_stop_incomplete");
    } catch (...) {
      stop_incomplete_ = true;
      core::LogLine(core::LogSeverity::kError, "execution host shutdown failed");
      RecordFailure(CaughtFailure(), "application_stop_incomplete");
    }
    // The adapter's stop records the kill of the host (a second stop
    // request); the Manager prints its lines here.
    const auto killed = execution_host_adapter_.HostForceKilledPid();
    if (killed) {
      LogStopForced("execution_host");
      std::cerr << "{\"code\":\"application_process_killed\",\"role\":"
                   "\"execution_host\",\"pid\":"
                << *killed << "}\n";
      stop_incomplete_ = true;
      RecordKilledProcess(core::ApplicationRole::kExecutionHost, *killed);
    }
    RecordStreamLostHostExit();
    const auto host_exit = execution_host_adapter_.HostExit();
    if (host_exit.has_value() && (host_exit->signaled || host_exit->value != 0)) {
      stop_incomplete_ = true;
      // Unless it was killed above, or its exit is what ended the application.
      if (!killed && !(application_end_.has_value() && application_end_->process.has_value() &&
                       application_end_->process->pid == host_exit->pid))
        RecordFailure(
            core::MakeError("kernel_owner_unavailable",
                            component_manager::execution_host_child_exit_reason(
                                host_exit->signaled ? std::nullopt
                                                    : std::optional<int>(host_exit->value))),
            "application_stop_incomplete",
            {.component_id = core::ApplicationRoleText(core::ApplicationRole::kExecutionHost),
             .pid = host_exit->pid});
    }
    // The host is reaped: its stream ends with its terminal message (the
    // seal, or a loss) read first; it is then joined.
    AwaitHostEventStreamEnd();
    if (delivers) ConfirmHistoryDelivery(host_exit, killed.has_value());
    // Q-9 (G slice 3): an independent recording the host saved at shutdown
    // is confirmed here, after the host's reap and before success is
    // declared (FinalRecordingsDelivered records a failure as the delivery
    // step's failure).
    if (delivers && !history_delivery_failure_.has_value())
      FinalRecordingsDelivered(recordings_mark);
    if (history_delivery_failure_.has_value()) stop_incomplete_ = true;
    // Only now: the managed Headless (OD-589 (a)).
    if (application_processes_.StopAll(stop_forced_fd_.get(), [this] {
          LogStopForced("application_processes");
        }))
      stop_incomplete_ = true;
    for (const auto &[role, pid] : application_processes_.TakeKilled())
      RecordKilledProcess(role, pid);
    StopApplyProgressLane();
    StopNativeManagerLivenessLane();
    // Every step above is done (the Halt request, the processes, the
    // execution host, History delivery, the Manager's lanes), so this write
    // delays none of them and holds no lock any other thread takes.
    // CloseHistory follows (the destructor), after the last Apply terminal.
    WriteApplicationEnd();
  }

  /// Main thread, after the host's reap: waits for the host event stream's
  /// end (EOF follows the host's exit, after its terminal message is read)
  /// and joins it. A second stop request ends it at once. Never waits for an
  /// end a dead host cannot send: the host is reaped here.
  void AwaitHostEventStreamEnd() noexcept {
    if (!host_event_stream_.joinable()) return;
    for (;;) {
      {
        const std::lock_guard lock(command_lane_mutex_);
        if (host_event_stream_ended_) break;
      }
      std::array<pollfd, 2U> ready{
          {{main_wake_fd_.get(), POLLIN, 0}, {stop_forced_fd_.get(), POLLIN, 0}}};
      if (::poll(ready.data(), ready.size(), -1) < 0) continue;  // EINTR
      if ((ready[0].revents & POLLIN) != 0) {
        std::uint64_t count = 0U;
        [[maybe_unused]] const auto io_result = ::read(main_wake_fd_.get(), &count, sizeof(count));
      }
      if ((ready[1].revents & POLLIN) != 0) break;
    }
    StopHostEventStream();
  }

  /// OD-589 (c), (e): the clean shutdown's History delivery, judged by the
  /// Manager alone: complete when the host observer saw `sealed {T}`, the
  /// host exited normally (its final export through T succeeded) and this
  /// Manager's own written watermark W >= T, with no chain failure. Waits
  /// (main thread, no lock held, no time limit) only while W can still
  /// reach T: never after a broken chain, a writer loss, a forced stop or a
  /// required peer's exit (the managed Headless, or the external Headless's
  /// writes connection). Neither a Stop id, queue emptiness, a sent socket
  /// message nor an EOF proves delivery.
  void ConfirmHistoryDelivery(const std::optional<component_manager::ExecutionHostExitDTO> &host_exit,
                              const bool host_killed) noexcept {
    const auto fail = [this](HistoryDeliveryFailure failure) {
      if (!history_delivery_failure_.has_value())
        history_delivery_failure_ = std::move(failure);
    };
    const auto forced = [&] {
      // The first step the second stop request forced.
      LogStopForced("history_delivery");
      HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kForced};
      failure.forced_step = std::string(stop_forced_step_);
      fail(std::move(failure));
    };
    const auto host_role =
        std::string(core::ApplicationRoleText(core::ApplicationRole::kExecutionHost));
    const auto headless_role =
        std::string(core::ApplicationRoleText(core::ApplicationRole::kHeadless));
    std::optional<std::uint64_t> sealed;
    std::optional<core::ErrorDTO> stream_failure;
    {
      const std::lock_guard lock(command_lane_mutex_);
      sealed = host_event_stream_sealed_;
      stream_failure = host_event_stream_final_failure_;
    }
    if (host_killed || StopForceRequested()) return forced();
    if (!sealed.has_value()) {
      // The host ended before its seal: what it had not sent is unreachable.
      HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kPeerExit, host_role};
      failure.error = stream_failure.value_or(core::MakeError(
          core::error_codes::kExecutionEventStreamFailed, link::ErrorReason::host_closed_stream));
      return fail(std::move(failure));
    }
    if (host_exit.has_value() && (host_exit->signaled || host_exit->value != 0)) {
      // The host sealed at T but did not exit cleanly: W cannot be expected
      // to reach T. Its failed final export (exit status 86) is its own
      // typed cause (OD-598 (3)); any other exit is a peer exit.
      const bool final_export_failed =
          !host_exit->signaled &&
          host_exit->value == component_manager::kExecutionHostShutdownIncompleteExitStatus;
      HistoryDeliveryFailure failure{final_export_failed
                                         ? HistoryDeliveryFailure::Cause::kHostFinalExportFailed
                                         : HistoryDeliveryFailure::Cause::kPeerExit,
                                     host_role};
      failure.error = core::MakeError(
          "kernel_owner_unavailable",
          component_manager::execution_host_child_exit_reason(
              host_exit->signaled ? std::nullopt : std::optional<int>(host_exit->value)));
      return fail(std::move(failure));
    }
    const auto tail = *sealed;
    // OD-598 (7): no Headless writes connection was ever opened, so no
    // Headless delivers the operation records: no delivery failure is
    // recorded for Headless (the delivery is not judged).
    if (!history_server_->OperationWriterEverOpened()) return;
    const bool managed_headless =
        application_processes_.Lists(core::ApplicationRole::kHeadless);
    bool logged = false;
    for (;;) {
      if (const auto chain = historian_->ChainFailure()) {
        using Kind = AsyncEventHistorian::OperationChainFailure::Kind;
        HistoryDeliveryFailure failure{chain->kind == Kind::kChainBreak
                                           ? HistoryDeliveryFailure::Cause::kChainBreak
                                           : HistoryDeliveryFailure::Cause::kWriterLoss};
        failure.position = chain->position;
        if (chain->kind == Kind::kChainBreak) {
          failure.expected_predecessor = chain->expected_predecessor;
          failure.received_predecessor = chain->received_predecessor;
        } else {
          failure.error = chain->cause;
        }
        return fail(std::move(failure));
      }
      if (historian_->CommittedOperationSequence() >= tail) return;
      if (StopForceRequested()) return forced();
      // A required peer's exit: the managed Headless's (its pidfd), or no
      // external Headless writes connection open (its end, or none opened).
      if (managed_headless) {
        if (const auto exit = application_processes_.PollExit()) {
          core::LogLine(core::LogSeverity::kError,
                        core::LogText(core::ApplicationRoleText(exit->role), " exited with ",
                                      exit->signaled ? "signal " : "status ", exit->value,
                                      " before History delivery completed"));
          HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kPeerExit,
                                         std::string(core::ApplicationRoleText(exit->role))};
          failure.error = core::MakeError("peer_closed");
          return fail(std::move(failure));
        }
        if (!application_processes_.IsRunning(core::ApplicationRole::kHeadless)) {
          HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kPeerExit, headless_role};
          failure.error = core::MakeError("peer_closed");
          return fail(std::move(failure));
        }
      } else if (history_server_->OperationWritersOpen() == 0U) {
        HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kPeerExit, headless_role};
        failure.error = core::MakeError("peer_closed");
        return fail(std::move(failure));
      }
      if (!logged) {
        logged = true;
        core::LogLine(core::LogSeverity::kInfo,
                      core::LogText("application stop: waiting at history_delivery: written=",
                                    historian_->CommittedOperationSequence(), " tail=", tail));
      }
      // The writer's progress or a writes connection's end, a child's exit,
      // a forced stop.
      std::array<pollfd, 3U> ready{{{history_progress_fd_.get(), POLLIN, 0},
                                    {application_processes_.ExitFd(), POLLIN, 0},
                                    {stop_forced_fd_.get(), POLLIN, 0}}};
      if (::poll(ready.data(), ready.size(), -1) < 0) continue;  // EINTR
      if ((ready[0].revents & POLLIN) != 0) {
        std::uint64_t count = 0U;
        [[maybe_unused]] const auto io_result =
            ::read(history_progress_fd_.get(), &count, sizeof(count));
      }
    }
  }

  /// Q-9 (G slice 3, design "Q-9 and incomplete outcomes"): the independent
  /// signal recording saved truncated at shutdown is History's only when the
  /// Manager drained the recorder's writes connections through their EOF
  /// (the host is reaped: every one has ended) and its own writer committed
  /// every recording saved during the stop (header `segment_digests` length
  /// = committed segments; IncompleteFinalRecording). Waits (main thread, no
  /// lock held, no time limit) on the writer's progress and the writers'
  /// ends; a forced stop ends it. A recording with missing segments is the
  /// delivery step's `writer_loss` with the typed incompleteness.
  void FinalRecordingsDelivered(const std::uint64_t mark) noexcept {
    const auto fail = [this](HistoryDeliveryFailure failure) {
      if (!history_delivery_failure_.has_value())
        history_delivery_failure_ = std::move(failure);
    };
    bool logged = false;
    for (;;) {
      if (StopForceRequested()) {
        LogStopForced("history_delivery");
        HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kForced};
        failure.forced_step = std::string(stop_forced_step_);
        return fail(std::move(failure));
      }
      if (history_server_->RecordWritersDrained()) {
        const auto health = historian_->Health();
        if (health.queue_depth == 0U && !health.write_in_flight) break;
      }
      if (!logged) {
        logged = true;
        core::LogLine(core::LogSeverity::kInfo,
                      "application stop: waiting at history_delivery: signal recordings");
      }
      // A writer's end, the writer's progress (a batch that leaves the queue
      // empty), a forced stop.
      std::array<pollfd, 2U> ready{{{history_progress_fd_.get(), POLLIN, 0},
                                    {stop_forced_fd_.get(), POLLIN, 0}}};
      if (::poll(ready.data(), ready.size(), -1) < 0) continue;  // EINTR
      if ((ready[0].revents & POLLIN) != 0) {
        std::uint64_t count = 0U;
        [[maybe_unused]] const auto io_result =
            ::read(history_progress_fd_.get(), &count, sizeof(count));
      }
    }
    std::optional<core::ErrorDTO> incomplete;
    try {
      incomplete = IncompleteFinalRecording(*history_store_, mark);
    } catch (const std::exception &error) {
      incomplete = core::CauseOf(error, "historian_store_failure", "component_manager");
    }
    if (!incomplete.has_value()) return;
    core::LogLine(core::LogSeverity::kError,
                  "application stop: a signal recording saved at shutdown is incomplete");
    HistoryDeliveryFailure failure{HistoryDeliveryFailure::Cause::kWriterLoss};
    failure.error = std::move(incomplete);
    fail(std::move(failure));
  }
  /// Main thread, memory only (OD-518, G-10): the application ended because
  /// the host's event stream was lost while no host exit was observed yet
  /// (`execution_host_stream_lost`). The end stays that one; the host's exit
  /// that its stop reaped (EndApplication, active_runtime_.Shutdown) is
  /// logged as SuperviseApplication logs an exit and kept as the end's
  /// `process` (manyforge.application_end.v1 allows it on this end). It
  /// reads only what the reap recorded: no wait.
  void RecordStreamLostHostExit() noexcept {
    if (!application_end_.has_value() ||
        application_end_->ended_by != "execution_host_stream_lost" ||
        application_end_->process.has_value())
      return;
    const auto exit = execution_host_adapter_.HostExit();
    if (!exit.has_value()) return;
    core::LogLine(core::LogSeverity::kError,
                  core::LogText("execution_host exited with ",
                                exit->signaled ? "signal " : "status ", exit->value));
    application_end_->process = ApplicationEndProcess{
        std::string(core::ApplicationRoleText(core::ApplicationRole::kExecutionHost)),
        exit->pid, exit->signaled, exit->value, exit->core_dumped};
  }

  /// In a catch block: the caught failure of the Manager itself, typed.
  [[nodiscard]] static core::ErrorDTO CaughtFailure() {
    try {
      throw;
    } catch (const std::exception &error) {
      return BoundaryErrorOf<link::ErrorDetailsExecutionTimingT>(error, "internal_error");
    } catch (...) {
      auto error = core::MakeError("internal_error");
      error.producer = std::string(kManagerProducer);
      return error;
    }
  }

  /// A failure of the Manager's own that no reply carries, whole in History
  /// as `event_type` (repeats counted, ErrorWriter); without History one log
  /// line. Memory only, any lane.
  void RecordFailure(core::ErrorDTO error, const std::string_view event_type,
                     const detail::RefusedRequest &concerns = {}) noexcept {
    try {
      if (error.producer.empty()) error.producer = std::string(kManagerProducer);
      if (error.reference == nullptr &&
          ErrorWriter().Keep(error, concerns, event_type).reference != nullptr)
        return;
      core::LogLine(core::LogSeverity::kError,
                    core::LogText(event_type, ": ", core::ErrorJson(error)), error.code);
    } catch (...) {
      // Allocation only: recording never changes what the caller does.
    }
  }

  /// A process the stop had to kill, in History (its typed line is printed).
  void RecordKilledProcess(const core::ApplicationRole role, const pid_t pid) noexcept {
    try {
      link::ErrorDetailsHostEventT details;
      details.component_id = std::string(core::ApplicationRoleText(role));
      details.pid = pid;
      RecordFailure(core::MakeError("component_process_killed", std::move(details)),
                    "application_stop_incomplete",
                    {.component_id = core::ApplicationRoleText(role), .pid = pid});
    } catch (...) {
      // Allocation only, as RecordFailure.
    }
  }

  /// RecordFailure once while the same error lasts; the caller resets `last`
  /// on its next success.
  void RecordFailureOnChange(std::optional<std::string> &last, core::ErrorDTO error,
                             const std::string_view event_type) noexcept {
    try {
      auto text = core::ErrorJson(error);
      if (last == text) return;
      last = std::move(text);
    } catch (...) {
      return;  // Allocation only, as RecordFailure.
    }
    RecordFailure(std::move(error), event_type);
  }

  /// Main thread, memory only: keeps the first application-ending event
  /// (OD-382). A later event, such as an exit during the stop, is not kept.
  void RecordApplicationEnd(const std::string_view ended_by,
                            std::optional<ApplicationEndProcess> process,
                            std::optional<core::ErrorDTO> cause = std::nullopt) {
    if (application_end_.has_value()) return;
    application_end_ = ApplicationEnd{
        ended_by, std::move(process), std::move(cause),
        MarkerUtcText(std::chrono::system_clock::now())};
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
      // OD-589 (e): the History delivery step's first typed failure, or
      // null (complete, or not judged: no History or no host).
      CanonicalValue delivery(nullptr);
      if (history_delivery_failure_.has_value()) {
        const auto &failure = *history_delivery_failure_;
        const auto number = [](const std::optional<std::uint64_t> &value) {
          return value.has_value() ? CanonicalValue(static_cast<double>(*value))
                                   : CanonicalValue(nullptr);
        };
        delivery = CanonicalValue(CanonicalValue::Object{
            {"cause", CanonicalValue(std::string(HistoryDeliveryCauseText(failure.cause)))},
            {"error", failure.error.has_value() ? core::ErrorCanonicalValue(*failure.error)
                                                : CanonicalValue(nullptr)},
            {"expected_predecessor", number(failure.expected_predecessor)},
            {"forced_step", failure.forced_step.has_value()
                                ? CanonicalValue(*failure.forced_step)
                                : CanonicalValue(nullptr)},
            {"position", number(failure.position)},
            {"received_predecessor", number(failure.received_predecessor)},
            {"role", failure.role.has_value() ? CanonicalValue(*failure.role)
                                              : CanonicalValue(nullptr)},
        });
      }
      const auto text =
          content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
              {"ended_at_wall", CanonicalValue(end->ended_at_wall)},
              {"ended_by", CanonicalValue(std::string(end->ended_by))},
              {"history_delivery", std::move(delivery)},
              {"process", std::move(process)},
              {"schema_version", CanonicalValue("manyforge.application_end.v2")},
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
        if (!file) FailErrno("manager.application_end.create");
        std::size_t offset = 0U;
        while (offset < text.size()) {
          const auto count =
              ::write(file.get(), text.data() + offset, text.size() - offset);
          if (count < 0 && errno == EINTR) continue;
          if (count <= 0) FailErrno("manager.application_end.write");
          offset += static_cast<std::size_t>(count);
        }
      }
      if (::rename(temporary.c_str(), path.c_str()) != 0)
        FailErrno("manager.application_end.rename");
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
    stop_forced_step_ = step;
    std::cerr << "{\"code\":\"application_stop_forced\",\"step\":\"" << step
              << "\"}\n";
  }

private:
  /// The queued store records first: an Apply terminal they commit still
  /// becomes its History record. Then History, then the stores.
  void CloseRecords() noexcept {
    core::LogLine(core::LogSeverity::kInfo, "application stop: waiting at manager_records: the "
                      "queued store records to be written");
    record_writer_.DrainAndStop();
    core::LogLine(core::LogSeverity::kInfo, "application stop: manager_records written");
    // Nothing posts any more: the lanes ended and the writer is drained.
    std::vector<component_manager::PersistedManagerApplyStatus> apply_records;
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      apply_records.swap(pending_apply_records_);
    }
    for (const auto &status : apply_records) WriteApplyRecord(status);
    CloseHistory();
    CloseStores();
  }

  /// The one shutdown point of the stores, every queued record written: close
  /// the Apply journal, the publication store and the bootstrap journal.
  /// Called only once nothing posts any more. The drain before it has no time
  /// limit (OD-187 (1)): a second stop request does not cut it. A close
  /// failure is ignored, as the stores' destructors ignore it.
  void CloseStores() noexcept {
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
    // manager_liveness_snapshot_generation_ of `snapshot`.
    std::uint64_t snapshot_generation{};
    bool forced_closed{};
    std::uint64_t readiness_barrier{};
    bool allow_native{};
    // The last Apply renewal request posted before this attempt started.
    std::uint64_t renewal_request{};
    bool ordinary_heartbeat{};
    // The Runner answered (its first probe or this heartbeat).
    bool runner_answered{};
    // The Kernel's cycle, read once per heartbeat (M3).
    std::optional<core::ProgramCycleStatusDTO> cycle_status;
    // Set when the Runner was renewed.
    std::optional<core::ManagerLivenessRequiredSetDTO> required_set;
    std::vector<core::RequiredManagerLivenessReceiverDTO> native_receivers;
    // The native receivers' reconciliation evidence digest, for a converged
    // runtime (built with the required set).
    std::optional<core::ContentDigest> reconciliation_evidence_digest;
    std::uint64_t heartbeat_sequence{};
    std::optional<core::ManagerLivenessObservationDTO> runner_observation;
    std::optional<RunnerLivenessFailure> failure;
    // The lane's stop ended a Runner exchange (OD-296 (a)).
    bool stopped{};
  };

  /// The required set the Runner lane built for one snapshot and one Runner
  /// identity (OD-497 (21) M3: built when either changes, not per heartbeat).
  struct RunnerRequiredSet final {
    std::uint64_t snapshot_generation{};
    ProgramRunnerLivenessIdentity runner;
    core::ManagerLivenessRequiredSetDTO required_set;
    std::vector<core::RequiredManagerLivenessReceiverDTO> native_receivers;
    std::optional<core::ContentDigest> reconciliation_evidence_digest;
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

  static DaemonConfig ValidateConfig(DaemonConfig config) {
    config.install_root =
        ExistingDirectory(std::move(config.install_root), "install root");
    std::error_code install_root_error;
    config.install_root =
        std::filesystem::canonical(config.install_root, install_root_error);
    Require(!install_root_error && config.install_root.is_absolute(),
          "config.install_root", core::ProblemKind::not_canonical);
    if (!config.activation_root.empty()) {
      config.activation_root = ExistingDirectory(
          std::move(config.activation_root),
          "activation root");
      std::error_code activation_root_error;
      config.activation_root = std::filesystem::canonical(
          config.activation_root, activation_root_error);
      Require(!activation_root_error &&
                  config.activation_root.is_absolute(),
          "config.activation_root", core::ProblemKind::not_canonical);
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
          "config.program_runner_liveness_socket", core::ProblemKind::invalid_value);
      static_cast<void>(
          ExistingDirectory(config.program_runner_liveness_socket.parent_path(),
                            "Program Runner liveness socket parent"));
      std::error_code error;
      Require(std::filesystem::equivalent(
                  config.program_runner_liveness_socket.parent_path(),
                  config.manager_run_root, error) &&
                  !error,
          "config.program_runner_liveness_socket", core::ProblemKind::invalid_value);
    }
    const bool projection = !config.artifact_root.empty();
    Require(projection == !config.node_catalog_path.empty() &&
                projection == !config.node_environment_manifest_path.empty(),
          "config.projection", core::ProblemKind::incomplete);
    if (!config.historian_directory.empty())
      config.historian_directory = ExistingDirectory(
          std::move(config.historian_directory), "History directory");
    if (projection) {
      config.artifact_root = ExistingDirectory(std::move(config.artifact_root),
                                               "run-start artifact root");
      Require(config.node_catalog_path.is_absolute() &&
                  config.node_environment_manifest_path.is_absolute(),
          "config.node_catalog_path", core::ProblemKind::invalid_value);
    }
    Require(config.reconciliation_period >= std::chrono::milliseconds(10) &&
                config.reconciliation_period <= std::chrono::seconds(60),
          "config.reconciliation_period", core::ProblemKind::out_of_range);
    return config;
  }

  std::uint64_t ElapsedNs() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - started_at_)
                             .count();
    Require(elapsed >= 0,
          "clock.monotonic", core::ProblemKind::invalid_value);
    return static_cast<std::uint64_t>(elapsed);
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
    throw ManagerPreviousRunError(
        core::MakeError("manager_run_folder_holds_previous_run"));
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
    Fail("manager.bootstrap", core::ProblemKind::incomplete);
  }

  struct FinalizedSceneRuntimeSelection final {
    core::ProjectionRevisionDTO projection_revision;
    core::ActiveBundlePublicationGeneration publication_generation;
  };

  [[nodiscard]] FinalizedSceneRuntimeSelection SelectFinalizedSceneRuntime(
      const core::ActiveBundlePublicationReceiptDTO &active_publication) {
    Require(active_publication.valid(),
          "scene_runtime.publication", core::ProblemKind::invalid_value);
    const auto *named = std::get_if<core::NamedApplyPublicationTransactionDTO>(
        &active_publication.request.transaction_ref);
    if (named == nullptr) {
      Require(std::holds_alternative<core::BootstrapPublicationTransactionDTO>(
                  active_publication.request.transaction_ref),
          "scene_runtime.publication.transaction", core::ProblemKind::unsupported);
      return {active_publication.request.candidate_projection_revision,
              active_publication.publication_generation};
    }

    const auto maintenance = scene_owner_.ReadMaintenanceInitialization(
        {named->apply_id, named->apply_generation});
    Require(maintenance.has_value() && maintenance->valid() &&
            core::SameProjectionIdentity(
                maintenance->target_projection_revision,
                active_publication.request.candidate_projection_revision) &&
            maintenance->target_projection_revision.retained_bundle_id ==
                active_publication.request.candidate_retained_bundle_id &&
            maintenance->target_projection_revision.graph_revision ==
                active_publication.request.candidate_graph_revision &&
            active_publication.request.expected_previous_publication_generation
                .has_value(),
          "scene_runtime.publication", core::ProblemKind::mismatch);

    if (maintenance->state ==
        core::ProjectionMaintenanceInitializationState::kCompleted) {
      Require(core::SamePublicationIdentity(maintenance->publication_receipt,
                                        active_publication),
          "scene_runtime.publication.scene_completion", core::ProblemKind::mismatch);
      return {maintenance->target_projection_revision,
              active_publication.publication_generation};
    }

    Require(maintenance->state ==
            core::ProjectionMaintenanceInitializationState::kInitialized,
          "scene_runtime.publication", core::ProblemKind::stale);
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
  /// `periodic`: the reconcile pass (OD-497 (20) M5), which rebuilds only
  /// the sections whose input changed (PublishActiveRuntime).
  PublicationGenerations ObserveRuntimeAndPublish(const bool periodic = false) {
    auto runtime = active_runtime_.Observe();
    // Read once after the observation: the accounting check and the Manager
    // section use the same read (M5).
    auto inventory = stores_.apply_journal().ReadRevisedStatusInventory();
    if (!ManagerRuntimeAccountsForCommittedApplies(runtime, inventory.statuses)) {
      // An Apply published after this observation read the durable pointer.
      // Its pointer is written before its journal receipt, so observing again
      // reads a publication that accounts for every receipt just seen.
      runtime = active_runtime_.Observe();
      inventory = stores_.apply_journal().ReadRevisedStatusInventory();
    }
    return PublishActiveRuntime(std::move(runtime), std::move(inventory), periodic);
  }

  /// The one effect-permitted convergence: at Manager start, it launches the
  /// empty cell's execution host and publishes. Nothing else starts a
  /// managed runtime unit (Q1, OD-122 (1)).
  PublicationGenerations LaunchEmptyRuntimeAndPublish() {
    return PublishActiveRuntime(active_runtime_.Initialize());
  }

  [[nodiscard]] CanonicalValue ApplyErrorResponseFromJournalEvidence(
      const CommandReply &reply, const ManagerCommand &command, const core::ErrorDTO &cause) {
    try {
      const auto accepted =
          stores_.apply_journal().ReadRequest(*command.request_key);
      if (!accepted.has_value())
        return ApplyKnownNoEffectDetailedErrorResponse(reply, command, cause);
    } catch (...) {
      // A failed journal observation cannot prove whether acceptance happened.
    }
    return ApplyDetailedErrorResponse(reply, command, cause);
  }

  // Only the active bundle's configured bindings, updated after actual pose
  // commits (the scene-runtime owner keeps the configured bindings).
  void
  RetainConfiguredPoseProviderOrigin(const PoseSourceObservation &observation) {
    auto object = scene_owner_.GetObjectState(
        core::SceneResourceId(observation.key.object_id));
    if (!object.provider_evidence || object.attached ||
        object.provider_evidence->provider_source_epoch !=
            SceneRuntimePoseProviderSourceEpoch(observation))
      return;
    scene_runtime_owner_.RetainPoseProviderOrigin(
        observation.key, observation.eligible,
        std::move(*object.provider_evidence));
  }

  /// `observed_inventory`: the Apply inventory the caller read after the
  /// observation (else it is read here, after the runtime is stored).
  /// `periodic` (OD-497 (20) M5): the logical scene is not rebuilt (every
  /// commit publishes it) and the scene runtime is requested from the
  /// command lane's scene schedule (published only when its owner changed
  /// or a fresh source expired since its last publication).
  PublicationGenerations PublishActiveRuntime(
      component_manager::ManagerActiveRuntimeConvergenceResult runtime,
      std::optional<component_manager::ManagerApplyStatusInventory> observed_inventory =
          std::nullopt,
      const bool periodic = false) {
    RefreshActiveSceneMeshes(runtime.plan.active_publication);
    const bool kernel_apply_available = HasConvergedKernelApplyOwner(runtime);
    if (kernel_apply_available && !scene_admission_reconciled_.exchange(
                                       true, std::memory_order_acq_rel)) {
      // Consume before I/O: a concurrent failed Commit may mark it dirty
      // again, and must not be overwritten by this successful reconciliation.
      const auto reconciled =
          scene_owner_.ReconcileAuthoredSceneAdmissionClaims();
      if (!reconciled.ok()) {
        scene_admission_reconciled_.store(false, std::memory_order_release);
        RecordFailureOnChange(scene_admission_last_warning_, reconciled.error(),
                              "scene_admission_closed");
      } else {
        scene_admission_last_warning_.reset();
      }
    }
    const auto bundle_id =
        runtime.plan.active_publication.request.candidate_retained_bundle_id;
    const auto active_bundle = verified_package_.get_verified(bundle_id);
    Require(active_bundle != nullptr,
          "scene_runtime.active_bundle", core::ProblemKind::missing);
    // OD-641: the alarm resource inventory is computed once per applied
    // configuration, outside the source lock, and published with it.
    std::shared_ptr<const CanonicalValue> alarm_resources;
    {
      std::lock_guard source_lock(manager_source_mutex_);
      if (last_active_bundle_ != nullptr &&
          last_active_bundle_->retained_bundle_id() ==
              active_bundle->retained_bundle_id())
        alarm_resources = active_alarm_resources_;
    }
    if (alarm_resources == nullptr)
      alarm_resources = std::make_shared<const CanonicalValue>(
          BuildAlarmResourceInventory(*active_bundle));
    std::optional<std::uint64_t> configured_order;
    {
      // The Apply progression lane publishes transitions from these: the
      // runtime, its bundle and inventory are stored together, so no reader
      // pairs a new runtime with the previous configuration.
      std::lock_guard source_lock(manager_source_mutex_);
      if (last_active_bundle_ == nullptr ||
          last_active_bundle_->retained_bundle_id() !=
              active_bundle->retained_bundle_id())
        configured_order = ++active_bundle_order_;
      last_active_bundle_ = active_bundle;
      active_alarm_resources_ = alarm_resources;
      last_runtime_ = runtime;
      ++last_runtime_generation_;
      kernel_apply_available_ = kernel_apply_available;
    }
    // The owner applies the newest bundle change's configuration (its order
    // is taken with `last_active_bundle_`).
    if (configured_order.has_value()) {
      scene_runtime_owner_.ConfigurePoseSources(
          *configured_order, OwnerPoseSources(*active_bundle));
      // OD-541 (2), (4): the applied cell's attached-object limits size the
      // scene's attachment counts and the urgent link's carrier-loss senders
      // (their sum is checked against the ceiling when the Apply is accepted).
      const auto &limits = active_bundle->value().attached_object_limits;
      scene_owner_.ConfigureAttachedObjectLimits(limits);
      Require(urgent_link_ != nullptr, "carried_object_lost.urgent_link",
              core::ProblemKind::missing);
      urgent_link_->ConfigureCarrierLossSenders(
          core::SumAttachedObjectLimits(limits));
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
          "scene_runtime.finalized_identity", core::ProblemKind::mismatch);
    const auto publication_generation =
        finalized_scene_runtime.publication_generation.value();
    const SceneRuntimeIdentity desired_scene_runtime{
        finalized_bundle->retained_bundle_id().value(),
        finalized_bundle->value().cell_graph.graph_revision.value(),
        publication_generation,
        0U,
        publication_generation,
    };
    if (const auto sessions =
            scene_runtime_owner_.EstablishOrAdoptFinalizedOpenRuntime(
                desired_scene_runtime, publication_generation,
                "durable_finalized_active_projection"))
      PublishViewerPoseSessions(*sessions);
    // Every Manager source value pairs one active publication with the
    // Apply history read after it (this runtime was stored above), and
    // values are stored in journal order: the inventory is read before the
    // source lock (no journal lock under it, OD-497 (20) M6) and published
    // only when no newer read is (its journal revision).
    const auto revised_inventory =
        observed_inventory.has_value() ? std::move(*observed_inventory)
                                       : stores_.apply_journal().ReadRevisedStatusInventory();
    const auto &apply_inventory = revised_inventory.statuses;
    const auto manager_generation = [&] {
      std::lock_guard source_lock(manager_source_mutex_);
      if (revised_inventory.revision < manager_inventory_revision_)
        return status_board_.Load()
            ->sections[static_cast<std::size_t>(ManagerStatusSection::kManager)]
            .generation;
      manager_inventory_revision_ = revised_inventory.revision;
      return PublishManagerSectionLocked(
          observed_at,
          BuildManagerSourcePayload(
              *active_bundle, *alarm_resources, admission_, runtime,
              stores_.apply_journal(),
              apply_inventory,
              kernel_apply_available
                  ? ManagerApplyMutationAvailability::kAvailable
                  : ManagerApplyMutationAvailability::kKernelOwnerUnavailable,
              // Lock-free, read after the journal (OD-387).
              named_apply_.SuccessSettlementPendingApply()));
    }();
    // A new publication's run-start object is built off this lane (M1).
    WakeRunStartRefresh();

    const auto scene_generation =
        periodic ? SectionGeneration(ManagerStatusSection::kLogicalScene)
                 : PublishLogicalScene(observed_at);
    // The reconcile pass leaves the scene runtime to the command lane's
    // scene schedule (its own retry; a failed scene read never fails the
    // pass); every other caller publishes it here.
    const auto scene_runtime_generation =
        periodic ? (RequestSceneRuntimePublication(),
                    SectionGeneration(ManagerStatusSection::kSceneRuntime))
                 : PublishSceneRuntime(observed_at);
    const auto unsettled = static_cast<std::size_t>(std::count_if(
        apply_inventory.begin(), apply_inventory.end(), [](const auto &status) {
          return !status.terminal_outcome.has_value();
        }));
    Require(unsettled <= std::numeric_limits<std::uint32_t>::max(),
          "readiness.unsettled_effect_count", core::ProblemKind::out_of_range);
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
          "readiness.runtime_unit_count", core::ProblemKind::out_of_range);
    std::uint32_t converged_runtime_units = 0U;
    std::uint32_t faulted_runtime_units = 0U;
    for (const auto &row : runtime.plan.runtime_units) {
      const auto *observation =
          runtime.observations.observation(row.runtime_unit_id.value());
      Require(observation != nullptr,
          "readiness.runtime_units", core::ProblemKind::missing);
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
      // application stop (the adapter's abandon signal). The probe proves the
      // engine answers; its cycle state is the Manager's P2 state.
      static_cast<void>(ProbeProgramRunnerLiveness(
          config_.program_runner_liveness_socket, admission_.cell_id(),
          {execution_host_adapter_.AbandonSignalFd(), &runner_exchanges_, nullptr}));
      const auto status = KernelCycle();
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
      throw ManagerDaemonError("readiness.kernel_admission",
                               core::ProblemKind::invalid_value, std::nullopt, {},
                               updated.error());
    }
    last_submitted_readiness_ = snapshot;
    if (snapshot.program_cycle_status_current && snapshot.program_cycle_status)
      established_program_cycle_status_ = snapshot.program_cycle_status;
    ClearCarriedObjectLostOnReset(snapshot);
  }

  /// `fault_cycle`: a Runner fault's own cycle; the fault counts only for its
  /// run. None for a lost contact.
  void RetainRunnerContactFailure(
      const std::string_view predicate,
      std::optional<core::ErrorDTO> fault = std::nullopt,
      const std::optional<core::ProgramCycleStatusDTO> &fault_cycle =
          std::nullopt) noexcept {
    try {
      if (program_runner_contact_loss_)
        return;
      // Kept: the next attempts report the same loss.
      established_program_cycle_status_ = RunnerLossCycle(
          established_program_cycle_status_,
          program_state_ != nullptr ? program_state_->LastActiveCycle()
                                    : std::nullopt);
      const auto &cycle = established_program_cycle_status_;
      if (!cycle ||
          (fault_cycle &&
           (fault_cycle->program_run_id != cycle->program_run_id ||
            fault_cycle->cycle_claim_generation !=
                cycle->cycle_claim_generation)))
        return;
      program_runner_contact_loss_ =
          MakeProgramRunnerContactLoss(cycle, predicate, std::move(fault));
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
      ++manager_liveness_snapshot_generation_;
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

  /// The Program cycle became idle (the run relay's thread): the liveness
  /// lanes give it to the Kernel now, not at the next heartbeat, so the cell
  /// admission opens as soon as the Reset is done.
  void WakeManagerLiveness() {
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      ++manager_liveness_wake_generation_;
    }
    manager_liveness_lane_condition_.notify_one();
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

  /// The Program cycle status the Kernel's liveness and readiness carry,
  /// from the Manager's P2 state (OD-470 (ay): "the Manager answers P3 from
  /// its P2 state"; p3.fbs: no longer in the engine's acknowledgement). None
  /// yet (no P2 snapshot received): the liveness exchange fails, as a P3
  /// answer without a valid cycle status did.
  [[nodiscard]] core::ProgramCycleStatusDTO KernelCycle() const {
    auto status = program_state_ != nullptr ? program_state_->KernelCycleStatus()
                                            : std::nullopt;
    if (!status.has_value() && program_link_ != nullptr) program_link_->RequestOpen();
    Require(status.has_value(),
          "program_cycle.status", core::ProblemKind::missing);
    return std::move(*status);
  }

  /// The silent engine as the Manager section's `fault` (the Headless API's
  /// alarm), until a Reset clears it.
  void PublishEngineSilence(const bool silent) {
    std::lock_guard source_lock(manager_source_mutex_);
    engine_silent_fault_.reset();
    if (silent) {
      auto fault = core::MakeError(detail::kEngineSilentCode, core::ErrorReason::silent);
      fault.producer = std::string(detail::kSilenceProducer);
      engine_silent_fault_ = core::ErrorCanonicalValue(fault);
    }
    if (last_manager_payload_ != nullptr)
      static_cast<void>(PublishManagerValueLocked(static_cast<std::int64_t>(ElapsedNs())));
  }

  /// OD-418 (3): a liveness answer's progress, judged where it arrives (the
  /// runner lane; no timer). The silence and its clearing are the alarm's
  /// edges; that the engine answers again is one log line.
  void ObserveEngineProgress(const ProgramEngineProgress &progress) noexcept {
    try {
      switch (engine_silence_.Observe(progress.counter, progress.work_pending,
                                      detail::EngineSilence::Clock::now())) {
        case detail::EngineSilence::Change::kSilent:
          PublishEngineSilence(true);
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
      if (engine_silence_.TakeCleared()) PublishEngineSilence(false);
    } catch (...) {
      // Publication availability never changes the judged state.
    }
  }

  /// Runner lane (OD-295 (3)(a)): renew the Program Runner with the exact
  /// required set minted from the snapshot's observed epochs. OD-497 (21)
  /// M3: the Runner is probed once for its identity (its first answer); the
  /// required set, its digest and the reconciliation digest are built when
  /// a new snapshot was published (or the identity is new), not per
  /// heartbeat; the Kernel's cycle is read once per heartbeat. An
  /// unreconciled Runner is renewed again with the reconciliation the
  /// host-liveness lane delivered to every native receiver of this same
  /// required set. No execution host call. Each Runner exchange ends on its
  /// reply, on the Runner refusing or closing the connection (a lost contact)
  /// or on this lane's stop (OD-296 (a)); a slow Runner holds only this lane.
  void RenewProgramRunner(
      RunnerLivenessAttempt &attempt,
      const std::optional<ReconciledRequiredSet> &reconciled) noexcept {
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
      if (!runner_liveness_identity_.has_value()) {
        auto runner = ProbeProgramRunnerLiveness(
            config_.program_runner_liveness_socket, admission_.cell_id(), end,
            &runner_liveness_connection_);
        attempt.runner_answered = true;
        ObserveEngineProgress(runner.progress);
        // S1.10b: the engine of this epoch answers; its records socket is
        // subscribed now (an event, never a timer).
        if (records_reader_ != nullptr)
          records_reader_->Ready(runner.runtime_epoch.value());
        runner_liveness_identity_ = std::move(runner);
      }
      const auto &runner = *runner_liveness_identity_;
      // The engine answers: the Manager's P1/P2 link opens now if it is not
      // open yet (before any run can start, so none ends unobserved).
      if (program_link_ != nullptr) program_link_->RequestOpen();
      // The cycle at this heartbeat: the Manager's P2 state (p3.fbs).
      attempt.cycle_status = KernelCycle();
      if (!runner_required_set_.has_value() ||
          runner_required_set_->snapshot_generation != attempt.snapshot_generation ||
          runner_required_set_->runner.runtime_unit_id != runner.runtime_unit_id ||
          runner_required_set_->runner.runtime_epoch != runner.runtime_epoch) {
        runner_required_set_.reset();
        runner_required_set_ = BuildRunnerRequiredSet(*attempt.snapshot,
                                                      attempt.snapshot_generation, runner,
                                                      track);
      }
      const auto &built = *runner_required_set_;
      const auto &required_set = built.required_set;
      track("required_runtime_set_valid", "cell");
      if (manager_heartbeat_sequence_ >= core::kMaximumManagerLivenessCounter) {
        Fail("manager.liveness.required_set", core::ProblemKind::out_of_range);
      }
      const auto heartbeat_sequence = ++manager_heartbeat_sequence_;
      // Renew the independent Runner before any native or readiness work.
      // Apply may deliberately retire a native receiver; that is not
      // evidence that this Manager process has disappeared.
      track("program_runner_liveness_renewal", "cell-role:program_runner",
            runner.runtime_unit_id.value());
      auto renewal = RenewProgramRunnerLiveness(
          config_.program_runner_liveness_socket, runner, required_set,
          heartbeat_sequence, std::nullopt, *attempt.cycle_status, end,
          &runner_liveness_connection_);
      attempt.runner_answered = true;
      ObserveEngineProgress(renewal.progress);
      if (renewal.observation.status.state !=
              core::ManagerLivenessStateDTO::kCurrent &&
          reconciled.has_value() &&
          reconciled->required_runtime_set_digest ==
              required_set.required_runtime_set_digest) {
        track("program_runner_reconciliation_sequence_available",
              "cell-role:program_runner", runner.runtime_unit_id.value());
        Require(manager_heartbeat_sequence_ <
                    core::kMaximumManagerLivenessCounter,
          "manager.heartbeat_sequence", core::ProblemKind::out_of_range);
        track("program_runner_reconciliation_renewal",
              "cell-role:program_runner", runner.runtime_unit_id.value());
        renewal = RenewProgramRunnerLiveness(
            config_.program_runner_liveness_socket, runner, required_set,
            ++manager_heartbeat_sequence_,
            reconciled->reconciliation_evidence_digest, *attempt.cycle_status, end,
            &runner_liveness_connection_);
      }
      attempt.required_set = required_set;
      attempt.native_receivers = built.native_receivers;
      attempt.reconciliation_evidence_digest = built.reconciliation_evidence_digest;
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

  /// Runner lane: the exact required set of `snapshot` with `runner`, its
  /// digest, and the native receivers' reconciliation evidence digest for a
  /// converged runtime (the host-liveness lane sends it with the native
  /// renewals). Throws, after `track` named the failing predicate, when a
  /// required receiver is not observable or the set is not valid.
  template <class Track>
  [[nodiscard]] RunnerRequiredSet
  BuildRunnerRequiredSet(const NativeManagerLivenessSnapshot &snapshot,
                         const std::uint64_t snapshot_generation,
                         const ProgramRunnerLivenessIdentity &runner, Track &&track) const {
    const auto &runtime = snapshot.runtime;
    const auto &active_bundle = *snapshot.active_bundle;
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
        Fail("manager.liveness.native_receiver", core::ProblemKind::missing);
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
    if (!core::ValidateManagerLivenessRequiredSet(required_set).ok()) {
        Fail("manager.liveness.required_set", core::ProblemKind::invalid_value);
    }
    std::optional<core::ContentDigest> reconciliation;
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
      reconciliation = core::ContentDigest(content_identity::sha256_digest(material));
    }
    return RunnerRequiredSet{snapshot_generation, runner, std::move(required_set),
                             std::move(native_receivers), std::move(reconciliation)};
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
    if (attempt.runner_answered) program_runner_contact_loss_.reset();
    if (attempt.failure.has_value()) {
      const auto &failure = *attempt.failure;
      track_failure(failure.predicate, failure.scope, failure.runtime_unit);
      if (failure.fault.has_value()) {
        // A responding Runner is present. Its BB key publisher or its tick
        // worker has failed; reuse required-owner containment without
        // manufacturing process death.
        track_failure("program_runner_fault", "cell-role:program_runner");
        RetainRunnerContactFailure(failure_predicate, *failure.fault,
                                   failure.fault_cycle);
        SubmitFailClosedReadiness(probed_cycle_status);
        warn_failure(failure.cause);
        return outcome;
      }
      if (failure_predicate == "program_runner_liveness_probe" ||
          failure_predicate == "program_runner_liveness_renewal" ||
          failure_predicate == "program_runner_reconciliation_renewal")
        RetainRunnerContactFailure(failure_predicate);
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
          "readiness.kernel_closed", core::ProblemKind::stale);
        }
      }
      const core::ManagerHeartbeatDTO heartbeat{
          required_set.cell_id,
          required_set.manager_runtime_unit_id,
          attempt.heartbeat_sequence,
          retained_policy.runtime_policy_id,
          retained_policy.runtime_policy_revision};
      // Built with the required set for this snapshot (M3).
      std::optional<core::ManagerLivenessReconciliationAck> reconciliation;
      if (attempt.reconciliation_evidence_digest.has_value()) {
        reconciliation = core::ManagerLivenessReconciliationAck{
            required_set.cell_id,
            required_set.manager_runtime_unit_id,
            required_set.active_bundle_id,
            required_set.required_runtime_set_digest,
            *attempt.reconciliation_evidence_digest};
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
        Fail("manager.liveness.native_receiver_batch",
             core::ProblemKind::cardinality);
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
        Fail("manager.liveness.native_receiver_batch",
             core::ProblemKind::mismatch);
        }
      }
      track_failure("runtime_reconciliation_converged", "cell");
      if (!reconciliation.has_value()) {
        Fail("manager.liveness.reconciliation", core::ProblemKind::missing);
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
        throw ManagerDaemonError("program_runner.liveness_publication",
                                 core::ProblemKind::invalid_value, std::nullopt,
                                 {}, published_runner.error());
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
          "manager.liveness_snapshot", core::ProblemKind::stale);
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
          "manager.liveness_lane", core::ProblemKind::duplicate);
    {
      std::lock_guard lock(manager_liveness_lane_mutex_);
      manager_liveness_lane_stop_ = false;
    }
    runner_lane_stop_fd_ =
        FileDescriptor(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!runner_lane_stop_fd_) FailErrno("manager.runner_lane_stop");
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
      attempt.snapshot_generation = manager_liveness_snapshot_generation_;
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
        } catch (...) {
          RecordFailureOnChange(heartbeat_settlement_last_warning_, CaughtFailure(),
                                "apply_settlement_deferred");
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
    last_manager_payload_ = std::make_shared<const CanonicalValue>(std::move(payload));
    return PublishManagerValueLocked(observed_at);
  }

  /// Under manager_source_mutex_, with a last base value; the Manager's
  /// fault (OD-529) joins every value once raised.
  std::uint64_t PublishManagerValueLocked(const std::int64_t observed_at) {
    // One `fault` at a time: the listener's outranks the engine's.
    const auto &fault = manager_fault_.has_value() ? manager_fault_ : engine_silent_fault_;
    if (outstanding_exchanges_.empty() && !fault.has_value())
      return HoldOwnManagerSectionLocked(
          status_board_.Publish(ManagerStatusSection::kManager, observed_at,
                                *last_manager_payload_),
          last_manager_payload_);
    auto value = outstanding_exchanges_.empty() ? *last_manager_payload_
                                                : WithOutstandingExchangesLocked();
    if (fault.has_value()) {
      auto object = std::move(value).take_object();
      object.emplace_back("fault", *fault);
      value = CanonicalValue(std::move(object));
    }
    const auto generation =
        status_board_.Publish(ManagerStatusSection::kManager, observed_at, value);
    return HoldOwnManagerSectionLocked(
        generation, std::make_shared<const CanonicalValue>(std::move(value)));
  }

  /// Under manager_source_mutex_ (the board's Manager section has no other
  /// producer): the value just published as the run-start reads read it
  /// (OD-497 (20) M1), when its generation rose. Memory only.
  std::uint64_t HoldOwnManagerSectionLocked(
      const std::uint64_t generation,
      std::shared_ptr<const CanonicalValue> payload) {
    const auto held = own_manager_section_.load();
    if (held != nullptr && held->generation == generation) return generation;
    const auto view = status_board_.Load();
    const auto &slot = view->sections[static_cast<std::size_t>(ManagerStatusSection::kManager)];
    own_manager_section_.store(std::make_shared<const OwnManagerSection>(
        OwnManagerSection{generation, slot.observed_at_ns, std::move(payload)}));
    return generation;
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
      if (last_manager_payload_ != nullptr)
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

  /// The command and scene lanes and the Apply lane, with no lock held. One numbered read of
  /// the scene owner; the board keeps the value of the newest read (OD-302),
  /// so a slower caller's older value is refused and the generation returned
  /// is that of a value at least as new as this read.
  std::uint64_t PublishLogicalScene(const std::int64_t observed_at) {
    const auto read = scene_owner_.ReadPublication();
    Require(read.snapshot.has_value(),
          "scene.publication", core::ProblemKind::missing);
    const auto generation = status_board_.PublishOrdered(
        ManagerStatusSection::kLogicalScene, read.read_sequence, observed_at,
        BuildLogicalSceneSourcePayload(read.access, read.snapshot));
    // Also carries a Manager value stored just before under the source lock.
    status_board_.NotifyIfChanged();
    // The scene lane pushes F17 if the revision changed (S1.8).
    if (scene_lane_wake_fd_) WakeSceneLane();
    return generation;
  }

  /// The command and scene lanes, with no other lock held (OD-400): one
  /// scene commit outcome outside a Program node attempt (a node's change is
  /// in its node attempt event) as one `scene_change` event of the status
  /// stream, which History records. Memory only under scene_changes_mutex_:
  /// the next sequence, the record and the board's lock-free swap, so the
  /// board holds the records in sequence order; the writers are woken after
  /// the lock is released (NotifyIfChanged takes the change signal's lock).
  void PublishSceneChange(const core::SceneTransactionRequestDTO &transaction,
                          const double duration_ms,
                          const std::string_view outcome,
                          const core::ErrorDTO *error,
                          const std::optional<std::uint64_t> scene_revision_id) noexcept {
    if (transaction.program_node_evidence.has_value())
      return;
    try {
      {
        const std::lock_guard lock(scene_changes_mutex_);
        const auto sequence = scene_change_sequence_ + 1U;
        status_board_.PublishSceneChange(
            static_cast<std::int64_t>(ElapsedNs()), sequence,
            detail::SceneChangeRecord(sequence, transaction, outcome, error,
                                      scene_revision_id, duration_ms));
        scene_change_sequence_ = sequence;
      }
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

  /// No lock held. The owner numbers each sessions value; the board keeps
  /// the newest (OD-302). A failure is logged.
  void PublishViewerPoseSessions(const PoseObserverSessionsView &sessions) noexcept {
    try {
      static_cast<void>(status_board_.PublishOrdered(
          ManagerStatusSection::kViewerPoseSessions, sessions.read_sequence,
          static_cast<std::int64_t>(ElapsedNs()),
          PoseObserverSessionsValue(sessions)));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager viewer pose session publication "
                                  "failed: ",
                                  error.what()));
    } catch (...) {
      core::LogLine(core::LogSeverity::kError,
                    "Manager viewer pose session publication failed with an "
                    "unknown error");
    }
  }

  /// The command and scene lanes and the Apply lane, with no lock held. Every input of the
  /// value (the runtime owner's snapshot, the pose replays, the configured
  /// pose sources) is read in one hold of the scene-runtime owner, which
  /// numbers the read; the board keeps the value of the newest read
  /// (OD-302), so a slower caller's older value is refused and the
  /// generation returned is that of a value at least as new as this read.
  /// The section's current generation (memory, lock-free).
  [[nodiscard]] std::uint64_t SectionGeneration(const ManagerStatusSection section) const {
    return status_board_.Load()->sections[static_cast<std::size_t>(section)].generation;
  }

  /// The command lane's scene schedule (OD-497 (20) M5): the scene runtime
  /// is rebuilt only when a read now would differ from the newest one
  /// published (its owner changed, or a fresh source's expiry passed).
  std::uint64_t PublishSceneRuntimeIfChanged(const std::int64_t observed_at) {
    std::optional<SceneRuntimeChangeMark> published;
    {
      const std::lock_guard lock(scene_runtime_mark_mutex_);
      published = scene_runtime_published_mark_;
    }
    if (published.has_value() && !scene_runtime_owner_.SceneRuntimeChangedSince(*published))
      return SectionGeneration(ManagerStatusSection::kSceneRuntime);
    return PublishSceneRuntime(observed_at);
  }

  std::uint64_t PublishSceneRuntime(const std::int64_t observed_at) {
    CanonicalValue payload;
    const auto read = scene_runtime_owner_.ReadSceneRuntime();
    {
      const auto &runtime_snapshot = read.snapshot;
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
            const auto replay = read.measured_replays.find(key);
            if (replay == read.measured_replays.end())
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
      for (const auto &source : read.joint_states) {
        joint_states.emplace_back(CanonicalValue::Object{
            {"object_id", CanonicalValue(source.object_id)},
            {"policy_id", CanonicalValue(source.policy_id)},
            {"source_id", CanonicalValue(source.source_id)},
            {"topic", CanonicalValue(source.topic)},
        });
      }
      payload_object.emplace_back("configured_joint_states",
                                  CanonicalValue(std::move(joint_states)));
      payload = CanonicalValue(std::move(payload_object));
    }
    const auto generation = status_board_.PublishOrdered(
        ManagerStatusSection::kSceneRuntime, read.read_sequence, observed_at,
        payload);
    status_board_.NotifyIfChanged();
    bool earlier_expiry = false;
    {
      // The newest read's mark (the board keeps the newest read's value).
      const std::lock_guard lock(scene_runtime_mark_mutex_);
      if (read.read_sequence > scene_runtime_published_sequence_) {
        const auto previous_expiry = scene_runtime_published_mark_
                                         ? scene_runtime_published_mark_->fresh_until_ns
                                         : std::nullopt;
        const auto expiry = read.change.fresh_until_ns;
        earlier_expiry = expiry && (!previous_expiry || *expiry < *previous_expiry);
        scene_runtime_published_sequence_ = read.read_sequence;
        scene_runtime_published_mark_ = read.change;
      }
    }
    // The scene lane may have moved the deadline of an outstanding poll.
    // The initial publication can run before the command lane has a wake fd.
    if (earlier_expiry && command_lane_wake_fd_) WakeCommandLane();
    return generation;
  }

  /// The Manager value of the last observed runtime with an Apply inventory
  /// read after it (OD-497 (20) M6: the journal is read outside the source
  /// lock). Readers keep the previous value when this one would be
  /// inconsistent: the last runtime predates a committed Apply (once the
  /// Apply has published, pairing them would show its committed record
  /// beside the predecessor publication; the command strand publishes the
  /// next observed runtime, which holds the new publication), or a value of
  /// a newer journal read stands. A runtime stored during the read is read
  /// again with a new inventory. `availability` is read under the source
  /// lock. True when published.
  template <class Availability>
  bool PublishManagerFromLastRuntime(const std::int64_t observed_at,
                                     Availability &&availability) {
    for (;;) {
      std::uint64_t runtime_generation = 0U;
      {
        std::lock_guard source_lock(manager_source_mutex_);
        if (!last_runtime_.has_value() || last_active_bundle_ == nullptr) return false;
        runtime_generation = last_runtime_generation_;
      }
      const auto revised_inventory = stores_.apply_journal().ReadRevisedStatusInventory();
      std::lock_guard source_lock(manager_source_mutex_);
      if (runtime_generation != last_runtime_generation_) continue;
      if (revised_inventory.revision < manager_inventory_revision_ ||
          !ManagerRuntimeAccountsForCommittedApplies(*last_runtime_,
                                                     revised_inventory.statuses))
        return false;
      manager_inventory_revision_ = revised_inventory.revision;
      static_cast<void>(PublishManagerSectionLocked(
          observed_at,
          BuildManagerSourcePayload(*last_active_bundle_, *active_alarm_resources_,
                                    admission_, *last_runtime_,
                                    stores_.apply_journal(), revised_inventory.statuses,
                                    availability(),
                                    // Lock-free, read after the journal (OD-387).
                                    named_apply_.SuccessSettlementPendingApply())));
      return true;
    }
  }

  void TryPublishApplyTransition() noexcept {
    try {
      const auto observed_at = static_cast<std::int64_t>(ElapsedNs());
      // Called from the command and scene lanes and the Apply progression lane.
      static_cast<void>(PublishManagerFromLastRuntime(
          observed_at, [this] {
            return kernel_apply_available_
                       ? ManagerApplyMutationAvailability::kAvailable
                       : ManagerApplyMutationAvailability::kKernelOwnerUnavailable;
          }));
      // The Apply that succeeded has its run-start object built (M1).
      WakeRunStartRefresh();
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

  /// One reconcile pass, on an event (audit R2). False when it should run
  /// again after `reconciliation_period`: it failed, or the scene
  /// admission is still unreconciled.
  [[nodiscard]] bool TryReconcile() noexcept {
    try {
      // Apply progression has one dedicated owner so slow projection work
      // cannot occupy the command/status strand. While it remains open, keep
      // readiness closed, publish its progress (the journal's change asked
      // for this pass) and leave ordinary active reconciliation alone. Its
      // passes run on events (OD-470 (bj) 127: the host event stream wakes
      // a pending staging pass).
      if (stores_.apply_journal().HasIncompleteApply()) {
        TrySubmitFailClosedReadiness();
        TryPublishApplyTransition();
        return true;
      }
      // Steady-state observation. A required managed unit that is absent is
      // contained fault evidence: it closes readiness and is never started or
      // replaced here. Only an explicit admitted maintenance operation may
      // initialize it again.
      static_cast<void>(ObserveRuntimeAndPublish(true));
      periodic_reconcile_last_warning_.reset();
      return !SceneAdmissionReconciliationPending();
    } catch (...) {
      TrySubmitFailClosedReadiness();
      RecordFailureOnChange(periodic_reconcile_last_warning_, CaughtFailure(),
                            "manager_reconcile_failed");
    }
    return false;
  }

  /// A converged Kernel Apply owner whose scene admission claims are not
  /// reconciled yet (a failed reconciliation or a failed commit).
  [[nodiscard]] bool SceneAdmissionReconciliationPending() {
    if (scene_admission_reconciled_.load(std::memory_order_acquire)) return false;
    std::lock_guard source_lock(manager_source_mutex_);
    return kernel_apply_available_;
  }

  /// Audit R2: asks the command lane for a reconcile pass (memory and one
  /// eventfd write: callable under a leaf lock, from any thread).
  void RequestReconcile() noexcept {
    reconcile_requested_.store(true, std::memory_order_release);
    WakeCommandLane();
  }

  /// Audit R2: asks the command lane to publish the scene runtime when its
  /// read changed (a mutation no publication followed).
  void RequestSceneRuntimePublication() noexcept {
    scene_runtime_publication_requested_.store(true, std::memory_order_release);
    WakeCommandLane();
  }

  /// The newest published scene-runtime read's earliest fresh-source expiry
  /// (HostMonotonicNs), none without a fresh source.
  [[nodiscard]] std::optional<std::int64_t> SceneRuntimeFreshUntil() {
    const std::lock_guard lock(scene_runtime_mark_mutex_);
    return scene_runtime_published_mark_.has_value()
               ? scene_runtime_published_mark_->fresh_until_ns
               : std::nullopt;
  }

  [[nodiscard]] bool SceneRuntimeExpiryPassed() {
    const auto until = SceneRuntimeFreshUntil();
    return until.has_value() && HostMonotonicNs() > *until;
  }

  /// How long until the newest published scene-runtime read's earliest
  /// fresh source expires (strictly after it); none without a fresh source.
  [[nodiscard]] std::optional<std::int64_t> SceneRuntimeExpiryInNs() {
    const auto until = SceneRuntimeFreshUntil();
    if (!until) return std::nullopt;
    return *until - HostMonotonicNs() + 1;
  }

  /// The scene runtime when a read now differs from the newest published
  /// (audit R2: on a change event or an expiry). False when it failed.
  [[nodiscard]] bool TryPublishSceneRuntimeIfChanged() noexcept {
    try {
      static_cast<void>(PublishSceneRuntimeIfChanged(static_cast<std::int64_t>(ElapsedNs())));
      WakeSceneLane();
      return true;
    } catch (...) {
      RecordFailureOnChange(periodic_reconcile_last_warning_, CaughtFailure(),
                            "manager_reconcile_failed");
    }
    return false;
  }

  void StartApplyProgressLane() {
    Require(!apply_progress_lane_.joinable(),
          "manager.apply_progress_lane", core::ProblemKind::duplicate);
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

  /// The Apply lane has no period: it waits on its wake only, and a pass that
  /// leaves the Apply pending runs again when an event requests it (the
  /// Apply's acceptance, the admission close result from the liveness lane,
  /// a heartbeat's settlement, a staging health change on the host's event
  /// stream).
  void RunApplyProgressLane() noexcept {
    CollectUnreferencedActivationContent();
    std::unique_lock lock(apply_progress_lane_mutex_);
    while (!apply_progress_lane_stop_) {
      apply_progress_lane_condition_.wait(lock, [&] {
        return apply_progress_lane_stop_ || apply_progress_requested_ ||
               apply_settlement_retry_requested_.has_value() ||
               !pending_apply_records_.empty();
      });
      if (apply_progress_lane_stop_) {
        break;
      }
      const bool progress_requested = apply_progress_requested_;
      const auto settlement_requested = std::move(apply_settlement_retry_requested_);
      auto apply_records = std::exchange(pending_apply_records_, {});
      apply_progress_requested_ = false;
      apply_settlement_retry_requested_.reset();
      lock.unlock();

      // G slice 2: the Apply records the journal's terminal observer posted,
      // written before this pass may collect the content they read.
      for (const auto &status : apply_records) WriteApplyRecord(status);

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
        if (progress_requested)
          note_success(named_apply_.RecoverIncompleteApply());
        if (succeeded) {
          // The claim is released: republish so `succeeded` reaches the
          // source's subscribers now (OD-387). No lane lock is held here.
          TryPublishApplyTransition();
          CollectUnreferencedActivationContent();
        }
      } catch (const std::exception &error) {
        // A nonterminal Apply's step failure is already its terminal outcome
        // (`apply_progression_failed`, in the coordinator) and a release after
        // a terminal outcome is a pending settlement (OD-188 P1). What still
        // escapes is an integrity or invariant failure of the Manager's own
        // state (journal writes never throw: the record writer drops, counts
        // and marks a lost record, OD-215): a Manager internal error
        // (OD-470 (bk) 133). It goes to the main thread, which ends the
        // application with the manager-failure end record; no retry.
        try {
          const auto cause =
              BoundaryErrorOf<link::ErrorDetailsExecutionTimingT>(
                  error, "internal_error");
          HandOverCommandLaneFailure(
              ("Apply progression pass failed: " + core::ErrorJson(cause))
                  .c_str());
        } catch (...) {
          HandOverCommandLaneFailure("Apply progression pass failed");
        }
        return;
      } catch (...) {
        HandOverCommandLaneFailure("Apply progression pass failed with an unknown error");
        return;
      }

      lock.lock();
    }
    // Stopping: the Apply records already posted are still written (the
    // History writer closes after this lane); later posts count as lost.
    auto apply_records = std::exchange(pending_apply_records_, {});
    lock.unlock();
    for (const auto &status : apply_records) WriteApplyRecord(status);
  }

  /// The Apply progress lane's share of the journal's terminal observer (on
  /// the record writer's thread, after the terminal committed): it only
  /// posts the status; the lane reads the content and enqueues the records
  /// (design:208). Memory only, never waits on a lane pass. A terminal that
  /// committed after the lane stopped is written when the records close
  /// (CloseRecords).
  void PostApplyRecord(
      const component_manager::PersistedManagerApplyStatus &status) noexcept {
    {
      std::lock_guard lock(apply_progress_lane_mutex_);
      pending_apply_records_.push_back(status);
    }
    apply_progress_lane_condition_.notify_one();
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
    Require(intent.has_value(),
          "apply.intent", core::ProblemKind::missing);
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
    if (const auto intent = ActiveApplyIntent(publication)) {
      next->table =
          ReceiptSceneMeshes(PreparedReceipt(intent->intent.prepared_activation));
      // Spec 210 §3.9.3: each perception component's observed-set shapes
      // are its workpiece meshes, one per mesh by index (OD-469 P2-5; the
      // schema allows at most 16), captured by the same Apply as a Program
      // scene mesh (OD-335). An uncaptured mesh keeps an empty digest and
      // the scene owner refuses the replacement `scene_mesh_unavailable`.
      const auto bundle = verified_package_.get_verified(
          publication.request.candidate_retained_bundle_id);
      Require(bundle != nullptr, "active_publication.retained_bundle",
              core::ProblemKind::missing);
      for (auto &row : deployment::PerceptionSceneConfigurations(*bundle)) {
        core::ObservedSetComponentDTO component{{}, row.max_instances};
        component.shapes.reserve(row.workpiece_mesh_resource_uris.size());
        for (const auto &uri : row.workpiece_mesh_resource_uris) {
          const auto captured = next->table.find(uri);
          component.shapes.emplace_back(core::MeshShapeDTO{
              uri, {1.0, 1.0, 1.0},
              captured == next->table.end() ? std::string{}
                                            : captured->second});
        }
        next->observed_set_components.emplace(
            row.controllable_component_id.value(), std::move(component));
      }
    }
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
    // Spec 210 §3.9.3: an observed-set replacement gets its component's
    // shape and bound from the active Deployment, in memory. A component
    // that is not an active perception component stays unresolved and the
    // scene owner refuses it `invalid_request`.
    if (auto *replace = std::get_if<core::ReplaceObservedSetRequestDTO>(
            &transaction.operation)) {
      const auto active = active_scene_meshes_.load(std::memory_order_acquire);
      const auto found = active->observed_set_components.find(
          replace->perception_component_id.value());
      replace->component =
          found == active->observed_set_components.end()
              ? std::nullopt
              : std::optional<core::ObservedSetComponentDTO>(found->second);
      return;
    }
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
      link::ErrorDetailsSceneMeshT details;
      details.content_digest = mesh->content_digest;
      details.resource_uri = mesh->resource_uri;
      throw core::TypedError(
          core::MakeError("scene_mesh_unavailable", std::move(details)));
    }
  }

  /// OD-507 (P2): the receipt table is the one owner and bound of the stored
  /// prepared activations. The trim keeps those its receipts name, the
  /// applied one and the last accepted one (and the newest, a preparation not
  /// yet previewed); it removes the rest. Command lane only (it owns the
  /// receipts), after each preview and accepted Apply has been answered; it
  /// never waits for a writer (deferred to the next trim). After a restart the
  /// table is empty and the applied one is kept: no special case. A failure is
  /// logged; the next trim removes what this one left.
  void TrimPreparedActivations() noexcept {
    if (config_.activation_root.empty())
      return;
    try {
      std::vector<core::ContentDigest> keep;
      keep.reserve(deployment_candidate_receipts_.size() + 2U);
      for (const auto &receipt : deployment_candidate_receipts_.held())
        keep.push_back(receipt.prepared_activation_id);
      if (last_accepted_prepared_activation_id_.has_value())
        keep.push_back(*last_accepted_prepared_activation_id_);
      if (const auto intent =
              ActiveApplyIntent(plan_source_.ReadCurrentPlan().active_publication))
        keep.push_back(intent->intent.prepared_activation.prepared_activation_id);
      static_cast<void>(
          deployment::trim_prepared_activations(config_.activation_root, keep));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kWarning,
                    core::LogText("Manager prepared activation trim skipped: ",
                                  error.what()));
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
        // Both snapshots are held for the loops: a range-for over a member of
        // a returned shared_ptr temporary reads freed memory under C++20.
        const auto meshes = active_scene_meshes_.load(std::memory_order_acquire);
        for (const auto &[uri, digest] : meshes->table)
          active.scene_mesh_digests.emplace_back(digest);
        // A mesh an API scene call added is named only by the logical Scene.
        const auto scene = scene_owner_.LogicalSnapshot();
        for (const auto &object : scene->objects)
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

  /// The Manager's attribution on its host commands: internal,
  /// unverified, no principal (as 0.4.1 wrote it).
  [[nodiscard]] static link::RequestAttributionIn InternalAttribution() noexcept {
    link::RequestAttributionIn attribution;
    attribution.assurance = link::AttributionAssurance::unverified;
    attribution.transport = link::AttributionTransport::internal;
    return attribution;
  }

  /// The host's ordinary command socket (`set_carried_object_lost`,
  /// OD-537) and its component socket (`read_stop`).
  static constexpr std::string_view kExecutionCommandSocket = "execution-command.sock";
  static constexpr std::string_view kExecutionComponentSocket = "execution-component.sock";

  /// One command on the host's socket `socket` (ExecutionCommand "MFXC" /
  /// ExecutionReply "MFXR", OD-470 (b): the host's one decoder): the verified
  /// reply, a view into `reply`. Ends as ExchangeLocalPacket does; the host's
  /// busy refusal (OD-470 (bf) 110) is read like any reply. A reply that does
  /// not verify fails the exchange.
  [[nodiscard]] const link::ExecutionReply &
  ExchangeExecutionCommand(const std::string_view socket, const std::string_view label,
                           const link::Command type, const void *command,
                           std::string &reply, const LocalExchangeEnd &end) const {
    reply = ExchangeLocalPacket(config_.execution_run_root / socket,
                                EncodeExecutionCommand(type, command), label,
                                kMaximumKernelStopResponseBytes, end);
    return VerifiedExecutionReply(reply, label);
  }

  [[nodiscard]] static std::string EncodeExecutionCommand(const link::Command type,
                                                          const void *command) {
    namespace cat = link::catalog;
    return EncodeColdMessage(
        cat::kExecutionCommandRequestBytes, cat::kExecutionCommandRequestOffsets,
        link::ExecutionCommandIdentifier(), [&](link::Encoder &encoder) {
          link::ExecutionCommandIn root;
          root.command = {type, command};
          return link::Encode(encoder, root);
        });
  }

  [[nodiscard]] static const link::ExecutionReply &
  VerifiedExecutionReply(const std::string &reply, const std::string_view label) {
    namespace cat = link::catalog;
    return VerifiedReply<link::ExecutionReply>(
        reply, label, cat::kExecutionReplyVerifierMaxDepth,
        cat::kExecutionReplyVerifierMaxTables, &link::VerifyExecutionReplyBuffer,
        &link::GetExecutionReply);
  }

  /// A carried-object-lost gripper signal sent, its reply outstanding (scene
  /// lane), or a carrier Stop's settlement (urgent-control link), with the
  /// loss it answers.
  struct CarrierStopReply final {
    enum class Kind { kStop, kSignal };
    Kind kind{Kind::kStop};
    SceneRuntimeCarriedObjectLoss loss;
    FileDescriptor connection;
    std::string response;
  };

  // Sends the normal operational Stop of the carrier's motion on the
  // Manager's urgent-control link (OD-541 (2)), on the carrier-loss sender of
  // the lost attachment, without waiting (OD-498 (i), OD-497 (20) M8): one
  // non-blocking send, or a place in that sender's FIFO behind its awaiting
  // Stop; the link's reply reader settles it (SettleUrgentCarrierStop).
  // Its acceptance is the Kernel's Stop event and its History record
  // (`stop_event_accepted`/`_completed` with this source label and reason).
  // It names the holder and every component it is mounted on, from the
  // active bundle's cell graph, so a loss during an arm move stops the arm.
  // A component with no running motion is a no-effect Stop. A Stop that
  // could not be sent is returned as its typed error; one the host refused
  // or whose reply was lost is settled on the scene lane: either never
  // reached the Kernel, so it is the loss's typed fact and a History record
  // (OD-499 (53) W2-1). Any lane.
  std::optional<core::ErrorDTO>
  RequestCarrierStop(const SceneRuntimeCarriedObjectLoss &loss) noexcept {
    constexpr std::string_view source = "manager.carried_object_lost";
    try {
      std::shared_ptr<const deployment::RetainedBundle> bundle;
      {
        std::lock_guard source_lock(manager_source_mutex_);
        bundle = last_active_bundle_;
      }
      Require(bundle != nullptr,
          "carried_object_lost.active_bundle", core::ProblemKind::missing);
      const auto stopped = SceneRuntimeCarrierStopComponents(
          bundle->value().cell_graph, loss.controllable_component_id);
      std::vector<link::StopComponentTargetIn> components(stopped.size());
      for (std::size_t i = 0U; i < stopped.size(); ++i) {
        components[i].controllable_component_id = stopped[i].value();
        components[i].expected_graph_revision = loss.graph_revision.value();
        components[i].expected_component_lifecycle_generation = 1U;
      }
      const auto request_key = core::RequestKeyText(MintRequestKey());
      link::RequestContextIn context;
      context.request_key = request_key;
      context.source_label = source;
      link::StopIntentIn intent;
      intent.request_context = &context;
      intent.components = link::Seq<link::StopComponentTargetIn>{components.data(),
                                                                 components.size()};
      intent.reason = core::kCarriedObjectLostReason;
      const auto attribution = InternalAttribution();
      link::StopCommandIn command;
      command.attribution = &attribution;
      command.request = &intent;
      auto encoded = EncodeExecutionCommand(link::Command::stop, &command);
      Require(urgent_link_ != nullptr, "carried_object_lost.urgent_link",
              core::ProblemKind::missing);
      const auto token = last_carrier_stop_token_.fetch_add(1U, std::memory_order_relaxed) + 1U;
      {
        const std::lock_guard lock(carrier_stops_mutex_);
        carrier_stops_awaiting_.emplace(token, loss);
      }
      try {
        urgent_link_->SubmitCarrierStop(loss.carried_object_attachment_id.value(), token,
                                        std::move(encoded));
      } catch (...) {
        // Not sent: the typed error below is the loss's fact.
        const std::lock_guard lock(carrier_stops_mutex_);
        carrier_stops_awaiting_.erase(token);
        throw;
      }
      return std::nullopt;
    } catch (const std::exception &error) {
      return CarrierStopNotAccepted(
          loss, BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
                    error, core::error_codes::kCarrierStopUnavailable));
    } catch (...) {
      return CarrierStopNotAccepted(
          loss, core::MakeError(core::error_codes::kCarrierStopUnavailable));
    }
  }

  // Sends the level `true` of the gripper's `carried_object_lost.<target>`
  // signal without waiting (OD-499 (53) W2-2: after the carrier Stop); the
  // scene lane settles the host's answer into the loss's typed fact. Returns
  // the typed error when it could not be sent. Any lane.
  std::optional<core::ErrorDTO>
  SendCarriedObjectLostSignal(const SceneRuntimeCarriedObjectLoss &loss) noexcept {
    try {
      link::CarriedObjectLostRequestIn request;
      request.controllable_component_id = loss.controllable_component_id.value();
      request.command_target_id = loss.command_target_id.value();
      request.level = true;
      request.carried_object_attachment_id = loss.carried_object_attachment_id.value();
      request.loss_event_id = loss.loss_event_id;
      request.scene_resource_id = loss.scene_resource_id.value();
      if (loss.set_key.has_value()) request.set_key = *loss.set_key;
      const auto attribution = InternalAttribution();
      link::SetCarriedObjectLostCommandIn command;
      command.attribution = &attribution;
      command.request = &request;
      // OD-537: an ordinary command, on the host's ordinary socket.
      auto connection = SendLocalPacketWithoutWaiting(
          config_.execution_run_root / kExecutionCommandSocket,
          EncodeExecutionCommand(link::Command::set_carried_object_lost, &command),
          "Kernel carried-object-lost signal", kMaximumKernelStopResponseBytes);
      SentCarrierExchange(CarrierStopReply::Kind::kSignal, loss, std::move(connection));
      return std::nullopt;
    } catch (const std::exception &error) {
      return BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
          error, core::error_codes::kCarriedObjectLostSignalUnavailable);
    } catch (...) {
      return core::MakeError(
          core::error_codes::kCarriedObjectLostSignalUnavailable);
    }
  }

  /// Hands one sent exchange to the scene lane's poll set (a leaf lock).
  void SentCarrierExchange(const CarrierStopReply::Kind kind,
                           const SceneRuntimeCarriedObjectLoss &loss,
                           FileDescriptor connection) {
    {
      const std::lock_guard lock(carrier_stops_mutex_);
      carrier_stops_sent_.push_back(CarrierStopReply{kind, loss, std::move(connection), {}});
    }
    WakeSceneLane();
  }

  /// A carrier Stop that never reached the Kernel (OD-499 (53) W2-1): one
  /// typed log line and one History record for the operator; its typed
  /// error, the loss's fact. Any lane; memory only, no lock held.
  core::ErrorDTO CarrierStopNotAccepted(const SceneRuntimeCarriedObjectLoss &loss,
                                        const core::ErrorDTO &failure) noexcept {
    auto error = failure;
    try {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("carried-object-lost Stop did not reach the "
                                  "Kernel: ",
                                  error.code),
                    error.code);
      if (historian_ != nullptr && error.reference == nullptr) {
        // OD-547 (1): the error whole under the Manager's next reference.
        auto kept = error;
        core::SetReference(kept, error_references_.Next());
        const auto now = std::chrono::system_clock::now();
        if (historian_->TryEnqueue(MakeHistorianEvent(
                "manyforge.manager", "carrier_stop_not_accepted", "ERROR", HostMonotonicNs(),
                private_stream::history::HistoryUtcNs(now),
                CanonicalValue(CanonicalValue::Object{
                    {"code", CanonicalValue(std::string(kept.code))},
                    {"command_target_id", CanonicalValue(loss.command_target_id.value())},
                    {"controllable_component_id",
                     CanonicalValue(loss.controllable_component_id.value())},
                    {"error", core::ErrorCanonicalValue(kept)},
                    {"error_reference", CanonicalValue(core::ErrorReferenceText(*kept.reference))},
                    {"loss_event_id", CanonicalValue(loss.loss_event_id)},
                    {"scene_resource_id", CanonicalValue(loss.scene_resource_id.value())},
                }))))
          error = std::move(kept);
      }
    } catch (...) {
      // Allocation or a closed History: the typed error is still the fact.
    }
    return error;
  }

  /// Scene lane: the exchanges other lanes sent join the lane's poll set.
  void TakeSentCarrierStops() {
    const std::lock_guard lock(carrier_stops_mutex_);
    for (auto &sent : carrier_stops_sent_)
      carrier_stops_outstanding_.push_back(std::move(sent));
    carrier_stops_sent_.clear();
  }

  /// Scene lane: one answered exchange into its loss's typed fact. A Stop
  /// the host accepted is the Kernel's record; a refused or lost one never
  /// reached the Kernel (W2-1). A signal is published, not applicable (no
  /// such signal on the target), or failed: a failed one fails closed (the
  /// alarm and, if not yet requested, the carrier Stop; W2-2).
  void SettleCarrierExchange(const CarrierStopReply &exchange,
                             const std::optional<core::ErrorDTO> &failure) noexcept {
    try {
      CarriedObjectLossSettlement settlement;
      if (exchange.kind == CarrierStopReply::Kind::kStop) {
        if (!failure.has_value()) return;
        settlement.stop_error =
            CarrierStopNotAccepted(exchange.loss, *failure).code;
      } else if (!failure.has_value()) {
        settlement.signal = CarriedObjectLossSignal::kPublished;
      } else if (failure->code == kCarriedObjectLostSignalNotApplicable) {
        settlement.signal = CarriedObjectLossSignal::kNotApplicable;
      } else {
        settlement.signal = CarriedObjectLossSignal::kFailed;
        settlement.signal_error = failure->code;
        if (!exchange.loss.stop_requested) {
          auto stop = exchange.loss;
          stop.stop_requested = true;
          if (const auto not_sent = RequestCarrierStop(stop))
            settlement.stop_error = not_sent->code;
        }
      }
      if (scene_runtime_owner_.SettleCarriedObjectLoss(exchange.loss.loss_event_id, settlement))
        RequestSceneRuntimePublication();
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("carried-object loss could not be settled: ", error.what()));
    }
  }

  /// OD-541 (2): a carrier Stop's settlement on the urgent-control link (its
  /// reply reader, or the sender that found the link lost): an acceptance is
  /// the Kernel's record; a refusal, or an unknown outcome (the link was lost
  /// before the acceptance, OD-214), is the loss's typed fact as a Stop that
  /// did not reach the Kernel (W2-1). No lock held but the leaf lock here.
  void SettleUrgentCarrierStop(const ManagerUrgentLink::Settlement &settled) noexcept {
    try {
      decltype(carrier_stops_awaiting_)::node_type pending;
      {
        const std::lock_guard lock(carrier_stops_mutex_);
        pending = carrier_stops_awaiting_.extract(settled.token);
      }
      if (pending.empty()) return;
      CarrierStopReply exchange{CarrierStopReply::Kind::kStop, std::move(pending.mapped()), FileDescriptor{}, {}};
      SettleCarrierExchange(exchange, settled.reply != nullptr
                                          ? CarrierExchangeFailure(exchange.kind, *settled.reply)
                                          : std::optional<core::ErrorDTO>(*settled.unknown));
    } catch (const std::exception &error) {
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("carried-object loss could not be settled: ", error.what()));
    }
  }

  /// The failure an answered exchange carries, else nullopt.
  [[nodiscard]] static std::optional<core::ErrorDTO>
  CarrierExchangeFailure(const CarrierStopReply::Kind kind, const link::ExecutionReply &reply) {
    if (!reply.ok()) {
      const auto *refusal = reply.refusal();
      if (refusal != nullptr && refusal->error() != nullptr)
        return detail::Unpacked(*refusal->error());
      return core::MakeError(kind == CarrierStopReply::Kind::kStop
                                 ? core::error_codes::kCarrierStopUnavailable
                                 : core::error_codes::kCarriedObjectLostSignalUnavailable);
    }
    if (kind == CarrierStopReply::Kind::kSignal) {
      // Recorded; a composition that does not hold the signal yet reports it.
      const auto *value = reply.reply_type() == link::Reply::set_carried_object_lost
                              ? reply.reply_as_set_carried_object_lost()
                              : nullptr;
      if (value != nullptr && value->publication_error() != nullptr)
        return detail::Unpacked(*value->publication_error());
    }
    return std::nullopt;
  }

  /// Scene lane: reads each outstanding exchange's reply without waiting
  /// (`polled`: one POLLIN result per outstanding exchange, in order); a
  /// complete reply or a closed connection ends it and settles its loss.
  void SettleCarrierStops(const pollfd *const polled) noexcept {
    std::size_t kept = 0U;
    for (std::size_t index = 0U; index < carrier_stops_outstanding_.size(); ++index) {
      auto &exchange = carrier_stops_outstanding_[index];
      bool ended = false;
      std::optional<core::ErrorDTO> failure;
      if ((polled[index].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
        // Only the gripper signals are here: the carrier Stops travel on the
        // urgent-control link (SettleUrgentCarrierStop).
        const auto unavailable = core::error_codes::kCarriedObjectLostSignalUnavailable;
        try {
          const auto read = detail::ReadLocalReply(exchange.connection.get(),
                                           kMaximumKernelStopResponseBytes, exchange.response);
          if (read != detail::LocalReplyRead::kNotYet) {
            ended = true;
            Require(read != detail::LocalReplyRead::kClosed,
          "carrier_stop.reply", core::ProblemKind::missing);
            Require(read == detail::LocalReplyRead::kReply,
          "carrier_stop.reply", core::ProblemKind::too_large);
            failure = CarrierExchangeFailure(
                exchange.kind, VerifiedExecutionReply(exchange.response,
                                                      "Kernel carried-object-lost signal"));
          }
        } catch (const std::exception &error) {
          ended = true;
          failure = BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
              error, unavailable);
        }
      }
      if (ended) {
        SettleCarrierExchange(exchange, failure);
        continue;
      }
      if (kept != index) carrier_stops_outstanding_[kept] = std::move(exchange);
      ++kept;
    }
    carrier_stops_outstanding_.erase(
        carrier_stops_outstanding_.begin() + static_cast<std::ptrdiff_t>(kept),
        carrier_stops_outstanding_.end());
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

  /// OD-541 (2): the planned Halt's settlement on the urgent-control link
  /// (its reply reader, or the stop sequence's own send): its accepted Stop
  /// event, the host's refusal, or unknown (the link was lost first,
  /// OD-214); then the stop sequence wakes. Memory only under the leaf lock.
  void SettlePlannedHalt(const ManagerUrgentLink::Settlement &settled) noexcept {
    try {
      PlannedHaltSettlement settlement;
      if (settled.reply == nullptr) {
        settlement.outcome = "unavailable";
        settlement.cause = *settled.unknown;
      } else if (const auto *accepted =
                     settled.reply->ok() && settled.reply->reply_type() == link::Reply::halt
                         ? settled.reply->reply_as_halt()->accepted()
                         : nullptr) {
        settlement.event_id = accepted->event_id();
      } else {
        settlement.outcome = "refused";
        settlement.cause =
            ExecutionRefusalOf(*settled.reply, core::error_codes::kManagerPlannedStopOverrun);
      }
      const std::lock_guard lock(planned_halt_mutex_);
      planned_halt_ = std::move(settlement);
    } catch (...) {
      // Allocation only: the stop sequence's wait still ends below, unsettled.
    }
    const std::uint64_t one = 1U;
    const auto written = ::write(planned_halt_settled_fd_.get(), &one, sizeof(one));
    static_cast<void>(written);
  }

  /// Planned application stop (OD-121 (7), (19); stop state model S17): one
  /// Halt on the Manager's urgent-control link (OD-541 (2): its Halt sender;
  /// RequestCarrierStop uses the same link), its acceptance waited for, then
  /// one held `read_stop` on the host's component socket with
  /// `known_state: pending` (OD-499 (48), OD-214): the host answers when the
  /// Stop's state differs, on the Kernel's change; a `pending` answer reads
  /// again. No time limit (OD-187 (1), OD-306 (a)): the wait ends when the
  /// Stop is complete, when the host refuses, the link is lost or the host
  /// cannot be reached or closes the connection (the exchange fails), or when
  /// a second stop request forces the stop. The abandon signal is already
  /// written here, so each wait ends on the forced-stop signal instead.
  /// Returns true only when the Stop completed.
  [[nodiscard]] bool RequestPlannedStopAndWait() noexcept {
    // Before host launch the adapter still holds the peer fd. No host can
    // accept a Halt and the socket cannot signal peer loss.
    if (!execution_host_adapter_.HasHostChild()) return true;
    core::LogLine(core::LogSeverity::kInfo, "application stop: waiting at halt: the Stop to "
                      "complete");
    const auto attribution = InternalAttribution();
    std::string_view outcome = "not_settled";
    std::optional<core::ErrorDTO> cause;
    const LocalExchangeEnd forced_end{stop_forced_fd_.get(), nullptr, nullptr};
    try {
      const auto request_key = core::RequestKeyText(MintRequestKey());
      link::RequestContextIn context;
      context.request_key = request_key;
      context.source_label = "manager.planned_application_stop";
      link::FullStopIntentIn intent;
      intent.request_context = &context;
      link::HaltCommandIn halt;
      halt.attribution = &attribution;
      halt.request = &intent;
      Require(urgent_link_ != nullptr, "planned_halt.urgent_link", core::ProblemKind::missing);
      urgent_link_->SubmitHalt(0U, EncodeExecutionCommand(link::Command::halt, &halt));
      // The acceptance (memory-only at the host) or the link's loss settles
      // it; only a second stop request ends the wait otherwise.
      std::optional<PlannedHaltSettlement> settled;
      while (!settled.has_value()) {
        std::array<pollfd, 2U> ready{{{planned_halt_settled_fd_.get(), POLLIN, 0},
                                      {stop_forced_fd_.get(), POLLIN, 0}}};
        if (::poll(ready.data(), ready.size(), -1) < 0) {
          if (errno == EINTR) continue;
          FailErrno("manager.planned_halt.poll");
        }
        if ((ready[1].revents & POLLIN) != 0) throw LocalExchangeStopped("Kernel Stop control");
        std::uint64_t count = 0U;
        [[maybe_unused]] const auto io_result =
            ::read(planned_halt_settled_fd_.get(), &count, sizeof(count));
        const std::lock_guard lock(planned_halt_mutex_);
        settled = std::exchange(planned_halt_, std::nullopt);
      }
      const auto accepted = settled->event_id;
      if (!accepted.has_value()) {
        outcome = settled->outcome;
        cause = std::move(settled->cause);
      }
      while (accepted.has_value()) {
        link::ReadStopCommandIn read_stop;
        read_stop.attribution = &attribution;
        read_stop.event_id = *accepted;
        read_stop.known_state = link::StopStatusState::pending;
        std::string read_reply;
        const auto &read = ExchangeExecutionCommand(
            kExecutionComponentSocket, "Kernel Stop status", link::Command::read_stop,
            &read_stop, read_reply, forced_end);
        if (!read.ok() || read.reply_type() != link::Reply::read_stop) {
          // The host answered the read with an error: the Stop's state
          // cannot be followed.
          outcome = "refused";
          cause = ExecutionRefusalOf(read, core::error_codes::kManagerPlannedStopOverrun);
          break;
        }
        if (read.reply_as_read_stop()->stop_status()->state() ==
            link::StopStatusState::complete) {
          outcome = {};
          break;
        }
      }
    } catch (const LocalExchangeStopped &) {
      LogStopForced("halt");
      RecordFailure(core::MakeError(core::error_codes::kManagerPlannedStopOverrun),
                    "application_stop_incomplete");
      return false;
    } catch (const std::exception &error) {
      // The host cannot be reached or closed the connection: typed cause.
      outcome = "unavailable";
      try {
        cause = BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
            error, core::error_codes::kManagerPlannedStopOverrun);
      } catch (...) {
        // Allocation only: the line below still names the outcome.
      }
    }
    if (!outcome.empty()) {
      try {
        auto failure = core::MakeError(core::error_codes::kManagerPlannedStopOverrun);
        if (cause.has_value() && cause->code == failure.code)
          failure = *cause;
        else if (cause.has_value())
          core::SetCause(failure, *cause);
        RecordFailure(std::move(failure), "application_stop_incomplete");
      } catch (...) {
        // Allocation only: the line below still says it.
      }
      try {
        core::LogLine(core::LogSeverity::kError,
                      core::LogText("application stop: halt not confirmed: outcome=", outcome,
                                    cause.has_value() ? " cause=" : "",
                                    cause.has_value() ? cause->code : std::string(),
                                    cause.has_value() ? ": " : "",
                                    cause.has_value() ? core::ErrorJson(*cause)
                                                      : std::string()),
                      core::error_codes::kManagerPlannedStopOverrun);
      } catch (...) {
        core::LogLine(core::LogSeverity::kError, "application stop: halt not confirmed",
                      core::error_codes::kManagerPlannedStopOverrun);
      }
      return false;
    }
    core::LogLine(core::LogSeverity::kInfo, "application stop: halt complete");
    return true;
  }

  /// The typed refusal of a host reply (its code, message and producer's
  /// text), else `fallback` with no message.
  [[nodiscard]] static core::ErrorDTO ExecutionRefusalOf(const link::ExecutionReply &reply,
                                                         const std::string_view fallback) {
    const auto *refusal = reply.refusal();
    if (refusal == nullptr || refusal->error() == nullptr)
      return core::MakeError(fallback);
    return detail::Unpacked(*refusal->error());
  }

  // Publishes the level `false` of one gripper's `carried_object_lost.<target>`
  // system signal into the execution host's signal ingress, on the host's
  // ordinary command socket (OD-537), as the level `true` (sent without
  // waiting, SendCarriedObjectLostSignal). The host records the
  // level even while no composition holds the signal. No time limit
  // (OD-306 (a)): ends on the reply, the host closing or refusing the
  // connection, or the application stop (`application_stopping`).
  std::optional<core::ErrorDTO> ClearCarriedObjectLostLevel(
      const core::ControllableComponentId &component,
      const core::CommandTargetId &target) {
    try {
      link::CarriedObjectLostRequestIn request;
      request.controllable_component_id = component.value();
      request.command_target_id = target.value();
      request.level = false;
      const auto attribution = InternalAttribution();
      link::SetCarriedObjectLostCommandIn command;
      command.attribution = &attribution;
      command.request = &request;
      std::string reply;
      const auto &response = ExchangeExecutionCommand(
          kExecutionCommandSocket, "Kernel carried-object-lost signal",
          link::Command::set_carried_object_lost, &command, reply,
          {execution_host_adapter_.AbandonSignalFd()});
      if (!response.ok()) {
        const auto *refusal = response.refusal();
        if (refusal != nullptr && refusal->error() != nullptr)
          return detail::Unpacked(*refusal->error());
        return core::MakeError(
            core::error_codes::kCarriedObjectLostSignalUnavailable);
      }
      // Recorded; a composition that does not hold the signal yet reports it.
      const auto *value = response.reply_type() == link::Reply::set_carried_object_lost
                              ? response.reply_as_set_carried_object_lost()
                              : nullptr;
      if (value != nullptr && value->publication_error() != nullptr)
        return detail::Unpacked(*value->publication_error());
      return std::nullopt;
    } catch (const LocalExchangeStopped &) {
      return core::MakeError(component_manager::kApplicationStoppingCode);
    } catch (const std::exception &error) {
      return BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
          error, core::error_codes::kCarriedObjectLostSignalUnavailable);
    }
  }

  // `false` for one gripper: its next attach, a Program detach, or Reset.
  // Best effort; a refusal is recorded (the host keeps the last level).
  void ClearCarriedObjectLost(const core::ControllableComponentId &component,
                              const core::CommandTargetId &target) noexcept {
    try {
      if (const auto refused =
              ClearCarriedObjectLostLevel(component, target);
          refused && refused->code != "io_signal_service_unavailable") {
        RecordFailure(*refused, "carried_object_lost_not_cleared",
                      {.component_id = component.value(), .command_target_id = target.value()});
      }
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
      // A departure can precede this commit by one host publication.
      {
        std::lock_guard lock(grip_mutex_);
        if (lost_grips_.empty()) return;
        check_grips_ = true;
      }
      WakeSceneLane();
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
        if (row.provider.profile == deployment::kSystemCarriedObjectProfile &&
            row.resource_role_id.value() == deployment::kCarriedObjectLostResourceRole)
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
          SceneRuntimeFailureFromException(
              core::MakeError("scene_runtime_pose_bundle_unavailable"), error));
    }
    if (bundle == nullptr ||
        bundle->retained_bundle_id().value() !=
            runtime_identity.retained_bundle_id ||
        bundle->value().cell_graph.graph_revision.value() !=
            runtime_identity.graph_revision ||
        bundle->value().cell_graph.cell_id != admission_.cell_id()) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::MakeError("scene_runtime_pose_bundle_unavailable"));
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
      link::ErrorDetailsScenePoseT details;
      details.policy_id = std::string(policy);
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::MakeError("scene_runtime_pose_policy_unsupported",
                          std::move(details)));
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
      link::ErrorDetailsScenePoseT details;
      details.initialization_state = std::string(ToString(owner.state));
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          core::MakeError("scene_runtime_pose_owner_not_open",
                          std::move(details)));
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
    const auto loss = scene_runtime_pose_projector_.TakeLastCarriedObjectLoss();
    if (application.ok() ||
        application.error().code != core::kCarriedObjectLostReason ||
        !loss.has_value())
      return;
    // OD-525 (1): event-only facts come from SceneRuntimeCarriedObjectLoss;
    // CarriedObjectLossEvent carries the typed ErrorDTO whole.
    CarriedObjectLossEvent event{
        loss->loss_event_id, object_id, application.error(),
        loss->carried_object_attachment_id.value(),
        loss->controllable_component_id.value(),
        loss->command_target_id.value(),
        core::GraspLostResponseDTO{loss->raise_alarm, loss->stop_requested,
                                   loss->set_key, loss->detach},
        loss->signal_error};
    if (loss->signal_attempted)
      event.signal = loss->signal_error.has_value()
                         ? CarriedObjectLossSignal::kFailed
                         : CarriedObjectLossSignal::kSent;
    if (loss->stop_error.has_value()) event.stop_error = loss->stop_error;
    scene_runtime_owner_.RecordCarriedObjectLoss(std::move(event));
    TryPublishLogicalScene();
    // The scene runtime's loss rows (audit R2: no reconcile period does it).
    RequestSceneRuntimePublication();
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
    const auto failure = [](core::ErrorDTO error) {
      return core::Result<BeforePlanningLatchResult>::Err(std::move(error));
    };
    auto pose_sessions = scene_runtime_owner_.ReadPoseSessions();
    const auto &owner = pose_sessions.owner;
    if (!owner.runtime_identity.has_value() ||
        *owner.runtime_identity != runtime_identity)
      return failure(core::MakeError("scene_runtime_identity_changed"));
    if (owner.state != SceneInitializationState::kOpen) {
      link::ErrorDetailsScenePoseT details;
      details.initialization_state = std::string(ToString(owner.state));
      return failure(core::MakeError("scene_runtime_pose_owner_not_open",
                                     std::move(details)));
    }
    const auto initial_projection = scene_owner_.CurrentProjectionRevision();
    if (initial_projection != expected_projection ||
        initial_projection.retained_bundle_id.value() !=
            runtime_identity.retained_bundle_id ||
        initial_projection.graph_revision.value() !=
            runtime_identity.graph_revision) {
      return failure(
          core::MakeError("scene_runtime_pose_projection_changed"));
    }

    std::shared_ptr<const deployment::RetainedBundle> bundle;
    try {
      bundle = verified_package_.get_verified(
          core::RetainedBundleId(runtime_identity.retained_bundle_id));
    } catch (const std::exception &error) {
      return core::Result<BeforePlanningLatchResult>::Err(
          SceneRuntimeFailureFromException(
              core::MakeError("scene_runtime_pose_bundle_unavailable"), error));
    }
    if (bundle == nullptr ||
        bundle->retained_bundle_id().value() !=
            runtime_identity.retained_bundle_id ||
        bundle->value().cell_graph.graph_revision.value() !=
            runtime_identity.graph_revision ||
        bundle->value().cell_graph.cell_id != admission_.cell_id()) {
      return failure(
          core::MakeError("scene_runtime_pose_bundle_unavailable"));
    }

    std::vector<ConfiguredPoseSource> configured_sources;
    try {
      configured_sources = ConfiguredPoseSources(*bundle);
    } catch (const std::exception &error) {
      return core::Result<BeforePlanningLatchResult>::Err(
          SceneRuntimeFailureFromException(
              core::MakeError("scene_runtime_pose_bundle_unavailable"), error));
    }
    struct LatchCandidate final {
      PoseObservationReplay *replay{};
      PoseSourceObservation observation;
      std::string apply_policy;
    };
    std::vector<LatchCandidate> candidates;
    const auto &sessions = pose_sessions.sessions;
    auto &replays = pose_sessions.replays;
    const auto &provider_origins = pose_sessions.provider_origins;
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
              SceneRuntimeFailureFromException(
                  core::MakeError("scene_runtime_pose_scene_unavailable"),
                  error));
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
            session->second.runtime_identity != runtime_identity) {
          link::ErrorDetailsScenePoseT details;
          details.source_id = key.source_id;
          details.object_id = key.object_id;
          return failure(core::MakeError(
              "scene_runtime_pose_observation_missing", std::move(details)));
        }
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
                session->second.source_epoch_order) {
          link::ErrorDetailsScenePoseT details;
          details.source_id = key.source_id;
          details.object_id = key.object_id;
          return failure(core::MakeError(
              "scene_runtime_pose_observation_stale", std::move(details)));
        }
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
                  replay->second.application->status)) {
            link::ErrorDetailsScenePoseT details;
            details.source_id = key.source_id;
            details.object_id = key.object_id;
            return failure(core::MakeError(
                "scene_runtime_pose_observation_unretained",
                std::move(details)));
          }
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
          link::ErrorDetailsScenePoseT details;
          details.object_id = binding.object_id;
          details.source_id = source_id;
          return failure(core::MakeError(
              "scene_runtime_pose_observation_missing", std::move(details)));
        }
        if (!observed->fresh || observed->buffered ||
            !observed->observation.eligible ||
            observed->observation.payload_quality != PoseSourceQuality::kGood) {
          link::ErrorDetailsScenePoseT details;
          details.object_id = binding.object_id;
          details.source_id = source_id;
          return failure(core::MakeError(
              "scene_runtime_pose_observation_stale", std::move(details)));
        }
        const auto replay = replays.find(key);
        if (replay == replays.end() ||
            replay->second.runtime_identity != runtime_identity ||
            replay->second.observation != observed->observation) {
          link::ErrorDetailsScenePoseT details;
          details.object_id = binding.object_id;
          details.source_id = source_id;
          return failure(core::MakeError(
              "scene_runtime_pose_observation_unretained",
              std::move(details)));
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
      for (auto *const record : applied_records) {
        record->publication_generation = generation;
        static_cast<void>(scene_runtime_owner_.StorePoseReplayIfCurrent(*record));
      }
    };
    for (auto &candidate : candidates) {
      if (!scene_runtime_owner_.PoseReplayIsCurrent(*candidate.replay))
        return failure(
            core::MakeError("scene_runtime_observer_session_stale"));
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
        return failure(application.error());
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
        link::ErrorDetailsScenePoseT details;
        details.status =
            std::string(ToString(application.value().status));
        return failure(core::MakeError("scene_runtime_pose_latch_result_invalid",
                                       std::move(details)));
      }
      {
        auto updated = *candidate.replay;
        updated.application = application.value();
        updated.publication_generation.reset();
        if (!scene_runtime_owner_.StorePoseReplayIfCurrent(updated))
          return failure(
              core::MakeError("scene_runtime_observer_session_stale"));
        *candidate.replay = std::move(updated);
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
          core::MakeError("scene_runtime_pose_projection_changed"));
    }
    {
      const auto current = scene_runtime_owner_.Snapshot();
      if (!current.runtime_identity ||
          *current.runtime_identity != runtime_identity)
        return failure(
            core::MakeError("scene_runtime_observer_session_stale"));
    }
    return core::Result<BeforePlanningLatchResult>::Ok(std::move(result));
  }

  /// One command, from `decode` (the one-shot socket's JSON, an L2 typed
  /// frame), answered through `reply`, on the lane that serves it.
  template <class Decode>
  bool HandleDecodedCommand(Decode &&decode, CommandReply &reply) {
    try {
      // A command that does not decode is one request-validation refusal.
      const auto command = [&] {
        try {
          return decode();
        } catch (const core::TypedError &) {
          throw;
        } catch (const std::exception &error) {
          throw core::TypedError(
              BoundaryErrorOf<link::ErrorDetailsInvalidRequestT>(
                  error, core::kErrorRequestInvalidCode));
        }
      }();
      reply.NameCommand(command.kind == CommandKind::kRunStartRead
                            ? std::string_view(command.run_start_read)
                            : CommandName(command.kind));
      switch (command.kind) {
      case CommandKind::kDeploymentCandidatePreview: {
        Require(command.deployment_revision.has_value() &&
                    command.candidate_retained_bundle_id.has_value() &&
                    command.candidate_graph_revision.has_value() &&
                    command.prepared_activation_id.has_value() &&
                    command.expected_current_retained_bundle_id.has_value() &&
                    command.expected_current_graph_revision.has_value() &&
                    command.expected_admission_generation.has_value(),
          "command.candidate_preview", core::ProblemKind::incomplete);
        try {
          const auto active = plan_source_.ReadCurrentPlan();
          const auto &current_pointer = active.active_publication.request;
          if (current_pointer.candidate_retained_bundle_id !=
                  *command.expected_current_retained_bundle_id ||
              current_pointer.candidate_graph_revision !=
                  *command.expected_current_graph_revision) {
            reply.Refuse(
                core::MakeError("deployment_candidate_current_changed"));
            return false;
          }
          const auto current_bundle =
              UnderBoundaryCode("deployment_candidate_rejected", [&] {
                return verified_package_.get_verified(
                    current_pointer.candidate_retained_bundle_id);
              });
          const auto candidate_bundle =
              UnderBoundaryCode("deployment_candidate_rejected", [&] {
                return verified_package_.get_verified(
                    *command.candidate_retained_bundle_id);
              });
          Require(current_bundle != nullptr && candidate_bundle != nullptr &&
                  current_bundle->retained_bundle_id() ==
                      current_pointer.candidate_retained_bundle_id &&
                  current_bundle->value().cell_graph.graph_revision ==
                      current_pointer.candidate_graph_revision &&
                  candidate_bundle->retained_bundle_id() ==
                      *command.candidate_retained_bundle_id &&
                  candidate_bundle->value().cell_graph.graph_revision ==
                      *command.candidate_graph_revision,
          "command.candidate_preview", core::ProblemKind::mismatch);
          if (candidate_bundle->value().cell_graph.cell_id !=
              current_bundle->value().cell_graph.cell_id) {
            reply.Refuse(
                core::MakeError("deployment_candidate_cell_mismatch"));
            return false;
          }
          const auto host_continuity =
              component_manager::VerifyExecutionHostContinuity(
                  *current_bundle, *candidate_bundle, verified_package_);
          if (!host_continuity.ok()) {
            const auto &error = host_continuity.error();
            reply.Refuse(error);
            return false;
          }
          auto collision_rules = verified_package_.CellCollisionRuleChanges(
              *current_bundle, *candidate_bundle);
          if (!collision_rules.ok()) {
            const auto &error = collision_rules.error();
            reply.Refuse(error);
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
          // OD-507 (P1): a full table replaces its oldest receipt; a newer
          // preview of the same candidate replaces that candidate's.
          deployment_candidate_receipts_.Retain(receipt);
          reply.Send(DeploymentCandidatePreviewResponse(
                  receipt, current_bundle->value().cell_graph,
                  candidate_bundle->value().cell_graph, std::move(impact)));
          TrimPreparedActivations();
        } catch (const std::exception &error) {
          reply.Refuse(BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
              error, "deployment_candidate_rejected"));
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
          "command.apply", core::ProblemKind::incomplete);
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
                reply, command, "deployment_candidate_receipt_mismatch"));
            return false;
          }
          if (!existing.has_value() && !kernel_apply_available_) {
            reply.Send(ApplyUnavailableResponse(reply, command));
            return false;
          }
          if (!existing.has_value() &&
              !PreparedActivationIsStoredExactly(config_.activation_root,
                                                 *command.prepared_activation)) {
            reply.Send(ApplyKnownNoEffectErrorResponse(
                reply, command, "prepared_activation_unverified"));
            return false;
          }
          if (!existing.has_value()) {
            if (!deployment_candidate_receipts_.Contains(candidate_receipt)) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                  reply, command, "deployment_candidate_receipt_unknown"));
              return false;
            }
            {
              // OD-526 (2): the pose sources and bindings are the owner's
              // capacity; a Deployment above the process ceilings is refused
              // here, before any effect.
              const auto candidate = verified_package_.get_verified(
                  candidate_receipt.candidate_retained_bundle_id);
              Require(candidate != nullptr,
                      "command.apply.candidate", core::ProblemKind::missing);
              if (!PoseConfigurationWithinCeilings(*candidate)) {
                reply.Send(ApplyKnownNoEffectErrorResponse(
                    reply, command, "deployment_pose_sources_over_ceiling"));
                return false;
              }
              // OD-541 (4), C16: the cell's attached objects fit the carrier-
              // loss senders the measured urgent-socket capacity takes.
              if (urgent_link_ != nullptr &&
                  !urgent_link_->AttachedObjectLimitsFit(
                      candidate->value().attached_object_limits)) {
                reply.Send(ApplyKnownNoEffectErrorResponse(
                    reply, command, "deployment_attached_objects_over_ceiling"));
                return false;
              }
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
                reply,                   command, "deployment_candidate_receipt_stale"));
              return false;
            }
            // OD-497 (21) M7: the previewed impact stands. The receipt is
            // this Manager's own (found above), its inputs are
            // content-addressed (the two retained bundles, the prepared
            // activation reverified above, this process's site facts) and
            // the current pointer is unchanged, so host continuity, the cell
            // collision rules and the impact are those the preview computed
            // and passed. A destructive impact must be explicitly accepted
            // by its exact digest, for every caller, before effects.
            if (candidate_receipt.destructive_impact &&
                command.accepted_impact_digest != candidate_receipt.impact_digest) {
              reply.Send(ApplyKnownNoEffectErrorResponse(
                reply,                   command, "confirmation_required"));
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
                  command.apply_kind,
                  command.request_attribution,
              },
              {});
          // OD-507 (P1): an accepted Apply clears every receipt (none can be
          // applied after it); the journal answers every replay of this
          // request from now on.
          const bool accepted = !existing.has_value() && !result.request_replayed;
          if (accepted) {
            deployment_candidate_receipts_.Clear();
            last_accepted_prepared_activation_id_ =
                command.prepared_activation->prepared_activation_id;
          }
          reply.Send(ApplyResponse(command, result));
          if (accepted) TrimPreparedActivations();
          if (result.state ==
                  component_manager::ManagerNamedApplyResultState::kPending &&
              !result.settlement_pending) {
            TrySubmitFailClosedReadiness();
            RequestApplyProgress();
            return false;
          }
          // A terminal replay is a read. The ordinary reconcile pass
          // publishes current runtime/source state without extending this
          // command or repeating an Apply effect.
        } catch (const component_manager::ManagerNamedApplyBusyError &) {
          reply.Send(ApplyErrorResponseFromJournalEvidence(
              reply, command, core::MakeError("apply_busy")));
        } catch (const std::exception &error) {
          reply.Send(ApplyErrorResponseFromJournalEvidence(
              reply, command,
              BoundaryErrorOf<link::ErrorDetailsValidationProblemT>(
                  error, "apply_rejected")));
        }
        return false;
      }
      case CommandKind::kApplyReleaseForNew: {
        // New: release whatever failed Apply still holds the cell.
        Require(command.request_key.has_value() && command.source_label.has_value(),
          "command.apply_release", core::ProblemKind::missing);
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
          "command.apply_status", core::ProblemKind::missing);
        const auto status = [&] {
          try {
            return stores_.apply_journal().ReadStatus(
                *command.apply_id, *command.apply_generation);
          } catch (const std::exception &error) {
            if (command.kind != CommandKind::kApplyAcknowledge) throw;
            auto cause =
                BoundaryErrorOf<link::ErrorDetailsComponentActionT>(
                    error, "manager_command_rejected");
            core::SetEffectNone(cause);
            throw core::TypedError(std::move(cause));
          }
        }();
        if (!status.has_value()) {
          auto error = core::MakeError("apply_status_not_found");
          if (command.kind == CommandKind::kApplyAcknowledge)
            core::SetEffectNone(error);
          reply.Refuse(error);
          return false;
        }
        if (command.kind == CommandKind::kApplyAcknowledge) {
          Require(command.request_key.has_value() && command.source_label.has_value(),
          "command.apply_acknowledgement", core::ProblemKind::missing);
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
          "command.scene_transaction", core::ProblemKind::missing);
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
          // A commit that left the admission claims unreconciled: the
          // reconcile pass reconciles them (audit R2: on this event).
          if (!scene_admission_reconciled_.load(std::memory_order_acquire)) RequestReconcile();
        } catch (const std::exception &error) {
          if (!scene_admission_reconciled_.load(std::memory_order_acquire)) RequestReconcile();
          // The refusal its reply carries (this command's catch below).
          auto cause =
              BoundaryErrorOf<link::ErrorDetailsComponentActionT>(
                  error, "manager_command_rejected");
          PublishSceneChange(transaction, elapsed_ms(), "refused",
                             &cause, std::nullopt);
          throw;
        }
        const auto &result = *committed;
        if (result.success) {
          ClearCarriedObjectLostAfterCommit(transaction, detached);
          // The durable scene result remains authoritative if this
          // publication fails (memory only: a defect, logged); the next
          // commit or Apply publishes the scene again (the reconcile pass
          // no longer rebuilds it, OD-497 (20) M5), and exact request replay
          // returns the same owner result without a second native scene
          // effect.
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
        // R8: F17 with this commit (or a later revision) precedes an engine
        // commit's result (the scene lane, F17's one producer); a one-shot
        // commit's is pushed at the scene lane's next turn
        // (TryPublishLogicalScene woke it).
        if (result.success && result.committed_projection_revision.has_value() &&
            reply.engine_request_id().has_value())
          PushSceneRevisionFact();
        // OD-547 (1): the commit's error kept before it leaves.
        auto kept = result;
        if (kept.error.has_value()) kept.error = reply.Keep(*kept.error);
        reply.SendSceneCommit(SceneCommitResponse(command, kept), kept);
        return false;
      }
      case CommandKind::kSceneOwnerRead: {
        const auto [projection, snapshot] =
            detail::ReadSceneOwnerView(scene_owner_);
        Require(snapshot != nullptr &&
                    snapshot->revision == projection.scene_revision,
          "scene.read", core::ProblemKind::stale);
        reply.Send(command.scene_resource_ids.empty()
                ? SceneOwnerReadResponse(projection, *snapshot)
                : SceneOwnerReadResponse(
                      projection, detail::SelectSceneResources(
                                      *snapshot, command.scene_resource_ids)));
        return false;
      }
      case CommandKind::kSceneCandidatePreview: {
        Require(command.scene_candidate_preview.has_value(),
          "command.scene_candidate_preview", core::ProblemKind::missing);
        reply.Send(SceneCandidatePreviewResponse(reply,
                            scene_owner_.PreviewResolvedSceneCandidate(
                                *command.scene_candidate_preview)));
        return false;
      }
      case CommandKind::kScenePoseQuery: {
        Require(command.expected_scene_projection.has_value() &&
                    !command.scene_resource_ids.empty(),
          "command.scene_pose_query", core::ProblemKind::incomplete);
        // Resolve against the current projection. A newer revision of the
        // same Scene is the latest truth; only a lineage change refuses.
        const auto current = scene_owner_.CurrentProjectionRevision();
        if (!core::ProjectionIsSameOrForwardInLineage(
                current, *command.expected_scene_projection)) {
          reply.Refuse(core::MakeError("scene_projection_changed"));
          return false;
        }
        std::vector<std::pair<core::SceneResourceId, core::Pose3DTO>> poses;
        poses.reserve(command.scene_resource_ids.size());
        for (const auto &scene_resource_id : command.scene_resource_ids) {
          const auto pose = scene_owner_.GetObjectPose(scene_resource_id);
          if (!pose.ok()) {
            const auto &error = pose.error();
            if (error.code.empty())
              reply.Refuse(core::MakeError("scene_pose_unavailable"));
            else
              reply.Refuse(error);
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
          reply.Refuse(core::MakeError("scene_runtime_owner_unavailable"));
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
          "command.scene_runtime_observer_open", core::ProblemKind::incomplete);
        const auto opened = scene_runtime_owner_.OpenPoseObserver(
            {*command.expected_scene_runtime_identity, *command.pose_source_id,
             *command.pose_source_epoch, command.pose_observer_bindings});
        if (opened.refusal.has_value()) {
          switch (*opened.refusal) {
          case PoseObserverOpenRefusal::kIdentityChanged:
            reply.Refuse(core::MakeError("scene_runtime_identity_changed"));
            break;
          case PoseObserverOpenRefusal::kNotConfigured: {
            link::ErrorDetailsScenePoseT details;
            details.source_id = opened.unconfigured.source_id;
            details.object_id = opened.unconfigured.object_id;
            reply.Refuse(core::MakeError("scene_runtime_pose_source_not_configured",
                                         std::move(details)));
            break;
          }
          case PoseObserverOpenRefusal::kRequestConflict:
            reply.Refuse(
                core::MakeError("scene_runtime_observer_request_conflict"));
            break;
          case PoseObserverOpenRefusal::kEpochExhausted:
            reply.Refuse(
                core::MakeError("scene_runtime_observer_epoch_exhausted"));
            break;
          case PoseObserverOpenRefusal::kWriterConflict:
            reply.Refuse(
                core::MakeError("scene_runtime_pose_writer_conflict"));
            break;
          }
          return false;
        }
        PublishViewerPoseSessions(opened.sessions);
        status_board_.NotifyIfChanged();
        reply.Send(SceneRuntimeObserverOpenResponse(
                            admission_.cell_id().value(),
                            opened.runtime_identity, *command.pose_source_id,
                            *command.pose_source_epoch, opened.source_epoch_order,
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
          "command.scene_runtime_observation", core::ProblemKind::incomplete);
        const PoseObservationKey observation_key{*command.pose_source_id,
                                                 *command.pose_object_id,
                                                 *command.pose_policy_id};
        std::shared_ptr<const deployment::RetainedBundle> policy_bundle;
        {
          std::lock_guard source_lock(manager_source_mutex_);
          policy_bundle = last_active_bundle_;
        }
        std::optional<PosePolicyBundleFacts> policy_facts;
        if (policy_bundle != nullptr)
          policy_facts = PosePolicyBundleFacts{
              policy_bundle->retained_bundle_id().value(),
              policy_bundle->value().cell_graph.graph_revision.value(),
              std::string(EffectivePosePolicy(*policy_bundle, observation_key))};
        const auto admitted = scene_runtime_owner_.ObserveSessionPose(
            {*command.expected_scene_runtime_identity, observation_key,
             *command.pose_source_epoch, *command.pose_source_sequence,
             *command.pose_lifetime_ns, *command.pose_payload_quality,
             *command.pose_eligible, *command.pose_payload, HostMonotonicNs(),
             std::move(policy_facts)});
        if (admitted.refusal.has_value()) {
          switch (*admitted.refusal) {
          case PoseSessionObservationRefusal::kIdentityChanged:
            reply.Refuse(core::MakeError("scene_runtime_identity_changed"));
            return false;
          case PoseSessionObservationRefusal::kSessionStale:
            reply.Refuse(
                core::MakeError("scene_runtime_observer_session_stale"));
            return false;
          case PoseSessionObservationRefusal::kNotDeclared:
            reply.Refuse(
                core::MakeError("scene_runtime_observation_not_declared"));
            return false;
          case PoseSessionObservationRefusal::kRequestConflict:
            reply.Refuse(
                core::MakeError("scene_runtime_observation_request_conflict"));
            return false;
          case PoseSessionObservationRefusal::kExpiryInvalid:
            reply.Refuse(
                core::MakeError("scene_runtime_observation_expiry_invalid"));
            return false;
          case PoseSessionObservationRefusal::kPolicyBundleMismatch:
            Require(false,
          "scene_runtime.observation.policy_bundle", core::ProblemKind::missing);
          }
        }
        Require(admitted.replay.has_value(),
          "scene_runtime.observation.replay", core::ProblemKind::missing);
        auto record = *admitted.replay;
        const bool applied_now = !record.application;
        if (!record.application) {
          const auto application = ResolvePoseApplication(
              record.runtime_identity, record.observation, record.acceptance);
          if (application.ok())
            record.application = application.value();
          static_cast<void>(scene_runtime_owner_.StorePoseReplayIfCurrent(record));
          if (!application.ok()) {
            if (!record.publication_generation)
              record.publication_generation = PublishSceneRuntime(
                  static_cast<std::int64_t>(ElapsedNs()));
            static_cast<void>(
                scene_runtime_owner_.StorePoseReplayIfCurrent(record));
            reply.Refuse(application.error());
            return false;
          }
        }
        if (!scene_runtime_owner_.PoseReplayIsCurrent(record)) {
          reply.Refuse(
              core::MakeError("scene_runtime_observer_session_stale"));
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
        if (!scene_runtime_owner_.StorePoseReplayIfCurrent(record)) {
          reply.Refuse(
              core::MakeError("scene_runtime_observer_session_stale"));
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
          "command.scene_runtime_latch", core::ProblemKind::incomplete);
        const auto result = LatchBeforePlanningObservations(
            *command.expected_scene_runtime_identity,
            scene_owner_.CurrentProjectionRevision(),
            between_nodes ? "between_nodes" : "before_planning",
            command.scene_resource_ids);
        if (!result.ok()) {
          reply.Refuse(result.error());
          return false;
        }
        reply.Send(SceneRuntimeBeforePlanningLatchResponse(
                *command.expected_scene_runtime_identity, result.value()));
        return false;
      }
      case CommandKind::kRunStartRead:
        // A one-shot run-start read is served off the lane by the run-start
        // worker, in arrival order: run readiness and the cell latch read
        // the host, whose scene lane reads this command lane (OD-428), and
        // no read waits behind a lane command (V-M9). (The engine's reads
        // never reach here: the link thread answers them, OD-470 (bh) 113.)
        QueueRunStartRead(RunStartReadRequest{std::move(reply), command.run_start_read,
                                              command.run_start_members});
        return false;
      case CommandKind::kShutdownRuntime:
        // The request is the first stop request; a later signal forces. The
        // stop sequence runs on the main thread, which answers the client
        // once it ended (OD-298 (a)).
        HandOverShutdown(reply.TakeClient());
        return true;
      }
    } catch (const std::exception &error) {
      reply.Refuse(BoundaryErrorOf<link::ErrorDetailsComponentActionT>(
          error, "manager_command_rejected"));
    } catch (...) {
      auto refusal = core::MakeError("manager_command_rejected");
      refusal.producer = std::string(kManagerProducer);
      reply.Refuse(refusal);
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
  // OD-547 (1): the references of the errors the Manager sends, its writer
  // epoch the application start id (nonzero), its sequence from 1.
  core::ErrorReferenceSource error_references_{application_start_id_.value};
  // The Manager's refusals that repeat: one whole record, then a count.
  detail::RefusalEpisodes refusal_episodes_{"manager:" + application_start_text_};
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
  // Guards retained runtime/source facts shared with the Apply progression
  // lane. Memory only; never spans child transport IO and never takes
  // another ManyForge lock (the observer sessions and replays are the
  // scene-runtime owner's, OD-497 (20) M6).
  std::mutex manager_source_mutex_;
  bool kernel_apply_available_{};
  std::atomic<bool> scene_admission_reconciled_{false};
  std::optional<std::string> scene_admission_last_warning_;
  // The last line of a repeating failure, printed once per change or episode
  // (LogOnChange); each is used by one thread only: the command lane and the
  // main thread.
  std::optional<std::string> periodic_reconcile_last_warning_;
  /// Audit R2: the command lane's pending events (RequestReconcile,
  /// RequestSceneRuntimePublication). The first pass runs at the lane's
  /// start.
  std::atomic<bool> reconcile_requested_{true};
  std::atomic<bool> scene_runtime_publication_requested_{false};
  std::optional<std::string> outstanding_exchange_last_warning_;
  std::optional<component_manager::ManagerActiveRuntimeConvergenceResult>
      last_runtime_;
  // Guarded by manager_source_mutex_: rises with each `last_runtime_`, and
  // the journal revision of the inventory the published Manager value was
  // built from (OD-497 (20) M6: the inventory is read outside the lock; a
  // value from an older read than the published one is dropped).
  std::uint64_t last_runtime_generation_{};
  std::uint64_t manager_inventory_revision_{};
  // The last Manager section value as built (without the outstanding
  // exchanges), and the outstanding exchanges the main thread last read.
  std::shared_ptr<const CanonicalValue> last_manager_payload_;
  /// OD-529: the Manager's own fault, raised once (`fault` member).
  std::optional<CanonicalValue> manager_fault_;
  /// The Program engine is silent (PublishEngineSilence), until a Reset.
  std::optional<CanonicalValue> engine_silent_fault_;
  CanonicalValue::Array outstanding_exchanges_;
  std::shared_ptr<const deployment::RetainedBundle> last_active_bundle_;
  /// OD-641: `last_active_bundle_`'s alarm resource inventory
  /// (BuildAlarmResourceInventory), set with it; guarded by
  /// manager_source_mutex_.
  std::shared_ptr<const CanonicalValue> active_alarm_resources_;
  component_manager::ManagerNamedApplyCoordinator named_apply_;
  // Guarded by manager_source_mutex_: rises with each change of
  // `last_active_bundle_`, the order of the pose-source configuration handed
  // to the scene-runtime owner.
  std::uint64_t active_bundle_order_{};
  SceneRuntimeStateOwner scene_runtime_owner_;
  // OD-216: the five status sections in memory, served on the status
  // stream's own socket and threads; no file is written.
  core::ExecutionEventChangeSignal status_signal_;
  ManagerStatusBoard status_board_;
  ManagerStatusStream status_stream_;
  // The engine's link L2: one link per Manager lifetime, served on its own
  // thread (StartEngineLinkThread, OD-470 (bh) 113). The held handler wakes
  // the scene lane, which pushes the scene revision (F17).
  engine_link::EngineLinkReceiver engine_link_{
      engine_link::kManagerReceiver, application_start_text_,
      [this](engine_link::ReceivedRequest request) {
        RouteEngineRequest(std::move(request));
      },
      [this] { WakeSceneLane(); }};
  // Link thread -> scene lane: the scene-element requests in arrival
  // order (ServeSceneRequests). A leaf lock, held for the deque only. Its
  // bound is the engine's: it never holds more than the scene requests the
  // engine has outstanding on L2, each an entry of the engine's route table
  // (event_loop.cpp ReserveRoutes: the open runs' route room plus the owner
  // routes, kOwnerRoutes); nothing is added on the Manager side.
  std::mutex scene_requests_mutex_;
  std::deque<engine_link::ReceivedRequest> scene_requests_;
  std::jthread engine_link_thread_;
  // Scene lane only: F17 on the held link (PushSceneRevisionFact).
  detail::SceneRevisionFact scene_revision_fact_;
  // SX-3021 (C3, C16): the one-shot clients' slots, sized in Run before the
  // lanes start; declared before every holder of a client, so it outlives
  // their slots.
  std::optional<detail::CommandClientSlots> command_clients_;
  // The scene lane's wake (WakeSceneLane, any thread): a scene request
  // handed over, a scene change it did not make (PublishLogicalScene), the
  // link held, a carried-object-lost Stop sent. Created in Run before the
  // lanes start.
  FileDescriptor scene_lane_wake_fd_;

  struct LostGrip {
    std::string bundle, component, target;
    std::uint64_t command;
    double opening, minimum, maximum;
    bool operator==(const LostGrip &) const = default;
  };
  std::mutex grip_mutex_;
  std::vector<LostGrip> lost_grips_;
  bool check_grips_{};
  // Scene lane only. Keep at most one entry per matching current attachment.
  using ReportedGrip = std::tuple<std::string, std::string, std::uint64_t>;
  std::set<ReportedGrip> reported_grips_;

  void UpdateLostGrips(const link::ExecutionEventState &state) {
    std::vector<LostGrip> next;
    if (const auto *rows = state.lost_grips()) {
      for (const auto *row : *rows) {
        Require(row->command_id() && std::isfinite(row->opening()) &&
                    std::isfinite(row->minimum()) && std::isfinite(row->maximum()) &&
                    row->minimum() < row->maximum() &&
                    (row->opening() < row->minimum() || row->opening() > row->maximum()),
                "lost_grips", core::ProblemKind::invalid_value);
        next.push_back({row->retained_bundle_id()->str(), row->component()->str(),
                        row->target()->str(), row->command_id(), row->opening(),
                        row->minimum(), row->maximum()});
      }
    }
    {
      std::lock_guard lock(grip_mutex_);
      if (next == lost_grips_) return;
      lost_grips_.swap(next);
      check_grips_ = true;
    }
    WakeSceneLane();
  }

  void CheckLostGrips() {
    std::vector<LostGrip> current;
    {
      std::lock_guard lock(grip_mutex_);
      if (!check_grips_) return;
      check_grips_ = false;
      current = lost_grips_;
    }
    if (current.empty()) {
      reported_grips_.clear();
      return;
    }
    const auto view = detail::LiveSceneOwnerView(scene_owner_);
    if (!view) {
      std::lock_guard lock(grip_mutex_);
      check_grips_ = true;
      return;
    }
    const auto &[projection, scene] = *view;
    std::set<ReportedGrip> reported;
    for (const auto &row : current) {
      if (row.bundle != projection.retained_bundle_id.value()) continue;
      for (const auto &attachment : scene->carried_object_attachments) {
        if (attachment.controllable_component_id.value() != row.component ||
            attachment.command_target_id.value() != row.target) continue;
        const auto [key, inserted] = reported.emplace(
            row.bundle, attachment.carried_object_attachment_id.value(), row.command);
        if (!inserted || reported_grips_.contains(*key)) continue;
        auto result = scene_runtime_pose_projector_.GripperOpeningLost(
            attachment, projection, row.command, row.opening, row.minimum, row.maximum);
        RecordCarriedObjectLoss(result, attachment.scene_resource_id.value());
      }
    }
    reported_grips_.swap(reported);
  }
  // The command lane's wake (WakeCommandLane): a one-shot request handed
  // over, a run-start answer handed back.
  FileDescriptor command_lane_wake_fd_;
  // Scene lane -> command lane: the one-shot requests it read that are not
  // its own, in arrival order. A leaf lock, held for the deque only. Bounded
  // by the command clients' slots (one request each), as the lane's waiting
  // set is.
  std::mutex one_shot_requests_mutex_;
  std::deque<OneShotRequest> one_shot_requests_;
  // Any lane -> scene lane: the carried-object-lost signals sent, their
  // reply outstanding (a leaf lock, held for the vector only); the scene
  // lane's own set it polls. One per loss, each loss fires once per
  // attachment.
  std::mutex carrier_stops_mutex_;
  std::vector<CarrierStopReply> carrier_stops_sent_;
  std::vector<CarrierStopReply> carrier_stops_outstanding_;
  // OD-541 (2), under carrier_stops_mutex_: the carrier Stops sent on the
  // urgent-control link, by token, until their acceptance or unknown
  // settlement (ManagerUrgentLink's reply reader).
  std::map<std::uint64_t, SceneRuntimeCarriedObjectLoss> carrier_stops_awaiting_;
  std::atomic<std::uint64_t> last_carrier_stop_token_{0U};
  // OD-541 (2): the planned Halt's settlement on the urgent-control link,
  // under its leaf lock; `planned_halt_settled_fd_` wakes the stop sequence.
  struct PlannedHaltSettlement final {
    std::optional<std::uint64_t> event_id;
    std::optional<core::ErrorDTO> cause;
    std::string_view outcome;
  };
  std::mutex planned_halt_mutex_;
  std::optional<PlannedHaltSettlement> planned_halt_;
  FileDescriptor planned_halt_settled_fd_{::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)};
  // Scene lane only (S1.10): its one-shot replies whose continuation
  // packets wait for their client.
  std::vector<PendingReply> scene_pending_replies_;

  /// The scene element on L2 (contract §2, §3.1, §5.6), on the scene lane:
  /// each request is the Manager command of the same name, its `members`
  /// the command's members, served by HandleDecodedCommand in arrival order, one at
  /// a time, as the one-shot socket's commands are. The element serves the
  /// scene commit (every scene node, attach with the holder frame the engine
  /// resolved, O14) and the scene reads; anything else is refused as the
  /// Manager refuses a command it does not decode.
  // ---- S1.10b: History (OD-416 D4) ----

  /// The writer of the errors the Manager sends (OD-547 (1)): History's
  /// writer, null without History.
  [[nodiscard]] detail::ManagerErrorWriter ErrorWriter() noexcept {
    return {error_references_, historian_.get(), &refusal_episodes_};
  }

  /// A Manager change record that could not be made or queued: counted and
  /// reported through the historian's loss path (as a queue overflow is).
  void ReportApplyRecordLost(const std::exception *error) noexcept {
    if (historian_ == nullptr) return;
    historian_->ReportDeliveryFailure(
        error != nullptr
            ? core::CauseOf(*error, "historian_projection_failure", kManagerProducer)
            : core::MakeError("historian_projection_failure"));
  }

  /// The Apply's own History record (G slice 2), on the Apply progress lane:
  /// its terminal, posted once by the journal's terminal observer after the
  /// terminal committed, and, for an Apply that took effect or may have, the
  /// documents it applied, read through the deployment stores' readers and
  /// kept once by digest. The record comes first: the content rows live as
  /// long as a record names them. Never waits; a failure loses the record (or
  /// its content), counted through the historian's loss path.
  void WriteApplyRecord(const component_manager::PersistedManagerApplyStatus &status) noexcept {
    if (historian_ == nullptr || !status.terminal_outcome.has_value()) return;
    try {
      const auto time = HostHistorianRecordTime();
      std::vector<AppliedDocument> documents;
      if (!config_.activation_root.empty() &&
          AppliedContentIsKept(status.terminal_outcome->terminal_outcome)) {
        try {
          if (applied_programs_ == nullptr)
            applied_programs_ = std::make_unique<deployment::FilesystemProgramRepository>(
                config_.activation_root);
          documents = ReadAppliedDocuments(verified_package_, *applied_programs_, status);
        } catch (const std::exception &error) {
          // The record is still written, naming no content; the content is
          // a counted loss.
          documents.clear();
          ReportApplyRecordLost(&error);
        }
      }
      static_cast<void>(historian_->TryEnqueue(ApplyFinishedEvent(status, documents, time)));
      for (const auto &document : documents)
        for (auto &event : AppliedContentEvents(document, time))
          static_cast<void>(historian_->TryEnqueue(std::move(event)));
    } catch (const std::exception &error) {
      ReportApplyRecordLost(&error);
    }
  }

  /// `application_started` with the site settings document it read, once the
  /// store is open (G slice 2).
  void RecordApplicationStarted() noexcept {
    try {
      const auto time = HostHistorianRecordTime();
      std::optional<AppliedDocument> settings;
      if (site_settings_document_.has_value())
        settings = AppliedDocument{"site_settings", "application/json", *site_settings_document_};
      const auto software = SoftwareDocument();
      static_cast<void>(historian_->TryEnqueue(
          ApplicationStartedEvent(application_start_text_, settings, software, time)));
      std::vector<AppliedDocument> documents{software};
      if (settings.has_value()) documents.push_back(*settings);
      for (const auto &document : documents)
        for (auto &event : AppliedContentEvents(document, time))
          static_cast<void>(historian_->TryEnqueue(std::move(event)));
    } catch (const std::exception &error) {
      // Counted as a lost record, as a queue overflow is.
      ReportApplyRecordLost(&error);
    }
  }

  /// Opens the store in --historian-directory, its writer (OD-210) and
  /// `manager-history.sock` (history_link.hpp). Without the directory there
  /// is no History.
  void StartHistory() {
    if (config_.historian_directory.empty()) return;
    // The store invokes this after commit, outside its lock. Only the
    // newest mark is held, and the status writers do all socket work.
    const auto publish = [this](const std::uint64_t last_sequence) {
      status_board_.PublishHistory(application_start_text_, last_sequence, HostMonotonicNs());
      status_board_.NotifyIfChanged();
    };
    history_store_ = std::make_shared<SqliteEventHistoryStore>(
        config_.historian_directory, application_start_text_, HistorianCaptureLimits{},
        HistorianWriterClock{}, publish);
    // Opening the store recovered the newest retained sequence. Seed the
    // snapshot before starting either writer, even if no new rows arrive.
    if (const auto last = history_store_->LastCommittedSequence(); last != 0U)
      publish(last);
    historian_ = std::make_unique<AsyncEventHistorian>(history_store_);
    history_socket_ = std::make_unique<CommandSocket>(config_.manager_run_root,
                                                      kManagerHistorySocketName);
    history_server_ = std::make_unique<HistoryServer>(
        history_socket_->get(), history_store_, *historian_, application_start_text_);
    // OD-589 (c), (f): the writer's progress (W moved, room for a held
    // operation record, a chain failure) wakes the writes connections (W
    // answers, held records) and the stop sequence's delivery step; outside
    // the writer's lock, memory and eventfd writes only. The server and the
    // historian end before either is destroyed (CloseHistory).
    if (!history_progress_fd_) FailErrno("manager.history_progress_wake");
    const auto wake = [server = history_server_.get(), fd = history_progress_fd_.get()] {
      server->WakeWriters();
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto written = ::write(fd, &one, sizeof(one));
    };
    historian_->SetProgressWake(wake);
    historian_->SetOperationRoomWake(wake);
    // An external Headless's end is its writes connection's end.
    history_server_->SetWriterEndWake([fd = history_progress_fd_.get()] {
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto written = ::write(fd, &one, sizeof(one));
    });
    history_server_->Start();
    // P4: the engine's records, read into the historian (S1.10b).
    records_reader_ = std::make_unique<detail::ProgramRecordsReader>(
        config_.manager_run_root, kRunRelayConnectLimit, application_start_text_,
        *historian_);
    records_reader_->Start();
    RecordApplicationStarted();
  }

  /// After Headless stopped and the last Apply terminal (EndApplication):
  /// the server ends its connections (a writes connection after what is
  /// readable, OD-589), the writer writes what is queued, the store closes.
  /// The writer ends before the server is destroyed (its progress wake
  /// reaches the server).
  void CloseHistory() noexcept {
    if (records_reader_ != nullptr) records_reader_->Close();
    records_reader_.reset();
    if (history_server_ != nullptr) history_server_->Close();
    if (historian_ != nullptr) {
      try {
        refusal_episodes_.Flush(*historian_, HostHistorianRecordTime(), true);
      } catch (...) {
        // Allocation only: each episode's first refusal is recorded.
      }
      historian_->Shutdown();
    }
    history_server_.reset();
    history_socket_.reset();
    historian_.reset();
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
        core::ProblemError("node_environment", core::ProblemKind::missing)
            .AsError("node_environment_projection_unavailable"));
  }

  /// The runtime root of the Manager's own `manager` section `section`
  /// (null: none published yet), as Headless's mirror carries it
  /// (OwnerRuntimeRoot): the `manager_status` and `manager_graph` reads,
  /// which read only that section. Any thread.
  [[nodiscard]] static CanonicalValue
  OwnManagerRuntimeRoot(const std::shared_ptr<const OwnManagerSection> &section) {
    std::array<std::optional<OwnedSectionValue>, 3U> sections;
    if (section != nullptr)
      sections[0] = OwnedSectionValue{section->generation, section->observed_at_ns,
                                      *section->payload};
    return OwnerRuntimeRoot(
        std::max<std::uint64_t>(section != nullptr ? section->generation : 0U, 1U),
        sections);
  }

  /// One host read on its request socket (no attribution); a transport
  /// failure keeps its code.
  [[nodiscard]] CanonicalValue HostRead(const std::string_view command) const {
    try {
      return host_reads_.Host(command, {});
    } catch (const gateway::GatewayError &error) {
      throw core::TypedError(error.error());
    }
  }

  /// The host's component model, refused with the host's code when it
  /// cannot be read (as Headless read it).
  [[nodiscard]] CanonicalValue HostComponentModel() const {
    auto reply = HostRead("read_component_model");
    const auto *ok = reply.find_object_member("ok");
    if (ok != nullptr && ok->is_bool() && ok->as_bool()) return reply;
    if (const auto *error = reply.find_object_member("error");
        error != nullptr && error->is_object())
      throw OperatorAlarmError(core::ErrorFromCanonicalValue(*error));
    throw OperatorAlarmError(core::MakeError("execution_command_response_invalid"));
  }

  /// RunReadiness (D3) from the host's component model (one component-lane read),
  /// the applied status and the cycle facts: the reader's own (the engine,
  /// G2) or the newest relayed Program cycle.
  [[nodiscard]] CanonicalValue
  RunReadinessRead(const std::optional<CanonicalValue> &run_cycle,
                   AppliedRunStartReader *const reader, const bool build) {
    const auto model = HostComponentModel();
    RunReadinessCycle cycle = RunCycleUnknown{"program_control_source_unavailable"};
    if (run_cycle.has_value()) {
      cycle = RunCycleFacts{
          run_cycle->find_object_member("state")->as_string(),
          run_cycle->find_object_member("resume_halt_allowed")->as_bool()};
    } else if (program_state_ != nullptr) {
      // The Manager's P2 state (OD-470 (w), (ay)): the cycle facts, or why
      // there are none (synchronizing before the first snapshot, source
      // unavailable once the stream is lost).
      cycle = program_state_->RunCycle();
      if (std::holds_alternative<RunCycleUnknown>(cycle) && program_link_ != nullptr)
        program_link_->RequestOpen();
    }
    CanonicalValue status(nullptr);
    if (reader != nullptr) {
      try {
        status = reader->Read("applied_status", std::nullopt,
                              own_manager_section_.load(), false, build);
      } catch (const OperatorAlarmError &) {
        // Unknown applied status: no binding reason.
      }
    }
    // Audit R5: the manual-operation fact comes with the component model
    // (component lane); nothing waits behind the host's ordinary lane.
    // The engine's own question (its cycle facts) leaves the admission to the
    // run's claim, which the Kernel decides.
    return RunReadiness(model, cycle, status, ComponentModelManualOperationResident(model),
                        run_cycle.has_value() || ComponentModelAuthoringAllowed(model));
  }

  /// One run-start read, with the calling thread's own reader: the
  /// run-start worker's run_start_reader_, or the engine link thread's
  /// link_reader_ (OD-497 (20) M10: one per reading thread, no pool; M1:
  /// they answer from the active publication's AppliedRunStart). `l2`: the
  /// value as L2 carries it. `build`: the run-start worker builds a missing
  /// object; the link thread never does (RunStartMissing: it hands the read
  /// to the worker).
  [[nodiscard]] CanonicalValue
  RunStartRead(const std::string &kind, const std::optional<CanonicalValue> &members,
               AppliedRunStartReader *const reader, const bool l2, const bool build) {
    const auto l2_value = [&](CanonicalValue value) {
      return l2 ? L2RunStartValue(kind, std::move(value),
                                  reader != nullptr
                                      ? std::string_view(reader->InstalledEnvironmentDigest())
                                      : std::string_view())
                : std::move(value);
    };
    if (kind == "cell_latch") {
      const auto model = HostComponentModel();
      const auto *latch = model.find_object_member("cell_latch");
      const auto *latched = latch != nullptr ? latch->find_object_member("latched")
                                             : nullptr;
      if (latched == nullptr || !latched->is_bool()) {
        throw OperatorAlarmError(
            core::ProblemError("component_model.cell_latch",
                               core::ProblemKind::invalid_value)
                .AsError("execution_command_response_invalid"));
      }
      return l2_value(*latch);
    }
    if (kind == "site_settings") {
      if (!site_settings_document_.has_value()) {
        throw OperatorAlarmError(
            core::ProblemError("site_settings", core::ProblemKind::missing)
                .AsError("site_settings_unavailable"));
      }
      const auto document =
          deployment::parse_strict_json_model_yaml(*site_settings_document_);
      return l2_value(document.root());
    }
    if (kind == "run_readiness") return l2_value(RunReadinessRead(members, reader, build));
    const auto section = own_manager_section_.load();
    if (kind == "manager_status")
      return l2_value(ManagerStatusProjection(OwnManagerRuntimeRoot(section)));
    if (kind == "manager_graph")
      return l2_value(ManagerGraphProjection(OwnManagerRuntimeRoot(section)));
    if (reader == nullptr) RunStartProjectionUnavailable();
    return reader->Read(kind, members, section, l2, build);
  }

  /// Run-start worker, woken after a Manager publication (OD-497 (20) M1):
  /// the active publication's AppliedRunStart is built here, off the lanes,
  /// when the publication changed, so a run start finds it ready.
  void RefreshAppliedRunStart() noexcept {
    const auto section = own_manager_section_.load();
    if (section == nullptr || run_start_reader_ == nullptr) return;
    try {
      run_start_reader_->Refresh(*section);
    } catch (const std::exception &error) {
      // A read that needs it builds it again (and answers the refusal).
      core::LogLine(core::LogSeverity::kError,
                    core::LogText("Manager run-start object build failed: ",
                                  error.what()));
    }
  }

  /// Any thread, after a Manager publication, with no lock held: wakes the
  /// run-start worker to refresh the run-start object. A leaf lock for the
  /// flag only.
  void WakeRunStartRefresh() {
    {
      const std::lock_guard lock(run_start_reads_mutex_);
      run_start_refresh_ = true;
    }
    run_start_reads_wake_.notify_one();
  }

  // The `manager` element (S1.10, G1) serves the run-start reads of
  // manager_command v5 (O21) the same way: memory reads of the Manager's own
  // state (run readiness also reads the host's component model), with the
  // engine's own cycle facts as `run_readiness`'s members (G2).
  //
  // OD-470 (bh) 113: runs on the engine link thread. The manager element is
  // answered here, in arrival order (E5), its host reads included (V-M2 stop
  // fd), so it never waits behind a command-lane command. Scene-element
  // requests go to the scene lane, the scene element's one line, in
  // arrival order (ServeSceneRequests); their refusals are made there too,
  // so they keep their place. An unknown element is refused here.
  void RouteEngineRequest(engine_link::ReceivedRequest request) {
    const auto *frame = request.l2();
    const auto *row = frame != nullptr ? L2RowOf(frame->body_type()) : nullptr;
    if (row != nullptr && row->element == "scene") {
      {
        const std::lock_guard lock(scene_requests_mutex_);
        scene_requests_.push_back(std::move(request));
      }
      WakeSceneLane();
      return;
    }
    ServeElementRequest(request);
  }

  /// Scene lane: the scene-element requests the link thread handed over,
  /// in arrival order.
  void ServeSceneRequests() {
    std::deque<engine_link::ReceivedRequest> requests;
    {
      const std::lock_guard lock(scene_requests_mutex_);
      requests.swap(scene_requests_);
    }
    for (const auto &request : requests) {
      ServeElementRequest(request);
      PushSceneRevisionFact();
    }
  }

  /// Wakes the scene lane (any thread): one eventfd write.
  void WakeSceneLane() noexcept {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result =
        ::write(scene_lane_wake_fd_.get(), &one, sizeof(one));
  }

  /// Wakes the command lane (any thread): one eventfd write.
  void WakeCommandLane() noexcept {
    const std::uint64_t one = 1U;
    [[maybe_unused]] const auto io_result =
        ::write(command_lane_wake_fd_.get(), &one, sizeof(one));
  }

  /// One element request: the scene element on the scene lane, the
  /// manager element (and a refusal of a request the catalog does not
  /// have) on the link thread. The request is decoded from its typed frame
  /// (DecodeL2Command); its element and command are its body's catalog row.
  void ServeElementRequest(const engine_link::ReceivedRequest &request) {
    const auto *frame = request.l2();
    const auto *row = frame != nullptr ? L2RowOf(frame->body_type()) : nullptr;
    if (row == nullptr) {
      const auto error = engine_link::CodeError(
          core::kErrorRequestInvalidCode, std::nullopt,
          engine_link::kManagerReceiver.producer);
      static_cast<void>(engine_link_.SendRefusal(request.request_id(), error));
      return;
    }
    const bool manager = row->element == "manager";
    CommandReply reply(engine_link_, request.request_id(), row->element,
                       std::string(row->command), ErrorWriter());
    if (!manager) {
      static_cast<void>(HandleDecodedCommand([&] { return DecodeL2Command(*frame, *row); }, reply));
      return;
    }
    // A manager-element request is a run-start read, answered here; a
    // decode refusal is HandleDecodedCommand's (the same caught refusal).
    LinkRunStartRead read{std::move(reply), {}, nullptr};
    try {
      read.command = DecodeL2Command(*frame, *row);
    } catch (const core::TypedError &) {
      read.refusal = std::current_exception();
    } catch (const std::exception &error) {
      read.refusal = std::make_exception_ptr(core::TypedError(
          BoundaryErrorOf<link::ErrorDetailsInvalidRequestT>(
              error, core::kErrorRequestInvalidCode)));
    } catch (...) {
      read.refusal = std::current_exception();
    }
    // Arrival order (E5): behind a read handed to the run-start worker, the
    // next ones go there too. Only this thread adds to link_reads_.
    {
      const std::lock_guard lock(run_start_reads_mutex_);
      if (!link_reads_.empty()) {
        link_reads_.push_back(std::move(read));
        run_start_reads_wake_.notify_one();
        return;
      }
    }
    if (AnswerLinkRead(read, false)) return;
    // Its publication's run-start object is not built yet: this thread never
    // builds (nor answers from another publication's object); the worker
    // builds it and answers.
    {
      const std::lock_guard lock(run_start_reads_mutex_);
      link_reads_.push_back(std::move(read));
    }
    run_start_reads_wake_.notify_one();
  }

  /// A manager-element read from the engine link, decoded (or its decode
  /// refusal).
  struct LinkRunStartRead {
    CommandReply reply;
    ManagerCommand command;
    std::exception_ptr refusal;
  };

  /// Answers `read` with link_reader_: on the link thread (`build` false),
  /// or on the run-start worker for a read handed to it (`build` true; the
  /// link thread reads nothing meanwhile: link_reads_ is not empty). False:
  /// not answered, its run-start object is missing.
  bool AnswerLinkRead(LinkRunStartRead &read, const bool build) {
    CanonicalValue response(nullptr);
    try {
      if (read.refusal != nullptr) std::rethrow_exception(read.refusal);
      response = RunStartReadResponse(
          read.command.run_start_read,
          RunStartRead(read.command.run_start_read, read.command.run_start_members,
                       link_reader_.get(), true, build));
    } catch (const RunStartMissing &) {
      return false;
    } catch (const std::exception &error) {
      read.reply.Refuse(BoundaryErrorOf<link::ErrorDetailsComponentActionT>(
          error, "manager_command_rejected"));
      return true;
    } catch (...) {
      auto refusal = core::MakeError("manager_command_rejected");
      refusal.producer = std::string(kManagerProducer);
      read.reply.Refuse(refusal);
      return true;
    }
    read.reply.Send(response);
    return true;
  }
  // OD-400 amendment: the sequence of the last scene change record added to
  // the status board, under scene_changes_mutex_ (a leaf lock, memory only,
  // PublishSceneChange). One record with its frame envelope always fits one
  // status frame (C16: the record's bound is derived from the LinkError's
  // canonical JSON bound).
  static_assert(SceneChangeFrameMaximumBytes(
                    detail::kSceneChangeRecordMaximumBytes,
                    std::tuple_size_v<decltype(core::FormatApplicationStartId({}))>) <=
                ManagerStatusStream::kMaximumFrameBytes);
  std::mutex scene_changes_mutex_;
  std::uint64_t scene_change_sequence_{};
  // OD-497 (20) M5: the change mark of the newest scene-runtime read
  // published (PublishSceneRuntime, any producer), read by the reconcile
  // pass (PublishSceneRuntimeIfChanged). A leaf lock, memory only.
  std::mutex scene_runtime_mark_mutex_;
  std::uint64_t scene_runtime_published_sequence_{};
  std::optional<SceneRuntimeChangeMark> scene_runtime_published_mark_;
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
  // Rises with every snapshot published (M3: the Runner lane's required set
  // is rebuilt only for a new snapshot).
  std::uint64_t manager_liveness_snapshot_generation_{};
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
  // Runner lane only (OD-497 (21) M3): the Runner's identity, from its first
  // probe answer (a new epoch comes only with a new engine, which ends the
  // application; the heartbeat answer's identity check still holds), and
  // the required set built for one snapshot and that identity.
  std::optional<ProgramRunnerLivenessIdentity> runner_liveness_identity_;
  // Runner lane only (link transport contract §8.1): the one P3 connection
  // its exchanges share; connected again after a failed exchange.
  FileDescriptor runner_liveness_connection_;
  std::optional<RunnerRequiredSet> runner_required_set_;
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
  /// G slice 2: terminal statuses the journal observer posted, for the lane
  /// to write as History records (guarded by apply_progress_lane_mutex_).
  std::vector<component_manager::PersistedManagerApplyStatus> pending_apply_records_;
  /// Apply progression lane only: the Programs of the activation root, read
  /// for the Apply records (opened at the first one).
  std::unique_ptr<deployment::FilesystemProgramRepository> applied_programs_;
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
    /// The active Deployment's perception components by id (spec 210
    /// §3.9.3): workpiece shapes by mesh index with their captured digests,
    /// and max_instances.
    std::map<std::string, core::ObservedSetComponentDTO, std::less<>>
        observed_set_components;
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
  /// The step the second stop request forced (a literal; main thread).
  std::string_view stop_forced_step_;
  // OD-497 (20) M15: written once the stop is forced (SignalStopForcedIfDue).
  FileDescriptor stop_forced_fd_{::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)};
  // Main thread only: the first application-ending event, until
  // WriteApplicationEnd writes it.
  std::optional<ApplicationEnd> application_end_;
  std::thread apply_progress_lane_;
  // OD-298 (a): the command lane, and what it hands to the main thread under
  // command_lane_mutex_ (a leaf lock, memory only). main_wake_fd_ wakes the
  // main thread for a hand-over.
  std::thread command_lane_;
  std::thread scene_lane_;
  FileDescriptor main_wake_fd_;
  std::mutex command_lane_mutex_;
  std::optional<std::string> command_lane_failure_;
  // OD-470 (bj) 127, under command_lane_mutex_: why the host event stream
  // was lost while the host lives (StartHostEventStream).
  std::optional<core::ErrorDTO> host_event_stream_lost_;
  /// OD-589 (c), under command_lane_mutex_: the host's seal (T), the
  /// stream's loss before it while the application stops, and the stream's
  /// end (its thread returned).
  std::optional<std::uint64_t> host_event_stream_sealed_;
  std::optional<core::ErrorDTO> host_event_stream_final_failure_;
  bool host_event_stream_ended_{false};
  /// OD-589 (e): the History delivery step's first failure (main thread).
  std::optional<HistoryDeliveryFailure> history_delivery_failure_;
  /// OD-589 (c): raised by History's writer on progress (W moved, a chain
  /// failure); polled by the stop sequence's delivery step.
  FileDescriptor history_progress_fd_{::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)};
  // OD-541 (5), under command_lane_mutex_: why the Manager's urgent-control
  // link was lost (its reply reader).
  std::optional<core::ErrorDTO> urgent_link_lost_;
  // OD-470 (bj) 127: the stream's own end signal (main thread).
  FileDescriptor host_event_stream_end_fd_;
  std::jthread host_event_stream_;
  std::optional<FileDescriptor> shutdown_client_;
  // The previews an Apply may name (W2-4; OD-506 (80)), command lane only.
  DeploymentCandidateReceipts deployment_candidate_receipts_;
  /// The prepared activation of the last Apply this Manager accepted (command
  /// lane): the trim keeps it while that Apply is in flight (OD-507 (P2)).
  std::optional<core::ContentDigest> last_accepted_prepared_activation_id_;
  // S1.10: the run-start reads. host_reads_ reads the host's component
  // model and control state (no attribution, one request per connection;
  // the application stop ends its wait, V-M2); run_start_reader_ is the
  // run-start worker's own, link_reader_ the engine link thread's; both
  // answer from applied_run_start_, the active publication's run-start
  // object (OD-497 (20) M1), checked against own_manager_section_, the
  // Manager's newest own value (set under manager_source_mutex_ with each
  // publication, read lock-free). program_link_ and program_state_ (the run relay's P1/P2 link and
  // its P2 state) live in Run's frame while the lanes run (set before they
  // start, cleared after they stop).
  gateway::Gateway host_reads_{gateway::GatewayConfig{
      config_.execution_run_root, std::nullopt,
      gateway::AttributionTransport::kInternal,
      gateway::GatewayConfig{}.connect_limit,
      execution_host_adapter_.AbandonSignalFd()}};
  std::atomic<std::shared_ptr<const OwnManagerSection>> own_manager_section_;
  std::atomic<std::shared_ptr<const AppliedRunStart>> applied_run_start_;
  std::unique_ptr<AppliedRunStartReader> run_start_reader_{
      RunStartProjectionConfig().has_value()
          ? std::make_unique<AppliedRunStartReader>(*RunStartProjectionConfig(),
                                                    applied_run_start_)
          : nullptr};
  std::unique_ptr<AppliedRunStartReader> link_reader_{
      RunStartProjectionConfig().has_value()
          ? std::make_unique<AppliedRunStartReader>(*RunStartProjectionConfig(),
                                                    applied_run_start_)
          : nullptr};
  // The Manager's P2 state (OD-470 (bd) 96; manager_program_state_internal.hpp):
  // the Kernel's cycle status (P3, (ay)) and run readiness's cycle facts.
  // The link opens at the engine's first liveness answer (before any run can
  // end, so no run record is missed) and again where a reader finds no state.
  detail::ManagerRunRelay *program_link_{};
  const detail::ProgramStatus *program_state_{};
  CommandSocket *command_socket_{};
  CommandSocket *engine_socket_{};
  // The one-shot run_start_read clients' reads (Headless) are served by one
  // worker, in arrival order, off the command lane: run readiness and the
  // cell latch read the host, whose scene-read lane reads the command lane
  // (OD-428), and no read waits behind a lane command (V-M9). The engine's
  // manager-element reads are answered on the engine link thread instead
  // (OD-470 (bh) 113), so a Headless readiness poll never holds them up;
  // only a read whose publication's run-start object is not built yet (and
  // the link reads after it, in arrival order) is handed to this worker,
  // which builds the object (OD-497 (20) M1; the link thread never builds)
  // and answers it before any one-shot read.
  // The lane queues the read with its reply; the answer is handed back to
  // the lane, which owns the one-shot replies (it wakes the lane through
  // command_lane_wake_fd_). A leaf lock, held for the queues only.
  // At the application stop the worker drains the queue before it returns
  // (the stop's abandon signal ends each host read with the typed
  // `application_stopping`, V-M1/V-M2), so no read stays unanswered.
  struct RunStartReadRequest {
    CommandReply reply;
    std::string kind;
    std::optional<CanonicalValue> members;
  };
  struct RunStartReadAnswer {
    CommandReply reply;
    CanonicalValue response;
  };
  std::mutex run_start_reads_mutex_;
  std::condition_variable_any run_start_reads_wake_;
  std::deque<RunStartReadRequest> run_start_reads_;
  std::vector<RunStartReadAnswer> run_start_answers_;
  // The engine link's reads whose run-start object was missing, in arrival
  // order: the link thread adds, the worker answers (with link_reader_) and
  // removes each once answered.
  std::deque<LinkRunStartRead> link_reads_;
  // A Manager publication since the worker last refreshed the run-start
  // object (WakeRunStartRefresh).
  bool run_start_refresh_{false};
  // Started in Run before the lanes; stopped after the command lane
  // (StopCommandLane, which EndApplication runs on every exit from Run).
  std::jthread run_start_worker_;

  void QueueRunStartRead(RunStartReadRequest read) {
    {
      const std::lock_guard lock(run_start_reads_mutex_);
      run_start_reads_.push_back(std::move(read));
    }
    run_start_reads_wake_.notify_one();
  }

  /// The run-start worker: the engine link's handed-over reads first, then
  /// the one-shot reads, each built for when its publication's object is
  /// missing (the only builder: one build per publication); the
  /// speculative refresh last, when no read waits.
  void RunRunStartWorker(const std::stop_token stop) {
    for (;;) {
      LinkRunStartRead *link_read = nullptr;
      std::optional<RunStartReadRequest> read;
      bool refresh = false;
      {
        std::unique_lock lock(run_start_reads_mutex_);
        if (!run_start_reads_wake_.wait(lock, stop, [this] {
              return !link_reads_.empty() || !run_start_reads_.empty() ||
                     run_start_refresh_;
            }))
          return;
        if (!link_reads_.empty()) {
          // Stays queued while answered (references survive push_back).
          link_read = &link_reads_.front();
        } else if (!run_start_reads_.empty()) {
          read.emplace(std::move(run_start_reads_.front()));
          run_start_reads_.pop_front();
        } else {
          refresh = std::exchange(run_start_refresh_, false);
        }
      }
      if (link_read != nullptr) {
        static_cast<void>(AnswerLinkRead(*link_read, true));
        const std::lock_guard lock(run_start_reads_mutex_);
        link_reads_.pop_front();
        continue;
      }
      // Not at the stop: the queued reads are drained, nothing speculative
      // is built.
      if (refresh) {
        if (!stop.stop_requested()) RefreshAppliedRunStart();
        continue;
      }
      CanonicalValue response(nullptr);
      try {
        response = RunStartReadResponse(
            read->kind,
            RunStartRead(read->kind, read->members, run_start_reader_.get(), false, true));
      } catch (const std::exception &error) {
        response = ErrorResponse(read->reply.Keep(
            BoundaryErrorOf<link::ErrorDetailsComponentActionT>(error, "manager_command_rejected")));
      } catch (...) {
        response = ErrorResponse(read->reply.Keep(core::MakeError("manager_command_rejected")));
      }
      {
        const std::lock_guard lock(run_start_reads_mutex_);
        run_start_answers_.push_back(
            RunStartReadAnswer{std::move(read->reply), std::move(response)});
      }
      const std::uint64_t one = 1U;
      [[maybe_unused]] const auto io_result = ::write(command_lane_wake_fd_.get(), &one, sizeof(one));
    }
  }

  /// Command lane: the one-shot answers the worker handed back, in arrival
  /// order.
  void SendRunStartAnswers() noexcept {
    std::vector<RunStartReadAnswer> answers;
    {
      const std::lock_guard lock(run_start_reads_mutex_);
      answers.swap(run_start_answers_);
    }
    for (auto &answer : answers)
      answer.reply.Send(answer.response);
  }

  /// Main thread, once the command lane has stopped (V-M1): the worker
  /// drains its queue and returns (the abandon signal ends each host read
  /// with `application_stopping`, V-M2; nothing queues after the lane
  /// stopped); the one-shot answers it handed back are sent in arrival
  /// order, completed by FinishPendingReplies. No reader waits for a second
  /// stop request.
  void StopRunStartWorker() noexcept {
    if (run_start_worker_.joinable()) {
      run_start_worker_.request_stop();
      run_start_worker_.join();
    }
    SendRunStartAnswers();
  }
  // Command lane only (S1.10): one-shot replies whose continuation packets
  // wait for their client.
  std::vector<PendingReply> pending_replies_;
  // S1.10b: History's store, its writer and its server (main thread only:
  // opened in the constructor, closed in the destructor).
  std::shared_ptr<SqliteEventHistoryStore> history_store_;
  // The historian's store: both writers' losses mark the coverage.
  std::unique_ptr<AsyncEventHistorian> historian_;
  std::unique_ptr<CommandSocket> history_socket_;
  std::unique_ptr<HistoryServer> history_server_;
  // P4's reader (S1.10b); Ready() is called by the Runner liveness lane.
  std::unique_ptr<detail::ProgramRecordsReader> records_reader_;
  // OD-541: the Manager's urgent-control link (its planned Halt and carrier
  // Stops); made before any child starts (StartUrgentControlLinks). Its
  // reader is joined before the members its settlements use go.
  std::unique_ptr<ManagerUrgentLink> urgent_link_;
  // Declared last, so it is destroyed first: its children stop before the
  // execution host (build spec 3.3 item 5).
  ApplicationProcessSupervisor application_processes_;
};

std::uint64_t ParsePeriod(const std::string_view value) {
  Require(!value.empty(),
          "config.reconciliation_period", core::ProblemKind::empty);
  std::uint64_t result = 0U;
  for (const char digit : value) {
    Require(digit >= '0' && digit <= '9',
          "config.reconciliation_period", core::ProblemKind::invalid_value);
    const auto next = static_cast<std::uint64_t>(digit - '0');
    Require(result <= (std::numeric_limits<std::uint64_t>::max() - next) / 10U,
          "config.reconciliation_period", core::ProblemKind::out_of_range);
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
    Require(index + 1 < argc,
          "arguments", core::ProblemKind::missing);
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
      Require(!value.empty(),
          "arguments.site_settings", core::ProblemKind::missing);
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
      Fail("arguments[" + std::string(option) + "]", core::ProblemKind::unknown_member);
    }
  }
  Require(install && manager && manager_run && execution_state && execution_run &&
          processes,
          "arguments", core::ProblemKind::missing);
  return config;
}

void InstallSignalHandlers() {
  struct sigaction action {};
  action.sa_handler = HandleStopSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  if (::sigaction(SIGINT, &action, nullptr) != 0 ||
      ::sigaction(SIGTERM, &action, nullptr) != 0) {
    FailErrno("manager.signal_handlers");
  }
  struct sigaction ignore {};
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  if (::sigaction(SIGPIPE, &ignore, nullptr) != 0) {
    FailErrno("manager.sigpipe");
  }
}

} // namespace

/// The one typed startup error as its canonical form: code, reason, details,
/// producer and outside text. A bootstrap failure has no boundary code (it
/// escapes to `main`, which logs it and exits 70); the caught failure is
/// reported as it is.
std::string EncodeManagerStartupError(const manyforge::core::ErrorDTO &error) {
  return manyforge::content_identity::canonical_json(
      manyforge::core::ErrorCanonicalValue(error));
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
  } catch (const manyforge::component_manager::SiteRosDiscoverySettingsError &error) {
    std::cerr << manyforge::headless::EncodeManagerStartupError(
        error.AsError("site_settings_ros_discovery_invalid"))
              << '\n';
    return 70;
  } catch (const manyforge::component_manager::SiteSettingsError &error) {
    // Any other site settings refusal: the Manager's startup failure, with the
    // problem naming the member (C19; the launcher reads this line).
    std::cerr << manyforge::headless::EncodeManagerStartupError(
        error.AsError("manager_startup_failed", std::nullopt, "manager"))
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
