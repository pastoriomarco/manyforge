// S2.8: reference tests of manyforge_behavior/tests/test_run_sender.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), ported to the engine's
// node actions (S2.3) and its run (S2.1). The run sender is gone (D9, D10):
// every request leaves at the node's entry. Each port keeps its reference's
// expected result; the mechanism words (queued, withdrawn, off the tick)
// drop. CHANGED-BY D9/E4: "not yet sent" is "the node is not entered" (a
// Halt, an operator Stop hold) or "the element held the Start before
// admission" (not started); nothing is withdrawn or resent. CHANGED-BY D22:
// the pneumatic command is one request. A fake link answers by hand; no
// sleep.

#include "ref_request_tree_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object Write(const bool value = true) {
  return {{"signal", RefOutputSignal()}, {"value", Flag(value)}};
}

/// A failed result's error: the host's code, its empty details arm and its
/// producer (a LinkError carries no text).
[[nodiscard]] CanonicalValue::Object Failed(const std::string &code) {
  return {{"outcome", Text("failed")},
          {"error", Obj({{"code", Text(code)}, {"details", Obj({})}, {"producer", Text("kernel")}})}};
}

[[nodiscard]] CanonicalValue::Object Succeeded() { return {{"outcome", Text("succeeded")}}; }

/// A contained Stop's result. Test-input correction (typed L1 StopResult,
/// l1_values.fbs): no Stop result carries a top-level `result`; the host's
/// `contained` is `stop_status.result != some_failed` (node_actions.cpp
/// LatchResult, kernel_cell_stop).
[[nodiscard]] CanonicalValue::Object Stopped() { return {{"contained", Flag(true)}}; }

/// The `value` of real L1 sample `fixture`.
[[nodiscard]] CanonicalValue::Object FixtureValue(const std::string_view fixture) {
  return Member(test_fixtures::LoadFixtureObject("l1", fixture), "value").as_object();
}

[[nodiscard]] CanonicalValue::Object StoppedMotion() { return FixtureValue("motion_interrupted_resident"); }

[[nodiscard]] CanonicalValue::Object AcceptedRecovery() { return FixtureValue("apply_operation_recovery_accepted"); }

[[nodiscard]] CanonicalValue::Object StopAssessment(const bool eligible = true) {
  auto value = FixtureValue("operation_assessment_settled");
  auto assessment = Member(value, "recovery_assessment").as_object();
  test_fixtures::ReplaceFixtureMember(assessment, "eligible_close", Flag(eligible));
  test_fixtures::ReplaceFixtureMember(value, "recovery_assessment", Obj(std::move(assessment)));
  return value;
}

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

[[nodiscard]] CanonicalValue::Object IoSucceeded() {
  return {{"result", Obj({{"outcome", Text("succeeded")}})}};
}

[[nodiscard]] CanonicalValue::Object IoFailed(const std::string &code) {
  return {{"result", Obj({{"outcome", Text("failed")},
                          {"error", Obj({{"code", Text(code)},
                                         {"details", Obj({})},
                                         {"producer", Text("kernel")}})}})}};
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id) {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

void Pneumatic(PermissiveBinding &binding) {
  binding.gripper.pneumatic = true;
  binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  binding.gripper.max_position = 1.0;
}

[[nodiscard]] CanonicalValue::Object Close() {
  return {{"target", Target("gripper", "jaw")}, {"position", Named("closed")}, {"dwell_while_held", Text("pause")}};
}

// --- The request, sent (sender tests re-expressed on the node). ---

// KEEP-AS-REFERENCE test_run_sender.py::a_sent_request_cannot_be_withdrawn_and_completes:
// a sent write ended early is not withdrawn; it completes with its result.
TEST(RunSenderReference, ASentRequestCannotBeWithdrawnAndCompletes) {
  Rig rig;
  auto action = rig.Make("io.set_output", Write());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), IoSucceeded())).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_run_sender.py::a_program_stop_follows_a_start_in_flight_until_its_answer:
