#include "application_process_supervisor.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <optional>
#include <atomic>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

namespace manyforge::headless {
namespace {

namespace core = manyforge::core;

constexpr core::ApplicationStartId kStartId{0x3f9a00000000c0deULL};

std::string Document(const std::string &processes) {
  return R"({"api_version":"manyforge.application_processes.v1","processes":[)" +
         processes + "]}";
}

std::string Entry(const std::string &role, const std::string &argv,
                  const std::string &start = "immediate",
                  const std::string &environment = "{}") {
  return R"({"role":")" + role + R"(","argv":)" + argv +
         R"(,"environment":)" + environment + R"(,"start":")" + start +
         R"("})";
}

std::filesystem::path TemporaryDirectory() {
  std::string pattern =
      (std::filesystem::temp_directory_path() / "application-processes-XXXXXX")
          .string();
  if (::mkdtemp(pattern.data()) == nullptr)
    throw std::runtime_error("temporary directory");
  return pattern;
}

/// OD-497 (20) M15: an exit is an event. The exit fd becomes readable (a
/// bounded wait, for the test only) and PollExit then finds the exit.
std::optional<ApplicationProcessExit>
WaitForExit(ApplicationProcessSupervisor &supervisor) {
  pollfd ready{supervisor.ExitFd(), POLLIN, 0};
  if (::poll(&ready, 1, 10000) != 1) return std::nullopt;
  return supervisor.PollExit();
}

/// The forced-stop eventfd (the Manager writes it on a second stop request).
struct ForceSignal final {
  ForceSignal() : fd(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  ~ForceSignal() { ::close(fd); }
  ForceSignal(const ForceSignal &) = delete;
  ForceSignal &operator=(const ForceSignal &) = delete;
  void Write() const {
    const std::uint64_t one = 1U;
    EXPECT_EQ(::write(fd, &one, sizeof(one)), static_cast<ssize_t>(sizeof(one)));
  }
  int fd;
};

TEST(ApplicationProcessList, DecodesTheThreeRolesInListOrder) {
  const auto specs = ParseApplicationProcessList(Document(
      Entry("headless", R"(["/usr/bin/headless","--port","1"])") + "," +
      Entry("program_runner", R"(["/usr/bin/runner"])") + "," +
      Entry("composer", R"(["/usr/bin/composer"])", "after_baseline",
            R"({"MANYFORGE_STATE_DIR":"/data"})")));
  ASSERT_EQ(specs.size(), 3U);
  EXPECT_EQ(specs[0].role, core::ApplicationRole::kHeadless);
  EXPECT_EQ(specs[0].argv,
            (std::vector<std::string>{"/usr/bin/headless", "--port", "1"}));
  EXPECT_FALSE(specs[0].after_baseline);
  EXPECT_EQ(specs[1].role, core::ApplicationRole::kProgramRunner);
  EXPECT_EQ(specs[2].role, core::ApplicationRole::kComposer);
  EXPECT_TRUE(specs[2].after_baseline);
  ASSERT_EQ(specs[2].environment.size(), 1U);
  EXPECT_EQ(specs[2].environment.front().first, "MANYFORGE_STATE_DIR");
}

// S2.6 (OD-416 D1): the model receiver is listed under its role `model`
// and started after the baseline, as Composer is.
TEST(ApplicationProcessList, DecodesTheModelReceiverAfterTheBaseline) {
  const auto specs = ParseApplicationProcessList(Document(
      Entry("program_runner", R"(["/usr/bin/engine"])") + "," +
      Entry("model", R"(["/usr/bin/python3","-m","manyforge_model_receiver"])",
            "after_baseline")));
  ASSERT_EQ(specs.size(), 2U);
  EXPECT_EQ(specs[1].role, core::ApplicationRole::kModel);
  EXPECT_TRUE(specs[1].after_baseline);
  EXPECT_EQ(core::ApplicationRoleText(core::ApplicationRole::kModel), "model");
}

TEST(ApplicationProcessList, RefusesEveryOutOfContractDocument) {
  const std::vector<std::string> invalid{
      R"({"api_version":"manyforge.application_processes.v0","processes":[]})",
      R"({"api_version":"manyforge.application_processes.v1","processes":[],"extra":1})",
      Document(R"({"role":"headless","argv":["/x"],"environment":{},"start":"immediate","name":"h"})"),
      Document(Entry("manager", R"(["/x"])")),
      Document(Entry("execution_host", R"(["/x"])")),
      Document(Entry("headless", R"(["/x"])") + "," + Entry("headless", R"(["/y"])")),
      Document(Entry("headless", R"(["relative"])")),
      Document(Entry("headless", R"([])")),
      Document(Entry("headless", R"(["/x",""])")),
      Document(Entry("headless", R"(["/x"])", "later")),
      Document(Entry("headless", R"(["/x"])", "immediate", R"({"lower":"v"})")),
  };
  for (const auto &document : invalid) {
    EXPECT_ANY_THROW(static_cast<void>(ParseApplicationProcessList(document)))
        << document;
  }
}

TEST(ApplicationProcessSupervisor, HandsTheStartIdentityAndEnvironmentAtLaunch) {
  const auto root = TemporaryDirectory();
  const auto output = root / "arguments";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "printf '%s\\n' \"$@\" \"$EXTRA\" > " + output.string(), "sh"},
        {{"EXTRA", "added"}},
        false}},
      kStartId);
  supervisor.StartImmediate();
  const auto exit = WaitForExit(supervisor);
  ASSERT_TRUE(exit.has_value());
  EXPECT_EQ(exit->role, core::ApplicationRole::kHeadless);
  EXPECT_FALSE(exit->signaled);
  EXPECT_EQ(exit->value, 0);
  EXPECT_GT(exit->pid, 0);
  EXPECT_FALSE(exit->core_dumped);
  std::ifstream stream(output);
  std::stringstream content;
  content << stream.rdbuf();
  EXPECT_EQ(content.str(),
            "--application-start-id\n3f9a00000000c0de\nadded\n");
  std::filesystem::remove_all(root);
}

