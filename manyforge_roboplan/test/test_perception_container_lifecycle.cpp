// OD-344 (OD-469 P2-4; spec 100 §6.7, §6.8): the execution host's client of
// the container starter against a fake starter socket (start, the exit as the
// process's exit, stop, typed refusals, the connection's loss, engine builds
// with their steps), and the perception adapter's container lifecycle against
// a fake starter: Prepare builds the engines then starts the container,
// Enable and Disable wait for the provider's report, the container's exit is
// the component's fault, Recover restarts it. ROS-free.

#include <manyforge_roboplan/container_starter_client.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/perception_component_adapter.hpp>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/external_text.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace manyforge::roboplan_backend {
namespace {

using content_identity::CanonicalValue;
using namespace std::chrono_literals;

constexpr const char *kContainerRow =
    R"({"image":"isaac-ros-perception-slim:5.0","launch":{"launch_file":"isaac_perception.launch.py",)"
    R"("package":"manyforge_perception_provider"},"template":"perception"})";

ContainerSpec Spec() { return ContainerSpec{content_identity::parse_canonical_json(kContainerRow)}; }

std::string Member(const CanonicalValue &value, const std::string_view name) {
  const auto *member = value.find_object_member(name);
  return member != nullptr && member->is_string() ? member->as_string() : std::string();
}

/// Waits (test only) until `done` holds or two seconds passed.
bool Eventually(const std::function<bool()> &done) {
  for (int i = 0; i < 2000; ++i) {
    if (done()) return true;
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

// ---------------------------------------------------------------------------
// A fake starter on a real Unix socket

class FakeStarterSocket final {
 public:
  /// Called per request with the request and the connection's writer.
  using Script = std::function<void(const CanonicalValue &, const std::function<void(std::string)> &)>;

  explicit FakeStarterSocket(Script script) : script_(std::move(script)) {
    static std::atomic<int> sockets{0};
    path_ = (std::filesystem::temp_directory_path() /
             ("mf_starter_" + std::to_string(::getpid()) + "_" + std::to_string(sockets++) + ".sock"))
                .string();
    std::filesystem::remove(path_);
    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof(address.sun_path), "%s", path_.c_str());
    EXPECT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    EXPECT_EQ(::listen(listen_fd_, 8), 0);
    acceptor_ = std::thread([this] { Accept(); });
  }

  ~FakeStarterSocket() {
    ::shutdown(listen_fd_, SHUT_RDWR);
    CloseConnections();
    acceptor_.join();
    for (auto &reader : readers_) reader.join();
    ::close(listen_fd_);
    for (const int fd : connections_) ::close(fd);
    std::filesystem::remove(path_);
  }

  [[nodiscard]] const std::string &path() const { return path_; }

  /// Writes one line to the latest connection (an event the starter sends
  /// later, e.g. a container's exit).
  void Send(const std::string &line) {
    int fd = -1;
    {
      const std::lock_guard lock(mutex_);
      if (!connections_.empty()) fd = connections_.back();
    }
    Write(fd, line);
  }

  void CloseConnections() {
    const std::lock_guard lock(mutex_);
    for (const int fd : connections_) ::shutdown(fd, SHUT_RDWR);
  }

  [[nodiscard]] std::vector<CanonicalValue> Requests() const {
    const std::lock_guard lock(mutex_);
    return requests_;
  }

 private:
  static void Write(const int fd, const std::string &line) {
    const auto data = line + "\n";
    if (fd >= 0) static_cast<void>(::send(fd, data.data(), data.size(), MSG_NOSIGNAL));
  }

  void Accept() {
    for (;;) {
      const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) return;
      const std::lock_guard lock(mutex_);
      connections_.push_back(fd);
      readers_.emplace_back([this, fd] { Read(fd); });
    }
  }

  void Read(const int fd) {
    std::string pending;
    char chunk[4096];
    for (;;) {
      const auto received = ::recv(fd, chunk, sizeof(chunk), 0);
      if (received <= 0) return;
      pending.append(chunk, static_cast<std::size_t>(received));
      for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
        const auto request = content_identity::parse_canonical_json(pending.substr(0, end));
        pending.erase(0, end + 1U);
        {
          const std::lock_guard lock(mutex_);
          requests_.push_back(request);
        }
        script_(request, [fd](std::string line) { Write(fd, line); });
      }
    }
  }

  Script script_;
  std::string path_;
  int listen_fd_{-1};
  std::thread acceptor_;
  mutable std::mutex mutex_;
  std::vector<int> connections_;
  std::vector<std::thread> readers_;
  std::vector<CanonicalValue> requests_;
};

std::string Response(const CanonicalValue &request, const std::string &outcome) {
  const auto id = std::to_string(static_cast<long long>(request.find_object_member("id")->as_number()));
  return R"({"id":)" + id + R"(,"outcome":")" + outcome + R"(","v":1})";
}

std::string Failed(const CanonicalValue &request, const std::string &code) {
  const auto id = std::to_string(static_cast<long long>(request.find_object_member("id")->as_number()));
  return R"({"error":{"code":")" + code + R"(","detail":"refused"},"id":)" + id +
         R"(,"outcome":"failed","v":1})";
}

/// The usual starter: accepts, then reports started / stopped / built.
void Usual(const CanonicalValue &request, const std::function<void(std::string)> &send) {
  const auto action = Member(request, "action");
  send(Response(request, "accepted"));
  if (action == "start")
    send(R"({"component_id":"cam","container":"manyforge-perception-cam","container_id":")" +
         std::string(64U, 'a') + R"(","event":"started","v":1})");
  else if (action == "stop")
    send(R"({"component_id":"cam","container":"manyforge-perception-cam","event":"stopped","v":1})");
  else if (action == "build_engines") {
    send(R"({"component_id":"cam","event":"progress","line":"building detector 1/2","v":1})");
    send(R"({"component_id":"cam","event":"progress","line":"building refine 2/2","v":1})");
    send(R"({"component_id":"cam","event":"engines_built","v":1})");
  }
}

ContainerRequest Request() {
  return ContainerRequest{"cam", Spec(),
                          {{"configuration", CanonicalValue(std::string("{}"))},
                           {"ros_namespace", CanonicalValue(std::string("/manyforge/cam"))}}};
}

TEST(ContainerStarterClient, StartsTheContainerAndReportsItsExitAsTheProcessExit) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  ASSERT_NE(process, nullptr);
  EXPECT_FALSE(process->exited().has_value());
  // The request carries the lane row's container as is and the values.
  const auto requests = starter.Requests();
  ASSERT_EQ(requests.size(), 1U);
  EXPECT_EQ(Member(requests[0], "action"), "start");
  EXPECT_EQ(Member(requests[0], "component_id"), "cam");
  EXPECT_EQ(*requests[0].find_object_member("container"), Spec().row);
  EXPECT_EQ(Member(*requests[0].find_object_member("values"), "ros_namespace"), "/manyforge/cam");
  // The exit is an event: a watcher is woken once by it (E6).
  std::atomic<int> woken{};
  const auto watch = std::make_shared<const std::function<void()>>([&] { ++woken; });
  process->watch_exit(watch);
  // The container dies: Docker's wait reported it, the starter sends it.
  starter.Send(R"({"component_id":"cam","container":"manyforge-perception-cam","event":"exited",)"
               R"("exit_code":137,"output_tail":"cuda error","requested":false,"v":1})");
  ASSERT_TRUE(Eventually([&] { return woken.load() == 1; }));
  ASSERT_TRUE(process->exited().has_value());
  // A watch after the exit is woken at once, on the caller's thread.
  int late = 0;
  process->watch_exit(std::make_shared<const std::function<void()>>([&] { ++late; }));
  EXPECT_EQ(late, 1);
  EXPECT_EQ(*process->exited(), "the container exited with code 137");
  EXPECT_EQ(process->output_tail().text, "cuda error");
  // Stop stops and removes it; nothing is reported after an ordered stop.
  EXPECT_TRUE(process->stop().ok());
  EXPECT_EQ(Member(starter.Requests().back(), "action"), "stop");
  EXPECT_FALSE(process->exited().has_value());
  EXPECT_TRUE(process->stop().ok());  // idempotent: no second request
  EXPECT_EQ(starter.Requests().size(), 2U);
}

