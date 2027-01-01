// The execution host's engine-link routing (S1.5; engine-receiver contract
// §1 "Threads and rules" and "Capacities", §2, §5; model E5; D2, D3, D10,
// O10) on the typed L1 envelope (WIRE-SWITCH-042 §9): the row of a request
// is the generated catalog's (`L1RowOf`), its element the typed `Element`.
// Gap 10 of the phase-0 test inventory: per-element send order, no delay
// across elements (a held fake device, no sleep), one line per device, a wide
// Parallel meets no capacity refusal. Memory only: the handlers stand in for
// S1.7's element tables. Waits are bounded condition waits.
#include "execution_host_engine_routing.hpp"

#include <gtest/gtest.h>
#include <flatbuffers/flatbuffers.h>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_routing {
namespace {

namespace el = manyforge::engine_link;
namespace catalog = manyforge::link::catalog;
using Body = link::L1Request;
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
  std::optional<link::ErrorReason> reason;
  /// The capacity refusal's element and key detail (the size_limit arm).
  std::optional<link::ErrorDetailsSizeLimitElement> element;
  std::optional<std::string> key;
};

/// A request's `result` frame as its element encodes it (the routing never
/// reads the value).
std::string ResultFrame(const std::uint64_t request_id) {
  flatbuffers::FlatBufferBuilder builder;
  const auto result = link::CreateL1ResultFrame(builder, request_id);
  builder.Finish(link::CreateL1Frame(builder, link::L1Message::result, result.Union()), "MFL1");
  return std::string(reinterpret_cast<const char *>(builder.GetBufferPointer()),
                     builder.GetSize());
}

/// The link's side: every frame the router sends, and the stall reports.
struct Link {
  Inbox<std::uint64_t> accepted;
  Inbox<std::uint64_t> results;
  Inbox<Refusal> refusals;
  Inbox<std::string> stalled;
  Inbox<std::string> settled;

  EngineRequestRouter::Sink Sink() {
    return EngineRequestRouter::Sink{
        [this](std::string frame) {
          const auto *root = flatbuffers::GetRoot<link::L1Frame>(frame.data());
          if (const auto *first = root->message_as_accepted())
            accepted.Push(first->request_id());
          else if (const auto *end = root->message_as_result())
            results.Push(end->request_id());
          return true;
        },
        [this](std::uint64_t id, const engine_link::LinkErrorIn &error) {
          Refusal refusal{id, std::string(error.code), error.reason, std::nullopt, std::nullopt};
          if (error.details.type == link::ErrorDetails::size_limit && error.details.value != nullptr) {
            const auto *capacity = static_cast<const link::ErrorDetailsSizeLimitIn *>(error.details.value);
            refusal.element = capacity->element;
            if (capacity->key) refusal.key = std::string(*capacity->key);
          }
          refusals.Push(std::move(refusal));
          return true;
        },
        [this](const std::string &device) { stalled.Push(device); },
        [this](const std::string &device) { settled.Push(device); }};
  }
};

bool Answer(Reply &reply) { return reply.Result(ResultFrame(reply.request_id())); }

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
    for (auto &reply : replies) static_cast<void>(engine_routing::Answer(reply));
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
    return reply && engine_routing::Answer(*reply);
  }

 private:
  std::mutex mutex_;
  std::vector<Reply> replies_;
};

