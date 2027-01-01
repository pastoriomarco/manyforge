// S2.3: the E4 table (model E4, §2.3; inventory gap 9) — one test per cell
// of request kind (completes by itself C, opens something O, none L) by
// cause (the parent ends it, an operator Stop holds it, Program Stop,
// Reset) by moment (not sent, sent), with the node's result, its keys and
// what the tree does next. Program Stop and Reset end the tree through the
// same End as a parent (Run::EndTree), so their cells are the parent's; an
// operator Stop acts at the element (contract §5) and reaches the leaf as
// its request's result. Reference: test_run_sender.py (KEEP: E4 cells),
// test_executable_node_runtime.py (interrupted / owner_cancellation_failed).

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include <set>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object Move() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] KeyDeclaration Outcome(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue Signal() { return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}}); }

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value.
[[nodiscard]] CanonicalValue::Object Observed(const SentRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", value}, {"quality", Text(quality)}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

// --- C: completes by itself. ---

// KEEP-AS-REFERENCE forced_end_after_the_write_was_sent_returns_the_real_result.
TEST(E4CompletesByItself, EndedAfterItWasSentItCompletesAndItsKeysAreWritten) {
  Rig rig({Key("seen", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  EXPECT_EQ(end.wait()->requests().size(), 1U);
  EXPECT_EQ(context.sent.size(), 1U);  // no cancel: a read completes
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed(context.Last(), Flag(true), "fresh"))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

// An operator Stop has no effect on a sent read or write (contract §5.3): the
// real result and keys are recorded, also while the node is held.
TEST(E4CompletesByItself, UnderAnOperatorStopItsRealResultIsRecorded) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"outcome", Text("succeeded")}})}}))
                  .succeeded());
}

[[nodiscard]] CanonicalValue::Object OutputParameters(const bool batch) {
  const auto signal = [](const char *name) {
    return Obj({{"component_id", Text("plc")}, {"signal_name", Text(name)}});
  };
  if (!batch) return {{"signal", signal("out1")}, {"value", Flag(true)}};
  return {{"outputs", Arr({Obj({{"signal", signal("out1")}, {"value", Flag(true)}}),
                           Obj({{"signal", signal("out2")}, {"value", Flag(false)}})})}};
}

enum class WriteResult { kPrevented, kApplied, kNotApplied };

[[nodiscard]] CanonicalValue::Object OutputAnswer(const WriteResult result) {
  if (result == WriteResult::kApplied)
    return {{"result", Obj({{"outcome", Text("succeeded")}})}};
  const bool prevented = result == WriteResult::kPrevented;
  CanonicalValue::Object error{{"code", Text(prevented ? "component_action_interrupted_by_stop" : "io_output_not_applied")},
                               {"producer", Text("kernel")}, {"details", Obj({})}};
  if (prevented) error.emplace_back("reason", Text("stop_before_output_sent"));
  return {{"result", Obj({{"outcome", Text("failed")}, {"error", Obj(std::move(error))}})}};
}

// The engine already sent one request to the host. A Stop may still prevent
// the device send. In either case the host's one answer settles the whole write.
TEST(E4CompletesByItself, AnOutputRequestKeepsItsTypedResultAcrossEnd) {
  for (const bool batch : {false, true}) {
    for (const auto result : {WriteResult::kPrevented, WriteResult::kApplied, WriteResult::kNotApplied}) {
      SCOPED_TRACE(batch);
      SCOPED_TRACE(static_cast<int>(result));
      Rig rig;
      auto action = rig.Make(batch ? "io.set_outputs" : "io.set_output", OutputParameters(batch));
      auto context = rig.Context();
      ASSERT_TRUE(action->Enter(context).running());
      ASSERT_EQ(context.sent.size(), 1U);
      const auto write = context.LastRef();
      EXPECT_EQ(context.Last().command, batch ? "set_io_outputs" : "set_io_output");
      if (batch) {
        EXPECT_EQ(Member(Member(context.Last().members, "request").as_object(), "outputs").as_array().size(), 2U);
      }
      const auto end = action->End(context);
      ASSERT_FALSE(end.ended());
      EXPECT_EQ(end.wait()->requests().size(), 1U);
      ASSERT_EQ(context.sent.size(), 1U);
      const auto step = JudgeAct(*action, context, CompleteResultOf(context, write, OutputAnswer(result)));
      EXPECT_FALSE(step.interrupted());
      EXPECT_EQ(context.sent.size(), 1U);
      if (result == WriteResult::kApplied) {
        EXPECT_TRUE(step.succeeded());
      } else {
        ASSERT_TRUE(step.failed());
        ASSERT_TRUE(step.failure().has_value());
        if (result == WriteResult::kPrevented) {
          EXPECT_EQ(step.failure()->code(), "component_action_interrupted_by_stop");
          EXPECT_EQ(step.failure()->reason(), ErrorReason::stop_before_output_sent);
        } else {
          EXPECT_EQ(step.failure()->code(), "io_output_not_applied");
        }
      }
    }
  }
}