// OD-653 (C): the starter removes an exited container; a failed removal
// arrives typed with the exit, and the exact-id stop still retires it.
TEST(ContainerStarterClient, AnExitedContainerThatCouldNotBeRemovedIsTyped) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  ASSERT_NE(process, nullptr);
  EXPECT_FALSE(process->exit_vendor_code().has_value());
  starter.Send(R"({"component_id":"cam","container":"manyforge-perception-cam",)"
               R"("error":{"code":"starter_container_remove_failed","detail":"busy"},"event":"exited",)"
               R"("exit_code":1,"output_tail":"","requested":false,"v":1})");
  ASSERT_TRUE(Eventually([&] { return process->exited().has_value(); }));
  EXPECT_EQ(process->exit_vendor_code(), std::optional<std::string>("starter_container_remove_failed"));
  EXPECT_TRUE(process->stop().ok());
  EXPECT_EQ(Member(starter.Requests().back(), "action"), "stop");
}

TEST(ContainerStarterClient, HandEyeStartedCanBeInterruptedBeforeReadiness) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  auto *handeye = dynamic_cast<IHandEyeProcess *>(process.get());
  ASSERT_NE(handeye, nullptr);
  EXPECT_EQ(handeye->Progress().port, 0U);
  std::stop_source interrupt;
  auto ready = std::async(std::launch::async, [&] { return handeye->WaitReady(interrupt.get_token()); });
  interrupt.request_stop();
  EXPECT_FALSE(ready.get());
  ASSERT_TRUE(process->stop().ok());
  const auto requests = starter.Requests();
  ASSERT_EQ(requests.size(), 2U);
  EXPECT_EQ(Member(*requests.back().find_object_member("values"), "container_id"), std::string(64U, 'a'));
}

TEST(ContainerStarterClient, HandEyePublishesTheBoundPortAndEveryCapture) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  auto *handeye = dynamic_cast<IHandEyeProcess *>(process.get());
  ASSERT_NE(handeye, nullptr);
  starter.Send(R"({"component_id":"cam","event":"handeye_ready","service_port":37211,"v":1})");
  ASSERT_TRUE(Eventually([&] { return handeye->Progress().port == 37211U; }));
  ASSERT_TRUE(handeye->WaitReady({}));
  for (int count = 0; count < 2; ++count)
    starter.Send(R"({"component_id":"cam","event":"handeye_status","status":"capture","v":1})");
  ASSERT_TRUE(Eventually([&] { return handeye->Progress().revision == 3U; }));
  EXPECT_EQ(handeye->Progress().status, "capture");
  EXPECT_TRUE(process->stop().ok());
}

TEST(ContainerStarterClient, HandEyeExitedBeforeReadyHasTypedFailureAndKeepsItsStopHandle) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  auto *handeye = dynamic_cast<IHandEyeProcess *>(process.get());
  ASSERT_NE(handeye, nullptr);
  starter.Send(R"({"component_id":"cam","event":"exited","exit_code":1,"output_tail":"bind failed","requested":false,"v":1})");
  ASSERT_TRUE(Eventually([&] { return process->exited().has_value(); }));
  try {
    static_cast<void>(handeye->WaitReady({}));
    FAIL() << "Readiness accepted after early exit";
  } catch (const ContainerStarterError &error) {
    EXPECT_EQ(error.code(), "starter_docker_failed");
    EXPECT_EQ(error.output_tail().text, "bind failed");
  }
  EXPECT_TRUE(process->stop().ok());
}

TEST(ContainerStarterClient, HandEyeReadinessFailureDoesNotLoseTheStartedHandle) {
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    Usual(request, send);
    if (Member(request, "action") == "start")
      send(R"({"component_id":"cam","error":{"code":"starter_docker_failed","detail":"logs lost"},)"
           R"("event":"start_failed","v":1})");
  });
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  auto *handeye = dynamic_cast<IHandEyeProcess *>(process.get());
  ASSERT_NE(handeye, nullptr);
  EXPECT_THROW(static_cast<void>(handeye->WaitReady({})), ContainerStarterError);
  ASSERT_TRUE(process->stop().ok());
  EXPECT_EQ(Member(*starter.Requests().back().find_object_member("values"), "container_id"),
            std::string(64U, 'a'));
}

TEST(ContainerStarterClient, ARequestedStopsExitIsNotAFault) {
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    Usual(request, send);
    if (Member(request, "action") == "stop")
      send(R"({"component_id":"cam","container":"manyforge-perception-cam","event":"exited",)"
           R"("exit_code":143,"output_tail":"","requested":true,"v":1})");
  });
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  EXPECT_TRUE(process->stop().ok());
  EXPECT_FALSE(process->exited().has_value());
}

TEST(ContainerStarterClient, AStopRefusalOrFailedEventCanBeRetriedExplicitly) {
  for (const bool refused : {false, true}) {
    int stops = 0;
    FakeStarterSocket starter([&](const CanonicalValue &request, const auto &send) {
      if (Member(request, "action") != "stop" || ++stops != 1) {
        Usual(request, send);
      } else if (refused) {
        send(Failed(request, "starter_request_invalid"));
      } else {
        send(Response(request, "accepted"));
        send(R"({"component_id":"cam","container":"manyforge-perception-cam",)"
             R"("error":{"code":"starter_docker_failed","detail":"cannot remove"},"event":"stop_failed","v":1})");
      }
    });
    auto process = UnixContainerStarter(starter.path()).Start(Request());
    const auto failed = process->stop();
    ASSERT_FALSE(failed.ok());
    EXPECT_EQ(failed.error().code, "component_process_stop_failed");
    const auto *details = core::DetailsOf<link::ErrorDetailsComponentFaultT>(failed.error());
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->vendor_code, refused ? "starter_request_invalid" : "starter_docker_failed");
    ASSERT_NE(failed.error().external_text, nullptr);
    EXPECT_EQ(failed.error().external_text->text, refused ? "refused" : "cannot remove");
    ASSERT_EQ(starter.Requests().size(), 2U);

    EXPECT_TRUE(process->stop().ok());
    ASSERT_EQ(starter.Requests().size(), 3U);
  }
}

TEST(ContainerStarterClient, DroppingAFailedStopDoesNotRequestItAgain) {
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    if (Member(request, "action") == "stop")
      send(Failed(request, "starter_request_invalid"));
    else
      Usual(request, send);
  });
  auto process = UnixContainerStarter(starter.path()).Start(Request());
  EXPECT_FALSE(process->stop().ok());
  process.reset();
  EXPECT_EQ(starter.Requests().size(), 2U);
}