/// One engine request of row `body` on the element `{component, target}`.
/// The router reads only the row and the element: the body's members stay
/// empty (memory only, never verified here).
ReceivedRequest Req(const std::uint64_t id, const Body body,
                    const std::optional<std::string> &component,
                    const std::optional<std::string> &target,
                    const std::optional<std::string> &node = std::nullopt,
                    const std::optional<std::uint64_t> run = kRun) {
  flatbuffers::FlatBufferBuilder builder;
  const auto element = link::CreateElementDirect(
      builder, component ? component->c_str() : nullptr, target ? target->c_str() : nullptr);
  flatbuffers::Offset<link::NodeAddress> address;
  if (node) address = link::CreateNodeAddressDirect(builder, 1U, node->c_str());
  const flatbuffers::Offset<void> members(builder.EndTable(builder.StartTable()));
  const auto frame = link::CreateL1RequestFrame(
      builder, id,
      run ? flatbuffers::Optional<std::uint64_t>(*run) : flatbuffers::Optional<std::uint64_t>(),
      address, element, body, members);
  builder.Finish(link::CreateL1Frame(builder, link::L1Message::request, frame.Union()), "MFL1");
  return ReceivedRequest(
      el::Link::kL1, std::string(reinterpret_cast<const char *>(builder.GetBufferPointer()),
                                 builder.GetSize()));
}
ReceivedRequest Robot(const std::uint64_t id, const Body body, const std::string &robot,
                      const std::optional<std::string> &node = std::nullopt,
                      const std::optional<std::uint64_t> run = kRun) {
  return Req(id, body, robot, std::string("arm"), node, run);
}
ReceivedRequest Io(const std::uint64_t id, const Body body, const std::string &device,
                   const std::optional<std::string> &node = std::nullopt) {
  return Req(id, body, device, std::nullopt, node);
}
ReceivedRequest Kind(const std::uint64_t id, const Body body,
                     const std::optional<std::string> &node = std::nullopt,
                     const std::optional<std::uint64_t> run = kRun) {
  return Req(id, body, std::nullopt, std::nullopt, node, run);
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
  for (const auto *kind : {"rules", "values", "frames", "planner", "simulator", "run", "cell", "data_exchange", "perception"}) {
    const auto parsed = catalog::ParseL1Element(kind);
    ASSERT_TRUE(parsed.has_value()) << kind;
    EXPECT_EQ(catalog::L1ElementName(*parsed), kind);
  }
  // The scene is the Manager's (L2), the model the model receiver's (L3):
  // L1 has no element of theirs.
  EXPECT_FALSE(catalog::ParseL1Element("scene").has_value());
  EXPECT_FALSE(catalog::ParseL1Element("model").has_value());

  const auto robot = ParseRoutedRequest(Robot(1U, Body::target_submit, "r1"));
  ASSERT_TRUE(std::holds_alternative<RoutedRequest>(robot));
  EXPECT_EQ(std::get<RoutedRequest>(robot).element,
            (ElementKey{ElementKind::kTarget, "r1", "arm"}));
  EXPECT_EQ(std::get<RoutedRequest>(robot).row, catalog::L1RowOf(Body::target_submit));
  EXPECT_EQ(std::get<RoutedRequest>(robot).frame().request_id(), 1U);

  const auto refused = [](ReceivedRequest request) {
    auto parsed = ParseRoutedRequest(std::move(request));
    if (!std::holds_alternative<engine_routing::Refusal>(parsed)) return false;
    auto refusal = std::get<engine_routing::Refusal>(std::move(parsed));
    return refusal.in().code == "execution_command_invalid";
  };
  const auto camera = ParseRoutedRequest(Req(2U, Body::perception_observe, "cam", std::nullopt));
  ASSERT_TRUE(std::holds_alternative<RoutedRequest>(camera));
  EXPECT_EQ(std::get<RoutedRequest>(camera).element, (ElementKey{ElementKind::kPerception, "cam", {}}));
  EXPECT_TRUE(refused(Kind(3U, Body::perception_observe)));
  EXPECT_TRUE(refused(Robot(9U, Body::perception_observe, "cam")));
  EXPECT_TRUE(refused(Kind(4U, Body::target_submit)));                             // no target
  EXPECT_TRUE(refused(Req(5U, Body::target_submit, std::string("r1"), std::nullopt)));
  EXPECT_TRUE(refused(Kind(6U, Body::io_set_io_output)));                         // no device
  EXPECT_TRUE(refused(Kind(9U, Body::data_exchange_exchange)));
  EXPECT_TRUE(refused(Robot(10U, Body::data_exchange_exchange, "camera")));
  EXPECT_TRUE(refused(Robot(7U, Body::io_set_io_output, "r1")));                  // not the io's
  EXPECT_TRUE(refused(Req(8U, Body::rules_set_rule_active, std::string("d"),
                          std::nullopt)));                                        // extra member
}

TEST(EngineRouting, TheContractsLinesAndAtOnceRequests) {
  const auto row = [](const Body body) { return catalog::L1RowOf(body); };
  // A Stop is applied on arrival and never waits in a line (OD-119).
  EXPECT_EQ(row(Body::target_stop)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::cell_cell_stop)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::run_stop_program_selection)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::target_cancel)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::data_exchange_cancel)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::data_exchange_exchange)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::perception_observe)->disposition, Disposition::kPool);
  EXPECT_EQ(row(Body::perception_observe)->pool_class, PoolClass::kBackground);
  for (const auto body : {Body::perception_select_part, Body::perception_mark_part}) {
    EXPECT_EQ(row(body)->disposition, Disposition::kAtOnceInOrder);
    EXPECT_EQ(row(body)->pool_class, PoolClass::kBackground);
  }
  EXPECT_EQ(row(Body::perception_cancel)->disposition, Disposition::kAtOnce);
  // Planning on the pool, in the model's order.
  EXPECT_EQ(row(Body::target_submit)->disposition, Disposition::kPool);
  EXPECT_EQ(row(Body::target_submit)->pool_class, PoolClass::kStart);
  EXPECT_EQ(row(Body::planner_plan_pick)->disposition, Disposition::kPool);
  EXPECT_EQ(row(Body::planner_plan_pick)->pool_class, PoolClass::kBackground);
  // One line per device for writes; reads and watches never behind a write.
  EXPECT_EQ(row(Body::io_set_io_output)->disposition, Disposition::kLine);
  EXPECT_TRUE(row(Body::io_set_io_output)->device_line);
  for (const auto body : {Body::io_query_target, Body::io_register_io_watch,
                          Body::io_release_io_watch})
    EXPECT_EQ(row(body)->disposition, Disposition::kAtOnce);
  EXPECT_EQ(row(Body::target_gripper_command)->disposition, Disposition::kLine);
  EXPECT_EQ(row(Body::simulator_simulation_step)->disposition, Disposition::kLine);
  EXPECT_EQ(row(Body::values_publish_program_bbkeys)->disposition, Disposition::kLine);
  // The Active TCP reset waits on the tool-offset service: on the run's line,
  // never on the link thread (OD-523).
  EXPECT_EQ(row(Body::run_reset_active_tcp)->disposition, Disposition::kLine);
  EXPECT_EQ(catalog::FindL1Row(ElementKind::kFrames, "submit"), nullptr);
}

