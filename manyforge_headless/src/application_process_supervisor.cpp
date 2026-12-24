#include "application_process_supervisor.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

extern char **environ;

namespace manyforge::headless {
namespace {

namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;
using content_identity::CanonicalValue;

constexpr std::size_t kMaximumArguments = 256U;
constexpr std::size_t kMaximumArgumentBytes = 4096U;
constexpr std::size_t kMaximumEnvironmentMembers = 64U;
constexpr std::size_t kMaximumEnvironmentValueBytes = 4096U;
constexpr int kChildSetupFailureStatus = 127;

[[noreturn]] void Fail(const std::string &path, const core::ProblemKind kind) {
  throw core::ProblemError(path, kind);
}

[[noreturn]] void FailErrno(const std::string &context, const int error) {
  throw std::runtime_error(context + ": " +
                           std::system_error(error, std::generic_category())
                               .what());
}

void RequireExactMembers(const CanonicalValue &object,
                         const std::set<std::string_view> &allowed,
                         const std::string &label) {
  if (!object.is_object()) Fail(label, core::ProblemKind::wrong_type);
  for (const auto &[name, value] : object.as_object()) {
    static_cast<void>(value);
    if (!allowed.contains(name))
      Fail(label + "." + name, core::ProblemKind::unknown_member);
  }
}

const CanonicalValue &RequiredMember(const CanonicalValue &object,
                                     const std::string_view name,
                                     const std::string &label) {
  const auto *member = object.find_object_member(name);
  if (member == nullptr)
    Fail(label + "." + std::string(name), core::ProblemKind::missing);
  return *member;
}

bool PlainText(const std::string &text, const std::size_t maximum) {
  return !text.empty() && text.size() <= maximum &&
         text.find('\0') == std::string::npos;
}

bool EnvironmentName(const std::string &name) {
  if (name.empty()) return false;
  const auto first = name.front();
  if (!((first >= 'A' && first <= 'Z') || first == '_')) return false;
  return std::all_of(name.begin(), name.end(), [](const char character) {
    return (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') || character == '_';
  });
}

std::string RoleText(const core::ApplicationRole role) {
  return std::string(core::ApplicationRoleText(role));
}

}  // namespace

std::vector<ApplicationProcessSpec>
ParseApplicationProcessList(const std::string_view document) {
  const auto parsed = deployment::parse_strict_json_model_yaml(document);
  const auto &root = parsed.root();
  const std::string document_label = "application_processes";
  RequireExactMembers(root, {"api_version", "processes"}, document_label);
  const auto &version = RequiredMember(root, "api_version", document_label);
  if (!version.is_string() ||
      version.as_string() != kApplicationProcessesApiVersion)
    Fail(document_label + ".api_version", core::ProblemKind::version_unsupported);
  const auto &processes = RequiredMember(root, "processes", document_label);
  if (!processes.is_array())
    Fail(document_label + ".processes", core::ProblemKind::wrong_type);
  std::vector<ApplicationProcessSpec> result;
  std::set<core::ApplicationRole> roles;
  for (const auto &entry : processes.as_array()) {
    const std::string label = "processes[" + std::to_string(result.size()) + "]";
    RequireExactMembers(entry, {"role", "argv", "environment", "start"}, label);
    ApplicationProcessSpec spec;
    const auto &role = RequiredMember(entry, "role", label);
    const auto parsed_role =
        role.is_string() ? core::ParseApplicationRole(role.as_string())
                         : std::nullopt;
    if (!parsed_role || (*parsed_role != core::ApplicationRole::kHeadless &&
                         *parsed_role != core::ApplicationRole::kProgramRunner &&
                         *parsed_role != core::ApplicationRole::kComposer &&
                         *parsed_role != core::ApplicationRole::kModel)) {
      core::ProblemError problem(label + ".role", core::ProblemKind::unsupported);
      if (role.is_string()) problem = problem.WithActual(role.as_string());
      throw problem;
    }
    if (!roles.insert(*parsed_role).second)
      Fail(label + ".role", core::ProblemKind::duplicate);
    spec.role = *parsed_role;
    const auto &argv = RequiredMember(entry, "argv", label);
    if (!argv.is_array() || argv.as_array().empty() ||
        argv.as_array().size() > kMaximumArguments)
      Fail(label + ".argv", core::ProblemKind::cardinality);
    for (const auto &argument : argv.as_array()) {
      if (!argument.is_string() ||
          !PlainText(argument.as_string(), kMaximumArgumentBytes))
        Fail(label + ".argv", core::ProblemKind::invalid_value);
      spec.argv.push_back(argument.as_string());
    }
    if (!std::filesystem::path(spec.argv.front()).is_absolute())
      Fail(label + ".argv[0]", core::ProblemKind::invalid_identifier);
    const auto &environment = RequiredMember(entry, "environment", label);
    if (!environment.is_object() ||
        environment.as_object().size() > kMaximumEnvironmentMembers)
      Fail(label + ".environment", core::ProblemKind::cardinality);
    for (const auto &[name, value] : environment.as_object()) {
      if (!EnvironmentName(name) || !value.is_string() ||
          value.as_string().size() > kMaximumEnvironmentValueBytes ||
          value.as_string().find('\0') != std::string::npos)
        Fail(label + ".environment." + name, core::ProblemKind::invalid_value);
      spec.environment.emplace_back(name, value.as_string());
    }
    const auto &start = RequiredMember(entry, "start", label);
    if (!start.is_string() || (start.as_string() != "immediate" &&
                               start.as_string() != "after_baseline"))
      Fail(label + ".start", core::ProblemKind::unsupported);
    spec.after_baseline = start.as_string() == "after_baseline";
    result.push_back(std::move(spec));
  }
  return result;
}

ApplicationProcessSupervisor::ApplicationProcessSupervisor(
    std::vector<ApplicationProcessSpec> specs,
    const core::ApplicationStartId application_start_id,
    const std::uint64_t core_dump_limit_bytes)
    : specs_(std::move(specs)), core_dump_limit_bytes_(core_dump_limit_bytes) {
  const auto text = core::FormatApplicationStartId(application_start_id);
  application_start_text_.assign(text.data(), text.size());
  running_.reserve(specs_.size());
  urgent_fds_.assign(specs_.size(), -1);
  exits_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (exits_ < 0) FailErrno("create the application process exit set", errno);
}

ApplicationProcessSupervisor::~ApplicationProcessSupervisor() {
  static_cast<void>(StopAll(-1, {}));
  for (const int fd : urgent_fds_)
    if (fd >= 0) ::close(fd);
  ::close(exits_);
}

void ApplicationProcessSupervisor::HandOverUrgentControlFd(
    const core::ApplicationRole role, const int fd) noexcept {
  const auto spec = std::find_if(specs_.begin(), specs_.end(),
                                 [&](const auto &entry) { return entry.role == role; });
  if (spec == specs_.end()) {
    ::close(fd);
    return;
  }
  auto &held = urgent_fds_[static_cast<std::size_t>(spec - specs_.begin())];
  if (held >= 0) ::close(held);
  held = fd;
}

void ApplicationProcessSupervisor::StartImmediate() {
  for (std::size_t index = 0U; index < specs_.size(); ++index)
    if (!specs_[index].after_baseline) Launch(index);
}

void ApplicationProcessSupervisor::StartAfterBaseline() {
  if (after_baseline_started_) return;
  after_baseline_started_ = true;
  for (std::size_t index = 0U; index < specs_.size(); ++index)
    if (specs_[index].after_baseline) Launch(index);
}

void ApplicationProcessSupervisor::Launch(const std::size_t spec_index) {
  const auto &spec = specs_[spec_index];
  // Everything the child needs is built before fork: between fork and exec
  // the child makes only async-signal-safe calls (as EnterChild does).
  std::vector<std::string> arguments = spec.argv;
  arguments.emplace_back("--application-start-id");
  arguments.push_back(application_start_text_);
  // OD-541 (1): this child's urgent-control end, closed here after the fork
  // (also when the launch fails); only the child clears its close-on-exec.
  const int urgent_fd = std::exchange(urgent_fds_[spec_index], -1);
  struct CloseUrgent final {
    int fd;
    ~CloseUrgent() {
      if (fd >= 0) ::close(fd);
    }
  } const close_urgent{urgent_fd};
  std::vector<char *> argv;
  argv.reserve(arguments.size() + 1U);
  for (auto &argument : arguments) argv.push_back(argument.data());
  argv.push_back(nullptr);

  std::vector<std::string> environment_storage;
  for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    const std::string_view variable(*entry);
    const auto name = variable.substr(0U, variable.find('='));
    if (name != kUrgentControlFdVariable &&
        std::none_of(spec.environment.begin(), spec.environment.end(),
                     [&](const auto &added) { return added.first == name; }))
      environment_storage.emplace_back(variable);
  }
  for (const auto &[name, value] : spec.environment)
    environment_storage.push_back(name + "=" + value);
  if (urgent_fd >= 0)
    environment_storage.push_back(std::string(kUrgentControlFdVariable) + "=" +
                                  std::to_string(urgent_fd));
  std::vector<char *> envp;
  envp.reserve(environment_storage.size() + 1U);
  for (auto &variable : environment_storage) envp.push_back(variable.data());
  envp.push_back(nullptr);