// --- O: opens something. ---

// CHANGED-BY D4
// forced_end_after_a_motion_start_was_sent_cancels_what_it_started;
// every_cancellable_leaf_adapter_reports_interrupted_and_no_other_does.
TEST(E4OpensSomething, EndedAfterItWasSentItIsCancelledAndRecordedInterrupted) {
  Rig rig({Outcome()});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_EQ(Member(context.Last().members, "target_request_id"), Int(1));
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("cancelling")}})).running());
  // D4: resident until settled F4 assessment decides closure, then closes and waits for close answer.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("interrupted")}})).running());
  ASSERT_TRUE(
      JudgeAct(*action, context,
                   CompleteFactOf(submit, "operation_assessment",
                          {{"operation_id", Int(41)},
                           {"resident", Flag(true)},
                           {"operation", Obj({{"operation_id", Int(41)},
                                              {"operation_revision", Int(4)},
                                              {"state", Text("stopped")},
                                              {"stop_event_id", Int(2)}})},
                           {"recovery_assessment", Obj({{"execution_state", Text("Stopped")},
                                                        {"status", Text("action_required")},
                                                        {"eligible_close", Flag(true)},
                                                        {"assessment_revision", Int(6)},
                                                        {"control_command_epoch", Int(3)},
                                                        {"execution_id", Int(19)}})}}))
          .running());
  ASSERT_EQ(context.sent.size(), 3U);
  EXPECT_EQ(context.Last().command, "close_operation");
  const LeafStep result =
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  EXPECT_TRUE(result.interrupted());
  EXPECT_EQ(result.failure()->code(), "operation_stopped");
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read(NodeOutcomeKey("n1"))), Text("none"));
}

// E4: "or the real result if it had completed first" (cancel `already_ended`).
TEST(E4OpensSomething, ARequestThatCompletedBeforeTheCancelRecordsItsRealResultAndKeys) {
  Rig rig({Outcome()});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  static_cast<void>(action->End(context));
  const LeafStep result = JudgeAct(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("succeeded")}}));
  EXPECT_TRUE(result.succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read(NodeOutcomeKey("n1"))), Text("completed"));
}

// KEEP-AS-REFERENCE refused_cancellation_reports_failure_never_interrupted.
TEST(E4OpensSomething, ARefusedCancellationIsOwnerCancellationFailed) {
  Rig rig({Outcome()});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  static_cast<void>(action->End(context));
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "operation_not_cancellable"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "owner_cancellation_failed");
}

// An operator Stop cancels a motion at the element: the result is
// `interrupted`, the node is re-entered fresh once released (tree below).
TEST(E4OpensSomething, AnOperatorStopAtTheElementIsRecordedInterrupted) {
  Rig rig({Outcome()});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("interrupted")}})).interrupted());
}

// Not sent, held: the element held the Start before admission (E4 row 1).
TEST(E4OpensSomething, AStartHeldBeforeAdmissionIsNotStarted) {
  Rig rig({Outcome()});
  auto action = rig.Make("motion.move_to_pose", Move());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("held_before_admission")}}))
                  .not_started());
}

// A watch ended early is released; a match crossing the release is the
// real result (ordering R7).
TEST(E4OpensSomething, AWatchEndedEarlyIsReleasedAndAMatchCrossingItIsTheResult) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", {{"signal", Signal()}, {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(watch, "watch_matched", NoSampleMatch())).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, watch, {{"released_by", Text("release_io_watch")}, {"outcome", Text("matched")}})).succeeded());
}

