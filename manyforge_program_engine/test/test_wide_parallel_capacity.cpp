// E5: "every capacity on the way is sized from the Program (one outstanding
// request per node), so a correct Program never meets a limit"; Test line:
// "a Program whose nodes are all outstanding at once (one wide Parallel)
// meets no capacity refusal" (industrial execution model §1 E5; contract §1
// "Capacities", D10, O10).
//
// The engine side: a real run (EventLoop) of one wide Parallel whose leaves
// are the engine's real node actions (S2.3), so every request is the one the
// engine really sends. All of them are outstanding at once, then the
// Parallel ends and every opened request's cancel or release is outstanding
// too. Every frame is routed through the execution host's real router
// (execution_host_engine_routing.cpp, compiled into this test) whose run
// capacities are sized by the host's own `SizeRunCapacities` from the
// Program's execution table: no frame meets `engine_link_capacity_exceeded`
// or `io_device_stalled`.
//
// TODO(C13): the execution table is built here from the same nodes, as the
// deployment capture names them (motion -> a target effect on its robot,
// I/O -> a signal reference on its device). Its real producer is
// manyforge_deployment's `capture_execution_table` (program_contract.cpp),
// which needs a retained node environment; it is not called here.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

#include "execution_host_engine_routing.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace er = ::manyforge::roboplan_backend::host_detail::engine_routing;

constexpr RunId kRun = 7U;
constexpr std::size_t kMotions = 6U;   // on one robot (its Kernel says busy, never the link)
constexpr std::size_t kWrites = 6U;    // io.set_output on one device
constexpr std::size_t kWatches = 6U;   // io.wait_for_input on the same device
constexpr std::size_t kChecks = 6U;    // io.check_input on the same device

[[nodiscard]] CanonicalValue::Object MoveParameters() {
  return {{"target", Target("arm", "tcp")},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target("arm", "tcp")}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(0.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] CanonicalValue Signal(const std::string &name) {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text(name)}});
}

[[nodiscard]] NodeSpec LeafOf(const std::string &id, const std::string &node_id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = node_id;
  node.kind = NodeKind::kLeaf;
  return node;
}

/// The host's side: the real router with its run sized from the table; the
/// handlers keep every reply unanswered (the request stays outstanding).
class Host {
 public:
  explicit Host(const core::ProgramExecutionTableDTO &table)
      : router_(Sink(), Handlers(), 2U) {
    router_.OpenRun(kRun, er::SizeRunCapacities(table, {}));
  }
  ~Host() {
    std::vector<er::Reply> replies;
    {
      const std::lock_guard lock(mutex_);
      replies = std::move(held_);
    }
    for (auto &reply : replies) static_cast<void>(reply.Result({}));
  }
  void Route(std::string frame) {
    router_.Route(engine_link::ReceivedRequest(engine_link::Link::kL1, std::move(frame)));
  }
  std::vector<std::pair<std::uint64_t, std::string>> Refusals() {
    const std::lock_guard lock(mutex_);
    return refusals_;
  }
  std::vector<std::string> Stalled() {
    const std::lock_guard lock(mutex_);
    return stalled_;
  }

 private:
  er::EngineRequestRouter::Sink Sink() {
    return er::EngineRequestRouter::Sink{
        [](std::string) { return true; },
        [this](std::uint64_t id, const link::LinkErrorIn &error) {
          const std::lock_guard lock(mutex_);
          refusals_.emplace_back(id, std::string(error.code));
          return true;
        },
        [this](const std::string &device) {
          const std::lock_guard lock(mutex_);
          stalled_.push_back(device);
        },
        [](const std::string &) {}};
  }
  er::EngineRequestRouter::Handlers Handlers() {
    const auto keep = [this](er::RoutedRequest, er::Reply reply) {
      const std::lock_guard lock(mutex_);
      held_.push_back(std::move(reply));
    };
    return er::EngineRequestRouter::Handlers{
        keep,
        [keep](er::RoutedRequest routed, er::Reply reply, std::stop_token) { keep(std::move(routed), std::move(reply)); },
        [keep](er::RoutedRequest routed, er::Reply reply, std::stop_token) { keep(std::move(routed), std::move(reply)); }};
  }

  std::mutex mutex_;
  std::vector<er::Reply> held_;
  std::vector<std::pair<std::uint64_t, std::string>> refusals_;
  std::vector<std::string> stalled_;
  er::EngineRequestRouter router_;
};

/// The execution host link as the engine's port sends on it: each request
/// recorded (its JSON view, as FakeSender) and its encoded L1 frame kept for
/// the host's router (as EngineLinkPort::Encode).
class EncodingSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request, const std::optional<RunId> run,
                                               const link::NodeAddressIn *node) override {
    const std::uint64_t id = next++;
    sent.push_back(Recorded(request, id, run, node));
    const auto &l1 = std::get<OutgoingRequest::L1>(request.frame);
    link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
    encoder.Begin();
    const link::L1RequestFrameIn frame{id, run, node, &l1.element, l1.body};
    link::L1FrameIn root;
    root.message = {link::L1Message::request, &frame};
    const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
    frames.emplace_back(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    return id;
  }
  void SendRunCapacity(RunId, std::uint32_t, bool) override {}
  std::uint64_t next{1U};
  std::vector<SentRequest> sent;
  std::vector<std::string> frames;
};