// a start entered before the Program Stop reaches the host before it; an
// I/O write in flight is never waited for (the Stop leaves at its entry).
TEST(RunSenderReference, AProgramStopFollowsAStartInFlightAndNeverWaitsForAWrite) {
  RequestTree tree;
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
  const NodeSpec write = tree.Node("w", "io.set_output", Write());
  const NodeSpec stop = tree.Node("s", "kernel.cell_stop", {});
  tree.Open(Parallel("p", "all", {move, write, stop}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "set_io_output", "cell_stop"}));
  Answer(tree, tree.IdOf("cell_stop"), Stopped());
  ASSERT_NE(tree.FinishedOf("s"), nullptr);
  EXPECT_EQ(tree.FinishedOf("s")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.FinishedOf("w"), nullptr);  // the write is still in flight
  Answer(tree, tree.IdOf("set_io_output"), IoSucceeded());
  EXPECT_EQ(tree.FinishedOf("w")->end, LeafEnd::kSucceeded);
}

// --- io.set_output and the scene nodes. ---

// KEEP-AS-REFERENCE test_run_sender.py::test_the_node_is_running_until_its_answer
// (both parameters: io.set_output, scene.add_object).
TEST(RunSenderReference, TheNodeIsRunningUntilItsAnswer) {
  {
    Rig rig;
    auto action = rig.Make("io.set_output", Write());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    // Test-input correction: `set_io_output` has no `accepted` frame on the
    // typed link (l1_values.fbs L1Accepted has no io_set_io_output arm); the
    // node is running from its entry until its result.
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), IoSucceeded())).succeeded());
    EXPECT_EQ(context.sent.size(), 1U);
  }
  {
    Rig rig;
    auto action = rig.Make("scene.add_object", {{"scene_resource_id", Text("box")},
                                                {"pose", Pose()},
                                                // Test-input correction: ProgramShape's tag is `type`
                                                // and a box names its dimensions (shared.fbs ProgramBoxShape).
                                                {"shape", Obj({{"type", Text("box")},
                                                               {"box_dimensions_m", Arr({Num(0.1), Num(0.1), Num(0.1)})}})}});
    auto context = rig.Context();
    context.Keep(SceneRevisionFactKey(), "scene_revision", {},
                 CompletedFactValue(LinkId::kManager, "scene_revision", {{"scene_revision_id", Int(3)}}),
                 LinkId::kManager);
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "scene_commit");
    // Test-input correction: `scene_commit` is an L2 request; L2 has no
    // `accepted` frame (engine_link.hpp: accepted is L1 only).
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).succeeded());
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_run_sender.py::a_raised_request_fails_as_before:
// a request whose transport failed is the node's failure,
// `owner_request_failed`, and is never sent again.
TEST(RunSenderReference, ARaisedRequestFailsAsBefore) {
  Rig rig;
  auto action = rig.Make("io.set_output", Write());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, LinkLost{LinkId::kExecutionHost, nullptr});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_run_sender.py::halt_after_the_write_was_sent_waits_for_its_real_result:
// the write's result arriving during the Halt is the node's after Execute.
TEST(RunSenderReference, HaltAfterTheWriteWasSentWaitsForItsRealResult) {
  RequestTree tree;
  tree.Open(tree.Node("w", "io.set_output", Write()));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output"}));
  tree.run->SetHalted(true);
  Answer(tree, tree.IdOf("set_io_output"), IoFailed("io_output_write_failed"));
  EXPECT_EQ(tree.FinishedOf("w"), nullptr);
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_NE(tree.FinishedOf("w"), nullptr);
  EXPECT_EQ(tree.FinishedOf("w")->end, LeafEnd::kFailed);
  EXPECT_EQ(tree.FinishedOf("w")->code, "io_output_write_failed");
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(tree.Commands().size(), 1U);
}

// CHANGED-BY D9/E4 test_run_sender.py::halt_before_the_write_was_sent_withdraws_it_execute_sends_it
// (and halt_withdrawal_by_the_run_is_resent_after_execute): a Halt before
// the node is entered sends nothing; after Execute it is entered and its one
// write is sent.
TEST(RunSenderReference, HaltBeforeTheWriteIsEnteredSendsItOnceAfterExecute) {
  RequestTree tree;
  tree.Open(tree.Node("w", "io.set_output", Write()), false);
  tree.run->SetHalted(true);
  tree.engine.Settle();
  EXPECT_TRUE(tree.Commands().empty());
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output"}));
  Answer(tree, tree.IdOf("set_io_output"), IoSucceeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.Commands().size(), 1U);
}

