// The execution host's engine-link routing (S1.5; engine-receiver contract
// §1 "Threads and rules" and "Capacities", §2, §5; model E5; D2, D3, D10,
// O10). Gap 10 of the phase-0 test inventory: per-element send order, no
// delay across elements (a held fake device, no sleep), one line per device,
// a wide Parallel meets no capacity refusal. Memory only: the handlers stand
// in for S1.7's element tables. Waits are bounded condition waits.
#include "execution_host_engine_routing.hpp"

#include <gtest/gtest.h>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_routing {
namespace {

namespace el = manyforge::engine_link;
using Object = CanonicalValue::Object;
using namespace std::chrono_literals;

constexpr auto kBound = 5000ms;
constexpr std::uint64_t kRun = 7U;

/// What the router hands over, taken by the test with a bounded wait.
template <typename T>
class Inbox {
 public:
  void Push(T value) {
    {
      const std::lock_guard lock(mutex_);
      items_.push_back(std::move(value));
    }
    ready_.notify_all();
  }
  std::optional<T> Pop() {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, kBound, [this] { return !items_.empty(); }))
      return std::nullopt;
    T value = std::move(items_.front());
    items_.pop_front();
    return value;
  }
  std::size_t size() {
    const std::lock_guard lock(mutex_);
    return items_.size();
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<T> items_;
};

/// A held fake device or planner: blocks its worker until released.
class Gate {
 public:
  void Wait() {
    std::unique_lock lock(mutex_);
    // Bounded: a test that never releases fails instead of hanging.
    EXPECT_TRUE(open_changed_.wait_for(lock, kBound, [this] { return open_; }));
  }
  void Open() {
    {
      const std::lock_guard lock(mutex_);
      open_ = true;
    }
    open_changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable open_changed_;
  bool open_{};
};

struct Refusal {
  std::uint64_t request_id{};
  std::string code;
};

/// The link's side: every frame the router sends, and the stall reports.
struct Link {
  Inbox<std::uint64_t> accepted;
  Inbox<std::uint64_t> results;
  Inbox<Refusal> refusals;
  Inbox<std::string> stalled;
  Inbox<std::string> settled;

  EngineRequestRouter::Sink Sink() {
    return EngineRequestRouter::Sink{
        [this](std::uint64_t id, Object) { accepted.Push(id); return true; },
        [this](std::uint64_t id, Object) { results.Push(id); return true; },
        [this](std::uint64_t id, LinkError error) {
          refusals.Push(Refusal{id, error.code});
          return true;
        },
        [this](const std::string &device) { stalled.Push(device); },
        [this](const std::string &device) { settled.Push(device); }};
  }
};

/// Replies kept unanswered (requests outstanding), answered later.
class Held {
 public:
  void Keep(Reply reply) {
    const std::lock_guard lock(mutex_);
    replies_.push_back(std::move(reply));
  }
  void AnswerAll() {
    std::vector<Reply> replies;
    {
      const std::lock_guard lock(mutex_);
      replies = std::move(replies_);
    }
    for (auto &reply : replies) reply.Result({});
  }
  bool Answer(std::uint64_t request_id) {
    std::optional<Reply> reply;
    {
      const std::lock_guard lock(mutex_);
      for (auto it = replies_.begin(); it != replies_.end(); ++it) {
        if (it->request_id() != request_id) continue;
        reply.emplace(std::move(*it));
        replies_.erase(it);
        break;
      }
    }
    return reply && reply->Result({});
  }

