// S2.8: reference tests of manyforge_behavior/tests/test_owner_calls_leave_the_tick.py
// (PHASE0-TEST-INVENTORY.md, area "Request sending"), ported onto the
// engine's node actions and its Run. The reference's point, "every owner call
// leaves the tick on the run's sender", is the engine's by construction (E3:
// a leaf sends its one request at entry and never blocks); what each test
// kept is the outcome: what is sent, when the node ends, and with which
// result. CHANGED rows take their decision's expectation:
// - D17: the run sends no read; results and assessments are pushed.
// - D8/E6: a wait is evaluated at its source (or on the pushed status) and
//   kept when met; no per-tick or cadence read.
// - D9/E4: no client queue; "a Halt withdraws a queued request" becomes "a
//   node not entered during the Halt sends nothing and is entered afresh at
//   Execute, sending once".
// Leaf tests use the fake link context; Run tests use the engine on a fake
// host link. No sleep; Program time is set by the test.

#include "real_producer_fixtures.hpp"
#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue IoSignal() {
  return Obj({{"component_id", Text("io.1")}, {"signal_name", Text("di_0")}});
}

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id) {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue::Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(0.0)},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] CanonicalValue::Object BoundsParameters() {
  return {{"pose", Pose(1.0)},
          {"frame_ref", Obj({{"kind", Text("target_frame")},
                             {"frame", Obj({{"component_id", Text("robot.1")}, {"frame_id", Text("base")}})}})},
          {"min_position_m", Arr({Num(0.0), Num(-1.0), Num(-1.0)})},
          {"max_position_m", Arr({Num(0.5), Num(1.0), Num(1.0)})},
          {"inclusive", Flag(true)}};
}

