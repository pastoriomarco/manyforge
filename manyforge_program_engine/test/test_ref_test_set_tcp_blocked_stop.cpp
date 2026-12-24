// S2.8: reference test of manyforge_behavior/tests/test_set_tcp_blocked_stop.py
// ported to a real run of two Set TCP nodes in a Sequence (S2.3 actions,
// S2.1 run, E4: a sent Set TCP completes by itself). The operator Stop's
// hold is the run's HoldGate, set by the test; the host's answers are posted
// by hand. The reference's blocked synchronous submit drops (D9: the request
// is sent at entry and the run never waits for it). No sleep.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

#include <set>

namespace manyforge::program_engine::test {
namespace {

using EngineRun = ::manyforge::program_engine::Run;

class SetHolds final : public HoldGate {
 public:
  bool Held(const NodeSpec &node) const override { return held.count(node.node_instance_id) != 0U; }
  std::set<std::string> held;
};

[[nodiscard]] CanonicalValue::Object SetTcp() {
  return {{"target", Target()}, {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}};
}

[[nodiscard]] NodeSpec SetTcpLeaf(const std::string &id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = "motion.set_tcp";
  node.kind = NodeKind::kLeaf;
  return node;
}

struct TwoSetTcp {
  TwoSetTcp() {
    rig.Register("motion.set_tcp", SetTcp(), "first");
    rig.Register("motion.set_tcp", SetTcp(), "second");
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = Sequence("root", {SetTcpLeaf("first"), SetTcpLeaf("second")});
    setup.leaves = rig.factory.get();
    setup.observer = &observer;
    setup.holds = &holds;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    run = std::get<EngineRun *>(opened);
    engine.Settle();
  }
  /// The submit's result: `ended_by` and `caused_by` are nullable members
  /// the result always carries (l1_values.fbs SubmitResult; null here).
  void Answer(const std::uint64_t request_id, CanonicalValue::Object value) {
    value.emplace_back("ended_by", CanonicalValue(nullptr));
    value.emplace_back("caused_by", CanonicalValue(nullptr));
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, request_id, "target_submit", std::move(value)));
    engine.Settle();
  }
  [[nodiscard]] std::size_t Count(const std::string &command) const {
    std::size_t count = 0U;
    for (const auto &request : engine.host.sent)
      count += request.command == command;
    return count;
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  SetHolds holds;
  EngineRun *run{nullptr};
};

// KEEP-AS-REFERENCE test_set_tcp_blocked_stop.py::test_stop_while_a_sent_set_tcp_step_is_blocked_completes_it_then_obeys_policy
// (hold, continue): a Stop after the step was sent does not withdraw it; the
// step completes and its node returns its real result; the Stop policy then
// decides whether the next node starts (hold: only after the release).
TEST(SetTcpBlockedStopReference, AStopWhileASentSetTcpStepIsOutstandingCompletesItThenObeysPolicy) {
  for (const bool hold : {true, false}) {
    TwoSetTcp tree;
    ASSERT_EQ(tree.engine.host.sent.size(), 1U);
    EXPECT_EQ(tree.engine.host.sent[0].command, "submit");
    const std::uint64_t first = tree.engine.host.sent[0].request_id;
    // The selected-scope Stop arrives while the sent step is outstanding.
    if (hold) {
      tree.holds.held = {"root", "first", "second"};
      tree.run->HoldsChanged();
      tree.engine.Settle();
    }
    EXPECT_EQ(tree.engine.host.sent.size(), 1U);  // nothing withdrawn, no cancel
    tree.Answer(first, {{"outcome", Text("succeeded")}});
    ASSERT_EQ(tree.observer.finished.size(), 1U);
    EXPECT_EQ(tree.observer.finished[0].attempt.node_instance_id, "first");
    EXPECT_EQ(tree.observer.finished[0].end, LeafEnd::kSucceeded);
    if (hold) {
      EXPECT_EQ(tree.engine.host.sent.size(), 1U);  // the next node waits for Run/Resume
      tree.holds.held.clear();
      tree.run->HoldsChanged();
      tree.engine.Settle();
    }
    ASSERT_EQ(tree.engine.host.sent.size(), 2U) << (hold ? "hold" : "continue");
    EXPECT_EQ(tree.engine.host.sent[1].command, "submit");
    ASSERT_TRUE(tree.engine.host.sent[1].node.has_value());
    EXPECT_EQ(tree.engine.host.sent[1].node->node_instance_id, "second");
    tree.Answer(tree.engine.host.sent[1].request_id, {{"outcome", Text("succeeded")}});
    EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
    EXPECT_EQ(tree.Count("cancel"), 0U);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