  std::array<int, 2> exec_pipe{-1, -1};
  if (::pipe2(exec_pipe.data(), O_CLOEXEC) != 0)
    FailErrno("create the launch status pipe of " + RoleText(spec.role), errno);
  const pid_t parent = ::getpid();
  const pid_t pid = ::fork();
  if (pid < 0) {
    const int error = errno;
    ::close(exec_pipe[0]);
    ::close(exec_pipe[1]);
    FailErrno("fork " + RoleText(spec.role), error);
  }
  if (pid == 0) {
    ::close(exec_pipe[0]);
    int error = 0;
    struct sigaction default_action {};
    default_action.sa_handler = SIG_DFL;
    sigemptyset(&default_action.sa_mask);
    sigset_t empty_mask;
    sigemptyset(&empty_mask);
    // The core-file size limit's soft value is the site's (0, core dumps
    // off, by default), at most the hard limit, which is kept.
    struct rlimit core_limit {};
    const bool core_limit_read = ::getrlimit(RLIMIT_CORE, &core_limit) == 0;
    core_limit.rlim_cur =
        std::min(static_cast<rlim_t>(core_dump_limit_bytes_), core_limit.rlim_max);
    if (::prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 ||
        (urgent_fd >= 0 && ::fcntl(urgent_fd, F_SETFD, 0) != 0) ||
        ::sigaction(SIGPIPE, &default_action, nullptr) != 0 ||
        ::sigprocmask(SIG_SETMASK, &empty_mask, nullptr) != 0 ||
        !core_limit_read || ::setrlimit(RLIMIT_CORE, &core_limit) != 0) {
      error = errno;
    } else if (::getppid() != parent) {
      error = ESRCH;
    } else {
      ::execve(argv[0], argv.data(), envp.data());
      error = errno;
    }
    // A pipe write of one int is atomic; only EINTR is retried. If it still
    // fails, the parent sees exec success and then this child's setup-failure
    // exit status.
    ssize_t written = -1;
    do {
      written = ::write(exec_pipe[1], &error, sizeof(error));
    } while (written < 0 && errno == EINTR);
    ::_exit(kChildSetupFailureStatus);
  }
  ::close(exec_pipe[1]);
  int child_error = 0;
  ssize_t count = -1;
  do {
    count = ::read(exec_pipe[0], &child_error, sizeof(child_error));
  } while (count < 0 && errno == EINTR);
  ::close(exec_pipe[0]);
  if (count != 0) {
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    FailErrno("start " + RoleText(spec.role),
              count == static_cast<ssize_t>(sizeof(child_error)) ? child_error
                                                                 : EIO);
  }
  // The child's pidfd (readable once it exited, before it is reaped) joins
  // the exit set; a child that cannot be watched is not kept running.
  const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0U));
  epoll_event watch{};
  watch.events = EPOLLIN;
  if (pidfd < 0 || ::epoll_ctl(exits_, EPOLL_CTL_ADD, pidfd, &watch) != 0) {
    const int error = errno;
    static_cast<void>(::kill(pid, SIGKILL));
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (pidfd >= 0) ::close(pidfd);
    FailErrno("watch " + RoleText(spec.role), error);
  }
  running_.push_back({spec_index, pid, pidfd});
  core::LogLine(core::LogSeverity::kInfo, core::LogText("started ", RoleText(spec.role),
                                   " pid=", pid));
}