/// The host's frame transform answer: the pose at x 0.1 in the box frame
/// (FrameTransformTargetObservation; the members the engine reads, the rest
/// completed).
[[nodiscard]] CanonicalValue::Object TransformAnswer() {
  return {{"target_observation",
           Obj({{"kind", Text("frame_transform")},
                {"source_frame", Obj({{"type", Text("cell_frame")}})},
                {"target_frame", Obj({{"type", Text("cell_frame")}})},
                {"value", Obj({{"position_m", Obj({{"x_m", Num(0.1)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                               {"orientation",
                                Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}})}})}};
}

/// An I/O read's answer: a fresh boolean of IoSignal(), as the host reports
/// it (fixtures/real_producers/l1/query_target_io_fresh.json).
[[nodiscard]] CanonicalValue::Object InputAnswer(const bool value) {
  return {{"target_observation",
           Obj({{"evaluated_at_ns", Int(110)},
                {"kind", Text("io_signal")},
                {"program_binding_id", Text("binding-1")},
                {"schema_version", Text("manyforge.target_observation.v3")},
                {"signal", IoSignal()},
                {"value", Obj({{"continuity_loss_generation", Text("0")},
                               {"error", CanonicalValue()},
                               {"liveness", Obj({{"mode", Text("periodic")}, {"warning", CanonicalValue()}})},
                               {"quality", Text("fresh")},
                               {"receipt_age_ns", Int(10)},
                               {"signal_name", Text("di_0")},
                               {"source_epoch", Text("incarnation.fixture")},
                               {"source_id", Text("source.fixture")},
                               {"source_sequence", Text("8")},
                               {"value", Flag(value)},
                               {"value_type", Text("bool")}})}})}};
}

/// F18 for the gripper target("gripper", "jaw"): its state and command scope.
[[nodiscard]] HeldEvent GripperStatus(const std::string &state) {
  return FactFrameOf(LinkId::kExecutionHost, "gripper_status",
                     {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}},
                     {{"active_control_configuration_generation", Int(1)},
                      {"active_control_configuration_id", Text("config")},
                      {"command_id", Int(1)},
                      {"generation", Int(1)},
                      {"grasp_confirmed", CanonicalValue(nullptr)},
                      {"revision", Int(1)},
                      {"source_epoch", Text("1")},
                      {"source_id", Text("jaw_source")},
                      {"source_revision", Text("1")},
                      {"state", Text(state)}});
}

/// The `accepted` of a watch `context`'s attempt registered: the
/// registration `id` names (IoWatchRegistration).
[[nodiscard]] HeldEvent Registered(const FakeContext &context, const RequestRef watch, const std::string &id) {
  const NodeAttempt &attempt = context.attempt();
  return AcceptedOf(
      context, watch,
      {{"registration",
        Obj({{"catalog_generation", Text("1")},
             {"registration_id", Text(id)},
             {"scope", Obj({{"program_run_id", Int(static_cast<std::int64_t>(attempt.program_run_id))},
                            {"node", Obj({{"node_attempt_id", Int(static_cast<std::int64_t>(attempt.node_attempt_id))},
                                          {"node_instance_id", Text(attempt.node_instance_id)}})}})}})}});
}

/// The watch's result when the engine's `release_io_watch` released it
/// (RegisterIoWatchResult).
[[nodiscard]] CanonicalValue::Object Released() {
  return {{"released_by", Text("release_io_watch")}, {"outcome", Text("interrupted")}};
}

/// The registration a `release_io_watch` names.
[[nodiscard]] const CanonicalValue &ReleasedId(const SentRequest &release) {
  return Member(Member(release.members, "registration").as_object(), "registration_id");
}

[[nodiscard]] CanonicalValue::Object GripperWaitParameters(const double timeout_s) {
  return {{"target", Target("gripper", "jaw")},
          {"expected_state", Text("reached")},
          {"timeout_s", Num(timeout_s)},
          {"timeout_while_held", Text("pause")}};
}

[[nodiscard]] std::size_t Count(const std::vector<std::pair<RequestRef, SentRequest>> &sent,
                                const std::string &command) {
  std::size_t count = 0U;
  for (const auto &[ref, request] : sent)
    if (request.command == command)
      ++count;
  return count;
}

[[nodiscard]] std::size_t Count(const std::vector<SentRequest> &sent, const std::string &command) {
  std::size_t count = 0U;
  for (const auto &request : sent)
    if (request.command == command)
      ++count;
  return count;
}

class SetGate final : public HoldGate {
 public:
  bool Held(const NodeSpec &) const override { return held; }
  bool held{false};
};

/// One real node action as the root of a real run on the fake host link.
/// The run is opened, not yet ticked: the test decides whether a Halt comes
/// first.
struct RunRig {
  RunRig(std::vector<KeyDeclaration> keys, const std::string &node_id, CanonicalValue::Object parameters,
         HoldGate *gate = nullptr, const bool mock_lane = false)
      : rig(std::move(keys)) {
    rig.services.mock_lane = mock_lane;
    rig.Register(node_id, std::move(parameters), "w");
    NodeSpec root;
    root.node_instance_id = "w";
    root.node_id = node_id;
    root.kind = NodeKind::kLeaf;
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = std::move(root);
    setup.leaves = rig.factory.get();
    setup.observer = &observer;
    setup.holds = gate;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    run = std::get<::manyforge::program_engine::Run *>(opened);
  }

  void Settle() {
    for (int round = 0; round < 8; ++round) {
      std::vector<RunEvent> events;
      events.swap(rig.events.events);
      for (auto &event : events)
        run->DeliverLocal(std::move(event));
      engine.Settle();
      if (rig.events.events.empty())
        return;
    }
  }

  /// The result of request `request_id` (its arm's value, the members left
  /// out completed).
  void Answer(const std::uint64_t request_id, CanonicalValue::Object value) {
    const SentRequest *sent = engine.host.Find(request_id);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request_id, sent->arm, std::move(value)));
    Settle();
  }

  void Refuse(const std::uint64_t request_id, std::string code) {
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request_id, std::move(code)));
    Settle();
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  ::manyforge::program_engine::Run *run{nullptr};
};

/// D9/E4: a node not entered during a Halt sends nothing; at Execute it is
/// entered once, its one request sent once.
void ExpectNotSentWhileHaltedThenSentOnceAtExecute(RunRig &rig, const std::string &command) {
  rig.run->SetHalted(true);
  rig.Settle();
  EXPECT_TRUE(rig.engine.host.sent.empty()) << command;
  EXPECT_TRUE(rig.observer.entered.empty()) << command;
  rig.run->SetHalted(false);
  rig.Settle();
  ASSERT_EQ(rig.engine.host.sent.size(), 1U) << command;
  EXPECT_EQ(rig.engine.host.sent[0].command, command);
  ASSERT_EQ(rig.observer.entered.size(), 1U);
}