// CHANGED-BY D9/E4 test_run_sender.py::held_before_the_write_was_sent_it_is_never_sent_while_held:
// a held node is not entered; released, it is entered and sends once.
TEST(RunSenderReference, HeldBeforeTheWriteIsEnteredItIsNeverSentWhileHeld) {
  RequestTree tree;
  tree.holds.held = {"w"};
  tree.Open(tree.Node("w", "io.set_output", Write()));
  tree.run->HoldsChanged();
  tree.engine.Settle();
  EXPECT_TRUE(tree.Commands().empty());
  tree.holds.held.clear();
  tree.run->HoldsChanged();
  tree.engine.Settle();
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output"}));
  Answer(tree, tree.IdOf("set_io_output"), IoSucceeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
}

// CHANGED-BY D9/E4 test_run_sender.py::forced_end_before_the_write_was_sent_sends_nothing:
// a node not entered when the tree ends sends nothing and is not started.
TEST(RunSenderReference, ForcedEndBeforeTheWriteIsEnteredSendsNothing) {
  RequestTree tree;
  tree.holds.held = {"w"};
  tree.Open(tree.Node("w", "io.set_output", Write()));
  tree.run->EndTree();
  tree.engine.Settle();
  EXPECT_TRUE(tree.run->tree_end().has_value());
  EXPECT_TRUE(tree.Commands().empty());
  EXPECT_TRUE(tree.observer.finished.empty());
}

// --- Set TCP (one immediate step). ---

// KEEP-AS-REFERENCE test_run_sender.py::set_tcp_is_running_until_its_answer_one_tick_later:
// RUNNING until its answer, one start, then success (OD-450: nothing is
// left to acknowledge).
TEST(RunSenderReference, SetTcpIsRunningUntilItsAnswer) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", RefSetTcpParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Succeeded())).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_run_sender.py::set_tcp_refusal_keeps_its_kernel_code.
TEST(RunSenderReference, SetTcpRefusalKeepsItsKernelCode) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", RefSetTcpParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "rule_holds"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "rule_holds");
}

// KEEP-AS-REFERENCE test_run_sender.py::set_tcp_halt_after_sent_keeps_halting_until_the_answer:
// the sent step's answer during the Halt is its result after Execute; one start.
TEST(RunSenderReference, SetTcpHaltAfterSentEndsWithItsAnswer) {
  RequestTree tree;
  tree.Open(tree.Node("t", "motion.set_tcp", RefSetTcpParameters()));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  tree.run->SetHalted(true);
  Answer(tree, tree.IdOf("submit"), Succeeded());
  EXPECT_EQ(tree.FinishedOf("t"), nullptr);
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_NE(tree.FinishedOf("t"), nullptr);
  EXPECT_EQ(tree.FinishedOf("t")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.Commands().size(), 1U);
}

// CHANGED-BY D9/E4 test_run_sender.py::set_tcp_halt_before_sent_withdraws_then_sends_after_execute.
TEST(RunSenderReference, SetTcpHaltBeforeEntrySendsAfterExecute) {
  RequestTree tree;
  tree.Open(tree.Node("t", "motion.set_tcp", RefSetTcpParameters()), false);
  tree.run->SetHalted(true);
  tree.engine.Settle();
  EXPECT_TRUE(tree.Commands().empty());
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  Answer(tree, tree.IdOf("submit"), Succeeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.Commands().size(), 1U);
}

// CHANGED-BY D9/E4 test_run_sender.py::set_tcp_held_before_sent_is_not_sent_held_after_sent_completes:
// held before entry it is not entered; held after its start was sent, the
// step completes with its real result while held.
TEST(RunSenderReference, SetTcpHeldBeforeEntryIsNotSentHeldAfterSentCompletes) {
  RequestTree tree;
  tree.holds.held = {"t"};
  tree.Open(tree.Node("t", "motion.set_tcp", RefSetTcpParameters()));
  EXPECT_TRUE(tree.Commands().empty());
  tree.holds.held.clear();
  tree.run->HoldsChanged();
  tree.engine.Settle();
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  tree.holds.held = {"t"};  // held again, after the start was sent
  Answer(tree, tree.IdOf("submit"), Succeeded());
  ASSERT_NE(tree.FinishedOf("t"), nullptr);
  EXPECT_EQ(tree.FinishedOf("t")->end, LeafEnd::kSucceeded);
  EXPECT_FALSE(tree.run->tree_end().has_value());  // the held branch does not advance
  EXPECT_EQ(tree.Commands().size(), 1U);
  EXPECT_TRUE(tree.rig.after.requests.empty());
}