TEST(ContainerStarterClient, DestroyingARunningContainerRequestsItsStopWithoutWaiting) {
  // The starter accepts the start but never answers the stop: a destructor
  // that waited would hang here.
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    if (Member(request, "action") == "start") Usual(request, send);
  });
  {
    auto process = UnixContainerStarter(starter.path()).Start(Request());
  }
  ASSERT_TRUE(Eventually([&] { return starter.Requests().size() == 2U; }));
  EXPECT_EQ(Member(starter.Requests().back(), "action"), "stop");
}

TEST(ContainerStarterClient, ARefusalAndAFailedStartAreTyped) {
  FakeStarterSocket refused([](const CanonicalValue &request, const auto &send) {
    send(Failed(request, "starter_image_not_allowed"));
  });
  try {
    static_cast<void>(UnixContainerStarter(refused.path()).Start(Request()));
    FAIL() << "the refusal was not reported";
  } catch (const ContainerStarterError &error) {
    EXPECT_EQ(error.code(), "starter_image_not_allowed");
  }
  FakeStarterSocket in_use([](const CanonicalValue &request, const auto &send) {
    send(Response(request, "accepted"));
    send(R"({"component_id":"cam","container":"manyforge-perception-cam","error":{"code":)"
         R"("starter_container_name_in_use","detail":"leftover"},"event":"start_failed","v":1})");
  });
  try {
    static_cast<void>(UnixContainerStarter(in_use.path()).Start(Request()));
    FAIL() << "the failed start was not reported";
  } catch (const ContainerStarterError &error) {
    EXPECT_EQ(error.code(), "starter_container_name_in_use");
    EXPECT_EQ(error.detail(), "leftover");
  }
}

TEST(ContainerStarterClient, NoStarterIsUnreachable) {
  const auto missing = (std::filesystem::temp_directory_path() / "mf_no_starter.sock").string();
  std::filesystem::remove(missing);
  try {
    static_cast<void>(UnixContainerStarter(missing).Start(Request()));
    FAIL() << "no starter was not reported";
  } catch (const ContainerStarterError &error) {
    EXPECT_EQ(error.code(), "starter_unreachable");
  }
}

TEST(ContainerStarterClient, ALostConnectionReadsAsTheContainersExit) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  auto process = client.Start(Request());
  std::atomic<int> woken{};
  const auto watch = std::make_shared<const std::function<void()>>([&] { ++woken; });
  process->watch_exit(watch);
  starter.CloseConnections();  // the starter went away: the exit can't be observed any more
  ASSERT_TRUE(Eventually([&] { return woken.load() == 1; }));
  ASSERT_TRUE(process->exited().has_value());
  EXPECT_NE(process->exited()->find("connection ended"), std::string::npos);
  // The explicitly requested Stop reconnects to address the same occurrence.
  ASSERT_EQ(starter.Requests().size(), 1U);
  EXPECT_TRUE(process->stop().ok());
  const auto requests = starter.Requests();
  ASSERT_EQ(requests.size(), 2U);
  EXPECT_EQ(Member(*requests.back().find_object_member("values"), "container_id"), std::string(64U, 'a'));
}

TEST(ContainerStarterClient, LosingThePeerDuringStopDoesNotResendUntilExplicitStop) {
  std::atomic<FakeStarterSocket *> endpoint{nullptr};
  std::atomic<int> stops{};
  FakeStarterSocket starter([&](const CanonicalValue &request, const auto &send) {
    if (Member(request, "action") == "stop" && ++stops == 1) {
      send(Response(request, "accepted"));
      endpoint.load()->CloseConnections();
    } else {
      Usual(request, send);
    }
  });
  endpoint.store(&starter);
  auto process = UnixContainerStarter(starter.path()).Start(Request());
  const auto failed = process->stop();
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "component_process_stop_failed");
  const auto *details = core::DetailsOf<link::ErrorDetailsComponentFaultT>(failed.error());
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->vendor_code, "starter_connection_lost");
  ASSERT_EQ(starter.Requests().size(), 2U);
  EXPECT_TRUE(process->stop().ok());
  const auto requests = starter.Requests();
  ASSERT_EQ(requests.size(), 3U);
  EXPECT_EQ(Member(*requests.back().find_object_member("values"), "container_id"), std::string(64U, 'a'));
}

TEST(ContainerStarterClient, AnEngineBuildReportsItsStepsAndItsResult) {
  FakeStarterSocket starter(Usual);
  UnixContainerStarter client(starter.path());
  std::vector<std::string> steps;
  EXPECT_TRUE(client.BuildEngines(Request(), [&](std::string line) { steps.push_back(std::move(line)); },
                                  {}));
  EXPECT_EQ(steps, (std::vector<std::string>{"building detector 1/2", "building refine 2/2"}));
  EXPECT_EQ(Member(starter.Requests()[0], "action"), "build_engines");
}

TEST(ContainerStarterClient, AFailedEngineBuildIsTyped) {
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    send(Response(request, "accepted"));
    send(R"({"component_id":"cam","error":{"code":"starter_docker_failed","detail":"exit 2"},)"
         R"("event":"engines_failed","exit_code":2,"output_tail":")" +
         std::string(1200U, 'x') + R"(engine binding mismatch","v":1})");
  });
  try {
    static_cast<void>(UnixContainerStarter(starter.path()).BuildEngines(Request(), {}, {}));
    FAIL() << "the failed build was not reported";
  } catch (const ContainerStarterError &error) {
    EXPECT_EQ(error.code(), "starter_docker_failed");
    EXPECT_EQ(error.detail(), "exit 2");
    EXPECT_TRUE(error.output_tail().cut);
    EXPECT_LE(error.output_tail().text.size(), link::kExternalTextBytes);
    EXPECT_TRUE(error.output_tail().text.ends_with("engine binding mismatch"));
  }
}

TEST(ContainerStarterClient, AStopEndsTheWaitForTheEngines) {
  FakeStarterSocket starter([](const CanonicalValue &request, const auto &send) {
    send(Response(request, "accepted"));  // the build runs on
  });
  std::stop_source stop;
  std::thread stopper([&] {
    std::this_thread::sleep_for(20ms);
    stop.request_stop();
  });
  EXPECT_FALSE(UnixContainerStarter(starter.path()).BuildEngines(Request(), {}, stop.get_token()));
  stopper.join();
}

// ---------------------------------------------------------------------------
// The lane row