// --- Quick reads and rule activation. ---

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_a_sent_rule_activation_completes_through_a_halt_with_its_real_result:
// the rule activation already with the host when the Halt comes completes;
// its refusal is the node's failure with the host's code, never interrupted.
TEST(OwnerCallsReference, ASentRuleActivationCompletesThroughAHaltWithItsRealResult) {
  RunRig rig({}, "rules.set_active", {{"rule_id", Text("unknown")}, {"active", Flag(false)}});
  rig.Settle();
  ASSERT_EQ(rig.engine.host.sent.size(), 1U);
  EXPECT_EQ(rig.engine.host.sent[0].command, "set_rule_active");
  rig.run->SetHalted(true);
  rig.Refuse(rig.engine.host.sent[0].request_id, "rule_unknown");
  rig.run->SetHalted(false);
  rig.Settle();
  ASSERT_EQ(rig.observer.finished.size(), 1U);
  EXPECT_EQ(rig.observer.finished[0].end, LeafEnd::kFailed);
  EXPECT_EQ(rig.observer.finished[0].code, "rule_unknown");
  EXPECT_EQ(rig.engine.host.sent.size(), 1U);  // never sent again
}

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_a_sent_read_of_a_stopped_tree_ends_its_attempt_with_the_real_result:
// a Program Stop after the read was sent waits for its answer; the answer
// (the input is true, false expected) is the attempt's real result.
TEST(OwnerCallsReference, ASentReadOfAStoppedTreeEndsItsAttemptWithTheRealResult) {
  RunRig rig({}, "io.check_input", {{"signal", IoSignal()}, {"expected_value", Flag(false)}});
  rig.Settle();
  ASSERT_EQ(rig.engine.host.sent.size(), 1U);
  EXPECT_EQ(rig.engine.host.sent[0].command, "query_target");
  rig.run->EndTree();
  rig.Settle();
  EXPECT_FALSE(rig.run->tree_end().has_value());  // waits for the sent read
  rig.Answer(rig.engine.host.sent[0].request_id, InputAnswer(true));
  ASSERT_EQ(rig.observer.finished.size(), 1U);
  EXPECT_EQ(rig.observer.finished[0].end, LeafEnd::kFailed);
  EXPECT_TRUE(rig.run->tree_end().has_value());
  EXPECT_EQ(rig.engine.host.sent.size(), 1U);
}

// --- I/O watch wait. ---

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_the_next_attempt_registers_only_after_the_last_release_is_sent:
// a stopped watch is released (shown interrupted) before the next attempt
// registers its own.
TEST(OwnerCallsReference, TheNextAttemptRegistersOnlyAfterTheLastReleaseIsSent) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", IoSignal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "watch.1")).running());
  const EndResult ending = action->End(context);
  EXPECT_FALSE(ending.ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "release_io_watch");
  EXPECT_EQ(ReleasedId(context.Last()), Text("watch.1"));
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, watch, Released())).interrupted());
  auto next = rig.Again();
  auto next_context = rig.Context();
  ASSERT_TRUE(next->Enter(next_context).running());
  ASSERT_EQ(next_context.sent.size(), 1U);
  EXPECT_EQ(next_context.Last().command, "register_io_watch");
  EXPECT_EQ(Member(Member(next_context.Last().members, "request").as_object(), "node_attempt_id"), Int(2));
}

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_a_sent_registration_answered_after_the_timeout_fails_and_releases:
// a match that arrives after `timeout_s` is no late success: the wait fails
// (io_wait_timeout) and its watch is released.
TEST(OwnerCallsReference, ASentRegistrationAnsweredAfterTheTimeoutFailsAndReleases) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", {{"signal", IoSignal()},
                                               {"expected_value", Flag(true)},
                                               {"edge", Text("level")},
                                               {"timeout_s", Num(1.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "watch.1")).running());
  context.now = kSecond + kSecond / 2;  // the match comes 0.5 s after the deadline
  const LeafStep late = JudgeAct(*action, context, FactOf(watch, "watch_matched", NoSampleMatch()));
  ASSERT_TRUE(late.failed());
  EXPECT_EQ(late.failure()->code(), "io_wait_timeout");
  EXPECT_EQ(Count(context.sent, "release_io_watch") + Count(rig.after.requests, "release_io_watch"), 1U);
}