// CHANGED-BY D9/E4 test_run_sender.py::set_tcp_forced_end_before_sent_is_interrupted_after_sent_real_result:
// ended before entry: nothing sent, not started; ended after its start was
// sent: the real result (success) once answered.
TEST(RunSenderReference, SetTcpForcedEndBeforeEntryIsNotStartedAfterSentRealResult) {
  {
    RequestTree tree;
    tree.holds.held = {"t"};
    tree.Open(tree.Node("t", "motion.set_tcp", RefSetTcpParameters()));
    tree.run->EndTree();
    tree.engine.Settle();
    EXPECT_TRUE(tree.run->tree_end().has_value());
    EXPECT_TRUE(tree.Commands().empty());
    EXPECT_TRUE(tree.observer.finished.empty());
  }
  {
    RequestTree tree;
    tree.Open(tree.Node("t", "motion.set_tcp", RefSetTcpParameters()));
    tree.run->EndTree();
    tree.engine.Settle();
    EXPECT_FALSE(tree.run->tree_end().has_value());  // a sent step completes by itself
    EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
    Answer(tree, tree.IdOf("submit"), Succeeded());
    ASSERT_NE(tree.FinishedOf("t"), nullptr);
    EXPECT_EQ(tree.FinishedOf("t")->end, LeafEnd::kSucceeded);
    EXPECT_TRUE(tree.FinishedOf("t")->ended_by_parent);
    EXPECT_TRUE(tree.run->tree_end().has_value());
    EXPECT_TRUE(tree.rig.after.requests.empty());
  }
}

// --- The pneumatic gripper (CHANGED-BY D22: one request to the element). ---

// CHANGED-BY D22 test_run_sender.py::a_failed_valve_write_fails_with_its_code_without_later_writes:
// the element's one answer carries the valve's failure code; nothing is resent.
TEST(RunSenderReference, AFailedValveWriteFailsWithItsCode) {
  Rig rig;
  Pneumatic(rig.binding);
  auto action = rig.Make("gripper.command_position", Close());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "gripper_command");
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Failed("io_output_write_failed")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_output_write_failed");
  EXPECT_EQ(context.sent.size(), 1U);
}

// CHANGED-BY D22 test_run_sender.py::halt_before_a_valve_write_was_sent_resends_the_same_valve:
// a Halt before entry sends nothing; after Execute the one command is sent.
TEST(RunSenderReference, HaltBeforeThePneumaticCommandIsEnteredSendsItOnceAfterExecute) {
  RequestTree tree;
  Pneumatic(tree.rig.binding);
  tree.Open(tree.Node("g", "gripper.command_position", Close()), false);
  tree.run->SetHalted(true);
  tree.engine.Settle();
  EXPECT_TRUE(tree.Commands().empty());
  tree.run->SetHalted(false);
  tree.engine.Settle();
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"gripper_command"}));
}

// CHANGED-BY D22 test_run_sender.py::forced_end_after_a_valve_write_was_sent_returns_its_failure:
// ended after the command was sent, the element's failure is the real result.
TEST(RunSenderReference, ForcedEndAfterThePneumaticCommandWasSentReturnsItsFailure) {
  Rig rig;
  Pneumatic(rig.binding);
  auto action = rig.Make("gripper.command_position", Close());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef command = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, command, Failed("io_output_write_failed")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_output_write_failed");
}

// --- Motion starts. ---

// KEEP-AS-REFERENCE test_run_sender.py::a_branch_stopped_after_its_motion_start_was_sent_cancels_and_drains_it:
// ended after its start was sent, the motion is cancelled and recorded
// interrupted only after its resident operation's eligible close answers.
TEST(RunSenderReference, ABranchStoppedAfterItsMotionStartWasSentCancelsAndDrainsIt) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submit, StoppedMotion())).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment",
                                             StopAssessment())).running());
  ASSERT_EQ(context.sent.size(), 3U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), AcceptedRecovery()))
                  .interrupted());
  EXPECT_EQ(OutcomeOf(*rig.store, "n1"), "none");
  EXPECT_TRUE(rig.after.requests.empty());
}