TEST(PerceptionContainerRow, ARowNamesExactlyOneProvider) {
  const std::string common =
      R"("adapter":"perception","failed_mark_match_tolerance_m":0.01,"max_instances":8,)"
      R"("observe_time_limit_s":120,"order_policy":"best_score","reuse_policy":"none",)"
      R"("workpiece_model":{"class_names":["capped"],"meshes":[{"class_names":["capped"],)"
      R"("mesh_id":"capped","mesh_resource_uri":"meshes/m.obj",)"
      R"("symmetry":{"continuous_axes":[],"discrete_rotations_xyzw":[[0,0,0,1]]}}],)"
      R"("model_id":"giotto_marker","model_revision":"r1"})";
  const auto container = content_identity::parse_canonical_json(
      std::string(R"({"adapter":"perception","container":)") + kContainerRow +
      common.substr(std::string(R"("adapter":"perception")").size()) + "}");
  const auto settings =
      perception_settings(container, "cam", "isaac", "cell", "world", "/run/m", "/run/a/c.json");
  ASSERT_TRUE(settings.container.has_value());
  EXPECT_EQ(settings.container->row, Spec().row);
  EXPECT_TRUE(settings.provider_package.empty());
  EXPECT_EQ(settings.configuration_json.find("container"), std::string::npos);
  const auto neither = content_identity::parse_canonical_json("{" + common + "}");
  EXPECT_THROW(static_cast<void>(perception_settings(neither, "cam", "isaac", "cell", "world",
                                                     "/run/m", "/run/a/c.json")),
               std::invalid_argument);
  const auto bad = content_identity::parse_canonical_json(R"({"container":{"image":"x:1"}})");
  EXPECT_THROW(static_cast<void>(container_spec(bad)), std::invalid_argument);
  EXPECT_FALSE(container_spec(content_identity::parse_canonical_json("{}")).has_value());
}

// ---------------------------------------------------------------------------
// The adapter's container lifecycle

class FakeContainer final : public IComponentProcess {
 public:
  core::Result<void> stop() override {
    ++stop_attempts;
    if (stop_error) return core::Result<void>::Err(*stop_error);
    *stopped = true;
    if (during_stop) during_stop();
    return core::Result<void>::Ok();
  }
  std::optional<std::string> exited() override {
    ++exit_reads;
    const std::lock_guard lock(mutex);
    return exit_reason;
  }
  core::ExternalText output_tail() const override {
    core::ExternalText output;
    output.text = "tail";
    return output;
  }
  // As the starter client: the exit wakes the watchers once, outside the
  // lock; a watch after the exit is woken at once.
  void watch_exit(std::weak_ptr<const std::function<void()>> on_exit) override {
    {
      const std::lock_guard lock(mutex);
      if (!exit_reason) {
        watchers.push_back(std::move(on_exit));
        return;
      }
    }
    if (const auto call = on_exit.lock()) (*call)();
  }
  void Exit(std::string reason) {
    std::vector<std::weak_ptr<const std::function<void()>>> woken;
    {
      const std::lock_guard lock(mutex);
      exit_reason = std::move(reason);
      woken.swap(watchers);
    }
    for (const auto &watcher : woken)
      if (const auto call = watcher.lock()) (*call)();
  }
  std::size_t Watchers() {
    const std::lock_guard lock(mutex);
    return watchers.size();
  }
  /// Shared with the starter: Prepare and Recover destroy the container they
  /// replace, and a test reads its stop afterwards.
  std::shared_ptr<std::atomic<bool>> stopped = std::make_shared<std::atomic<bool>>(false);
  std::function<void()> during_stop;
  int stop_attempts{};
  std::optional<core::ErrorDTO> stop_error;
  std::atomic<int> exit_reads{};
  mutable std::mutex mutex;
  std::optional<std::string> exit_reason;
  std::vector<std::weak_ptr<const std::function<void()>>> watchers;
};

class FakeStarter final : public IContainerStarter {
 public:
  std::unique_ptr<IComponentProcess> Start(const ContainerRequest &request) override {
    starts.push_back(request);
    auto container = std::make_unique<FakeContainer>();
    containers.push_back(container.get());
    stops.push_back(container->stopped);
    if (on_start) on_start();
    return container;
  }
  bool BuildEngines(const ContainerRequest &request, std::function<void(std::string)> progress,
                    std::stop_token) override {
    builds.push_back(request);
    progress("building detector 1/2");
    if (during_build) during_build();
    if (build_error) throw *build_error;
    return build_result;
  }
  std::vector<ContainerRequest> starts;
  std::vector<ContainerRequest> builds;
  /// The started containers; one that Prepare or Recover replaced is destroyed
  /// (its stop is read through `stops`).
  std::vector<FakeContainer *> containers;
  std::vector<std::shared_ptr<std::atomic<bool>>> stops;
  std::function<void()> during_build;
  /// The started provider's first report (Rig: provider n echoes "not
  /// accepting" as it starts).
  std::function<void()> on_start;
  std::optional<ContainerStarterError> build_error;
  bool build_result{true};
};

class FakeLink final : public IPerceptionActionLink {
 public:
  std::unique_ptr<IPerceptionGoalHandle> Send(const PerceptionGoal &,
                                              std::function<void(PerceptionAnswer)>, OnCapture) override {
    return nullptr;
  }
  void SetEnabled(const bool value) override { enabled.push_back(value); }
  // As the ROS link: an echo carries its publisher (the provider process);
  // a retired publisher's echo never counts. Every read is counted.
  bool Accepting() const override {
    ++reads;
    return accepting && publisher != retired;
  }
  std::optional<std::string> ConfigurationInvalid() const override {
    ++reads;
    if (!invalid || publisher == retired) return std::nullopt;
    const std::lock_guard lock(mutex);
    return invalid_reason;
  }
  bool Reported() const override {
    ++reads;
    return !awaiting && !invalid && publisher != retired;
  }
  bool AwaitingCamera() const override {
    ++reads;
    return awaiting && publisher != retired;
  }
  bool ServerReady() const override {
    ++reads;
    return server_ready;
  }
  void ForgetReport() noexcept override { retired = publisher.load(); }
  // As the ROS link: one watch, replaced by the next; woken by each echo and
  // each graph change.
  void WatchReport(std::weak_ptr<const std::function<void()>> on_report) override {
    const std::lock_guard lock(mutex);
    watch = std::move(on_report);
    ++watches;
  }
  void AwaitCamera(const int from) {
    invalid = false;
    accepting = false;
    awaiting = true;
    publisher = from;
    Wake();
  }
  void Echo(const bool value, const int from) {
    publisher = from;
    invalid = false;
    awaiting = false;
    accepting = value;
    Wake();
  }
  /// OD-477: the provider reports its configuration invalid.
  void ReportInvalid(std::string reason, const int from) {
    {
      const std::lock_guard lock(mutex);
      invalid_reason = std::move(reason);
    }
    publisher = from;
    accepting = false;
    awaiting = false;
    invalid = true;
    Wake();
  }
  /// The graph observer reports the server match or loss.
  void Discover(bool ready = true) {
    server_ready = ready;
    Wake();
  }
  void Wake() {
    std::weak_ptr<const std::function<void()>> current;
    {
      const std::lock_guard lock(mutex);
      current = watch;
    }
    if (const auto call = current.lock()) (*call)();
  }
  bool Watched() const {
    const std::lock_guard lock(mutex);
    return !watch.expired();
  }
  std::vector<bool> enabled;
  std::atomic<bool> accepting{};
  std::atomic<bool> awaiting{};
  std::atomic<int> publisher{};
  std::atomic<int> retired{-1};
  std::atomic<bool> server_ready{};
  std::atomic<bool> invalid{};
  mutable std::atomic<int> reads{};
  std::atomic<int> watches{};
  mutable std::mutex mutex;
  std::string invalid_reason;
  std::weak_ptr<const std::function<void()>> watch;
};

class FakeTransforms final : public IPerceptionTransforms {
 public:
  std::unique_ptr<IPerceptionTransformWait> AwaitTransform(
      const std::string &, const std::string &, std::int64_t,
      std::function<void(std::optional<PerceptionTransform>)> done) override {
    done(PerceptionTransform{});
    return nullptr;
  }
};