// CHANGED-BY D8/E6 test_owner_calls_leave_the_tick.py::test_watch_registration_reads_and_release_leave_the_tick:
// one registration at entry, no read while pending; the pushed match ends
// the node; the release is sent after the result, not awaited.
TEST(OwnerCallsReference, WatchRegistrationReadsAndReleaseLeaveTheTick) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", IoSignal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "register_io_watch");
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "watch.1")).running());
  EXPECT_EQ(context.sent.size(), 1U);  // no read
  EXPECT_TRUE(JudgeAct(*action, context, FactOf(watch, "watch_matched", NoSampleMatch())).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  EXPECT_EQ(ReleasedId(rig.after.requests[0]), Text("watch.1"));
}

// CHANGED-BY D8/E6 test_owner_calls_leave_the_tick.py::test_a_queued_watch_read_at_the_timeout_is_withdrawn_and_the_watch_released:
// at the timeout no read is made: the watch is released and the wait fails
// io_wait_timeout. The host saw a registration and a release only.
TEST(OwnerCallsReference, AtTheTimeoutTheWatchIsReleasedAndTheWaitFails) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input", {{"signal", IoSignal()},
                                               {"expected_value", Flag(true)},
                                               {"edge", Text("level")},
                                               {"timeout_s", Num(1.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, Registered(context, watch, "watch.1")).running());
  context.now = kSecond;
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.sent[0].second.command, "register_io_watch");
  EXPECT_EQ(context.sent[1].second.command, "release_io_watch");
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, watch, Released()));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
}

// CHANGED-BY D9/E4 test_owner_calls_leave_the_tick.py::test_a_halt_withdraws_a_queued_registration_and_execute_sends_it_again
TEST(OwnerCallsReference, AHaltBeforeEntrySendsNoRegistrationAndExecuteSendsItOnce) {
  RunRig rig({}, "io.wait_for_input",
             {{"signal", IoSignal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}});
  ExpectNotSentWhileHaltedThenSentOnceAtExecute(rig, "register_io_watch");
}

// CHANGED-BY D9/E4 test_owner_calls_leave_the_tick.py::test_a_halt_withdraws_a_queued_rule_activation_and_it_is_sent_after_execute
TEST(OwnerCallsReference, AHaltBeforeEntrySendsNoRuleActivationAndExecuteSendsItOnce) {
  RunRig rig({}, "rules.set_active", {{"rule_id", Text("guard")}, {"active", Flag(true)}});
  ExpectNotSentWhileHaltedThenSentOnceAtExecute(rig, "set_rule_active");
  rig.Answer(rig.engine.host.sent[0].request_id, {});
  EXPECT_EQ(rig.run->tree_end(), TreeEnd::kSucceeded);
}

// --- Gripper status wait (D8/E6: evaluated on the pushed status). ---

// CHANGED-BY D8/E6 test_owner_calls_leave_the_tick.py::test_gripper_status_reads_leave_the_tick_at_their_cadence:
// no read at any cadence: each pushed status is judged; the wait succeeds on
// the status that reaches the state, having sent nothing.
TEST(OwnerCallsReference, GripperStatusIsJudgedOnEachPushedStatusWithoutReads) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters(5.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, GripperStatus("executing")).running());
  context.now = kSecond / 10;
  EXPECT_TRUE(JudgeAct(*action, context, GripperStatus("completed")).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

// CHANGED-BY D8/E6 test_owner_calls_leave_the_tick.py::test_a_gripper_read_queued_at_the_deadline_is_withdrawn_and_the_wait_fails:
// at the deadline the wait fails gripper_wait_timeout; nothing was read.
TEST(OwnerCallsReference, AtTheDeadlineTheGripperWaitFailsWithoutARead) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters(1.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  context.now = kSecond;
  const LeafStep failed = JudgeAct(*action, context, DeadlineReached{kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "gripper_wait_timeout");
  EXPECT_TRUE(context.sent.empty());
}

// CHANGED-BY D8/E6 test_owner_calls_leave_the_tick.py::test_a_sent_gripper_read_answered_after_the_deadline_fails_as_late:
// no read exists; a status that reaches the state only after the deadline is
// no late success: the wait fails gripper_wait_timeout.
TEST(OwnerCallsReference, AStatusReachedAfterTheDeadlineFailsAsLate) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters(1.0));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  context.now = kSecond + kSecond / 2;
  const LeafStep late = JudgeAct(*action, context, GripperStatus("completed"));
  ASSERT_TRUE(late.failed());
  EXPECT_EQ(late.failure()->code(), "gripper_wait_timeout");
}