// The part-lost branch fails while pick_retreat is in flight. The Fallback's
// recovery branch uses the same robot once the Parallel has ended its children.
TEST(RunSenderReference, ARecoveryMotionWaitsForTheStoppedBranchToDrain) {
  RequestTree tree({RefOutcomeKey("pick_retreat"), RefOutcomeKey("safe_pose_after_loss")});
  const auto retreat = tree.Node("pick_retreat", "motion.move_to_pose", RefMoveParameters());
  const auto gate = tree.Node("part_lost", "io.set_output", Write());
  const auto safe = tree.Node("safe_pose_after_loss", "motion.move_to_pose", RefMoveParameters());
  tree.Open(Fallback("recover", {Parallel("carry", "all", {retreat, gate}), safe}));
  const auto submit = tree.IdOf("submit");
  Answer(tree, tree.IdOf("set_io_output"), IoFailed("part_lost"));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "set_io_output", "cancel"}));
  Answer(tree, tree.IdOf("cancel"), {});
  Answer(tree, submit, StoppedMotion());
  EXPECT_EQ(tree.EnteredCount("safe_pose_after_loss"), 0U);
  tree.engine.PostFact("operation_assessment", {{"request_id", Int(static_cast<std::int64_t>(submit))}},
                       CompletedFactValue(LinkId::kExecutionHost, "operation_assessment", StopAssessment()));
  tree.engine.Settle();
  ASSERT_EQ(tree.Commands(),
            (std::vector<std::string>{"submit", "set_io_output", "cancel", "apply_operation_recovery"}));
  const auto &members = tree.engine.host.sent.back().members;
  EXPECT_EQ(Member(members, "operation_id"), Int(41));
  EXPECT_EQ(Member(members, "expected_operation_revision"), Int(4));
  EXPECT_EQ(Member(Member(members, "request").as_object(), "expected_assessment_revision"), Int(6));
  EXPECT_EQ(tree.EnteredCount("safe_pose_after_loss"), 0U);
  Answer(tree, tree.IdOf("apply_operation_recovery"), AcceptedRecovery());
  EXPECT_EQ(tree.Commands(),
            (std::vector<std::string>{"submit", "set_io_output", "cancel", "apply_operation_recovery", "submit"}));
  ASSERT_NE(tree.FinishedOf("pick_retreat"), nullptr);
  EXPECT_EQ(tree.FinishedOf("pick_retreat")->end, LeafEnd::kInterrupted);
  EXPECT_EQ(tree.EnteredCount("safe_pose_after_loss"), 1U);
}

// test_motion_automatic_retry.py::an_abandoned_move_not_eligible_to_close_is_left_for_reset.
TEST(RunSenderReference, AStoppedBranchWithoutClosePermissionIsLeftForReset) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto submit = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submit, StoppedMotion())).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment",
                                             StopAssessment(false))).interrupted());
  EXPECT_EQ(context.sent.size(), 2U);
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_run_sender.py::a_new_attempt_waits_for_the_stopped_attempts_sent_start:
// a stopped attempt's sent start is answered before the node's next attempt
// sends its own (one operation per node).
TEST(RunSenderReference, ANewAttemptWaitsForTheStoppedAttemptsSentStart) {
  RequestTree tree;
  tree.Open(tree.Node("m", "motion.move_to_pose", RefMoveParameters()));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  tree.holds.held = {"m"};  // an operator Stop holds the node
  tree.run->HoldsChanged();
  tree.engine.Settle();
  EXPECT_EQ(tree.Commands().size(), 1U);  // the first attempt is still at its start
  Answer(tree, 1U, {{"outcome", Text("interrupted")}});
  EXPECT_EQ(tree.Commands().size(), 1U);
  tree.holds.held.clear();
  tree.run->HoldsChanged();
  tree.engine.Settle();
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "submit"}));
  EXPECT_EQ(tree.EnteredCount("m"), 2U);
}

// KEEP-AS-REFERENCE test_run_sender.py::halt_after_a_motion_start_was_sent_observes_the_accepted_operation:
// the accepted operation's result during the Halt is the node's after
// Execute; the Kernel retires the completed operation itself (OD-450).
TEST(RunSenderReference, HaltAfterAMotionStartWasSentObservesTheAcceptedOperation) {
  RequestTree tree;
  tree.Open(tree.Node("m", "motion.move_to_pose", RefMoveParameters()));
  tree.run->SetHalted(true);
  Accept(tree, 1U);
  Answer(tree, 1U, Succeeded());
  EXPECT_EQ(tree.FinishedOf("m"), nullptr);
  EXPECT_TRUE(tree.rig.after.requests.empty());
  tree.run->SetHalted(false);
  tree.engine.Settle();
  ASSERT_NE(tree.FinishedOf("m"), nullptr);
  EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kSucceeded);
  EXPECT_TRUE(tree.rig.after.requests.empty());
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
}