TEST(EngineRouting, CapacitiesAreSizedFromTheCapturedProgram) {
  using catalog::CapacityClass;
  auto table = Table(2U, 3U, {"d1"});
  table.nodes.push_back(Node("logic"));
  const auto off = SizeRunCapacities(table, CapacityInputs{0U});
  EXPECT_EQ(CapacityOf(off, CapacityClass::kAddressed, ElementKey{ElementKind::kTarget, "r1", "arm"}),
            2U * kOutstandingPerAddressingNode);
  // A gripper shares its target's row.
  EXPECT_EQ(CapacityOf(off, CapacityClass::kAddressed,
                       ElementKey{ElementKind::kTarget, "r1", "arm"}),
            2U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, CapacityClass::kAddressed, ElementKey{ElementKind::kIo, "d1", {}}),
            3U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, CapacityClass::kAddressed, ElementKey{ElementKind::kIo, "d2", {}}), 0U);
  EXPECT_EQ(CapacityOf(off, CapacityClass::kAnyNode, ElementKey{ElementKind::kRules, {}, {}}),
            6U * kOutstandingPerAddressingNode);
  EXPECT_EQ(CapacityOf(off, CapacityClass::kRunScope, ElementKey{ElementKind::kRun, {}, {}}),
            kRunScopeRequests + 6U * kOutstandingPerAddressingNode);
  // Look-ahead adds a preparation per motion node and one armed blend (A1).
  const auto on = SizeRunCapacities(table, CapacityInputs{2U});
  EXPECT_EQ(CapacityOf(on, CapacityClass::kAddressed, ElementKey{ElementKind::kTarget, "r1", "arm"}),
            2U * (kOutstandingPerAddressingNode + kOutstandingPerPreparedMotion) +
                kOutstandingPerArmedRobot);
}

class RouterTest : public ::testing::Test {
 protected:
  RouterTest() = default;

  void Make(std::size_t pool_workers,
            std::function<void(RoutedRequest, Reply)> line = {},
            std::function<void(RoutedRequest, Reply, std::stop_token)> pool = {},
            std::function<std::stop_token(const std::string &)> write_stop = {}) {
    router_.emplace(
        link_.Sink(),
        EngineRequestRouter::Handlers{
            [this](RoutedRequest routed, Reply reply) {
              at_once_.Push(routed.request.request_id());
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
                       }),
            std::move(write_stop)},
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
    router_->Route(Robot(++id, Body::target_submit, "r1", node));
    router_->Route(Robot(++id, Body::target_cancel, "r1", node));
  }
  for (const auto *device : {"d1", "d2"}) {
    for (std::size_t i = 0U; i < kWriters; ++i) {
      const auto node = std::string(device) + "_w" + std::to_string(i);
      // O10: two writes of each writing node outstanding.
      router_->Route(Io(++id, Body::io_set_io_output, device, node));
      router_->Route(Io(++id, Body::io_set_io_output, device, node));
      router_->Route(Io(++id, Body::io_release_io_watch, device, node));
    }
  }
  for (std::size_t i = 0U; i < kMotions + 2U * kWriters; ++i)
    router_->Route(Kind(++id, Body::rules_set_rule_active, "n" + std::to_string(i)));
  EXPECT_EQ(link_.refusals.size(), 0U);
  EXPECT_TRUE(link_.stalled.size() == 0U);
}

TEST_F(RouterTest, AFrameBeyondItsCapacityIsRefusedAndAnAnswerFreesIt) {
  Make(1U);
  router_->OpenRun(kRun, SizeRunCapacities(Table(1U, 0U, {}), {}));
  for (std::uint64_t id = 1U; id <= kOutstandingPerAddressingNode; ++id)
    router_->Route(Robot(id, Body::target_stop, "r1"));
  router_->Route(Robot(10U, Body::target_stop, "r1"));
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->request_id, 10U);
  EXPECT_EQ(refusal->code, core::error_codes::kEngineLinkCapacityExceeded);
  EXPECT_EQ(refusal->reason, link::ErrorReason::element_capacity_reached);
  // The refusal names the target element and the target's identity.
  EXPECT_EQ(refusal->element, link::ErrorDetailsSizeLimitElement::target);
  EXPECT_EQ(refusal->key, "r1/arm");
  // The engine sees a result only after its capacity was returned.
  ASSERT_TRUE(held_.Answer(1U));
  router_->Route(Robot(11U, Body::target_stop, "r1"));
  EXPECT_EQ(at_once_.size(), kOutstandingPerAddressingNode + 1U);
  // A robot no node names, and a run never opened, have no capacity.
  router_->Route(Robot(12U, Body::target_stop, "r9"));
  router_->Route(Robot(13U, Body::target_stop, "r1", std::nullopt, 99U));
  for (const auto &[id, reason] : {std::pair{12U, link::ErrorReason::element_capacity_reached},
                                    std::pair{13U, link::ErrorReason::run_capacities_not_open}}) {
    const auto refused = link_.refusals.Pop();
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->request_id, id);
    EXPECT_EQ(refused->code, core::error_codes::kEngineLinkCapacityExceeded);
    EXPECT_EQ(refused->reason, reason);
    EXPECT_EQ(refused->element, link::ErrorDetailsSizeLimitElement::target);
    EXPECT_EQ(refused->key, id == 12U ? "r9/arm" : "r1/arm");
  }
  // `open_run` is the run's first frame and counted nowhere.
  router_->Route(Kind(14U, Body::run_open_run, std::nullopt, 8U));
  EXPECT_EQ(link_.refusals.size(), 0U);
}