TEST(ApplicationProcessSupervisor, StartsEveryProcessWithCoreDumpsOff) {
  const auto root = TemporaryDirectory();
  const auto output = root / "core-limit";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c", "ulimit -c > " + output.string() + "; kill -TERM $$"},
        {},
        false}},
      kStartId);
  supervisor.StartImmediate();
  const auto exit = WaitForExit(supervisor);
  ASSERT_TRUE(exit.has_value());
  EXPECT_TRUE(exit->signaled);
  EXPECT_EQ(exit->value, SIGTERM);
  EXPECT_FALSE(exit->core_dumped);
  std::ifstream stream(output);
  std::stringstream content;
  content << stream.rdbuf();
  EXPECT_EQ(content.str(), "0\n");
  std::filesystem::remove_all(root);
}

TEST(ApplicationProcessSupervisor, StartsEveryProcessWithTheSiteCoreDumpLimit) {
  const auto root = TemporaryDirectory();
  const auto output = root / "core-limit";
  constexpr std::uint64_t kLimit = 1048576U;
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "grep '^Max core file size' /proc/self/limits > " + output.string()},
        {},
        false}},
      kStartId, kLimit);
  supervisor.StartImmediate();
  const auto exit = WaitForExit(supervisor);
  ASSERT_TRUE(exit.has_value());
  EXPECT_FALSE(exit->signaled);
  EXPECT_EQ(exit->value, 0);
  struct rlimit own {};
  ASSERT_EQ(::getrlimit(RLIMIT_CORE, &own), 0);
  // Only the soft value changes, and never above the hard limit.
  const auto soft = std::min(static_cast<rlim_t>(kLimit), own.rlim_max);
  const std::string hard = own.rlim_max == RLIM_INFINITY
                               ? std::string("unlimited")
                               : std::to_string(own.rlim_max);
  std::ifstream stream(output);
  std::string max, core, file, size, soft_text, hard_text;
  stream >> max >> core >> file >> size >> soft_text >> hard_text;
  EXPECT_EQ(soft_text, std::to_string(soft));
  EXPECT_EQ(hard_text, hard);
  std::filesystem::remove_all(root);
}

