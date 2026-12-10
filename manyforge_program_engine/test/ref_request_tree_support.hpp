#pragma once

// S2.8 test support for the "Request sending" reference ports
// (test_ref_test_run_sender.cpp, test_ref_test_program_stop_never_waits.cpp): the
// real node actions (S2.3) of several nodes in one real run on a fake host
// link, with an operator Stop hold gate set by the test. No sleep: answers
// are posted by hand and the loop settles; Program time is the fake clock.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {

/// The operator Stop holds named by the test (spec 400 §7.2).
class TestHolds final : public HoldGate {
 public:
  bool Held(const NodeSpec &node) const override { return held.count(node.node_instance_id) != 0U; }
  std::set<std::string> held;
};

[[nodiscard]] inline CanonicalValue::Object RefMoveParameters(const std::string &component = "arm") {
  return {{"target", Target(component)},
          {"base_frame", Obj({{"component_id", Text(component)}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target(component)}})},
          {"goal", Pose()},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] inline CanonicalValue::Object RefSetTcpParameters() {
  return {{"target", Target()}, {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}};
}

[[nodiscard]] inline CanonicalValue RefOutputSignal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("do1")}});
}

[[nodiscard]] inline KeyDeclaration RefOutcomeKey(const std::string &id) {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

/// The motion nodes' `node_outcome` keys (the tests' motion ids `m`, `a`,
/// `b`), with the test's own keys: a captured motion always has its key.
[[nodiscard]] inline std::vector<KeyDeclaration> RefTreeKeys(std::vector<KeyDeclaration> keys) {
  for (const char *motion : {"m", "a", "b"}) {
    const std::string key = NodeOutcomeKey(motion);
    if (std::none_of(keys.begin(), keys.end(), [&key](const KeyDeclaration &declared) { return declared.key == key; }))
      keys.push_back(RefOutcomeKey(motion));
  }
  return keys;
}

/// Several real node actions in one run.
struct RequestTree {
  explicit RequestTree(std::vector<KeyDeclaration> keys = {}) : rig(RefTreeKeys(std::move(keys))) {}

  /// Declares leaf `id` of kind `node_id`; every leaf before Open.
  NodeSpec Node(const std::string &id, const std::string &node_id, CanonicalValue::Object parameters) {
    rig.Register(node_id, std::move(parameters), id);
    NodeSpec node;
    node.node_instance_id = id;
    node.node_id = node_id;
    node.kind = NodeKind::kLeaf;
    return node;
  }

  /// Opens the run; with `settle` its first tick runs.
  ::manyforge::program_engine::Run &Open(NodeSpec root, const bool settle = true) {
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.leaves = &rig.Root(root);  // the factory over the run's branches
    setup.root = std::move(root);
    setup.observer = &observer;
    setup.holds = &holds;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    run = std::get<::manyforge::program_engine::Run *>(opened);
    if (settle)
      engine.Settle();
    return *run;
  }

  /// The result of request `request_id` (its arm's `value`).
  void Answer(const std::uint64_t request_id, CanonicalValue::Object value) {
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, request_id, ArmOf(request_id), std::move(value)));
    engine.Settle();
  }

  void Refuse(const std::uint64_t request_id, std::string code) {
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request_id, std::move(code)));
    engine.Settle();
  }

  /// The `accepted` frame of request `request_id` (its arm's `value`).
  void Accept(const std::uint64_t request_id, CanonicalValue::Object value = {}) {
    Deliver(engine.loop, AcceptedOf(RequestRef{LinkId::kExecutionHost, request_id}, ArmOf(request_id), std::move(value)));
    engine.Settle();
  }

  /// The union arm of host request `request_id`.
  [[nodiscard]] std::string ArmOf(const std::uint64_t request_id) const {
    const SentRequest *sent = engine.host.Find(request_id);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request " << request_id;
      return {};
    }
    return sent->arm;
  }

  /// The commands the host received, in send order.
  [[nodiscard]] std::vector<std::string> Commands() const {
    std::vector<std::string> commands;
    for (const auto &request : engine.host.sent)
      commands.push_back(request.command);
    return commands;
  }

  /// The id of the one request the host received for `command` on the
  /// element of `component_id` (any element when empty); 0 when none.
  [[nodiscard]] std::uint64_t IdOf(const std::string &command, const std::string &component_id = {}) const {
    for (const auto &request : engine.host.sent) {
      if (request.command != command)
        continue;
      if (!component_id.empty()) {
        const CanonicalValue *component = nullptr;
        for (const auto &[name, value] : request.element)
          if (name == "component_id")
            component = &value;
        if (component == nullptr || !component->is_string() || component->as_string() != component_id)
          continue;
      }
      return request.request_id;
    }
    return 0U;
  }

  /// The last recorded end of leaf `id`; null before it finished.
  [[nodiscard]] const RecordingObserver::Finished *FinishedOf(const std::string &id) const {
    const RecordingObserver::Finished *last = nullptr;
    for (const auto &finished : observer.finished)
      if (finished.attempt.node_instance_id == id)
        last = &finished;
    return last;
  }

  [[nodiscard]] std::size_t EnteredCount(const std::string &id) const {
    std::size_t count = 0U;
    for (const auto &attempt : observer.entered)
      if (attempt.node_instance_id == id)
        ++count;
    return count;
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  TestHolds holds;
  ::manyforge::program_engine::Run *run{nullptr};
};

}  // namespace manyforge::program_engine::test