 private:
  std::mutex mutex_;
  std::vector<Reply> replies_;
};

Object Robot(const std::string &component, const std::string &target = "arm") {
  return Object{{"command_target_id", CanonicalValue(target)},
                {"component_id", CanonicalValue(component)},
                {"kind", CanonicalValue("robot")}};
}
Object Io(const std::string &component) {
  return Object{{"component_id", CanonicalValue(component)}, {"kind", CanonicalValue("io")}};
}
Object Kind(const char *kind) { return Object{{"kind", CanonicalValue(kind)}}; }

el::Request Req(std::uint64_t id, Object element, std::string command,
                std::optional<std::string> node = std::nullopt,
                std::optional<std::uint64_t> run = kRun) {
  el::Request request;
  request.request_id = id;
  request.program_run_id = run;
  if (node) request.node = el::NodeAddress{*node, 1U};
  request.element = std::move(element);
  request.command = std::move(command);
  return request;
}

core::ProgramExecutionNodeDTO Node(const std::string &id) {
  core::ProgramExecutionNodeDTO node{core::ProgramNodeInstanceId(id), "kernel.operation", {}};
  return node;
}
core::ProgramExecutionNodeDTO MotionNode(const std::string &id, const std::string &robot) {
  auto node = Node(id);
  node.target_effects.push_back(core::ProgramNodeTargetEffectDTO{
      core::ProgramTargetReferenceDTO{core::ControllableComponentId(robot),
                                      core::CommandTargetId("arm")},
      core::CapabilityId("motion"), true});
  return node;
}
core::ProgramExecutionNodeDTO IoNode(const std::string &id, const std::string &device) {
  auto node = Node(id);
  node.signal_references.push_back(
      core::ProgramSignalReferenceDTO{core::ControllableComponentId(device), "out_0"});
  return node;
}

/// A table of `motions` motion nodes on `robot` and `writers` I/O nodes on
/// each of `devices`.
core::ProgramExecutionTableDTO Table(std::size_t motions, std::size_t writers,
                                     const std::vector<std::string> &devices,
                                     const std::string &robot = "r1") {
  core::ProgramExecutionTableDTO table;
  for (std::size_t i = 0U; i < motions; ++i)
    table.nodes.push_back(MotionNode("m" + std::to_string(i), robot));
  for (const auto &device : devices)
    for (std::size_t i = 0U; i < writers; ++i)
      table.nodes.push_back(IoNode(device + "_w" + std::to_string(i), device));
  return table;
}

TEST(EngineRouting, EveryHostElementParsesAndOthersAreRefusedTyped) {
  for (const auto *kind : {"rules", "values", "frames", "planner", "simulator", "run", "cell"}) {
    const auto parsed = ParseElementKind(kind);
    ASSERT_TRUE(parsed.has_value()) << kind;
    EXPECT_EQ(ElementKindName(*parsed), kind);
  }
  const auto robot = ParseRoutedRequest(Req(1U, Robot("r1"), "submit"));
  ASSERT_TRUE(std::holds_alternative<RoutedRequest>(robot));
  EXPECT_EQ(std::get<RoutedRequest>(robot).element,
            (ElementKey{ElementKind::kRobot, "r1", "arm"}));

  const auto refused = [](el::Request request) {
    const auto parsed = ParseRoutedRequest(std::move(request));
    return std::holds_alternative<LinkError>(parsed) &&
           std::get<LinkError>(parsed).code == "execution_command_invalid";
  };
  // The scene is the Manager's (L2), the model the model receiver's (L3).
  EXPECT_TRUE(refused(Req(2U, Kind("scene"), "scene_commit")));
  EXPECT_TRUE(refused(Req(3U, Kind("model"), "query_model")));
  EXPECT_TRUE(refused(Req(4U, Object{}, "submit")));
  EXPECT_TRUE(refused(Req(5U, Kind("robot"), "submit")));                      // no target
  EXPECT_TRUE(refused(Req(6U, Object{{"kind", CanonicalValue("io")}}, "set_io_output")));
  EXPECT_TRUE(refused(Req(7U, Robot("r1"), "set_io_output")));                // not the robot's
  EXPECT_TRUE(refused(Req(8U, Object{{"component_id", CanonicalValue("d")},
                                     {"kind", CanonicalValue("rules")}},
                          "set_rule_active")));                               // extra member
}

TEST(EngineRouting, TheContractsLinesAndAtOnceRequests) {
  const auto route = [](ElementKind kind, const char *command) { return RouteOf(kind, command); };
  // A Stop is applied on arrival and never waits in a line (OD-119).
  EXPECT_EQ(route(ElementKind::kRobot, "stop")->disposition, Disposition::kAtOnce);
  EXPECT_EQ(route(ElementKind::kCell, "cell_stop")->disposition, Disposition::kAtOnce);
  EXPECT_EQ(route(ElementKind::kRun, "stop_program_selection")->disposition, Disposition::kAtOnce);
  for (const auto *command : {"cancel", "arm", "disarm"})
    EXPECT_EQ(route(ElementKind::kRobot, command)->disposition, Disposition::kAtOnce) << command;
  // Planning on the pool, in the model's order.
  EXPECT_EQ(route(ElementKind::kRobot, "submit"),
            (Route{Disposition::kPool, PoolClass::kStart, false}));
  EXPECT_EQ(route(ElementKind::kRobot, "prepare"),
            (Route{Disposition::kPool, PoolClass::kPreparation, false}));
  EXPECT_EQ(route(ElementKind::kPlanner, "plan_pick"),
            (Route{Disposition::kPool, PoolClass::kBackground, false}));
  // One line per device for writes; reads and watches never behind a write.
  EXPECT_EQ(route(ElementKind::kIo, "set_io_output"),
            (Route{Disposition::kLine, PoolClass::kStart, true}));
  for (const auto *command : {"query_target", "register_io_watch", "release_io_watch"})
    EXPECT_EQ(route(ElementKind::kIo, command)->disposition, Disposition::kAtOnce) << command;
  EXPECT_EQ(route(ElementKind::kGripper, "gripper_command")->disposition, Disposition::kLine);
  EXPECT_EQ(route(ElementKind::kSimulator, "simulation_step")->disposition, Disposition::kLine);
  EXPECT_EQ(route(ElementKind::kValues, "publish_program_bbkeys")->disposition,
            Disposition::kLine);
  EXPECT_FALSE(route(ElementKind::kFrames, "submit").has_value());
}

TEST(EngineRouting, CapacitiesAreSizedFromTheCapturedProgram) {
  auto table = Table(2U, 3U, {"d1"});
  table.nodes.push_back(Node("logic"));
  const auto off = SizeRunCapacities(table, CapacityInputs{0U});
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kRobot, "r1", "arm"}),
            2U * kOutstandingPerAddressingNode);
  // A gripper shares its target's row.
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kGripper, "r1", "arm"}),
            2U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kIo, "d1", {}}),
            3U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kIo, "d2", {}}), 0U);
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kRules, {}, {}}),
            6U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, ElementKey{ElementKind::kRun, {}, {}}),
            kRunScopeRequests + 6U * kOutstandingPerAddressingNode);
  // Look-ahead adds a preparation per motion node and one armed blend (A1).
  const auto on = SizeRunCapacities(table, CapacityInputs{2U});
  EXPECT_EQ(CapacityOf(on, ElementKey{ElementKind::kRobot, "r1", "arm"}),
            2U * (kOutstandingPerAddressingNode + kOutstandingPerPreparedMotion) +
                kOutstandingPerArmedRobot);
}