TEST(ApplicationProcessSupervisor, ReportsAnExitAndStartsAfterBaselineOnlyOnce) {
  const auto root = TemporaryDirectory();
  const auto marker = root / "composer.started";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless, {"/bin/sh", "-c", "exit 3"}, {}, false},
       {core::ApplicationRole::kComposer,
        {"/bin/sh", "-c", "echo x >> " + marker.string() + "; sleep 30"},
        {},
        true}},
      kStartId);
  supervisor.StartImmediate();
  EXPECT_FALSE(std::filesystem::exists(marker));
  const auto exit = WaitForExit(supervisor);
  ASSERT_TRUE(exit.has_value());
  EXPECT_EQ(exit->role, core::ApplicationRole::kHeadless);
  EXPECT_EQ(exit->value, 3);
  supervisor.StartAfterBaseline();
  supervisor.StartAfterBaseline();
  EXPECT_TRUE(supervisor.after_baseline_started());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(marker) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // A process that ends on SIGTERM is not killed.
  EXPECT_FALSE(supervisor.StopAll(-1, {}));
  std::ifstream stream(marker);
  std::stringstream content;
  content << stream.rdbuf();
  EXPECT_EQ(content.str(), "x\n");
  EXPECT_FALSE(supervisor.PollExit().has_value());
  std::filesystem::remove_all(root);
}

// OD-497 (20) M15: the exit fd is readable exactly while an exited child
// waits to be reaped; a running child keeps it quiet.
TEST(ApplicationProcessSupervisor, TheExitFdWakesOnAnExitOnly) {
  const auto root = TemporaryDirectory();
  const auto release = root / "release";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "while [ ! -e " + release.string() + " ]; do sleep 0.01; done; exit 5"},
        {},
        false},
       {core::ApplicationRole::kComposer, {"/bin/sh", "-c", "sleep 30"}, {}, false}},
      kStartId);
  supervisor.StartImmediate();
  pollfd ready{supervisor.ExitFd(), POLLIN, 0};
  EXPECT_EQ(::poll(&ready, 1, 100), 0);
  { std::ofstream(release.string()) << ""; }
  ASSERT_EQ(::poll(&ready, 1, 10000), 1);
  const auto exit = supervisor.PollExit();
  ASSERT_TRUE(exit.has_value());
  EXPECT_EQ(exit->role, core::ApplicationRole::kHeadless);
  EXPECT_EQ(exit->value, 5);
  // Reaped: its pidfd left the set; the composer still runs.
  EXPECT_EQ(::poll(&ready, 1, 50), 0);
  EXPECT_FALSE(supervisor.StopAll(-1, {}));
  std::filesystem::remove_all(root);
}

bool WaitForFile(const std::filesystem::path &path) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(path)) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

std::string ReadFile(const std::filesystem::path &path) {
  std::ifstream stream(path);
  std::stringstream content;
  content << stream.rdbuf();
  return content.str();
}

