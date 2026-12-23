#pragma once

#include <manyforge_core/types/application_identity.hpp>

#include <sys/types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless {

/// `manyforge.application_processes.v1` (build spec 3.3, S3; contract 1.1):
/// the application processes the Manager starts, watches and stops. The
/// Manager does not know what they are; it runs the list it is given.
inline constexpr std::string_view kApplicationProcessesApiVersion =
    "manyforge.application_processes.v1";

/// The Manager's exit status when an application process or the execution
/// host exits outside the stop sequence (OD-122 (1); contract 1.1, P-11).
inline constexpr int kApplicationComponentExitStatus = 72;

/// The Manager's exit status after an orderly stop in which a step did not
/// complete: a process was killed, the execution host's exit was not clean
/// or the planned Halt did not complete (OD-187 (2)). 0 when every step
/// completed.
inline constexpr int kApplicationStopIncompleteExitStatus = 74;

/// OD-541 (1): the environment variable naming the urgent-control link end a
/// child inherits (Headless and the Program engine): `MANYFORGE_URGENT_FD=<fd>`.
/// Only the child that owns an end gets it; the Manager's own value never
/// passes through.
inline constexpr std::string_view kUrgentControlFdVariable = "MANYFORGE_URGENT_FD";

struct ApplicationProcessSpec final {
  manyforge::core::ApplicationRole role{};
  std::vector<std::string> argv;
  /// Added to the Manager's own environment for this child.
  std::vector<std::pair<std::string, std::string>> environment;
  /// Launched on the first observation tick after the Manager published its
  /// first converged baseline (build spec 4.7 option a).
  bool after_baseline{};

  friend bool operator==(const ApplicationProcessSpec &,
                         const ApplicationProcessSpec &) = default;
};

/// Strict decode; unknown members, roles other than `headless`,
/// `program_runner`, `composer`, a repeated role and every bound of contract
/// 1.1 are refused with an exception naming the field.
[[nodiscard]] std::vector<ApplicationProcessSpec>
ParseApplicationProcessList(std::string_view document);

/// One application process exit, as the supervisor observed it.
struct ApplicationProcessExit final {
  manyforge::core::ApplicationRole role{};
  /// True when `value` is the terminating signal, false when it is the exit
  /// status.
  bool signaled{};
  int value{};
  pid_t pid{};
  /// The kernel reported a core dump for the terminating signal (WCOREDUMP).
  bool core_dumped{};
};

/// Starts, watches and stops the listed processes. Used only from the
/// Manager's main thread, which lives as long as the Manager, so the
/// children's PR_SET_PDEATHSIG stays bound to the Manager (build spec 3.2
/// caveat). No lock is held anywhere in it. Each running child has its pidfd
/// in one epoll set (ExitFd): an exit is an event (OD-497 (20) M15), never a
/// periodic check.
class ApplicationProcessSupervisor final {
public:
  /// `core_dump_limit_bytes`: the soft core-file size limit each child
  /// starts with (0, core dumps off, unless the site settings enable them),
  /// capped at the hard limit, which is kept.
  ApplicationProcessSupervisor(std::vector<ApplicationProcessSpec> specs,
                               manyforge::core::ApplicationStartId application_start_id,
                               std::uint64_t core_dump_limit_bytes = 0U);
  ~ApplicationProcessSupervisor();

  ApplicationProcessSupervisor(const ApplicationProcessSupervisor &) = delete;
  ApplicationProcessSupervisor &
  operator=(const ApplicationProcessSupervisor &) = delete;

  /// OD-541 (1): the urgent-control link end the child of `role` gets: the
  /// supervisor owns `fd` (close-on-exec) from here. The launch of that child
  /// clears close-on-exec on `fd` in the child only and sets
  /// `MANYFORGE_URGENT_FD=<fd>` in its environment;
  /// the child sets close-on-exec again at its start, so its descendants
  /// never inherit it. Every other child gets none (close-on-exec closes it
  /// at their exec). The supervisor closes its copy right after the fork,
  /// also when the launch fails; an end whose role is not in the list, or
  /// whose child never launched, is closed here or at destruction.
  void HandOverUrgentControlFd(manyforge::core::ApplicationRole role, int fd) noexcept;