class RouterTest : public ::testing::Test {
 protected:
  RouterTest() = default;

  void Make(std::size_t pool_workers,
            std::function<void(RoutedRequest, Reply)> line = {},
            std::function<void(RoutedRequest, Reply, std::stop_token)> pool = {}) {
    router_.emplace(
        link_.Sink(),
        EngineRequestRouter::Handlers{
            [this](RoutedRequest routed, Reply reply) {
              at_once_.Push(routed.request.request_id);
              held_.Keep(std::move(reply));
            },
            line ? std::function<void(RoutedRequest, Reply, std::stop_token)>(
                       [line = std::move(line)](RoutedRequest routed, Reply reply,
                                                std::stop_token) {
                         line(std::move(routed), std::move(reply));
                       })
                 : std::function<void(RoutedRequest, Reply, std::stop_token)>(
                       [this](RoutedRequest, Reply reply, std::stop_token) {
                         held_.Keep(std::move(reply));
                       }),
            pool ? std::move(pool)
                 : std::function<void(RoutedRequest, Reply, std::stop_token)>(
                       [this](RoutedRequest, Reply reply, std::stop_token) {
                         held_.Keep(std::move(reply));
                       })},
        pool_workers);
  }

  void TearDown() override {
    held_.AnswerAll();
    router_.reset();
  }

  Link link_;
  Held held_;
  Inbox<std::uint64_t> at_once_;
  std::optional<EngineRequestRouter> router_;
};

TEST_F(RouterTest, AWideParallelMeetsNoCapacityRefusal) {
  // Every node outstanding at once, each with its cancel (one wide Parallel).
  constexpr std::size_t kMotions = 16U;
  constexpr std::size_t kWriters = 16U;
  Make(2U);
  router_->OpenRun(kRun, SizeRunCapacities(Table(kMotions, kWriters, {"d1", "d2"}), {}));
  std::uint64_t id = 0U;
  for (std::size_t i = 0U; i < kMotions; ++i) {
    const auto node = "m" + std::to_string(i);
    router_->Route(Req(++id, Robot("r1"), "submit", node));
    router_->Route(Req(++id, Robot("r1"), "cancel", node));
  }
  for (const auto *device : {"d1", "d2"}) {
    for (std::size_t i = 0U; i < kWriters; ++i) {
      const auto node = std::string(device) + "_w" + std::to_string(i);
      // O10: two writes of each writing node outstanding.
      router_->Route(Req(++id, Io(device), "set_io_output", node));
      router_->Route(Req(++id, Io(device), "set_io_output", node));
      router_->Route(Req(++id, Io(device), "release_io_watch", node));
    }
  }
  for (std::size_t i = 0U; i < kMotions + 2U * kWriters; ++i)
    router_->Route(Req(++id, Kind("rules"), "set_rule_active", "n" + std::to_string(i)));
  EXPECT_EQ(link_.refusals.size(), 0U);
  EXPECT_TRUE(link_.stalled.size() == 0U);
}