// OD-187 (1): no time limit; only a second stop request (the force
// predicate) kills a process that ignores SIGTERM, with one typed line.
TEST(ApplicationProcessSupervisor, StopsAllInParallelAndKillsOnlyWhenForced) {
  const auto root = TemporaryDirectory();
  const auto order = root / "order";
  const auto headless_ready = root / "headless.ready";
  const auto runner_ready = root / "runner.ready";
  // The first ignores SIGTERM: it ends only when forced.
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "trap 'echo headless >> " + order.string() + "' TERM; : > " +
             headless_ready.string() + "; while :; do sleep 0.05; done"},
        {},
        false},
       {core::ApplicationRole::kProgramRunner,
        {"/bin/sh", "-c",
         "trap 'echo program_runner >> " + order.string() +
             "; exit 0' TERM; echo $$ > " + runner_ready.string() +
             "; while :; do sleep 0.05; done"},
        {},
        false}},
      kStartId);
  supervisor.StartImmediate();
  ASSERT_TRUE(WaitForFile(headless_ready));
  ASSERT_TRUE(WaitForFile(runner_ready));
  std::string runner_pid;
  const auto read_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((runner_pid = ReadFile(runner_ready)).empty() ||
         runner_pid.back() != '\n') {
    ASSERT_LT(std::chrono::steady_clock::now(), read_deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  runner_pid.pop_back();
  // Both get their SIGTERM at once, in either order of arrival. The second
  // request comes once Headless has seen its SIGTERM and stayed, and the
  // runner's exit has been reaped (its /proc entry is gone).
  const auto both_termed = [&] {
    const auto text = ReadFile(order);
    return text == "program_runner\nheadless\n" || text == "headless\nprogram_runner\n";
  };
  const ForceSignal force;
  std::atomic<bool> stopped{false};
  std::thread second_request([&] {
    while (!stopped.load() &&
           !(both_termed() && !std::filesystem::exists("/proc/" + runner_pid)))
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    force.Write();
  });
  testing::internal::CaptureStderr();
  int forced_calls = 0;
  const bool killed = supervisor.StopAll(force.fd, [&] { ++forced_calls; });
  const auto log = testing::internal::GetCapturedStderr();
  stopped.store(true);
  second_request.join();
  EXPECT_TRUE(killed);
  EXPECT_EQ(forced_calls, 1);
  EXPECT_TRUE(both_termed());
  EXPECT_NE(log.find("application stop: waiting at program_runner: pid="),
            std::string::npos);
  EXPECT_NE(log.find("application stop: program_runner exited pid="),
            std::string::npos);
  EXPECT_NE(log.find("{\"code\":\"application_process_killed\",\"role\":"
                     "\"headless\",\"pid\":"),
            std::string::npos);
  EXPECT_EQ(log.find("\"role\":\"program_runner\""), std::string::npos);
  EXPECT_NE(log.find("application stop: headless exited pid="),
            std::string::npos);
  EXPECT_NE(log.find(" signal=9"), std::string::npos);
  // The killed process, for the application stop's History record; once.
  const auto killed_processes = supervisor.TakeKilled();
  ASSERT_EQ(killed_processes.size(), 1U);
  EXPECT_EQ(killed_processes.front().first, core::ApplicationRole::kHeadless);
  EXPECT_GT(killed_processes.front().second, 0);
  EXPECT_TRUE(supervisor.TakeKilled().empty());
  std::filesystem::remove_all(root);
}

// OD-470 (z) W4: every process has its SIGTERM before the stop waits for
// any exit. The runner (signalled first) exits only after Headless has seen
// its SIGTERM; one after the other, this stop would never end unforced.
// OD-589 (a): the kept role keeps running through the first StopAll (no
// SIGTERM); the others stop. Its later exit is reported by PollExit; the
// second StopAll stops it.
TEST(ApplicationProcessSupervisor, StopAllKeepsTheKeptRoleRunning) {
  const auto root = TemporaryDirectory();
  const auto release = root / "release";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "trap '' TERM; while [ ! -e " + release.string() + " ]; do sleep 0.01; done; exit 4"},
        {},
        false},
       {core::ApplicationRole::kComposer, {"/bin/sh", "-c", "sleep 30"}, {}, false}},
      kStartId);
  supervisor.StartImmediate();
  EXPECT_TRUE(supervisor.Lists(core::ApplicationRole::kHeadless));
  EXPECT_FALSE(supervisor.StopAll(-1, {}, core::ApplicationRole::kHeadless));
  EXPECT_TRUE(supervisor.IsRunning(core::ApplicationRole::kHeadless));
  EXPECT_FALSE(supervisor.IsRunning(core::ApplicationRole::kComposer));
  { std::ofstream(release.string()) << ""; }
  const auto exit = WaitForExit(supervisor);
  ASSERT_TRUE(exit.has_value());
  EXPECT_EQ(exit->role, core::ApplicationRole::kHeadless);
  EXPECT_EQ(exit->value, 4);
  EXPECT_FALSE(supervisor.IsRunning(core::ApplicationRole::kHeadless));
  EXPECT_FALSE(supervisor.StopAll(-1, {}));
  std::filesystem::remove_all(root);
}

// OD-589 (a): a forced stop kills the kept role as well.
TEST(ApplicationProcessSupervisor, AForcedStopKillsTheKeptRoleToo) {
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless, {"/bin/sh", "-c", "trap '' TERM; sleep 30"}, {}, false}},
      kStartId);
  supervisor.StartImmediate();
  ForceSignal force;
  force.Write();
  EXPECT_TRUE(supervisor.StopAll(force.fd, {}, core::ApplicationRole::kHeadless));
  EXPECT_FALSE(supervisor.IsRunning(core::ApplicationRole::kHeadless));
}