TEST_F(RouterTest, ACapacityRefusalNamesTheTargetAtMaximumIdentityLengths) {
  // OD-596: both capacity reasons carry `key` = component_id/command_target_id
  // of the refused row, each identity at its 128-byte bound (257 bytes with
  // the slash); the same local id under another component is another key.
  Make(1U);
  const std::string component(128U, 'c');
  const std::string target(128U, 't');
  core::ProgramExecutionTableDTO table;
  auto node = Node("m0");
  node.target_effects.push_back(core::ProgramNodeTargetEffectDTO{
      core::ProgramTargetReferenceDTO{core::ControllableComponentId(component), core::CommandTargetId(target)},
      core::CapabilityId("motion"), true});
  table.nodes.push_back(std::move(node));
  router_->OpenRun(kRun, SizeRunCapacities(table, {}));
  const auto request = [&](const std::uint64_t id, const std::string &on, const std::optional<std::uint64_t> run) {
    router_->Route(Req(id, Body::target_stop, on, target, std::nullopt, run));
  };
  for (std::uint64_t id = 1U; id <= kOutstandingPerAddressingNode; ++id) request(id, component, kRun);
  EXPECT_EQ(link_.refusals.size(), 0U);
  request(10U, component, kRun);                // element_capacity_reached
  request(11U, component, std::uint64_t{99U});  // run_capacities_not_open
  request(12U, std::string(128U, 'd'), kRun);   // the same target id under another component
  for (const auto &[id, reason, on] :
       {std::tuple{10U, link::ErrorReason::element_capacity_reached, component},
        std::tuple{11U, link::ErrorReason::run_capacities_not_open, component},
        std::tuple{12U, link::ErrorReason::element_capacity_reached, std::string(128U, 'd')}}) {
    const auto refused = link_.refusals.Pop();
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->request_id, id);
    EXPECT_EQ(refused->reason, reason);
    EXPECT_EQ(refused->element, link::ErrorDetailsSizeLimitElement::target);
    ASSERT_TRUE(refused->key.has_value());
    EXPECT_EQ(refused->key->size(), 257U);
    EXPECT_EQ(*refused->key, on + "/" + target);
  }
}

TEST_F(RouterTest, ANonTargetCapacityRefusalKeepsItsDetails) {
  // A refusal of any other element names its kind and no key.
  Make(1U);
  router_->Route(Kind(1U, Body::rules_set_rule_active, "n0", std::uint64_t{99U}));
  const auto refused = link_.refusals.Pop();
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->reason, link::ErrorReason::run_capacities_not_open);
  EXPECT_EQ(refused->element, link::ErrorDetailsSizeLimitElement::rules);
  EXPECT_FALSE(refused->key.has_value());
}

TEST_F(RouterTest, CloseRunDropsTheRunsRows) {
  Make(1U);
  router_->OpenRun(kRun, SizeRunCapacities(Table(1U, 0U, {}), {}));
  router_->Route(Robot(1U, Body::target_stop, "r1"));
  router_->CloseRun(kRun);
  // The outstanding request still answers; a later one of the run is refused.
  EXPECT_TRUE(held_.Answer(1U));
  router_->Route(Robot(2U, Body::target_stop, "r1"));
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->code, core::error_codes::kEngineLinkCapacityExceeded);
  EXPECT_EQ(refusal->reason, link::ErrorReason::run_capacities_not_open);
}

TEST_F(RouterTest, AThirdWriteOfOneWriterStallsTheDeviceUntilItsWritesEnd) {
  Gate device;
  Make(1U, [&](RoutedRequest, Reply reply) {
    device.Wait();
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 2U, {"d1"}), {}));
  router_->Route(Io(1U, Body::io_set_io_output, "d1", "d1_w0"));  // in flight, held
  router_->Route(Io(2U, Body::io_set_io_output, "d1", "d1_w0"));  // waiting in the line
  router_->Route(Io(3U, Body::io_set_io_output, "d1", "d1_w0"));  // a loop re-entering it
  const auto refusal = link_.refusals.Pop();
  ASSERT_TRUE(refusal.has_value());
  EXPECT_EQ(refusal->request_id, 3U);
  EXPECT_EQ(refusal->code, core::error_codes::kIoDeviceStalled);
  EXPECT_EQ(link_.stalled.Pop(), std::optional<std::string>("d1"));
  // Another writer's write still enters the line (the host refuses only the
  // third write; the latched cell stops what else the Program does).
  router_->Route(Io(4U, Body::io_set_io_output, "d1", "d1_w1"));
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
        static_cast<void>(Answer(reply));
      },
      [&](RoutedRequest routed, Reply reply, std::stop_token) {
        planned.Push(routed.request.request_id());
        static_cast<void>(Answer(reply));
      });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 2U, {"slow", "fast"}), {}));
  router_->Route(Io(1U, Body::io_set_io_output, "slow", "slow_w0"));
  const auto sent = std::chrono::steady_clock::now();
  router_->Route(Io(2U, Body::io_set_io_output, "fast", "fast_w0"));
  router_->Route(Robot(3U, Body::target_submit, "r1", "m0"));  // e.g. a Set TCP step
  router_->Route(Io(4U, Body::io_query_target, "slow", "slow_w1"));  // a read, at once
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
    written.Push(routed.request.request_id());
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 8U, {"d1"}), {}));
  for (std::uint64_t id = 1U; id <= 8U; ++id)
    router_->Route(Io(id, Body::io_set_io_output, "d1", "d1_w" + std::to_string(id - 1U)));
  for (std::uint64_t id = 1U; id <= 8U; ++id) EXPECT_EQ(written.Pop(), id);
}