std::optional<ApplicationProcessExit> ApplicationProcessSupervisor::PollExit() {
  if (!reaped_exits_.empty()) {
    auto exit = reaped_exits_.front();
    reaped_exits_.erase(reaped_exits_.begin());
    return exit;
  }
  for (auto child = running_.begin(); child != running_.end(); ++child) {
    int status = 0;
    pid_t result = -1;
    do {
      result = ::waitpid(child->pid, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0) continue;
    if (result < 0) FailErrno("observe " + RoleText(specs_[child->spec_index].role), errno);
    ApplicationProcessExit exit{
        specs_[child->spec_index].role, WIFSIGNALED(status),
        WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status),
        child->pid, WIFSIGNALED(status) && WCOREDUMP(status) != 0};
    Forget(static_cast<std::size_t>(child - running_.begin()));
    return exit;
  }
  return std::nullopt;
}

void ApplicationProcessSupervisor::Forget(const std::size_t index) noexcept {
  ::close(running_[index].pidfd);
  running_.erase(running_.begin() + static_cast<std::ptrdiff_t>(index));
}

bool ApplicationProcessSupervisor::IsRunning(const core::ApplicationRole role) const noexcept {
  return std::any_of(running_.begin(), running_.end(), [&](const Running &child) {
    return specs_[child.spec_index].role == role;
  });
}