TEST(ApplicationProcessSupervisor, SendsEverySigtermBeforeWaitingForAnExit) {
  const auto root = TemporaryDirectory();
  const auto headless_termed = root / "headless.termed";
  const auto headless_ready = root / "headless.ready";
  const auto runner_ready = root / "runner.ready";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c",
         "trap ': > " + headless_termed.string() + "; exit 0' TERM; : > " +
             headless_ready.string() + "; while :; do sleep 0.05; done"},
        {},
        false},
       {core::ApplicationRole::kProgramRunner,
        {"/bin/sh", "-c",
         "trap 'while [ ! -e " + headless_termed.string() +
             " ]; do sleep 0.01; done; exit 0' TERM; : > " +
             runner_ready.string() + "; while :; do sleep 0.05; done"},
        {},
        false}},
      kStartId);
  supervisor.StartImmediate();
  ASSERT_TRUE(WaitForFile(headless_ready));
  ASSERT_TRUE(WaitForFile(runner_ready));
  // Forces only if the stop is still waiting after 10 s.
  const ForceSignal force;
  std::atomic<bool> stopped{false};
  std::thread second_request([&] {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!stopped.load() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!stopped.load()) force.Write();
  });
  testing::internal::CaptureStderr();
  const bool killed = supervisor.StopAll(force.fd, {});
  const auto log = testing::internal::GetCapturedStderr();
  stopped.store(true);
  second_request.join();
  EXPECT_FALSE(killed) << log;
  EXPECT_EQ(log.find("application_process_killed"), std::string::npos) << log;
  EXPECT_NE(log.find("application stop: program_runner exited pid="),
            std::string::npos);
  EXPECT_NE(log.find("application stop: headless exited pid="),
            std::string::npos);
  EXPECT_FALSE(supervisor.PollExit().has_value());
  std::filesystem::remove_all(root);
}

TEST(ApplicationProcessSupervisor, AForcedStopKillsWithoutSigterm) {
  const auto root = TemporaryDirectory();
  const auto order = root / "order";
  const auto ready = root / "runner.ready";
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kProgramRunner,
        {"/bin/sh", "-c",
         "trap 'echo program_runner >> " + order.string() +
             "; exit 0' TERM; : > " + ready.string() +
             "; while :; do sleep 0.05; done"},
        {},
        false}},
      kStartId);
  supervisor.StartImmediate();
  ASSERT_TRUE(WaitForFile(ready));
  const ForceSignal force;
  force.Write();
  int forced_calls = 0;
  EXPECT_TRUE(supervisor.StopAll(force.fd, [&] { ++forced_calls; }));
  EXPECT_EQ(forced_calls, 1);
  EXPECT_FALSE(std::filesystem::exists(order));
  EXPECT_FALSE(supervisor.PollExit().has_value());
  std::filesystem::remove_all(root);
}

TEST(ApplicationProcessSupervisor, AFailedExecRefusesTheLaunch) {
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kComposer, {"/nonexistent/composer"}, {}, false}},
      kStartId);
  EXPECT_THROW(supervisor.StartImmediate(), std::runtime_error);
  EXPECT_FALSE(supervisor.PollExit().has_value());
}

/// One socketpair (AF_UNIX, SOCK_SEQPACKET, close-on-exec), as the Manager
/// creates the urgent-control links (OD-541 (1)).
struct UrgentPair final {
  UrgentPair() {
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0)
      throw std::runtime_error("socketpair");
  }
  ~UrgentPair() {
    for (const int fd : fds)
      if (fd >= 0) ::close(fd);
  }
  UrgentPair(const UrgentPair &) = delete;
  UrgentPair &operator=(const UrgentPair &) = delete;
  /// Hands end 1 over (the caller owns it no more).
  int Release() { return std::exchange(fds[1], -1); }
  /// The next datagram on end 0, waiting at most 10 s (test bound only):
  /// "" at EOF, nullopt when nothing came.
  [[nodiscard]] std::optional<std::string> Receive() const {
    pollfd ready{fds[0], POLLIN, 0};
    if (::poll(&ready, 1, 10000) != 1) return std::nullopt;
    char bytes[64];
    const auto count = ::recv(fds[0], bytes, sizeof(bytes), MSG_DONTWAIT);
    if (count < 0) return std::nullopt;
    return std::string(bytes, static_cast<std::size_t>(count));
  }
  int fds[2]{-1, -1};
};