// A pneumatic command (O3) ended early is cancelled at the element.
TEST(E4OpensSomething, APneumaticCommandEndedEarlyIsCancelledAtTheElement) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("target"));
}

// --- L: no request. ---

TEST(E4EngineLocal, ATimerIsEndedInPlace) {
  Rig rig;
  auto action = rig.Make("timer", {{"duration_s", Num(1.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->End(context).ended());
  EXPECT_TRUE(context.sent.empty());
}

TEST(E4EngineLocal, AValueWaitIsEndedInPlaceAndItsWatchDropped) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  auto action = rig.Make("logic.wait_for_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(1)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->End(context).ended());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(1), OperatorOrigin())));
  EXPECT_TRUE(rig.events.Met().empty());
}

// --- The tree's side: D4 b, the not-started and held re-entry. ---

class SetHolds final : public HoldGate {
 public:
  bool Held(const NodeSpec &node) const override { return held.count(node.node_instance_id) != 0U; }
  std::set<std::string> held;
};

[[nodiscard]] NodeSpec MotionLeaf(const std::string &id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = "motion.move_to_pose";
  node.kind = NodeKind::kLeaf;
  return node;
}

struct TreeRig {
  TreeRig() : rig({Outcome("m")}) { rig.Register("motion.move_to_pose", Move(), "m"); }
  ::manyforge::program_engine::Run &Open(NodeSpec root) {
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = std::move(root);
    setup.leaves = rig.factory.get();
    setup.observer = &observer;
    setup.holds = &holds;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    return *std::get<::manyforge::program_engine::Run *>(opened);
  }
  void Answer(const std::uint64_t request_id, CanonicalValue::Object value) {
    const SentRequest *sent = engine.host.Find(request_id);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request_id, sent->arm, std::move(value)));
  }
  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  SetHolds holds;
};

// CHANGED-BY D4
// Program Stop: the tree ends only once the cancelled motion's settled Stop
// assessment and close answer are recorded.
TEST(E4Tree, AProgramStopEndsTheTreeOnlyOnceTheCancelledMotionIsRecorded) {
  TreeRig tree;
  ::manyforge::program_engine::Run &run = tree.Open(MotionLeaf("m"));
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 1U);
  run.EndTree();
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 2U);
  EXPECT_EQ(tree.engine.host.sent[1].command, "cancel");
  EXPECT_FALSE(run.tree_end().has_value());
  tree.Answer(1U, {{"outcome", Text("interrupted")}});
  tree.engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  tree.engine.PostFact("operation_assessment", {{"request_id", Int(1)}},
                       CompletedFactValue(LinkId::kExecutionHost, "operation_assessment", {{"operation_id", Int(41)},
                        {"resident", Flag(true)},
                        {"operation", Obj({{"operation_id", Int(41)},
                                           {"operation_revision", Int(4)},
                                           {"state", Text("stopped")},
                                           {"stop_event_id", Int(2)}})},
                        {"recovery_assessment", Obj({{"execution_state", Text("Stopped")},
                                                     {"status", Text("action_required")},
                                                     {"eligible_close", Flag(true)},
                                                     {"assessment_revision", Int(6)},
                                                     {"control_command_epoch", Int(3)},
                                                     {"execution_id", Int(19)}})}}));
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 3U);
  EXPECT_EQ(tree.engine.host.sent[2].command, "close_operation");
  tree.Answer(tree.engine.host.sent[2].request_id, {{"result", Obj({{"accepted", Flag(true)}})}});
  tree.engine.Settle();
  ASSERT_TRUE(run.tree_end().has_value());
  ASSERT_EQ(tree.observer.finished.size(), 1U);
  EXPECT_EQ(tree.observer.finished[0].end, LeafEnd::kInterrupted);
  EXPECT_TRUE(tree.observer.finished[0].ended_by_parent);
}

// E4 row 1: a Start held before admission leaves the node not started; it is
// entered again, as a fresh attempt, when the holds change.
TEST(E4Tree, ANotStartedNodeIsEnteredAgainFreshWhenItsHoldsChange) {
  TreeRig tree;
  ::manyforge::program_engine::Run &run = tree.Open(MotionLeaf("m"));
  tree.engine.Settle();
  tree.Answer(1U, {{"outcome", Text("held_before_admission")}});
  tree.engine.Settle();
  EXPECT_EQ(tree.engine.host.sent.size(), 1U);
  EXPECT_FALSE(run.tree_end().has_value());
  run.HoldsChanged();
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 2U);
  EXPECT_EQ(tree.engine.host.sent[1].command, "submit");
  ASSERT_EQ(tree.observer.entered.size(), 2U);
  EXPECT_NE(tree.observer.entered[0].node_attempt_id, tree.observer.entered[1].node_attempt_id);
}