// CHANGED-BY D1/D2 test_run_sender.py::parallel_motion_starts_reach_the_host_in_tick_order_one_at_a_time:
// no order is promised between Parallel branches and starts to different
// robots never wait for each other: both leave before either is answered.
TEST(RunSenderReference, ParallelMotionStartsNeverWaitForEachOther) {
  RequestTree tree;
  const NodeSpec a = tree.Node("a", "motion.move_to_pose", RefMoveParameters("arm1"));
  const NodeSpec b = tree.Node("b", "motion.move_to_pose", RefMoveParameters("arm2"));
  tree.Open(Parallel("p", "all", {a, b}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit", "submit"}));
  Answer(tree, tree.IdOf("submit", "arm2"), Succeeded());
  Answer(tree, tree.IdOf("submit", "arm1"), Succeeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_TRUE(tree.rig.after.requests.empty());  // OD-450: nothing to acknowledge
}

// CHANGED-BY D9/E4 test_run_sender.py::a_branch_stopped_before_its_motion_start_was_sent_sends_nothing:
// a start the element held before admission is not started; ending the
// tree then sends nothing more (no cancel).
TEST(RunSenderReference, ABranchStoppedBeforeItsMotionStartWasAdmittedSendsNothing) {
  RequestTree tree({RefOutcomeKey("m")});
  tree.Open(tree.Node("m", "motion.move_to_pose", RefMoveParameters()));
  tree.Refuse(1U, "program_node_stop_fence_active");
  ASSERT_NE(tree.FinishedOf("m"), nullptr);
  EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kNotStarted);
  tree.run->EndTree();
  tree.engine.Settle();
  EXPECT_TRUE(tree.run->tree_end().has_value());
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  EXPECT_EQ(OutcomeOf(*tree.rig.store, "m"), "none");
}

// CHANGED-BY D9/E4 test_run_sender.py::halt_before_a_motion_start_was_sent_withdraws_it_execute_sends_it.
TEST(RunSenderReference, HaltBeforeAMotionIsEnteredSendsItsStartAfterExecute) {
  RequestTree tree;
  tree.Open(tree.Node("m", "motion.move_to_pose", RefMoveParameters()), false);
  tree.run->SetHalted(true);
  tree.engine.Settle();
  EXPECT_TRUE(tree.Commands().empty());
  tree.run->SetHalted(false);
  tree.engine.Settle();
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
  EXPECT_EQ(tree.EnteredCount("m"), 1U);
}

// --- A Stop between a request and its recorded result. ---

// KEEP-AS-REFERENCE test_run_sender.py::a_stop_while_a_completed_motions_acknowledgement_is_sent_ends_it_with_success
// (and a_branch_stopped_while_an_acknowledgement_is_sent_ends_on_the_runs_tick):
// a completed motion is success with its outcome key (the Kernel retires
// its operation itself, OD-450); a Stop after it changes nothing and cancels
// nothing.
TEST(RunSenderReference, AStopAfterACompletedMotionEndsItWithSuccess) {
  RequestTree tree({RefOutcomeKey("m")});
  const NodeSpec move = tree.Node("m", "motion.move_to_pose", RefMoveParameters());
  const NodeSpec timer = tree.Node("t", "timer", {{"duration_s", Num(1.0)}});
  tree.Open(Sequence("s", {move, timer}));
  Answer(tree, 1U, Succeeded());
  tree.run->EndTree();
  tree.engine.Settle();
  EXPECT_TRUE(tree.run->tree_end().has_value());
  ASSERT_NE(tree.FinishedOf("m"), nullptr);
  EXPECT_EQ(tree.FinishedOf("m")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(OutcomeOf(*tree.rig.store, "m"), "completed");
  EXPECT_TRUE(tree.rig.after.requests.empty());
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"submit"}));
}