PerceptionSettings ContainerSettings() {
  PerceptionSettings settings;
  settings.component_id = "cam";
  settings.lane = "isaac";
  settings.container = Spec();
  settings.model_id = "giotto_marker";
  settings.model_revision = "r1";
  settings.class_names = {"capped"};
  settings.class_mesh = {0U};
  settings.max_instances = 4U;
  settings.failed_mark_match_tolerance_m = 0.01;
  settings.observe_time_limit = 1s;
  settings.configuration_json = R"({"max_instances":4})";
  settings.cell_id = "cell";
  settings.cell_frame_id = "world";
  settings.manager_run_root = "/run/manager";
  settings.configuration_file = "/run/unused/configuration.json";
  return settings;
}

struct Rig {
  explicit Rig(PerceptionSettings settings = ContainerSettings())
      : requests(std::make_shared<PerceptionRequests>(
            std::move(settings), link, std::make_shared<FakeTransforms>())) {}
  std::shared_ptr<FakeLink> link = std::make_shared<FakeLink>();
  std::shared_ptr<PerceptionRequests> requests;
  std::shared_ptr<FakeStarter> starter = std::make_shared<FakeStarter>();
  // Provider n (the n-th container) reports "not accepting" as it starts,
  // which ends Prepare's wait (OD-478 Q2).
  bool echo_on_start = [this] {
    starter->on_start = [this] {
      if (echo_on_start) link->Echo(false, static_cast<int>(starter->starts.size()));
    };
    return true;
  }();
  PerceptionComponentAdapter adapter{
      "/manyforge/cam",
      [](const ComponentProcessCommand &) -> std::unique_ptr<IComponentProcess> {
        ADD_FAILURE() << "a container lane never launches a host process";
        return nullptr;
      },
      requests, starter};

  /// Runs `action` on its own thread and returns once it has set its report
  /// watch (the events a test then sends wake its wait).
  std::future<core::ActionResult> Start(const core::ComponentAction action,
                                        const std::stop_token stop = {}) {
    const int before = link->watches.load();
    auto run = std::async(std::launch::async,
                          [this, action, stop] { return adapter.Run(action, stop); });
    EXPECT_TRUE(Eventually([&] { return link->watches.load() > before; }));
    return run;
  }
  /// The running action still waits after 100 ms (it did not end on what
  /// was sent so far).
  static bool StillWaiting(std::future<core::ActionResult> &run) {
    return run.wait_for(100ms) == std::future_status::timeout;
  }
  static core::ActionResult Finish(std::future<core::ActionResult> &run) {
    EXPECT_EQ(run.wait_for(5s), std::future_status::ready);
    return run.get();
  }
};

TEST(PerceptionContainerLifecycle, PrepareBuildsTheEnginesThenStartsTheContainer) {
  Rig rig;
  std::vector<core::ComponentDetail> during;
  rig.starter->during_build = [&] { during = rig.adapter.State(1).details; };
  const auto prepared = rig.adapter.Run(core::ComponentAction::kPrepare, {});
  EXPECT_EQ(prepared.outcome, core::ActionOutcome::kSucceeded);
  // The builder's line is the component's detail while it builds, then gone.
  ASSERT_EQ(during.size(), 1U);
  EXPECT_EQ(during[0].name, "engine_build");
  EXPECT_EQ(during[0].value, "building detector 1/2");
  EXPECT_TRUE(rig.adapter.State(2).details.empty());
  ASSERT_EQ(rig.starter->builds.size(), 1U);
  ASSERT_EQ(rig.starter->starts.size(), 1U);
  EXPECT_EQ(rig.starter->builds[0].component_id, "cam");
  EXPECT_EQ(Member(CanonicalValue(rig.starter->builds[0].values), "configuration"),
            R"({"max_instances":4})");
  EXPECT_EQ(Member(CanonicalValue(rig.starter->starts[0].values), "ros_namespace"), "/manyforge/cam");
  EXPECT_EQ(rig.adapter.State(3).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(rig.link->enabled, std::vector<bool>{false});  // started disabled (OD-466 (8))
}

TEST(PerceptionContainerLifecycle, AFailedBuildFailsPrepareWithTheStartersCode) {
  Rig rig;
  core::ExternalText output;
  output.text = "engine binding mismatch";
  output.cut = true;
  rig.starter->build_error = ContainerStarterError(
      "starter_docker_failed", "the engine builder exited with 2", output);
  const auto prepared = rig.adapter.Run(core::ComponentAction::kPrepare, {});
  EXPECT_EQ(prepared.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_EQ(prepared.error->code, "component_process_start_failed");
  EXPECT_EQ(prepared.error->vendor_code, std::optional<std::string>("starter_docker_failed"));
  ASSERT_TRUE(prepared.error->external_text.has_value());
  EXPECT_EQ(prepared.error->external_text->text, "the engine builder exited with 2\nengine binding mismatch");
  EXPECT_TRUE(prepared.error->external_text->cut);
  EXPECT_TRUE(rig.starter->starts.empty());
  const auto state = rig.adapter.State(1);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kNotPrepared);
  EXPECT_TRUE(state.details.empty());
}

TEST(PerceptionContainerLifecycle, AStopEndsTheWaitForTheEngines) {
  Rig rig;
  rig.starter->build_result = false;
  const auto prepared = rig.adapter.Run(core::ComponentAction::kPrepare, {});
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_EQ(prepared.error->code, "component_action_interrupted_by_stop");
  EXPECT_TRUE(rig.starter->starts.empty());
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kNotPrepared);
}

TEST(PerceptionContainerLifecycle, EnableWaitsUntilTheProviderAcceptsWithItsServerDiscovered) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto enabling = rig.Start(core::ComponentAction::kEnable);
  rig.link->Echo(true, 1);  // the echo first
  EXPECT_TRUE(Rig::StillWaiting(enabling));
  rig.link->Discover();  // then the server is discovered
  EXPECT_EQ(Rig::Finish(enabling).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kEnabled);
  auto disabling = rig.Start(core::ComponentAction::kDisable);
  EXPECT_TRUE(Rig::StillWaiting(disabling));
  rig.link->Echo(false, 1);
  EXPECT_EQ(Rig::Finish(disabling).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(rig.adapter.State(2).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(rig.link->enabled, (std::vector<bool>{false, true, false}));
}

TEST(PerceptionContainerLifecycle, AnEnableEndsWhenTheContainerExitsAndWithdrawsItsFlag) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto enabling = rig.Start(core::ComponentAction::kEnable);
  rig.starter->containers.back()->Exit("the container exited with code 1");
  const auto enabled = Rig::Finish(enabling);
  ASSERT_TRUE(enabled.error.has_value());
  EXPECT_EQ(enabled.error->code, "component_action_result_not_observed");
  EXPECT_EQ(rig.link->enabled.back(), false);
}

TEST(PerceptionContainerLifecycle, AStopInterruptsTheEnable) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  std::stop_source stop;
  auto enabling = rig.Start(core::ComponentAction::kEnable, stop.get_token());
  stop.request_stop();
  const auto enabled = Rig::Finish(enabling);
  ASSERT_TRUE(enabled.error.has_value());
  EXPECT_EQ(enabled.error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(rig.link->enabled.back(), false);
}