TEST_F(RouterTest, AFrameBeyondItsCapacityIsRefusedAndAnAnswerFreesIt) {
  Make(1U);
  router_->OpenRun(kRun, SizeRunCapacities(Table(1U, 0U, {}), {}));
  for (std::uint64_t id = 1U; id <= kOutstandingPerAddressingNode; ++id)
    router_->Route(Req(id, Robot("r1"), "stop"));
  router_->Route(Req(10U, Robot("r1"), "stop"));
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->request_id, 10U);
  EXPECT_EQ(refusal->code, core::error_codes::kEngineLinkCapacityExceeded);
  // The engine sees a result only after its capacity was returned.
  ASSERT_TRUE(held_.Answer(1U));
  router_->Route(Req(11U, Robot("r1"), "stop"));
  EXPECT_EQ(at_once_.size(), kOutstandingPerAddressingNode + 1U);
  // A robot no node names, and a run never opened, have no capacity.
  router_->Route(Req(12U, Robot("r9"), "stop"));
  router_->Route(Req(13U, Robot("r1"), "stop", std::nullopt, 99U));
  for (const std::uint64_t id : {12U, 13U}) {
    const auto refused = link_.refusals.Pop();
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->request_id, id);
    EXPECT_EQ(refused->code, core::error_codes::kEngineLinkCapacityExceeded);
  }
  // `open_run` is the run's first frame and counted nowhere.
  router_->Route(Req(14U, Kind("run"), "open_run", std::nullopt, 8U));
  EXPECT_EQ(link_.refusals.size(), 0U);
}

TEST_F(RouterTest, CloseRunDropsTheRunsRows) {
  Make(1U);
  router_->OpenRun(kRun, SizeRunCapacities(Table(1U, 0U, {}), {}));
  router_->Route(Req(1U, Robot("r1"), "stop"));
  router_->CloseRun(kRun);
  // The outstanding request still answers; a later one of the run is refused.
  EXPECT_TRUE(held_.Answer(1U));
  router_->Route(Req(2U, Robot("r1"), "stop"));
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, core::error_codes::kEngineLinkCapacityExceeded);
}

TEST_F(RouterTest, AThirdWriteOfOneWriterStallsTheDeviceUntilItsWritesEnd) {
  Gate device;
  Make(1U, [&](RoutedRequest, Reply reply) {
    device.Wait();
    reply.Result({});
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 2U, {"d1"}), {}));
  router_->Route(Req(1U, Io("d1"), "set_io_output", "d1_w0"));  // in flight, held
  router_->Route(Req(2U, Io("d1"), "set_io_output", "d1_w0"));  // waiting in the line
  router_->Route(Req(3U, Io("d1"), "set_io_output", "d1_w0"));  // a loop re-entering it
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->request_id, 3U);
  EXPECT_EQ(refusal->code, core::error_codes::kIoDeviceStalled);
  EXPECT_EQ(link_.stalled.Pop(), std::optional<std::string>("d1"));
  // Another writer's write still enters the line (the host refuses only the
  // third write; the latched cell stops what else the Program does).
  router_->Route(Req(4U, Io("d1"), "set_io_output", "d1_w1"));
  EXPECT_EQ(link_.refusals.size(), 0U);
  device.Open();
  for (const std::uint64_t id : {1U, 2U, 4U}) EXPECT_EQ(link_.results.Pop(), id);
  // The stall clears once the device has no write outstanding.
  EXPECT_EQ(link_.settled.Pop(), std::optional<std::string>("d1"));
  EXPECT_EQ(link_.stalled.size(), 0U);
}