/// The fd numbers one shell child holds open, among `candidates`, one per
/// line, then its arguments.
std::string FdProbe(const std::filesystem::path &output,
                    const std::vector<int> &candidates) {
  std::string list;
  for (const int fd : candidates) list += std::to_string(fd) + " ";
  return "for fd in " + list + "; do [ -h /proc/$$/fd/$fd ] && echo open $fd; done > " +
         output.string() + "; printf '%s\\n' \"$@\" >> " + output.string() +
         "; echo \"urgent=${MANYFORGE_URGENT_FD:-none}\" >> " + output.string();
}

// OD-541 (1): each child gets its own urgent-control end only, at its number,
// named by MANYFORGE_URGENT_FD; every other end (close-on-exec) does not
// survive its exec. The supervisor closes its copy after the fork: the child's
// exit is then its peer's EOF.
TEST(ApplicationProcessSupervisor, HandsEachChildOnlyItsUrgentControlEnd) {
  const auto root = TemporaryDirectory();
  UrgentPair headless;
  UrgentPair engine;
  UrgentPair manager;  // the Manager's own link: never inherited
  const int headless_fd = headless.fds[1];
  const int engine_fd = engine.fds[1];
  const std::vector<int> candidates{headless.fds[0], headless_fd, engine.fds[0],
                                    engine_fd, manager.fds[0], manager.fds[1]};
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless,
        {"/bin/sh", "-c", FdProbe(root / "headless", candidates), "sh"}, {}, false},
       {core::ApplicationRole::kProgramRunner,
        {"/bin/sh", "-c", FdProbe(root / "engine", candidates), "sh"}, {}, true},
       {core::ApplicationRole::kComposer,
        {"/bin/sh", "-c", FdProbe(root / "composer", candidates), "sh"},
        {}, false}},
      kStartId);
  supervisor.HandOverUrgentControlFd(core::ApplicationRole::kHeadless, headless.Release());
  supervisor.HandOverUrgentControlFd(core::ApplicationRole::kProgramRunner,
                                     engine.Release());
  supervisor.StartImmediate();
  // EOF once the child exited: no other copy is left open.
  EXPECT_EQ(headless.Receive(), std::optional<std::string>(""));
  supervisor.StartAfterBaseline();
  EXPECT_EQ(engine.Receive(), std::optional<std::string>(""));
  for (int exits = 0; exits < 3; ++exits) {
    EXPECT_TRUE(WaitForExit(supervisor).has_value());
  }
  const auto expected = [&](const int fd) {
    return "open " + std::to_string(fd) +
           "\n--application-start-id\n3f9a00000000c0de\nurgent=" + std::to_string(fd) +
           "\n";
  };
  EXPECT_EQ(ReadFile(root / "headless"), expected(headless_fd));
  EXPECT_EQ(ReadFile(root / "engine"), expected(engine_fd));
  EXPECT_EQ(ReadFile(root / "composer"),
            "--application-start-id\n3f9a00000000c0de\nurgent=none\n");
  std::filesystem::remove_all(root);
}

// OD-541 (1): a launch that fails still closes the supervisor's copy, and an
// end whose role is not listed is closed at once: the peer sees EOF.
TEST(ApplicationProcessSupervisor, ClosesTheUrgentControlEndOnLaunchFailure) {
  UrgentPair headless_link;
  UrgentPair unlisted;
  ApplicationProcessSupervisor supervisor(
      {{core::ApplicationRole::kHeadless, {"/nonexistent/headless"}, {}, false}},
      kStartId);
  supervisor.HandOverUrgentControlFd(core::ApplicationRole::kHeadless,
                                     headless_link.Release());
  supervisor.HandOverUrgentControlFd(core::ApplicationRole::kProgramRunner,
                                     unlisted.Release());
  EXPECT_EQ(unlisted.Receive(), std::optional<std::string>(""));
  EXPECT_THROW(supervisor.StartImmediate(), std::runtime_error);
  EXPECT_EQ(headless_link.Receive(), std::optional<std::string>(""));
}

}  // namespace
}  // namespace manyforge::headless