TEST(PerceptionContainerLifecycle, TheContainersExitIsTheFaultAndRecoverRestartsIt) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto *first = rig.starter->containers.back();
  first->Exit("the container exited with code 137");
  const auto faulted = rig.adapter.State(1);
  EXPECT_EQ(faulted.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(static_cast<bool>(faulted.fault));
  EXPECT_EQ(faulted.fault->code, core::FaultCode::kProcessExited);
  ASSERT_TRUE(faulted.fault->external_text.has_value());
  EXPECT_EQ(faulted.fault->external_text->text, "tail");
  EXPECT_EQ(rig.adapter.Run(core::ComponentAction::kEnable, {}).error->code, "component_not_prepared");
  // Recover: the exited container is stopped (removed), engines checked, a
  // new one started.
  EXPECT_EQ(rig.adapter.Run(core::ComponentAction::kRecover, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(*rig.starter->stops.front());
  EXPECT_EQ(rig.starter->builds.size(), 2U);
  EXPECT_EQ(rig.starter->starts.size(), 2U);
  EXPECT_EQ(rig.adapter.State(2).lifecycle, core::ComponentLifecycle::kPrepared);
}

TEST(PerceptionContainerLifecycle, StateDuringContainerStopKeepsAnUnrequestedExit) {
  for (const bool already_exited : {false, true}) {
    Rig rig;
    ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
              core::ActionOutcome::kSucceeded);
    auto *provider = rig.starter->containers.back();
    // The starter only reports an exit reason for an unrequested exit.
    if (already_exited) provider->Exit("the container exited with code 137");
    bool read = false;
    provider->during_stop = [&] {
      const auto state = rig.adapter.State(1);
      read = true;
      EXPECT_EQ(static_cast<bool>(state.fault), already_exited);
      if (state.fault) {
        EXPECT_EQ(state.fault->code, core::FaultCode::kProcessExited);
      }
    };
    ASSERT_TRUE(rig.adapter.RetireProcess().ok());
    EXPECT_TRUE(read);
  }
}

TEST(PerceptionContainerLifecycle, RetirementStopsWithoutPreparingANewGeneration) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  const auto generation = rig.requests->PreparedGeneration();
  rig.requests->SetEnabled(true);
  rig.link->Echo(true, 1);
  ASSERT_TRUE(rig.requests->Availability().enabled);
  const auto published = rig.link->enabled.size();
  ASSERT_TRUE(rig.adapter.RetireProcess().ok());
  EXPECT_TRUE(rig.adapter.RetireProcess().ok());
  EXPECT_EQ(rig.link->enabled.size(), published);
  EXPECT_TRUE(*rig.starter->stops.front());
  EXPECT_FALSE(rig.requests->Availability().enabled);
  EXPECT_EQ(rig.requests->PreparedGeneration(), generation);
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kNotPrepared);
}