TEST_F(RouterTest, TwoRobotsPlanAtOnceAndOneRobotsStartsStayInOrder) {
  Gate r1_planning;
  Inbox<std::uint64_t> started;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push(routed.request.request_id());
    if (routed.request.request_id() == 1U) r1_planning.Wait();
    static_cast<void>(Answer(reply));
  });
  auto table = Table(2U, 0U, {}, "r1");
  for (const auto &node : Table(2U, 0U, {}, "r2").nodes) {
    auto renamed = node;
    renamed.instance_id = core::ProgramNodeInstanceId("r2_" + node.instance_id.value());
    table.nodes.push_back(renamed);
  }
  router_->OpenRun(kRun, SizeRunCapacities(table, {}));
  router_->Route(Robot(1U, Body::target_submit, "r1", "m0"));
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Robot(2U, Body::target_submit, "r1", "m1"));  // behind r1's planning
  router_->Route(Robot(3U, Body::target_submit, "r2", "r2_m0"));
  // r2 plans while r1 still plans; r1's next Start waits for r1 only.
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(3U));
  EXPECT_EQ(started.size(), 0U);
  r1_planning.Open();
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(2U));
}

TEST_F(RouterTest, DiscardIsScopedAndStartInterruptsSpeculationOnItsRobot) {
  Gate finish;
  Inbox<std::uint64_t> started;
  Inbox<std::uint64_t> canceled;
  Make(1U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token stop) {
    const auto id = routed.request.request_id();
    std::stop_callback observe(stop, [&] { canceled.Push(id); });
    started.Push(id);
    if (id == 1U) finish.Wait();
    static_cast<void>(Answer(reply));
  });
  core::ProgramExecutionTableDTO table;
  for (const auto *robot : {"r1", "r2"}) table.nodes.push_back(MotionNode(robot, robot));
  router_->OpenRun(kRun, SizeRunCapacities(table, CapacityInputs{2U}));
  router_->Route(Robot(1U, Body::target_prepare, "r1", "r1"));
  EXPECT_EQ(started.Pop(), 1U);
  router_->Route(Robot(2U, Body::target_prepare, "r2", "r2"));
  const ElementKey second{ElementKind::kTarget, "r2", "arm"};
  router_->CancelPreparation(second, 1U, kRun);
  router_->CancelPreparation(second, 2U, kRun);
  EXPECT_EQ(canceled.size(), 0U);
  router_->Route(Robot(3U, Body::target_submit, "r1", "r1"));
  EXPECT_EQ(canceled.Pop(), 1U);
  finish.Open();
  EXPECT_EQ(started.Pop(), 3U);
  EXPECT_EQ(started.Pop(), 2U);
  EXPECT_EQ(canceled.Pop(), 2U);
}

TEST_F(RouterTest, ThePoolServesStartsBeforeBackgroundPlanning) {
  // Different elements compete by class, then posting order.
  Gate busy;
  Inbox<std::uint64_t> started;
  Make(1U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push(routed.request.request_id());
    if (routed.request.request_id() == 1U) busy.Wait();
    static_cast<void>(Answer(reply));
  });
  core::ProgramExecutionTableDTO table;
  for (const auto *robot : {"r1", "r2", "r3"}) table.nodes.push_back(MotionNode(robot, robot));
  table.nodes.push_back(Node("pick"));
  router_->OpenRun(kRun, SizeRunCapacities(table, CapacityInputs{2U}));
  router_->Route(Robot(1U, Body::target_submit, "r1", "r1"));  // holds the one worker
  EXPECT_EQ(started.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Kind(2U, Body::planner_plan_pick, "pick"));
  router_->Route(Robot(3U, Body::target_prepare, "r2", "r2"));
  router_->Route(Robot(4U, Body::target_submit, "r3", "r3"));
  busy.Open();
  for (const std::uint64_t id : {4U, 3U, 2U}) EXPECT_EQ(started.Pop(), id);
}

// E5 (contract §5.11): select and mark run at once while nothing of the
// element is on the pool, and after its observe otherwise; another
// perception component's select never waits for it.
TEST_F(RouterTest, PerceptionSelectWaitsOnlyForItsOwnObserve) {
  Gate observing;
  Inbox<std::uint64_t> pooled;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    pooled.Push(routed.request.request_id());
    if (routed.request.request_id() == 2U) observing.Wait();
    static_cast<void>(Answer(reply));
  });
  core::ProgramExecutionTableDTO table;
  for (int index = 0; index < 4; ++index) table.nodes.push_back(Node("n" + std::to_string(index)));
  router_->OpenRun(kRun, SizeRunCapacities(table, {}));
  router_->Route(Req(1U, Body::perception_select_part, "cam", std::nullopt, "n0"));
  EXPECT_EQ(at_once_.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Req(2U, Body::perception_observe, "cam", std::nullopt, "n1"));
  EXPECT_EQ(pooled.Pop(), std::optional<std::uint64_t>(2U));
  router_->Route(Req(3U, Body::perception_select_part, "cam", std::nullopt, "n2"));   // behind 2
  router_->Route(Req(4U, Body::perception_mark_part, "other", std::nullopt, "n3"));  // at once
  EXPECT_EQ(at_once_.Pop(), std::optional<std::uint64_t>(4U));
  EXPECT_EQ(pooled.size(), 0U);
  observing.Open();
  EXPECT_EQ(pooled.Pop(), std::optional<std::uint64_t>(3U));
  EXPECT_EQ(at_once_.size(), 0U);
}

