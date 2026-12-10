// S2.8: reference tests of manyforge_behavior/tests/test_program_stop_never_waits.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), ported to the engine's
// node actions (S2.3) in a real run (S2.1). The Program's Stop nodes
// (`kernel.cell_stop`, `kernel.stop_operation`) send their one Stop at entry
// and never wait behind the run's other requests; a request already sent
// completes with its real result. CHANGED-BY D9: there is no queued Start
// for the Stop to withdraw and no wait for an admission answer; the element
// applies the Stop on arrival and holds later Starts before admission, so
// such a Start is not started (E4 row 1) and is made afresh on Run/Resume.
// A fake link answers by hand; no sleep.

#include "ref_request_tree_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object Write() { return {{"signal", RefOutputSignal()}, {"value", Flag(true)}}; }

[[nodiscard]] CanonicalValue::Object Succeeded() { return {{"outcome", Text("succeeded")}}; }

/// A contained Stop's result. Test-input correction (typed L1 StopResult,
/// l1_values.fbs): no Stop result carries a top-level `result`; the host's
/// `contained` is `stop_status.result != some_failed` (node_actions.cpp
/// LatchResult, kernel_cell_stop).
[[nodiscard]] CanonicalValue::Object Stopped() { return {{"contained", Flag(true)}}; }

/// The result/accepted union arm that answers a request of arm `arm`: the
/// host answers a `*_stop_query` / `*_reset_query` request (the Program's
/// stop/reset of a target) in the `*_stop` / `*_reset` arm
/// (manyforge_roboplan execution_host_engine_elements.cpp:195-210).
[[nodiscard]] std::string AnswerArm(std::string arm) {
  for (const std::string_view query : {"_stop_query", "_reset_query"})
    if (arm.size() > query.size() && arm.ends_with(query))
      arm.resize(arm.size() - std::string_view("_query").size());
  return arm;
}

/// The result of host request `request_id` with `value` completed to its
/// answer arm's shape (typed_values_support.hpp), as RequestTree::Answer posts it.
void Answer(RequestTree &tree, const std::uint64_t request_id, CanonicalValue::Object value) {
  Deliver(tree.engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request_id,
                                                AnswerArm(tree.ArmOf(request_id)), std::move(value)));
  tree.engine.Settle();
}

/// The `accepted` frame of host request `request_id`, its value completed
/// to its arm's shape (typed_values_support.hpp), as RequestTree::Accept posts it.
void Accept(RequestTree &tree, const std::uint64_t request_id, CanonicalValue::Object value = {}) {
  const std::string arm = AnswerArm(tree.ArmOf(request_id));
  Deliver(tree.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, request_id}, arm,
                     completion::Completed(completion::ArmTable("L1Accepted", arm), std::move(value))));
  tree.engine.Settle();
}

/// The Program Stop node of `kind` (its target `arm` for stop_operation)
/// and the command it sends.
struct StopKind {
  std::string node_id;
  std::string command;
  CanonicalValue::Object parameters;
};

[[nodiscard]] std::vector<StopKind> StopKinds() {
  return {{"kernel.cell_stop", "cell_stop", {}},
          {"kernel.stop_operation", "stop", {{"target", Target("arm")}}}};
}

// --- Pick planning (as test_node_actions.cpp's planning rows). ---

[[nodiscard]] CanonicalValue Envelope() {
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  return Obj({{"position_min_m", zero}, {"position_max_m", zero},
              {"orientation_rpy_min_deg", zero}, {"orientation_rpy_max_deg", zero}});
}

[[nodiscard]] CanonicalValue::Object PickParameters() {
  return {{"target", Target()},
          {"tool_target", Target("gripper", "jaw")},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"carrier_frame_ref", Obj({{"component_id", Text("gripper")}, {"frame_id", Text("tool0")}})},
          {"selected_object_id", Text("box")},
          {"synthesis", Obj({{"pick_offset_envelope", Envelope()}, {"approach_offset_envelope", Envelope()}})},
          {"tool_position", Named("closed")},
          {"output_key", Text("plan")}};
}

[[nodiscard]] CanonicalValue::Object NoFeasibleCandidate(const std::string &sequence_id) {
  CanonicalValue::Object planning{{"schema_version", Text("manyforge.pick_place_planning_result.v1")},
                                  {"sequence_id", Text(sequence_id)},
                                  {"kind", Text("pick")},
                                  {"selected_object_id", Text("box")},
                                  {"status", Text("no_feasible_candidate")},
                                  {"attempted_candidate_count", Int(3)},
                                  {"reports", Arr({})}};
  return {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text("pick")}, {"state", Text("done")},
                                {"planning_result", Obj(std::move(planning))}})}};
}