TEST_F(RouterTest, ASlowWriteOnOneDeviceDelaysNeitherAnotherDeviceNorARobot) {
  // The measure of S1.5 step 7 (and the M7 live check "Set TCP on the
  // submission lane"): a held fake device blocks only its own line.
  Gate slow_device;
  Inbox<std::uint64_t> planned;
  Make(
      2U,
      [&](RoutedRequest routed, Reply reply) {
        if (routed.element.component_id == "slow") slow_device.Wait();
        reply.Result({});
      },
      [&](RoutedRequest routed, Reply reply, std::stop_token) {
        planned.Push(routed.request.request_id);
        reply.Result({});
      });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 2U, {"slow", "fast"}), {}));
  router_->Route(Req(1U, Io("slow"), "set_io_output", "slow_w0"));
  const auto sent = std::chrono::steady_clock::now();
  router_->Route(Req(2U, Io("fast"), "set_io_output", "fast_w0"));
  router_->Route(Req(3U, Robot("r1"), "submit", "m0"));  // e.g. a Set TCP step
  router_->Route(Req(4U, Io("slow"), "query_target", "slow_w1"));  // a read, at once
  EXPECT_EQ(at_once_.Pop(), std::optional<std::uint64_t>(4U));
  EXPECT_EQ(planned.Pop(), std::optional<std::uint64_t>(3U));
  const auto first = link_.results.Pop();
  const auto second = link_.results.Pop();
  ASSERT_TRUE(first.has_value() && second.has_value());
  std::vector<std::uint64_t> done{*first, *second};
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  std::sort(done.begin(), done.end());
  EXPECT_EQ(done, (std::vector<std::uint64_t>{2U, 3U}));
  // The slow write is still held: nothing above waited for it.
  EXPECT_EQ(link_.results.size(), 0U);
  ::testing::Test::RecordProperty(
      "other_elements_while_one_device_held_us",
      std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
  slow_device.Open();
  EXPECT_EQ(link_.results.Pop(), std::optional<std::uint64_t>(1U));
}

TEST_F(RouterTest, SendOrderIsKeptPerElement) {
  Inbox<std::uint64_t> written;
  Make(2U, [&](RoutedRequest routed, Reply reply) {
    written.Push(routed.request.request_id);
    reply.Result({});
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 8U, {"d1"}), {}));
  for (std::uint64_t id = 1U; id <= 8U; ++id)
    router_->Route(Req(id, Io("d1"), "set_io_output", "d1_w" + std::to_string(id - 1U)));
  for (std::uint64_t id = 1U; id <= 8U; ++id) EXPECT_EQ(written.Pop(), id);
}

TEST_F(RouterTest, TwoRobotsPlanAtOnceAndOneRobotsStartsStayInOrder) {
  Gate r1_planning;
  Inbox<std::uint64_t> started;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push(routed.request.request_id);
    if (routed.request.request_id == 1U) r1_planning.Wait();
    reply.Result({});
  });
  auto table = Table(2U, 0U, {}, "r1");
  for (const auto &node : Table(2U, 0U, {}, "r2").nodes) {
    auto renamed = node;
    renamed.instance_id = core::ProgramNodeInstanceId("r2_" + node.instance_id.value());
    table.nodes.push_back(renamed);
  }
  router_->OpenRun(kRun, SizeRunCapacities(table, {}));
  router_->Route(Req(1U, Robot("r1"), "submit", "m0"));
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Req(2U, Robot("r1"), "submit", "m1"));  // behind r1's planning
  router_->Route(Req(3U, Robot("r2"), "submit", "r2_m0"));
  // r2 plans while r1 still plans; r1's next Start waits for r1 only.
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(3U));
  EXPECT_EQ(started.size(), 0U);
  r1_planning.Open();
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(2U));
}

TEST_F(RouterTest, ThePoolServesStartsThenPreparationsThenBackground) {
  Gate busy;
  Inbox<std::uint64_t> started;
  Make(1U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push(routed.request.request_id);
    if (routed.request.request_id == 1U) busy.Wait();
    reply.Result({});
  });
  core::ProgramExecutionTableDTO table;
  for (const auto *robot : {"r1", "r2", "r3"}) table.nodes.push_back(MotionNode(robot, robot));
  table.nodes.push_back(Node("pick"));
  router_->OpenRun(kRun, SizeRunCapacities(table, CapacityInputs{2U}));
  router_->Route(Req(1U, Robot("r1"), "submit", "r1"));  // holds the one worker
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Req(2U, Kind("planner"), "plan_pick", "pick"));
  router_->Route(Req(3U, Robot("r2"), "prepare", "r2"));
  router_->Route(Req(4U, Robot("r3"), "submit", "r3"));
  busy.Open();
  for (const std::uint64_t id : {4U, 3U, 2U}) EXPECT_EQ(started.Pop(), id);
}