  /// Launches every `immediate` entry, in list order, with no readiness wait.
  /// Each child runs with the core-file size limit's soft value at
  /// `core_dump_limit_bytes` (0 by default: core dumps off).
  void StartImmediate();
  /// Launches every `after_baseline` entry, in list order, once.
  void StartAfterBaseline();
  [[nodiscard]] bool after_baseline_started() const noexcept {
    return after_baseline_started_;
  }
  /// The `after_baseline` entries: each holds one exit descriptor (pidfd)
  /// once launched (OD-529, the Manager's declared descriptor bound).
  [[nodiscard]] std::size_t AfterBaselineCount() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(specs_.begin(), specs_.end(),
                      [](const ApplicationProcessSpec &spec) { return spec.after_baseline; }));
  }
  /// Readable (POLLIN) while a running child has exited and is not reaped
  /// yet: the caller's poll set wakes on an exit, then calls PollExit.
  [[nodiscard]] int ExitFd() const noexcept { return exits_; }
  /// One `waitpid(WNOHANG)` per running child; the first exit found (reaped).
  [[nodiscard]] std::optional<ApplicationProcessExit> PollExit();
  /// All in parallel (OD-470 (z) W4): SIGTERM to each (reverse list order),
  /// then wait for every exit with no time limit (OD-187 (1)), logging the
  /// waits and each exit as it comes. The wait ends on the exits (ExitFd) or
  /// on `forced_fd` (-1: none) becoming readable, an eventfd that stays
  /// readable once the stop is forced: `forced` is called once, then every
  /// process still running is killed (SIGKILL), each with one typed line.
  /// Returns true when it killed a process.
  /// OD-589 (a), changing W4's set: `keep` (the managed Headless) is
  /// neither signalled nor waited for, so it keeps delivering History until
  /// the stop sequence confirmed delivery; a later StopAll stops it. A
  /// forced stop kills it with the others.
  [[nodiscard]] bool StopAll(int forced_fd, const std::function<void()> &forced,
                             std::optional<manyforge::core::ApplicationRole> keep =
                                 std::nullopt) noexcept;
  /// The processes StopAll killed since the last call.
  [[nodiscard]] std::vector<std::pair<manyforge::core::ApplicationRole, pid_t>> TakeKilled() {
    return std::exchange(killed_, {});
  }
  /// A child of `role` was launched and is not reaped yet.
  [[nodiscard]] bool IsRunning(manyforge::core::ApplicationRole role) const noexcept;
  /// The list names a child of `role` (whether or not it runs).
  [[nodiscard]] bool Lists(manyforge::core::ApplicationRole role) const noexcept {
    return std::any_of(specs_.begin(), specs_.end(),
                       [role](const ApplicationProcessSpec &spec) { return spec.role == role; });
  }

private:
  struct Running final {
    std::size_t spec_index;
    pid_t pid;
    /// Its pidfd, in the `exits_` set until it is reaped.
    int pidfd;
  };

  void Launch(std::size_t spec_index);
  /// Reaps `running_[index]` and closes its pidfd (leaving the set).
  void Forget(std::size_t index) noexcept;

  std::vector<ApplicationProcessSpec> specs_;
  std::string application_start_text_;
  std::uint64_t core_dump_limit_bytes_{};
  std::vector<Running> running_;
  /// OD-541 (1): per spec, the urgent-control end its child gets (-1: none).
  std::vector<int> urgent_fds_;
  /// Exits of `keep` children reaped during a StopAll, handed out by
  /// PollExit first (their pidfd would otherwise keep the set readable).
  std::vector<ApplicationProcessExit> reaped_exits_;
  std::vector<std::pair<manyforge::core::ApplicationRole, pid_t>> killed_;
  /// The epoll set of the running children's pidfds.
  int exits_{-1};
  bool after_baseline_started_{};
};

}  // namespace manyforge::headless