// CHANGED-BY D9 test_program_stop_never_waits.py::test_a_program_stop_is_sent_and_read_inside_the_tick
// (both parameters): the Stop is one request sent at entry; no read follows;
// its result ends the node.
TEST(ProgramStopNeverWaitsReference, AProgramStopIsSentAtEntryAndItsResultEndsIt) {
  for (const StopKind &kind : StopKinds()) {
    Rig rig;
    auto action = rig.Make(kind.node_id, kind.parameters);
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running()) << kind.node_id;
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, kind.command);
    const RequestRef stop = context.LastRef();
    const std::string arm = AnswerArm(context.ArmOf(stop));
    EXPECT_TRUE(JudgeAct(*action, context,
                         AcceptedOf(stop, arm, completion::Completed(completion::ArmTable("L1Accepted", arm), {})))
                    .running());
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultFrame(LinkId::kExecutionHost, stop.request_id, arm, Stopped()))
                    .succeeded());
    EXPECT_EQ(context.sent.size(), 1U);  // no read
  }
}

// KEEP-AS-REFERENCE test_program_stop_never_waits.py::parallel_move_and_stop_the_stop_is_sent_at_once:
// Parallel[move, cell_stop]: the Stop leaves in the first tick, without
// waiting for the start's answer, and succeeds on its own result.
TEST(ProgramStopNeverWaitsReference, ParallelMoveAndStopTheStopIsSentAtOnce) {
  RequestTree tree;
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {move, stop}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "cell_stop"}));
  EXPECT_EQ(tree.FinishedOf("s"), nullptr);
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  ASSERT_NE(tree.FinishedOf("s"), nullptr);
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.FinishedOf("m"), nullptr);
}

// CHANGED-BY D9 test_program_stop_never_waits.py::test_no_queued_motion_start_reaches_the_host_after_the_program_stop
// (both parameters): the element holds the Start that reaches it after the
// Stop; the move is not started (no failure, nothing admitted, no cancel)
// and is made afresh on Run/Resume.
TEST(ProgramStopNeverWaitsReference, NoMotionStartIsAdmittedAfterTheProgramStop) {
  for (const StopKind &kind : StopKinds()) {
    RequestTree tree;
    const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
    const NodeSpec stop = tree.Node("s", kind.node_id, kind.parameters);
    tree.Open(Parallel("p", "all", {move, stop}));
    EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", kind.command})) << kind.node_id;
    Answer(tree, tree.IdOf(kind.command), Stopped());
    tree.Refuse(tree.IdOf("submit"), "program_run_stop_fence_active");
    ASSERT_NE(tree.FinishedOf("m"), nullptr);
    EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kNotStarted);
    EXPECT_FALSE(tree.run->tree_end().has_value());
    EXPECT_EQ(tree.Commands().size(), 2U);
    tree.run->HoldsChanged();  // Run/Resume
    tree.engine.Settle();
    EXPECT_EQ(tree.EnteredCount("m"), 2U);
    EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", kind.command, "submit"}));
  }
}

// CHANGED-BY D9 test_program_stop_never_waits.py::a_program_stop_on_another_target_leaves_the_queued_start:
// `kernel.stop_operation` is one Stop to its own target's element; another
// target's start is not cancelled and ends with its real result.
TEST(ProgramStopNeverWaitsReference, AProgramStopOnAnotherTargetLeavesTheStart) {
  RequestTree tree;
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters("arm_a"));
  const NodeSpec stop = tree.Node("s", "kernel.stop_operation", {{"target", Target("arm_b")}});
  tree.Open(Parallel("p", "all", {move, stop}));
  EXPECT_NE(tree.IdOf("stop", "arm_b"), 0U);
  Answer(tree, tree.IdOf("stop"), Stopped());
  EXPECT_EQ(tree.FinishedOf("m"), nullptr);
  Answer(tree, tree.IdOf("submit", "arm_a"), Succeeded());
  EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "stop"}));
}

// CHANGED-BY D9/E4 test_program_stop_never_waits.py::test_a_withdrawn_start_holds_or_fails_as_base_on_the_stop_scope
// (both parameters: held, not held): a Start the element held before
// admission is not started and is made afresh on Run/Resume, once its node
// is no longer held.
TEST(ProgramStopNeverWaitsReference, AHeldStartIsNotStartedAndIsMadeAfreshOnResume) {
  for (const bool held : {true, false}) {
    RequestTree tree;
    const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
    const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
    tree.Open(Parallel("p", "all", {move, stop}));
    if (held)
      tree.holds.held = {"m"};
    tree.Refuse(tree.IdOf("submit"), "program_run_stop_fence_active");
    ASSERT_NE(tree.FinishedOf("m"), nullptr);
    EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kNotStarted) << held;
    tree.run->HoldsChanged();
    tree.engine.Settle();
    if (held) {
      EXPECT_EQ(tree.EnteredCount("m"), 1U);  // still held: not entered
      tree.holds.held.clear();
      tree.run->HoldsChanged();
      tree.engine.Settle();
    }
    EXPECT_EQ(tree.EnteredCount("m"), 2U) << held;
    EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "cell_stop", "submit"})) << held;
    EXPECT_FALSE(tree.run->tree_end().has_value());
  }
}