// --- Mock simulation START (the node's input script rides with its read, O4). ---

// CHANGED-BY D9/E4 test_owner_calls_leave_the_tick.py::test_a_refused_mock_start_fails_the_node_and_a_queued_one_is_never_sent:
// a refused input script fails the node `mock_simulation_refused`; a node
// stopped before it was entered sends nothing. (The reference's per-attempt
// script end has no engine request: the script rides with the node's one
// read.)
TEST(OwnerCallsReference, ARefusedMockStartFailsTheNodeAndOneNeverEnteredIsNeverSent) {
  const CanonicalValue::Object parameters{
      {"signal", IoSignal()},
      {"expected_value", Flag(true)},
      {"mock_simulation", Arr({Obj({{"signal", IoSignal()}, {"start_value", Flag(true)}})})}};
  {
    Rig rig;
    rig.services.mock_lane = true;
    auto action = rig.Make("io.check_input", parameters);
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(context.Last().members.size() == 2U);  // the query and its script
    // The host refuses the script's START as `mock_simulation_refused`, the
    // start's own code (`mock_simulation_invalid`) named in its message
    // (execution_host_engine_elements.cpp `StartMock`).
    const LeafStep refused = JudgeAct(*action, context, RefusalOf(context.LastRef(), "mock_simulation_refused"));
    ASSERT_TRUE(refused.failed());
    EXPECT_EQ(refused.failure()->code(), "mock_simulation_refused");
  }
  RunRig rig({}, "io.check_input", parameters, nullptr, true);
  rig.run->EndTree();
  rig.Settle();
  EXPECT_TRUE(rig.engine.host.sent.empty());
  EXPECT_TRUE(rig.observer.entered.empty());
}

// --- Pure frame transforms. ---

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_a_frame_transform_leaves_the_tick_and_the_expression_waits_for_it:
// the bounds check waits for its one transform and decides on its answer.
TEST(OwnerCallsReference, AFrameTransformLeavesTheTickAndTheExpressionWaitsForIt) {
  Rig rig;
  auto action = rig.Make("geometry.check_pose_bounds", BoundsParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "query_target");
  EXPECT_EQ(Member(Member(context.Last().members, "query").as_object(), "kind"), Text("frame_transform"));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), TransformAnswer())).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// CHANGED-BY D9/E4 test_owner_calls_leave_the_tick.py::test_a_halt_withdraws_a_queued_frame_transform_and_it_is_sent_again
TEST(OwnerCallsReference, AHaltBeforeEntrySendsNoFrameTransformAndExecuteSendsItOnce) {
  RunRig rig({}, "geometry.check_pose_bounds", BoundsParameters());
  ExpectNotSentWhileHaltedThenSentOnceAtExecute(rig, "query_target");
  rig.Answer(rig.engine.host.sent[0].request_id, TransformAnswer());
  EXPECT_EQ(rig.run->tree_end(), TreeEnd::kSucceeded);
}