TEST_F(RouterTest, AQueuedRequestIsWithdrawnAndARunningOneStopped) {
  Inbox<std::uint64_t> entered;
  Inbox<bool> stop_seen;
  Make(1U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token stop) {
    entered.Push(routed.request.request_id);
    if (routed.request.request_id == 1U) {
      std::mutex mutex;
      std::condition_variable_any changed;
      std::unique_lock lock(mutex);
      // Planning that ends only on its stop (bounded for a failing test).
      static_cast<void>(changed.wait_for(lock, stop, kBound, [] { return false; }));
      stop_seen.Push(stop.stop_requested());
    }
    reply.Result({});
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 0U, {}), {}));
  router_->Route(Req(1U, Robot("r1"), "submit", "m0"));
  EXPECT_EQ(entered.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Req(2U, Robot("r1"), "submit", "m1"));  // behind 1, same robot
  // Not yet started: withdrawn with its Reply (E4: as if never sent).
  auto withdrawn = router_->Withdraw(2U);
  ASSERT_TRUE(withdrawn.has_value());
  EXPECT_EQ(withdrawn->second.request_id(), 2U);
  EXPECT_FALSE(router_->Withdraw(2U).has_value());
  EXPECT_TRUE(withdrawn->second.Refuse(
      LinkError{"operation_cancelled_pre_dispatch", "cancelled before it started", {}, "kernel"}));
  EXPECT_FALSE(withdrawn->second.Result({}));  // one end only
  EXPECT_TRUE(router_->StopInFlight(1U));
  EXPECT_EQ(stop_seen.Pop(), std::optional<bool>(true));
  EXPECT_EQ(link_.results.Pop(), std::optional<std::uint64_t>(1U));
  EXPECT_FALSE(router_->StopInFlight(1U));
  EXPECT_EQ(entered.size(), 0U);  // the withdrawn request never ran
}

TEST_F(RouterTest, AnElementsOwnWritesCountUnderO10) {
  Gate device;
  Make(1U, [&](RoutedRequest, Reply reply) { reply.Result({}); });
  Inbox<int> written;
  const auto write = [&] {
    device.Wait();
    written.Push(1);
  };
  EXPECT_FALSE(router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write).has_value());
  EXPECT_FALSE(router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write).has_value());
  const auto third = router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write);
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third->code, core::error_codes::kIoDeviceStalled);
  EXPECT_EQ(link_.stalled.Pop(), std::optional<std::string>("d1"));
  device.Open();
  EXPECT_EQ(written.Pop(), std::optional<int>(1));
  EXPECT_EQ(written.Pop(), std::optional<int>(1));
  EXPECT_EQ(link_.settled.Pop(), std::optional<std::string>("d1"));
}

// OD-418 (1): the Kernel's motion Prepare after `accepted` runs on the pool
// as a Start of its robot, in post order with that robot's routed Starts,
// beside other robots; once the router is gone the port refuses.
TEST_F(RouterTest, TheKernelsPreparesRunAsTheirRobotsStarts) {
  Gate r1_planning;
  Inbox<std::string> started;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push("routed " + std::to_string(routed.request.request_id));
    r1_planning.Wait();
    reply.Result({});
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 0U, {}, "r1"), {}));
  const auto pool = router_->PlanningPool();
  router_->Route(Req(1U, Robot("r1"), "submit", "m0"));
  EXPECT_EQ(started.Pop(), std::optional<std::string>("routed 1"));
  const auto element = [](const char *component) {
    return core::PlanningPoolElement{core::ControllableComponentId(component),
                                     core::CommandTargetId("arm")};
  };
  EXPECT_TRUE(pool->Post(element("r1"), [&] { started.Push("prepare r1"); }));
  EXPECT_TRUE(pool->Post(element("r2"), [&] { started.Push("prepare r2"); }));
  // r2's Prepare runs while r1 plans; r1's waits for r1's Start only.
  EXPECT_EQ(started.Pop(), std::optional<std::string>("prepare r2"));
  EXPECT_EQ(started.size(), 0U);
  r1_planning.Open();
  EXPECT_EQ(started.Pop(), std::optional<std::string>("prepare r1"));
  held_.AnswerAll();
  router_.reset();
  bool ran = false;
  EXPECT_FALSE(pool->Post(element("r1"), [&] { ran = true; }));
  EXPECT_FALSE(ran);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_routing