TEST_F(RouterTest, AQueuedRequestIsWithdrawnAndARunningOneStopped) {
  Inbox<std::uint64_t> entered;
  Inbox<bool> stop_seen;
  Make(1U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token stop) {
    entered.Push(routed.request.request_id());
    if (routed.request.request_id() == 1U) {
      std::mutex mutex;
      std::condition_variable_any changed;
      std::unique_lock lock(mutex);
      // Planning that ends only on its stop (bounded for a failing test).
      static_cast<void>(changed.wait_for(lock, stop, kBound, [] { return false; }));
      stop_seen.Push(stop.stop_requested());
    }
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 0U, {}), {}));
  router_->Route(Robot(1U, Body::target_submit, "r1", "m0"));
  EXPECT_EQ(entered.Pop(), std::optional<std::uint64_t>(1U));
  router_->Route(Robot(2U, Body::target_submit, "r1", "m1"));  // behind 1, same robot
  // Not yet started: withdrawn with its Reply (E4: as if never sent).
  auto withdrawn = router_->Withdraw(2U);
  ASSERT_TRUE(withdrawn.has_value());
  EXPECT_EQ(withdrawn->second.request_id(), 2U);
  EXPECT_FALSE(router_->Withdraw(2U).has_value());
  EXPECT_TRUE(withdrawn->second.Refuse(engine_link::CodeError("operation_cancelled_pre_dispatch", std::nullopt, "kernel")));
  EXPECT_FALSE(Answer(withdrawn->second));  // one end only
  EXPECT_TRUE(router_->StopInFlight(1U));
  EXPECT_EQ(stop_seen.Pop(), std::optional<bool>(true));
  EXPECT_EQ(link_.results.Pop(), std::optional<std::uint64_t>(1U));
  EXPECT_FALSE(router_->StopInFlight(1U));
  EXPECT_EQ(entered.size(), 0U);  // the withdrawn request never ran
}

TEST_F(RouterTest, AnElementsOwnWritesCountUnderO10) {
  Gate device;
  Make(1U, [&](RoutedRequest, Reply reply) { static_cast<void>(Answer(reply)); });
  Inbox<int> written;
  const auto write = [&] {
    device.Wait();
    written.Push(1);
  };
  EXPECT_FALSE(router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write).has_value());
  EXPECT_FALSE(router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write).has_value());
  auto third = router_->EnqueueDeviceWrite("d1", kRun, "trigger_0", write);
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third->in().code, core::error_codes::kIoDeviceStalled);
  EXPECT_EQ(link_.stalled.Pop(), std::optional<std::string>("d1"));
  device.Open();
  EXPECT_EQ(written.Pop(), std::optional<int>(1));
  EXPECT_EQ(written.Pop(), std::optional<int>(1));
  EXPECT_EQ(link_.settled.Pop(), std::optional<std::string>("d1"));
}

std::vector<RoutedRequest> Parsed(ReceivedRequest first, ReceivedRequest second, ReceivedRequest third) {
  std::vector<RoutedRequest> parsed;
  for (auto *request : {&first, &second, &third})
    parsed.push_back(std::get<RoutedRequest>(ParseRoutedRequest(std::move(*request))));
  return parsed;
}

TEST_F(RouterTest, AReservationsWritesEnterTheirLineAtItsCommitAndAnswerAtItsPublish) {
  Inbox<std::uint64_t> written;
  Inbox<std::uint64_t> answered;
  Make(1U, [&](RoutedRequest routed, Reply reply) {
    written.Push(routed.request.request_id());
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 2U, {"d1"}), {}));
  auto reserved = router_->Reserve(
      Parsed(Io(1U, Body::io_set_io_output, "d1", "d1_w0"), Io(2U, Body::io_set_io_output, "d1", "d1_w1"),
             Kind(3U, Body::rules_set_rule_active, "d1_w0")),
      [&](const std::uint64_t id, const std::string &) { answered.Push(id); });
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(reserved));
  const auto reservation = std::get<std::shared_ptr<Reservation>>(std::move(reserved));
  EXPECT_EQ(written.size(), 0U);

  reservation->Commit();
  reservation->Commit();  // once only
  router_->Route(Io(4U, Body::io_set_io_output, "d1", "d1_w0"));  // behind them on the line
  for (const std::uint64_t id : {1U, 2U, 4U}) EXPECT_EQ(written.Pop(), id);
  EXPECT_EQ(at_once_.Pop(), std::optional<std::uint64_t>(3U));
  EXPECT_EQ(link_.results.Pop(), std::optional<std::uint64_t>(4U));
  ASSERT_TRUE(held_.Answer(3U));
  EXPECT_EQ(link_.results.size(), 0U);  // theirs wait
  EXPECT_EQ(answered.size(), 0U);

  reservation->Publish();
  for (const std::uint64_t id : {1U, 2U, 3U}) {
    EXPECT_EQ(link_.results.Pop(), id);
    EXPECT_EQ(answered.Pop(), id);
  }
  EXPECT_EQ(written.size(), 0U);
}