core::ProgramExecutionNodeDTO TableNode(const std::string &id, const std::string &node_id) {
  return core::ProgramExecutionNodeDTO{core::ProgramNodeInstanceId(id), node_id, {}};
}

TEST(WideParallel, EveryNodeOutstandingAtOnceMeetsNoCapacityRefusal) {
  // Each node's `node_outcome.<id>` key (written at its result) and the
  // last node's key, as the capture declares them.
  std::vector<KeyDeclaration> keys{Key("done", "int64", KeyAccess::kReadWrite, Int(0))};
  for (const auto *prefix : {"move", "write", "watch", "check"})
    for (std::size_t i = 0U; i < 6U; ++i)
      keys.push_back(Key(NodeOutcomeKey(prefix + std::to_string(i)), "string", KeyAccess::kRead,
                         Text(std::string(kNodeOutcomeNone))));
  keys.push_back(Key(NodeOutcomeKey("last"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone))));
  Rig rig(std::move(keys));
  core::ProgramExecutionTableDTO table;
  std::vector<NodeSpec> children;
  const auto add = [&](const std::string &id, const std::string &node_id, CanonicalValue::Object parameters) {
    rig.Register(node_id, std::move(parameters), id);
    children.push_back(LeafOf(id, node_id));
    auto node = TableNode(id, node_id);
    if (node_id.starts_with("motion."))
      node.target_effects.push_back(core::ProgramNodeTargetEffectDTO{
          core::ProgramTargetReferenceDTO{core::ControllableComponentId("arm"), core::CommandTargetId("tcp")},
          core::CapabilityId("execution.trajectory.execute"), true});
    if (node_id.starts_with("io."))
      node.signal_references.push_back(
          core::ProgramSignalReferenceDTO{core::ControllableComponentId("plc"), "s"});
    table.nodes.push_back(std::move(node));
  };
  for (std::size_t i = 0U; i < kMotions; ++i)
    add("move" + std::to_string(i), "motion.move_to_pose", MoveParameters());
  for (std::size_t i = 0U; i < kWrites; ++i)
    add("write" + std::to_string(i), "io.set_output",
        {{"signal", Signal("do" + std::to_string(i))}, {"value", Flag(true)}});
  for (std::size_t i = 0U; i < kWatches; ++i)
    add("watch" + std::to_string(i), "io.wait_for_input",
        {{"signal", Signal("di" + std::to_string(i))}, {"expected_value", Flag(true)}});
  for (std::size_t i = 0U; i < kChecks; ++i)
    add("check" + std::to_string(i), "io.check_input",
        {{"signal", Signal("di" + std::to_string(i))}, {"expected_value", Flag(true)}});
  // Last: an engine-local node that succeeds at once, so the Parallel (one
  // success ends it) ends every other branch while all of them are open.
  add("last", "logic.set_value", {{"key", Text("done")}, {"value", Int(1)}});
  const std::size_t requesting = kMotions + kWrites + kWatches + kChecks;

  Engine engine;
  EncodingSender sender;
  engine.loop.AttachLink(LinkId::kExecutionHost, sender);
  RecordingObserver observer;
  RunSetup setup;
  setup.program_run_id = kRun;
  setup.root = Parallel("wide", "one", std::move(children));
  setup.leaves = rig.factory.get();
  setup.observer = &observer;
  auto opened = engine.loop.OpenRun(std::move(setup));
  ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
  engine.Settle();

  // Every requesting node sent its request in the same pass: all are
  // outstanding at once (nothing answered yet), each from its own node.
  const auto &sent = sender.sent;
  std::set<std::string> nodes;
  std::size_t starts = 0U;
  for (const auto &request : sent) {
    ASSERT_TRUE(request.node.has_value());
    ASSERT_EQ(request.program_run_id, std::optional<std::uint64_t>(kRun));
    if (request.command == "submit" || request.command == "set_io_output" ||
        request.command == "register_io_watch" || request.command == "query_target") {
      ++starts;
      nodes.insert(request.node->node_instance_id);
    }
  }
  std::string ended;
  for (const auto &finished : observer.finished)
    ended += finished.attempt.node_instance_id + ":" + finished.code + " ";
  EXPECT_EQ(starts, requesting) << "ended: " << ended;
  EXPECT_EQ(nodes.size(), requesting);
  // The Parallel ended its open branches: their cancels and releases were
  // sent behind (E4), still with nothing answered.
  EXPECT_GT(sent.size(), requesting);

  // Every frame reaches the host's router, sized from the same Program.
  Host host(table);
  for (const auto &frame : sender.frames) host.Route(frame);
  std::string refused;
  for (const auto &[id, code] : host.Refusals()) refused += std::to_string(id) + ":" + code + " ";
  EXPECT_TRUE(host.Refusals().empty()) << refused;
  EXPECT_TRUE(host.Stalled().empty());
  ::testing::Test::RecordProperty("outstanding_frames", std::to_string(sent.size()));
}

}  // namespace
}  // namespace manyforge::program_engine::test