bool ApplicationProcessSupervisor::StopAll(
    const int forced_fd, const std::function<void()> &forced,
    const std::optional<core::ApplicationRole> keep) noexcept {
  // OD-470 (z) W4: the processes stop in parallel. Each gets its SIGTERM at
  // once (list order reversed: Composer, the runner, Headless), then the stop
  // waits for every exit, logged as it comes. OD-589 (a): `keep` stays
  // running (and is not waited for) unless the stop is forced.
  const auto kept = [&](const Running &child) {
    return keep.has_value() && specs_[child.spec_index].role == *keep;
  };
  const auto waited = [&] {
    return std::count_if(running_.begin(), running_.end(),
                         [&](const Running &child) { return !kept(child); });
  };
  const auto role_of = [&](const Running &child) {
    return core::ApplicationRoleText(specs_[child.spec_index].role);
  };
  const auto kill_child = [&](const Running &child) {
    static_cast<void>(::kill(child.pid, SIGKILL));
    std::cerr << "{\"code\":\"application_process_killed\",\"role\":\""
              << role_of(child) << "\",\"pid\":" << child.pid << "}\n";
    killed_.emplace_back(specs_[child.spec_index].role, child.pid);
  };
  pollfd force{forced_fd, POLLIN, 0};
  bool killed = forced_fd >= 0 && ::poll(&force, 1, 0) == 1 && (force.revents & POLLIN) != 0;
  // Nothing to stop: none waited for, or (forced) none running; a forced
  // stop kills a lone kept child too.
  if (killed ? running_.empty() : waited() == 0) return false;
  if (killed && forced) forced();
  for (auto child = running_.rbegin(); child != running_.rend(); ++child) {
    if (killed) {
      kill_child(*child);
      continue;
    }
    if (kept(*child)) continue;
    static_cast<void>(::kill(child->pid, SIGTERM));
    core::LogLine(core::LogSeverity::kInfo,
                  core::LogText("application stop: waiting at ", role_of(*child),
                                ": pid=", child->pid, " to exit"));
  }
  // No time limit: the exits (their pidfds) end the wait, or a second stop
  // request (`forced_fd`), which kills every process still running.
  while (killed ? !running_.empty() : waited() != 0) {
    for (std::size_t index = running_.size(); index-- > 0U;) {
      const auto child = running_[index];
      int status = 0;
      const auto result = ::waitpid(child.pid, &status, WNOHANG);
      if (result == 0 || (result < 0 && errno == EINTR)) continue;
      if (!killed && kept(child)) {
        // A kept child's exit is the caller's to observe (PollExit).
        if (result == child.pid)
          reaped_exits_.push_back(ApplicationProcessExit{
              specs_[child.spec_index].role, WIFSIGNALED(status),
              WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status), child.pid,
              WIFSIGNALED(status) && WCOREDUMP(status) != 0});
        Forget(index);
        continue;
      }
      if (result == child.pid)
        core::LogLine(core::LogSeverity::kInfo,
                      core::LogText("application stop: ", role_of(child),
                                    " exited pid=", child.pid,
                                    WIFSIGNALED(status) ? " signal=" : " status=",
                                    WIFSIGNALED(status) ? WTERMSIG(status)
                                                        : WEXITSTATUS(status)));
      Forget(index);
    }
    if (killed ? running_.empty() : waited() == 0) break;
    std::array<pollfd, 2U> ready{{{exits_, POLLIN, 0}, {forced_fd, POLLIN, 0}}};
    const nfds_t count = forced_fd >= 0 && !killed ? 2U : 1U;
    if (::poll(ready.data(), count, -1) < 0) continue;  // EINTR
    if (count == 2U && (ready[1].revents & POLLIN) != 0) {
      killed = true;
      if (forced) forced();
      for (auto child = running_.rbegin(); child != running_.rend(); ++child)
        kill_child(*child);
    }
  }
  return killed;
}

}  // namespace manyforge::headless