// A request handled at once is handled before the next one of the
// reservation starts: the tree's order also holds on one device.
TEST_F(RouterTest, AReservationsRequestsStartInTheirOrderWhateverServesThem) {
  Inbox<std::uint64_t> written;
  std::atomic<std::size_t> cleared_before{0U};
  Make(1U, [&](RoutedRequest routed, Reply reply) {
    if (routed.request.request_id() == 2U) cleared_before = at_once_.size();
    written.Push(routed.request.request_id());
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 2U, {"d1"}), {}));
  auto reserved = router_->Reserve(
      Parsed(Io(1U, Body::io_clear_outside_change, "d1", "d1_w0"), Io(2U, Body::io_set_io_output, "d1", "d1_w1"),
             Io(3U, Body::io_set_io_output, "d1", "d1_w1")),
      {});
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(reserved));
  std::get<std::shared_ptr<Reservation>>(reserved)->Commit();
  for (const std::uint64_t id : {2U, 3U}) EXPECT_EQ(written.Pop(), id);
  EXPECT_EQ(cleared_before.load(), 1U);
  EXPECT_EQ(at_once_.Pop(), std::optional<std::uint64_t>(1U));
}

// Race the first line's startup from a pool reservation against shutdown.
// The pool owns the in-flight call until it returns. No commit means no write.
TEST_F(RouterTest, ShutdownJoinsAFirstDeviceLineStartedByThePool) {
  Inbox<int> entering;
  Inbox<int> finished;
  Inbox<int> written;
  Make(1U, [&](RoutedRequest, Reply) { written.Push(1); }, {}, [&](const std::string &) {
    entering.Push(1);
    return std::stop_token{};
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 1U, {"d1"}), {}));
  const auto pool = router_->PlanningPool();
  const core::PlanningPoolElement element{core::ControllableComponentId("r1"), core::CommandTargetId("arm")};
  ASSERT_TRUE(pool->Post(element, [&, router = &*router_] {
    std::vector<RoutedRequest> requests;
    requests.push_back(std::get<RoutedRequest>(ParseRoutedRequest(Io(1U, Body::io_set_io_output, "d1", "d1_w0"))));
    auto reserved = router->Reserve(std::move(requests), {});
    finished.Push(std::holds_alternative<std::shared_ptr<Reservation>>(reserved) ? 1 : 0);
  }));
  EXPECT_EQ(entering.Pop(), std::optional<int>(1));
  router_.reset();
  EXPECT_EQ(finished.Pop(), std::optional<int>(1));
  EXPECT_FALSE(pool->Post(element, [] {}));
  EXPECT_EQ(written.size(), 0U);
}

// A pool step that is the last owner of a reservation nobody committed gives
// its places back, and the worker goes on.
TEST_F(RouterTest, APoolStepMayDropTheLastReferenceToAReservation) {
  Inbox<int> done;
  Make(1U);
  const auto reserve = [&] { return router_->ReserveDeviceWrite("d1", kRun, "move/0", [&done] { done.Push(0); }); };
  auto first = reserve();
  auto second = reserve();
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(first));
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(second));
  const core::PlanningPoolElement element{core::ControllableComponentId("r1"), core::CommandTargetId("arm")};
  const auto pool = router_->PlanningPool();
  ASSERT_TRUE(pool->Post(element, [&done, last = std::get<std::shared_ptr<Reservation>>(std::move(first))] {
    done.Push(1);
  }));
  ASSERT_TRUE(pool->Post(element, [&done] { done.Push(2); }));
  EXPECT_EQ(done.Pop(), std::optional<int>(1));
  EXPECT_EQ(done.Pop(), std::optional<int>(2));
  EXPECT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(reserve()));
  EXPECT_EQ(done.size(), 0U);
}

TEST_F(RouterTest, AReservationIsTakenWholeOrNotAndReleasesItsPlaces) {
  Inbox<std::uint64_t> written;
  Make(1U, [&](RoutedRequest routed, Reply reply) {
    written.Push(routed.request.request_id());
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 2U, {"d1"}), {}));
  const auto write = [](const std::uint64_t id, const std::string &node) {
    return Io(id, Body::io_set_io_output, "d1", node);
  };
  // The third write of one writer: none of the three is kept, and no write
  // was refused on the device, so it does not count as stalled.
  auto refused = router_->Reserve(Parsed(write(1U, "d1_w0"), write(2U, "d1_w0"), write(3U, "d1_w0")), {});
  ASSERT_TRUE(std::holds_alternative<engine_routing::Refusal>(refused));
  EXPECT_EQ(std::get<engine_routing::Refusal>(refused).in().code, core::error_codes::kIoDeviceStalled);
  EXPECT_EQ(link_.stalled.size(), 0U);
  for (int round = 0; round < 2; ++round) {
    auto reserved = router_->Reserve(Parsed(write(1U, "d1_w0"), write(2U, "d1_w0"), write(3U, "d1_w1")), {});
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(reserved)) << round;
    // Released, or dropped at the scope's end: neither sends anything.
    const auto reservation = std::get<std::shared_ptr<Reservation>>(std::move(reserved));
    if (round == 0) {
      reservation->Release();
      reservation->Commit();
    }
  }
  router_->Route(write(4U, "d1_w0"));
  EXPECT_EQ(written.Pop(), std::optional<std::uint64_t>(4U));
  EXPECT_EQ(link_.results.Pop(), std::optional<std::uint64_t>(4U));
  EXPECT_EQ(written.size(), 0U);
}