TEST(PerceptionContainerLifecycle, FailedStopRetainsTheProviderUntilAnExplicitRecover) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto *original = rig.starter->containers.front();
  link::ErrorDetailsComponentFaultT details;
  details.vendor_code = "starter_connection_lost";
  original->stop_error = core::MakeError("component_process_stop_failed", std::move(details));
  core::SetExternalText(*original->stop_error, "connection closed before confirming Stop");
  const auto generation = rig.requests->PreparedGeneration();

  const auto failed = rig.adapter.Run(core::ComponentAction::kRecover, {});
  ASSERT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.error->code, "component_process_stop_failed");
  EXPECT_EQ(failed.error->vendor_code, "starter_connection_lost");
  const auto state = rig.adapter.State(1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessStopFailed);
  EXPECT_EQ(state.fault->vendor_code, "starter_connection_lost");
  ASSERT_TRUE(failed.error->external_text);
  EXPECT_EQ(state.fault->external_text, failed.error->external_text);
  EXPECT_EQ(rig.requests->PreparedGeneration(), generation);
  EXPECT_FALSE(rig.requests->Availability().enabled);
  EXPECT_FALSE(rig.adapter.RetireProcess().ok());
  ASSERT_EQ(rig.starter->starts.size(), 1U);
  EXPECT_FALSE(*rig.starter->stops.front());

  for (const auto action : {core::ComponentAction::kPrepare, core::ComponentAction::kEnable}) {
    const auto blocked = rig.adapter.Run(action, {});
    ASSERT_TRUE(blocked.error);
    EXPECT_EQ(blocked.error->code, "component_process_stop_failed");
  }
  EXPECT_EQ(rig.adapter.Run(core::ComponentAction::kDisable, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(original->stop_attempts, 1);
  EXPECT_EQ(rig.starter->builds.size(), 1U);
  EXPECT_EQ(rig.starter->starts.size(), 1U);

  original->stop_error.reset();
  EXPECT_EQ(rig.adapter.Run(core::ComponentAction::kRecover, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(*rig.starter->stops.front());
  EXPECT_EQ(rig.starter->starts.size(), 2U);
  EXPECT_EQ(rig.requests->PreparedGeneration(), generation + 1U);
  EXPECT_FALSE(rig.adapter.State(2).fault);
}

TEST(PerceptionContainerLifecycle, AfterRecoverOnlyTheNewProvidersEchoCompletesEnable) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  rig.link->server_ready = true;
  auto enabling = rig.Start(core::ComponentAction::kEnable);
  rig.link->Echo(true, 1);  // provider 1 accepts
  ASSERT_EQ(Rig::Finish(enabling).outcome, core::ActionOutcome::kSucceeded);
  // Provider 1 crashes; its latched echo stays true in the link.
  rig.starter->containers.back()->Exit("the container exited with code 139");
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kRecover, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(rig.link->Accepting());
  // A late latched sample of provider 1 arrives, then provider 2 echoes.
  auto again = rig.Start(core::ComponentAction::kEnable);
  rig.link->Echo(true, 1);
  EXPECT_TRUE(Rig::StillWaiting(again));  // not completed on provider 1's echo
  rig.link->Echo(true, 2);
  EXPECT_EQ(Rig::Finish(again).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kEnabled);
}

// OD-477: a provider that reports its configuration invalid keeps running; the
// Enable fails `perception_configuration_invalid` with its reason and
// withdraws its flag; the report is a component fault (OD-478 Q3); after
// Recover the retired report no longer counts.
TEST(PerceptionContainerLifecycle, AnInvalidConfigurationReportFailsTheEnable) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto enabling = rig.Start(core::ComponentAction::kEnable);
  EXPECT_TRUE(Rig::StillWaiting(enabling));
  rig.link->ReportInvalid("the RF-DETR-Seg outputs have inconsistent shapes", 1);
  const auto enabled = Rig::Finish(enabling);
  EXPECT_EQ(enabled.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(enabled.error.has_value());
  EXPECT_EQ(enabled.error->code, "perception_configuration_invalid");
  ASSERT_TRUE(enabled.error->external_text.has_value());
  EXPECT_EQ(enabled.error->external_text->text, "the RF-DETR-Seg outputs have inconsistent shapes");
  EXPECT_EQ(rig.link->enabled.back(), false);
  // The provider keeps running; the component faults until Recover.
  const auto state = rig.adapter.State(1);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(static_cast<bool>(state.fault));
  EXPECT_EQ(state.fault->code, core::FaultCode::kConfigurationInvalid);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  ASSERT_TRUE(state.fault->external_text.has_value());
  EXPECT_EQ(state.fault->external_text->text, "the RF-DETR-Seg outputs have inconsistent shapes");
  EXPECT_FALSE(*rig.starter->containers.back()->stopped);
  // Recover restarts it; the old report is retired and provider 2 accepts.
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kRecover, {}).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(rig.link->ConfigurationInvalid().has_value());
  rig.link->server_ready = true;
  auto again = rig.Start(core::ComponentAction::kEnable);
  rig.link->Echo(true, 2);
  EXPECT_EQ(Rig::Finish(again).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(static_cast<bool>(rig.adapter.State(2).fault));
}

// Bound a failing test without leaving a blocked action's future at destruction.
void ExpectCameraAction(Rig &rig, core::ComponentAction action, int bootstrap = 0) {
  std::stop_source stop;
  auto pending = rig.Start(action, stop.get_token());
  if (bootstrap) rig.link->AwaitCamera(bootstrap);
  if (pending.wait_for(5s) != std::future_status::ready) stop.request_stop();
  EXPECT_EQ(Rig::Finish(pending).outcome, core::ActionOutcome::kSucceeded);
}

TEST(PerceptionContainerLifecycle, CameraBootstrapDoesNotHoldPrepareEnableOrRecover) {
  for (const auto lane : {"isaac", "real"}) {
    SCOPED_TRACE(lane);
    auto settings = ContainerSettings();
    settings.lane = lane;
    const bool match_first = settings.lane == "real";
    Rig rig(std::move(settings));
    rig.echo_on_start = false;
    ExpectCameraAction(rig, core::ComponentAction::kPrepare, 1);
    const auto prepared = rig.adapter.State(1);
    EXPECT_EQ(prepared.lifecycle, core::ComponentLifecycle::kPrepared);
    ASSERT_TRUE(prepared.reason);
    EXPECT_EQ(prepared.reason->code, "perception_camera_unavailable");
    EXPECT_FALSE(prepared.fault);
    EXPECT_FALSE(rig.requests->Availability().enabled);
    ExpectCameraAction(rig, core::ComponentAction::kEnable);
    const auto waiting = [&] {
      const auto state = rig.adapter.State(2);
      EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
      ASSERT_TRUE(state.reason);
      EXPECT_EQ(state.reason->code, "perception_camera_unavailable");
      EXPECT_FALSE(state.fault);
    };
    waiting();
    // The sequencer can first report disabled. Exercise both orders of the
    // subsequent accepting report and the action server match.
    rig.link->Echo(false, 2);
    waiting();
    if (match_first) rig.link->Discover();
    else rig.link->Echo(true, 2);
    waiting();
    if (match_first) rig.link->Echo(true, 2);
    else rig.link->Discover();
    const auto ready = rig.adapter.State(3);
    EXPECT_EQ(ready.lifecycle, core::ComponentLifecycle::kEnabled);
    EXPECT_FALSE(ready.reason);
    EXPECT_FALSE(ready.fault);
    EXPECT_EQ(rig.link->enabled, (std::vector<bool>{false, true}));
    EXPECT_EQ(rig.starter->starts.size(), 1U);
    rig.link->Discover(false);
    waiting();
    rig.link->Discover();
    EXPECT_FALSE(rig.adapter.State(4).reason);

    ExpectCameraAction(rig, core::ComponentAction::kRecover, 3);
    EXPECT_EQ(rig.adapter.State(4).lifecycle, core::ComponentLifecycle::kPrepared);
    EXPECT_TRUE(rig.adapter.State(4).reason);
    rig.link->Echo(false, 4);
    EXPECT_FALSE(rig.adapter.State(5).reason);
    EXPECT_FALSE(rig.requests->Availability().enabled);
  }
}

TEST(PerceptionContainerLifecycle, DisableDuringBootstrapWithdrawsTheLatchedEnable) {
  Rig rig;
  // A bootstrap report can arrive before Start hands back the process.
  rig.starter->on_start = [&] { rig.link->AwaitCamera(1); };
  ExpectCameraAction(rig, core::ComponentAction::kPrepare);
  ExpectCameraAction(rig, core::ComponentAction::kEnable);
  ExpectCameraAction(rig, core::ComponentAction::kDisable);
  EXPECT_EQ(rig.link->enabled, (std::vector<bool>{false, true, false}));
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_TRUE(rig.adapter.State(1).reason);
  rig.link->Discover();
  rig.link->Echo(false, 2);
  EXPECT_FALSE(rig.adapter.State(2).reason);
  EXPECT_FALSE(rig.requests->Availability().enabled);
}

TEST(PerceptionContainerLifecycle, CameraBootstrapDoesNotHideLateProviderFaults) {
  for (const bool enable : {false, true}) {
    Rig rig;
    rig.echo_on_start = false;
    ExpectCameraAction(rig, core::ComponentAction::kPrepare, 1);
    if (enable) ExpectCameraAction(rig, core::ComponentAction::kEnable);
    rig.link->ReportInvalid("incompatible model outputs", 2);
    const auto invalid = rig.adapter.State(1);
    EXPECT_EQ(invalid.lifecycle, core::ComponentLifecycle::kFault);
    ASSERT_TRUE(invalid.fault);
    EXPECT_EQ(invalid.fault->code, core::FaultCode::kConfigurationInvalid);
    ASSERT_TRUE(invalid.fault->external_text);
    EXPECT_EQ(invalid.fault->external_text->text, "incompatible model outputs");
    EXPECT_FALSE(invalid.reason);
    ExpectCameraAction(rig, core::ComponentAction::kRecover, 3);
    if (enable) ExpectCameraAction(rig, core::ComponentAction::kEnable);
    rig.starter->containers.back()->Exit("the container exited with code 139");
    const auto exited = rig.adapter.State(2);
    ASSERT_TRUE(exited.fault);
    EXPECT_EQ(exited.fault->code, core::FaultCode::kProcessExited);
    EXPECT_FALSE(exited.reason);
  }
}

TEST(PerceptionContainerLifecycle, PrepareWaitsForTheProvidersFirstReport) {
  Rig rig;
  rig.echo_on_start = false;
  auto preparing = rig.Start(core::ComponentAction::kPrepare);
  EXPECT_TRUE(Rig::StillWaiting(preparing));
  rig.link->Echo(false, 1);
  EXPECT_EQ(Rig::Finish(preparing).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(rig.adapter.State(1).lifecycle, core::ComponentLifecycle::kPrepared);
}

// OD-478 (Q2, Q3): an invalid configuration fails Prepare typed; the provider
// keeps running and the component faults; Recover restarts it.
TEST(PerceptionContainerLifecycle, AnInvalidConfigurationFailsPrepareAndFaults) {
  Rig rig;
  rig.echo_on_start = false;
  auto preparing = rig.Start(core::ComponentAction::kPrepare);
  rig.link->ReportInvalid("class_mesh names a mesh outside mesh_count", 1);
  const auto prepared = Rig::Finish(preparing);
  EXPECT_EQ(prepared.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_EQ(prepared.error->code, "perception_configuration_invalid");
  ASSERT_TRUE(prepared.error->external_text.has_value());
  EXPECT_EQ(prepared.error->external_text->text, "class_mesh names a mesh outside mesh_count");
  const auto state = rig.adapter.State(1);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(static_cast<bool>(state.fault));
  EXPECT_EQ(state.fault->code, core::FaultCode::kConfigurationInvalid);
  EXPECT_FALSE(*rig.starter->containers.back()->stopped);
  auto recovering = rig.Start(core::ComponentAction::kRecover);
  rig.link->Echo(false, 2);
  EXPECT_EQ(Rig::Finish(recovering).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_TRUE(*rig.starter->stops.front());
  EXPECT_EQ(rig.adapter.State(2).lifecycle, core::ComponentLifecycle::kPrepared);
}

// OD-478 (Q2): Prepare's wait also ends on the provider's exit and on a Stop.
TEST(PerceptionContainerLifecycle, PreparesWaitEndsOnTheProvidersExitOrAStop) {
  {
    Rig rig;
    rig.echo_on_start = false;
    auto preparing = rig.Start(core::ComponentAction::kPrepare);
    rig.starter->containers.back()->Exit("exit code 1");
    const auto prepared = Rig::Finish(preparing);
    ASSERT_TRUE(prepared.error.has_value());
    EXPECT_EQ(prepared.error->code, "component_action_result_not_observed");
    EXPECT_EQ(rig.adapter.State(1).fault->code, core::FaultCode::kProcessExited);
  }
  {
    Rig rig;
    rig.echo_on_start = false;
    std::stop_source stop;
    auto preparing = rig.Start(core::ComponentAction::kPrepare, stop.get_token());
    stop.request_stop();
    const auto prepared = Rig::Finish(preparing);
    ASSERT_TRUE(prepared.error.has_value());
    EXPECT_EQ(prepared.error->code, "component_action_interrupted_by_stop");
  }
}

// E6/E7: Prepare, Recover, Enable and Disable read nothing while they wait
// (no periodic read of the provider's report or exit) and end at once on
// their event; each drops its watches when it ends.
TEST(PerceptionContainerLifecycle, TheLifecycleWaitsReadNothingUntilTheirEvent) {
  Rig rig;
  rig.echo_on_start = false;
  // Nothing is read for ten former poll periods; then `event` ends the wait
  // at once, with the watch dropped.
  const auto idle_then = [&](std::future<core::ActionResult> &run,
                             const std::function<void()> &event) {
    auto *container = rig.starter->containers.back();
    std::this_thread::sleep_for(50ms);  // the wait's first reads, right after its watches
    const auto watch = [&] {
      const std::lock_guard lock(rig.link->mutex);
      return rig.link->watch;
    }();
    const int reads = rig.link->reads.load();
    const int exit_reads = container->exit_reads.load();
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(rig.link->reads.load(), reads);
    EXPECT_EQ(container->exit_reads.load(), exit_reads);
    const auto sent_at = std::chrono::steady_clock::now();
    event();
    const auto result = Rig::Finish(run);
    EXPECT_LT(std::chrono::steady_clock::now() - sent_at, 100ms);
    EXPECT_TRUE(watch.expired());
    return result;
  };
  auto preparing = rig.Start(core::ComponentAction::kPrepare);
  EXPECT_EQ(idle_then(preparing, [&] { rig.link->Echo(false, 1); }).outcome,
            core::ActionOutcome::kSucceeded);
  rig.link->Echo(true, 1);  // accepting, its server not yet discovered
  auto enabling = rig.Start(core::ComponentAction::kEnable);
  EXPECT_EQ(idle_then(enabling, [&] { rig.link->Discover(); }).outcome,
            core::ActionOutcome::kSucceeded);
  auto disabling = rig.Start(core::ComponentAction::kDisable);
  EXPECT_EQ(idle_then(disabling, [&] { rig.link->Echo(false, 1); }).outcome,
            core::ActionOutcome::kSucceeded);
  auto recovering = rig.Start(core::ComponentAction::kRecover);
  EXPECT_EQ(idle_then(recovering, [&] { rig.link->Echo(false, 2); }).outcome,
            core::ActionOutcome::kSucceeded);
  // The provider's exit (watch_exit) wakes an Enable the same way.
  rig.link->server_ready = true;
  auto exiting = rig.Start(core::ComponentAction::kEnable);
  const auto exited = idle_then(
      exiting, [&] { rig.starter->containers.back()->Exit("the container exited with code 139"); });
  ASSERT_TRUE(exited.error.has_value());
  EXPECT_EQ(exited.error->code, "component_action_result_not_observed");
}

// OD-478 (Q6): a provider that exits while a goal is out ends the Observe at
// once with a typed failure, not at the observe time limit.
TEST(PerceptionContainerLifecycle, AProviderExitEndsAnObserveInFlight) {
  Rig rig;
  ASSERT_EQ(rig.adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  rig.starter->containers.back()->Exit("the container exited with code 139");
  PerceptionGoal goal;
  goal.max_instances = 4U;
  const auto started = std::chrono::steady_clock::now();
  const auto answer = rig.requests->Observe(goal, {});  // the fake never answers
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kProviderExited);
  // Well before the 1 s observe time limit, and no not-answering fault.
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(500));
  EXPECT_FALSE(rig.requests->NotAnswering());
}

// E6/E7: the exit is an event. A waiting Observe reads nothing while the
// provider runs (no periodic wake) and ends at once when the exit wakes it.
TEST(PerceptionContainerLifecycle, AnExitDuringAnObserveWakesItWithoutPolling) {
  Rig rig;
  rig.requests = std::make_shared<PerceptionRequests>(
      [] {
        auto settings = ContainerSettings();
        settings.observe_time_limit = 10s;
        return settings;
      }(),
      rig.link, std::make_shared<FakeTransforms>());
  PerceptionComponentAdapter adapter{
      "/manyforge/cam",
      [](const ComponentProcessCommand &) -> std::unique_ptr<IComponentProcess> { return nullptr; },
      rig.requests, rig.starter};
  ASSERT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome,
            core::ActionOutcome::kSucceeded);
  auto *container = rig.starter->containers.back();
  PerceptionGoal goal;
  goal.max_instances = 4U;
  auto observed = std::async(std::launch::async, [&] { return rig.requests->Observe(goal, {}); });
  ASSERT_TRUE(Eventually([&] { return container->Watchers() == 1U; }));
  const auto watch = [&] {
    const std::lock_guard lock(container->mutex);
    return container->watchers.front();
  }();
  const int reads = container->exit_reads.load();
  std::this_thread::sleep_for(200ms);  // ten former poll periods
  EXPECT_EQ(container->exit_reads.load(), reads);
  const auto exited_at = std::chrono::steady_clock::now();
  container->Exit("the container exited with code 139");
  ASSERT_EQ(observed.wait_for(5s), std::future_status::ready);
  const auto answer = observed.get();
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kProviderExited);
  EXPECT_LT(std::chrono::steady_clock::now() - exited_at, 100ms);
  EXPECT_EQ(container->exit_reads.load(), reads + 1);
  EXPECT_FALSE(rig.requests->NotAnswering());
  // The Observe dropped its watch.
  EXPECT_TRUE(watch.expired());
}

TEST(PerceptionContainerLifecycle, AContainerRowNeedsTheStarter) {
  auto link = std::make_shared<FakeLink>();
  auto requests = std::make_shared<PerceptionRequests>(ContainerSettings(), link,
                                                       std::make_shared<FakeTransforms>());
  EXPECT_THROW(PerceptionComponentAdapter(
                   "/manyforge/cam",
                   [](const ComponentProcessCommand &) -> std::unique_ptr<IComponentProcess> {
                     return nullptr;
                   },
                   requests),
               std::invalid_argument);
}

}  // namespace
}  // namespace manyforge::roboplan_backend