// KEEP-AS-REFERENCE test_run_sender.py::a_stop_while_a_failed_motions_close_is_sent_ends_it_with_its_failure:
// a failed motion fails with its operation's code and outcome key, and is
// closed once.
TEST(RunSenderReference, AFailedMotionEndsWithItsFailureAndIsClosed) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  // The Kernel lets the failed operation close (v2_owner.py `_close_eligible`).
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteFactOf(context.LastRef(), "operation_assessment",
                                      test_fixtures::L1FixtureValue(
                                          "operation_assessment_pending",
                                          {{"recovery_assessment", Obj({{"execution_state", Text("Failed")},
                                                                        {"eligible_close", Flag(true)}})}})))
                  .running());
  // Test-input correction: the host carries a motion operation's failure in
  // the submit result's `terminal_error` (execution_host_engine_elements.cpp:376-390;
  // `error` only for grasp_not_confirmed).
  const LeafStep failed = JudgeAct(*action, context,
                                   CompleteResultOf(context, context.LastRef(),
                                                    {{"outcome", Text("failed")},
                                                     {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                             {"details", Obj({})},
                                                                             {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(OutcomeOf(*rig.store, "n1"), "failed");
  // Its close (`close_operation`) is the bookkeeping after the result.
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "apply_operation_recovery");
  EXPECT_EQ(context.sent.size(), 1U);
}

// CHANGED-BY D4 (INDUSTRIAL_EXECUTION_MODEL.md:468)
// CHANGED-BY D17 test_run_sender.py::a_stop_while_an_undecided_failures_read_is_sent_then_interrupts:
// no read; a motion still RUNNING when the Stop came is cancelled, waits for
// its settled Stop assessment and close answer, and is recorded interrupted
// with no outcome written.
TEST(RunSenderReference, AStopBeforeTheMotionsResultInterruptsIt) {
  Rig rig({RefOutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("interrupted")}})).running());
  ASSERT_TRUE(
      JudgeAct(*action, context,
                   CompleteFactOf(submit, "operation_assessment", StopAssessment()))
          .running());
  ASSERT_EQ(context.Last().command, "apply_operation_recovery");
  EXPECT_TRUE(
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}))
          .interrupted());
  EXPECT_EQ(OutcomeOf(*rig.store, "n1"), "none");
}

// KEEP-AS-REFERENCE test_run_sender.py::test_a_stop_after_a_motion_start_was_sent_and_refused_ends_with_the_refusal
// (both parameters: rule_holds, priority): the refusal is the node's result
// with its code and outcome key.
TEST(RunSenderReference, AStopAfterAMotionStartWasSentAndRefusedEndsWithTheRefusal) {
  {
    Rig rig({RefOutcomeKey("n1")});
    auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef submit = context.LastRef();
    static_cast<void>(action->End(context));
    const LeafStep failed = JudgeAct(*action, context, RefusalOf(submit, "rule_holds"));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "rule_holds");
    EXPECT_EQ(OutcomeOf(*rig.store, "n1"), "failed");
  }
  {
    Rig rig({RefOutcomeKey("n1")});
    auto action = rig.Make("motion.move_to_pose", RefMoveParameters());
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef submit = context.LastRef();
    static_cast<void>(action->End(context));
    const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("refused_by_priority")}}));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), "refused_by_priority");
    EXPECT_EQ(OutcomeOf(*rig.store, "n1"), "refused_by_priority");
  }
}

// CHANGED-BY D9/E4 test_run_sender.py::a_program_stop_withdraws_only_the_queued_starts_it_covers:
// the Program Stop of one target is one request to that target's element;
// the run's other requests (a write, another target's start) are neither
// cancelled nor resent.
TEST(RunSenderReference, AProgramStopTouchesOnlyItsOwnTarget) {
  RequestTree tree;
  const NodeSpec write = tree.Node("w", "io.set_output", Write());
  const NodeSpec move_b = tree.Node("b", "motion.move_to_pose", RefMoveParameters("arm_b"));
  const NodeSpec stop_a = tree.Node("s", "kernel.stop_operation", {{"target", Target("arm_a")}});
  tree.Open(Parallel("p", "all", {write, move_b, stop_a}));
  EXPECT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output", "submit", "stop"}));
  EXPECT_NE(tree.IdOf("stop", "arm_a"), 0U);
  Answer(tree, tree.IdOf("stop"), Stopped());
  Answer(tree, tree.IdOf("set_io_output"), IoSucceeded());
  Answer(tree, tree.IdOf("submit", "arm_b"), Succeeded());
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.Commands().size(), 3U);  // no cancel, nothing resent
}

}  // namespace
}  // namespace manyforge::program_engine::test