// An operator Stop holding the node: interrupted, then re-entered once released.
TEST(E4Tree, AHeldInterruptedNodeIsEnteredAgainOnceReleased) {
  TreeRig tree;
  ::manyforge::program_engine::Run &run = tree.Open(MotionLeaf("m"));
  tree.engine.Settle();
  tree.holds.held.insert("m");
  tree.Answer(1U, {{"outcome", Text("interrupted")}});
  tree.engine.Settle();
  EXPECT_EQ(tree.engine.host.sent.size(), 1U);
  tree.holds.held.clear();
  run.HoldsChanged();
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 2U);
  EXPECT_EQ(tree.engine.host.sent[1].command, "submit");
}

// The operator holds the tree while the answer arrives. On release a
// Sequence continues after success and a Fallback after failure. Neither
// path re-enters the write, even if Stop prevented the device send.
TEST(E4Tree, ReleasingAHoldContinuesFromTheAtomicOutputResult) {
  for (const bool batch : {false, true}) {
    for (const auto result : {WriteResult::kPrevented, WriteResult::kApplied, WriteResult::kNotApplied}) {
      SCOPED_TRACE(batch);
      SCOPED_TRACE(static_cast<int>(result));
      TreeRig tree;
      auto write = Leaf("write");
      write.node_id = batch ? "io.set_outputs" : "io.set_output";
      tree.rig.Register(write.node_id, OutputParameters(batch), "write");
      const bool applied = result == WriteResult::kApplied;
      auto root = applied ? Sequence("root", {write, MotionLeaf("m")}) : Fallback("root", {write, MotionLeaf("m")});
      tree.rig.Root(root);
      auto &run = tree.Open(std::move(root));
      tree.engine.Settle();
      ASSERT_EQ(tree.engine.host.sent.size(), 1U);
      tree.holds.held = {"write", "m"};
      tree.Answer(1U, OutputAnswer(result));
      tree.engine.Settle();
      ASSERT_EQ(tree.observer.finished.size(), 1U);
      EXPECT_EQ(tree.observer.finished.front().end, applied ? LeafEnd::kSucceeded : LeafEnd::kFailed);
      EXPECT_EQ(tree.engine.host.sent.size(), 1U);
      tree.holds.held.clear();
      run.HoldsChanged();
      tree.engine.Settle();
      ASSERT_EQ(tree.engine.host.sent.size(), 2U);
      ASSERT_EQ(tree.engine.host.sent.back().command, "submit");
      tree.Answer(2U, {{"outcome", Text("succeeded")}});
      tree.engine.Settle();
      EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
      EXPECT_EQ(tree.observer.finished.size(), 2U);
    }
  }
}

// E3: a late result of an ended attempt changes no other attempt.
TEST(E4Tree, ALateResultOfAnEndedAttemptChangesNoOtherAttempt) {
  TreeRig tree;
  ::manyforge::program_engine::Run &run = tree.Open(MotionLeaf("m"));
  tree.engine.Settle();
  tree.Answer(1U, {{"outcome", Text("held_before_admission")}});
  tree.engine.Settle();
  run.HoldsChanged();
  tree.engine.Settle();
  // The first attempt's request again: its result ended it, so the link rule
  // refuses a second one before any attempt sees it (EventLoop::Admit,
  // event_loop.cpp:519-523; inventory L-030: a result names an outstanding
  // request). It reaches no attempt. OD-499 (62) B12: this refusal is the
  // confirmed E3 reading.
  const HeldEvent again = CompleteResultFrame(LinkId::kExecutionHost, 1U, "target_submit", {{"outcome", Text("succeeded")}});
  EXPECT_TRUE(tree.engine.loop.Admit(again.frame()).has_value());
  tree.engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  tree.Answer(2U, {{"outcome", Text("succeeded")}});
  tree.engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

}  // namespace
}  // namespace manyforge::program_engine::test