// A write carries its device's Stop from when it was admitted to the line, a
// reserved one from its reservation: a Stop while either waits reaches it.
TEST_F(RouterTest, AWaitingWriteIsReachedByAStopOfItsDevice) {
  Inbox<std::uint64_t> stopped;
  Inbox<std::uint64_t> written;
  Gate first;
  std::map<std::string, std::stop_source> stops{{"d1", {}}, {"d2", {}}};
  Make(1U,
       [&](RoutedRequest routed, Reply reply) {
         const auto id = routed.request.request_id();
         if (id == 1U) first.Wait();
         (routed.write_stop.stop_requested() ? stopped : written).Push(id);
         static_cast<void>(Answer(reply));
       },
       {}, [&](const std::string &device) { return stops.at(device).get_token(); });
  router_->OpenRun(kRun, SizeRunCapacities(Table(0U, 3U, {"d1", "d2"}), {}));
  router_->Route(Io(1U, Body::io_set_io_output, "d2", "d2_w0"));
  router_->Route(Io(2U, Body::io_set_io_output, "d2", "d2_w1"));
  auto reserved = router_->Reserve(
      Parsed(Io(3U, Body::io_set_io_output, "d1", "d1_w0"), Io(4U, Body::io_set_io_output, "d1", "d1_w1"),
             Io(5U, Body::io_set_io_output, "d2", "d2_w2")), {});
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(reserved));

  stops.at("d1").request_stop();
  std::get<std::shared_ptr<Reservation>>(reserved)->Commit();
  EXPECT_EQ(stopped.Pop(), std::optional<std::uint64_t>(3U));
  EXPECT_EQ(stopped.Pop(), std::optional<std::uint64_t>(4U));
  stops.at("d2").request_stop();
  first.Open();
  for (const std::uint64_t id : {1U, 2U, 5U}) EXPECT_EQ(stopped.Pop(), id);
  EXPECT_EQ(written.size(), 0U);
}

TEST_F(RouterTest, AReservedDeviceWriteRunsOnItsLineAtItsCommit) {
  Inbox<int> written;
  Make(1U);
  const auto reserve = [&](const int value) {
    return router_->ReserveDeviceWrite("d1", kRun, "move/0", [&written, value] { written.Push(value); });
  };
  auto first = reserve(1);
  auto second = reserve(2);
  auto third = reserve(3);
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(first));
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<Reservation>>(second));
  ASSERT_TRUE(std::holds_alternative<engine_routing::Refusal>(third));
  std::get<std::shared_ptr<Reservation>>(second)->Commit();
  EXPECT_EQ(written.Pop(), std::optional<int>(2));
  std::get<std::shared_ptr<Reservation>>(first)->Commit();
  EXPECT_EQ(written.Pop(), std::optional<int>(1));
  EXPECT_EQ(written.size(), 0U);
}

TEST_F(RouterTest, ACompetingKernelPlanCancelsSpeculationButWaitsForItsPoolSlot) {
  Gate finish;
  Inbox<std::uint64_t> started;
  Inbox<std::uint64_t> canceled;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token stop) {
    const auto id = routed.request.request_id();
    std::stop_callback on_stop(stop, [&] { canceled.Push(id); });
    started.Push(id);
    finish.Wait();
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 0U, {}, "r1"), {}));
  router_->Route(Robot(1U, Body::target_prepare, "r1", "m0"));
  ASSERT_EQ(started.Pop(), 1U);

  const auto pool = router_->PlanningPool();
  EXPECT_TRUE(pool->Post({core::ControllableComponentId("r1"), core::CommandTargetId("arm")},
                         [&] { started.Push(2U); }));
  EXPECT_EQ(canceled.Pop(), 1U);
  EXPECT_EQ(started.size(), 0U);
  finish.Open();
  EXPECT_EQ(started.Pop(), 2U);
}

// OD-418 (1): the Kernel's motion Prepare after `accepted` runs on the pool
// as a Start of its robot, in post order with that robot's routed Starts,
// beside other robots; once the router is gone the port refuses.
TEST_F(RouterTest, TheKernelsPreparesRunAsTheirRobotsStarts) {
  Gate r1_planning;
  Inbox<std::string> started;
  Make(2U, {}, [&](RoutedRequest routed, Reply reply, std::stop_token) {
    started.Push("routed " + std::to_string(routed.request.request_id()));
    r1_planning.Wait();
    static_cast<void>(Answer(reply));
  });
  router_->OpenRun(kRun, SizeRunCapacities(Table(2U, 0U, {}, "r1"), {}));
  const auto pool = router_->PlanningPool();
  router_->Route(Robot(1U, Body::target_submit, "r1", "m0"));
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