// KEEP-AS-REFERENCE test_program_stop_never_waits.py::a_program_stop_follows_a_motion_start_in_flight:
// the start entered first reaches the host first, the Stop after it; the
// admitted move observes its operation as a started one does.
TEST(ProgramStopNeverWaitsReference, AProgramStopFollowsAMotionStartInFlight) {
  RequestTree tree;
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {move, stop}));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "cell_stop"}));
  Accept(tree, tree.IdOf("submit"));
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  ASSERT_NE(tree.FinishedOf("s"), nullptr);
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.FinishedOf("m"), nullptr);  // admitted: still running
  Answer(tree, tree.IdOf("submit"), Succeeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
}

// KEEP-AS-REFERENCE test_program_stop_never_waits.py::a_program_stop_during_planning_leaves_the_planning_job:
// the Stop is sent at once, the job is not cancelled, and the planning node
// ends with the job's real result.
TEST(ProgramStopNeverWaitsReference, AProgramStopDuringPlanningLeavesThePlanningJob) {
  RequestTree tree({Key("plan", "pick_planning_result")});
  tree.rig.binding.gripper.command_schema_id = "gripper.v1";
  tree.rig.binding.gripper.command_schema_revision = "1";
  tree.rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
  const NodeSpec planning = tree.Node("pl", "planning.plan_pick_sequence", PickParameters());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {planning, stop}));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"plan_pick", "cell_stop"}));
  const std::string sequence_id =
      Member(Member(tree.engine.host.sent[0].members, "intent").as_object(), "sequence_id").as_string();
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  Answer(tree, tree.IdOf("plan_pick"), NoFeasibleCandidate(sequence_id));
  ASSERT_NE(tree.FinishedOf("pl"), nullptr);
  EXPECT_EQ(tree.FinishedOf("pl")->end, LeafEnd::kFailed);
  EXPECT_EQ(tree.FinishedOf("pl")->code, "no_feasible_candidate");
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"plan_pick", "cell_stop"}));  // no cancel
}

// CHANGED-BY D9 test_program_stop_never_waits.py::a_program_stop_while_a_motion_start_is_queued:
// a write in flight, a start and the Stop: the Stop is sent at once; the
// write ends with its real result; the start reaching the element after the
// Stop is held there (not started, nothing admitted).
TEST(ProgramStopNeverWaitsReference, AProgramStopWhileAWriteIsInFlightAndAStartFollows) {
  RequestTree tree;
  const NodeSpec write = tree.Node("w", "io.set_output", Write());
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {write, move, stop}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output", "submit", "cell_stop"}));
  tree.Refuse(tree.IdOf("submit"), "program_run_stop_fence_active");
  Answer(tree, tree.IdOf("set_io_output"), {{"result", Obj({{"outcome", Text("succeeded")}})}});
  ASSERT_NE(tree.FinishedOf("w"), nullptr);
  EXPECT_EQ(tree.FinishedOf("w")->end, LeafEnd::kSucceeded);
  ASSERT_NE(tree.FinishedOf("m"), nullptr);
  EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kNotStarted);
  EXPECT_EQ(tree.Commands().size(), 3U);
}

// CHANGED-BY D9 test_program_stop_never_waits.py::a_program_stop_while_a_motion_start_is_queued_is_not_delayed:
// the Stop is sent and completes while the write is still in flight; the
// write then ends with its real result.
TEST(ProgramStopNeverWaitsReference, AProgramStopIsNotDelayedByAWriteInFlight) {
  RequestTree tree;
  const NodeSpec write = tree.Node("w", "io.set_output", Write());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {write, stop}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output", "cell_stop"}));
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.FinishedOf("w"), nullptr);
  Answer(tree, tree.IdOf("set_io_output"), {{"result", Obj({{"outcome", Text("succeeded")}})}});
  EXPECT_EQ(tree.FinishedOf("w")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
}

// CHANGED-BY D9 test_program_stop_never_waits.py::a_halt_leaves_a_sent_program_stop_and_execute_reads_it:
// a Halt does not touch a sent Stop; its result during the Halt ends the
// node after Execute, with no second request.
TEST(ProgramStopNeverWaitsReference, AHaltLeavesASentProgramStop) {
  RequestTree tree;
  tree.Open(tree.Node("s", "kernel.cell_stop", {}));
  tree.run->SetHalted(true);
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  EXPECT_EQ(tree.FinishedOf("s"), nullptr);
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_NE(tree.FinishedOf("s"), nullptr);
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"cell_stop"}));
}

// CHANGED-BY E4 (class C) test_program_stop_never_waits.py::a_forced_end_after_a_program_stop_was_sent_ends_its_observation
// (PHASE0-TEST-INVENTORY "Reclassified during S2.8": the Forced End of a
// sent Stop node waits for the Stop's result): a Forced Program End after
// the Stop was sent leaves the accepted Stop to complete; the tree ends with
// its result; nothing else is sent.
TEST(ProgramStopNeverWaitsReference, AForcedEndAfterAProgramStopWasSentEndsItsObservation) {
  RequestTree tree;
  tree.Open(tree.Node("s", "kernel.cell_stop", {}));
  Accept(tree, tree.IdOf("cell_stop"));
  tree.run->EndTree();
  tree.engine.Settle();
  EXPECT_FALSE(tree.run->tree_end().has_value());  // the sent Stop completes by itself
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  EXPECT_TRUE(tree.run->tree_end().has_value());
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"cell_stop"}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