// --- Control nodes. ---

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_program_control_nodes_leave_the_tick
// (kernel.reset_operation): one reset at entry; its answer ends the node. The
// reference's consumption of the owner task (an `acknowledge`) is the Python
// task port's and has no engine request.
TEST(OwnerCallsReference, ProgramControlNodesLeaveTheTick) {
  Rig rig;
  auto action = rig.Make("kernel.reset_operation", {{"target", Target("ur5_robot", "arm")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "reset");
  // The host answers at the Reset's end (OD-214): the real producer's sample (C13).
  const auto fixture = test_fixtures::LoadFixtureObject("l1", "robot_reset_succeeded");
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, context.LastRef(), Member(fixture, "value").as_object()))
                  .succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- Motion results and automatic retry. ---

// CHANGED-BY D17 test_owner_calls_leave_the_tick.py::test_a_motion_reads_its_result_and_acknowledges_it_off_the_tick:
// the result is pushed (no read); CHANGED-BY OD-450: the Kernel retires the
// completed operation itself, so nothing is sent after the result.
TEST(OwnerCallsReference, AMotionsPushedResultEndsItWithNothingSentAfter) {
  Rig rig({OutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);  // the submit only: no read
  EXPECT_TRUE(rig.after.requests.empty());
}

// CHANGED-BY D17 test_owner_calls_leave_the_tick.py::test_a_failed_motion_reads_its_assessment_and_closes_off_the_tick:
// a failed operation that is not retry-eligible fails the node with its
// terminal code and is closed once after the result; nothing is read.
TEST(OwnerCallsReference, AFailedMotionFailsWithItsTerminalCodeAndIsClosedOnce) {
  Rig rig({OutcomeKey("n1")});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  // The failed operation's assessment, pushed (D17): the Kernel lets it
  // close (the reference's `eligible_close`), it is not retry-eligible.
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(context.LastRef(), "operation_assessment",
                                           {{"recovery_assessment",
                                             Obj({{"execution_state", Text("Failed")},
                                                  {"status", Text("action_required")},
                                                  {"eligible_close", Flag(true)},
                                                  {"assessment_revision", Int(3)}})}}))
                  .running());
  const LeafStep failed = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")},
                                            {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                    {"message", Text("no")}, {"details", Obj({})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(rig.after.requests.size(), 1U);
}

/// A motion whose first operation failed retry-eligible, closed, with no
/// delay: the retry is due.
struct RetryDue {
  RetryDue() : rig({OutcomeKey("n1")}) {
    action = rig.Make("motion.move_to_pose", MoveParameters());
    context = std::make_unique<FakeContext>(rig.Context());
    EXPECT_TRUE(action->Enter(*context).running());
    const RequestRef first = context->LastRef();
    EXPECT_TRUE(JudgeAct(*action, *context, CompleteFactOf(first, "operation_assessment",
                                              {{"recovery_assessment",
                                                Obj({{"execution_state", Text("Failed")},
                                                     {"eligible_close", Flag(true)},
                                                     {"retry_eligibility",
                                                      Obj({{"eligible", Flag(true)},
                                                           {"cause", Text("planning_no_effect")}})}})}}))
                    .running());
    EXPECT_TRUE(JudgeAct(*action, *context, CompleteResultOf(*context, first, {{"outcome", Text("failed")}})).running());
    // Its close is sent and accepted (the reference's drained close): the
    // retry then waits its (zero) delay.
    EXPECT_EQ(context->Last().command, "apply_operation_recovery");
    EXPECT_TRUE(JudgeAct(*action, *context, CompleteResultOf(*context, context->LastRef(),
                                                {{"result", Obj({{"action", Text("close_operation")},
                                                                 {"accepted", Flag(true)},
                                                                 {"resulting_assessment",
                                                                  Obj({{"status", Text("unavailable")}})}})}}))
                    .running());
    step = JudgeAct(*action, *context, DeadlineReached{0});
  }
  [[nodiscard]] std::size_t Checks() const {
    return Count(context->sent, "check_program_node_motion_attention") +
           Count(rig.after.requests, "check_program_node_motion_attention");
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
  LeafStep step{LeafStep::Succeeded()};
};

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_the_automatic_retry_checks_attention_then_starts_off_the_tick:
// before the retry's fresh submit the node's motion attention is checked
// once; the submit follows the check.
TEST(OwnerCallsReference, TheAutomaticRetryChecksAttentionThenStarts) {
  RetryDue retry;
  ASSERT_TRUE(retry.step.running());
  EXPECT_EQ(retry.Checks(), 1U);
  EXPECT_EQ(Count(retry.context->sent, "submit"), 1U);  // not before the check is answered
}

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::test_a_refused_attention_check_fails_the_retry_with_its_code
TEST(OwnerCallsReference, ARefusedAttentionCheckFailsTheRetryWithItsCode) {
  RetryDue retry;
  ASSERT_TRUE(retry.step.running());
  ASSERT_EQ(Count(retry.context->sent, "check_program_node_motion_attention"), 1U);
  const RequestRef check = retry.context->LastRef();
  const LeafStep refused =
      JudgeAct(*retry.action, *retry.context, RefusalOf(check, "operator_alarm_attention_required"));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "operator_alarm_attention_required");
  EXPECT_EQ(Count(retry.context->sent, "submit"), 1U);
}

// CHANGED-BY D9/E4 test_owner_calls_leave_the_tick.py::test_a_halt_drops_the_retry_check_and_execute_checks_again:
// no check is queued to drop: the retry's delay is Program time, which a
// Halt stops; when the delay ends (after Execute) the attention is checked
// before any start.
TEST(OwnerCallsReference, AfterTheRetryDelayTheAttentionIsCheckedBeforeAnyStart) {
  RetryDue retry;
  EXPECT_EQ(retry.Checks(), 1U);
  EXPECT_EQ(Count(retry.context->sent, "submit"), 1U);
}

// --- A stopped, unstarted operation (D17: decided on the pushed facts). ---

// CHANGED-BY D17 test_owner_calls_leave_the_tick.py::test_a_stopped_unstarted_task_reads_the_stop_scope_off_the_tick[True]:
// a Start the element held before admission, with the node held: the node
// is held (not started), and entered afresh once its holds change.
TEST(OwnerCallsReference, AStoppedUnstartedTaskOfAHeldNodeIsHeld) {
  SetGate gate;
  RunRig rig({OutcomeKey("w")}, "motion.move_to_pose", MoveParameters(), &gate);
  rig.Settle();
  ASSERT_EQ(rig.engine.host.sent.size(), 1U);
  gate.held = true;
  rig.Answer(rig.engine.host.sent[0].request_id, {{"outcome", Text("held_before_admission")}});
  ASSERT_EQ(rig.observer.finished.size(), 1U);
  EXPECT_EQ(rig.observer.finished[0].end, LeafEnd::kNotStarted);
  EXPECT_FALSE(rig.run->tree_end().has_value());
  EXPECT_EQ(rig.engine.host.sent.size(), 1U);  // nothing sent while held
  gate.held = false;
  rig.run->HoldsChanged();
  rig.Settle();
  EXPECT_EQ(rig.engine.host.sent.size(), 2U);  // a fresh attempt at the release
}

// CHANGED-BY D17, E4 (row 1) test_owner_calls_leave_the_tick.py::test_a_stopped_unstarted_task_reads_the_stop_scope_off_the_tick[False]
// (PHASE0-TEST-INVENTORY "Reclassified during S2.8": the not-started node
// that is not held is entered again when its holds change, rather than
// failing `operation_stopped`): the same with the node not held: not
// started, no failure, a fresh attempt once its holds change.
TEST(OwnerCallsReference, AStoppedUnstartedTaskOfANodeNotHeldFails) {
  SetGate gate;
  RunRig rig({OutcomeKey("w")}, "motion.move_to_pose", MoveParameters(), &gate);
  rig.Settle();
  ASSERT_EQ(rig.engine.host.sent.size(), 1U);
  rig.Answer(rig.engine.host.sent[0].request_id, {{"outcome", Text("held_before_admission")}});
  ASSERT_EQ(rig.observer.finished.size(), 1U);
  EXPECT_EQ(rig.observer.finished[0].end, LeafEnd::kNotStarted);
  EXPECT_FALSE(rig.run->tree_end().has_value());
  EXPECT_EQ(rig.engine.host.sent.size(), 1U);  // nothing sent until the holds change
  rig.run->HoldsChanged();
  rig.Settle();
  EXPECT_EQ(rig.engine.host.sent.size(), 2U);  // a fresh attempt
}

}  // namespace
}  // namespace manyforge::program_engine::test
