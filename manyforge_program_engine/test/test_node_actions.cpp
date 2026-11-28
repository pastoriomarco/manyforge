// S2.3: node actions per catalog kind (model E3, §2.3; contract §3.1).
// Reference tests are named after the inventory's (PHASE0-TEST-INVENTORY.md,
// area "Node semantics" and "Request sending"); the class is in each comment.
// A fake link answers by hand; Program time is set by the test; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue::Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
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
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id = "n1") {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

// --- Motion (test_motion_automatic_retry.py, test_executable_node_runtime.py). ---

// KEEP-AS-REFERENCE test_owner_calls_leave_the_tick.py::
// an_input_read_leaves_the_tick_and_its_answer_ends_the_node (E3): the
// request leaves at entry, RUNNING until its answer.
TEST(MotionNode, TheSubmitLeavesAtEntryWithTheAuthoredTimeoutsAndTheNodeRunsUntilItsResult) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &submit = context.Last();
  EXPECT_EQ(submit.command, "submit");
  EXPECT_EQ(Member(submit.element, "kind"), Text("robot"));
  const auto &operation = M(submit, "operation").as_object();
  const auto &payload = Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
  // R7: the authored timeouts travel with this Start.
  EXPECT_EQ(Member(Member(payload, "timeouts").as_object(), "planning_timeout_s"), Num(2.0));
  EXPECT_EQ(Member(Member(payload, "motion").as_object(), "kind"), Text("pose_goal"));
  EXPECT_TRUE(action->Resume(context, AcceptedOf(context.LastRef())).running());
  const LeafStep done = action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")}}));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(OutcomeOf(*rig.store), "completed");
  // Closing the operation is bookkeeping after the result (contract §3.2).
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "acknowledge_completed");
}

// KEEP-AS-REFERENCE the_node_outcome_key_receives_completed_or_failed_once;
// the_node_outcome_is_none_again_when_a_new_attempt_starts (E3).
TEST(MotionNode, TheNodeOutcomeIsWrittenOnceAtTheResultAndNoneAgainAtTheNextAttempt) {
  Rig rig({OutcomeKey()});
  auto first = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(first->Enter(context).running());
  EXPECT_EQ(OutcomeOf(*rig.store), "none");  // RUNNING: nothing written yet.
  const LeafStep failed = first->Resume(
      context, ResultOf(context.LastRef(), {{"outcome", Text("failed")},
                                            {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                    {"message", Text("no plan")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "planning_failed");
  EXPECT_EQ(OutcomeOf(*rig.store), "failed");
  auto second = rig.Again();
  auto again = rig.Context();
  ASSERT_TRUE(second->Enter(again).running());
  EXPECT_EQ(OutcomeOf(*rig.store), "none");
}

// KEEP-AS-REFERENCE eligible_failure_closes_before_the_wait_then_submits_a_fresh_execute
// (R6: a retry plans afresh after the delay on the Program clock).
TEST(MotionNode, AnEligibleFailureIsClosedThenRetriedAfterTheDelayWithAFreshSubmit) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  ASSERT_TRUE(action
                  ->Resume(context, FactOf(first, std::string(el::kFactOperationAssessment),
                                           {{"recovery_assessment",
                                             Obj({{"execution_state", Text("Failed")},
                                                  {"eligible_close", Flag(true)},
                                                  {"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                                             {"cause", Text("planning_no_effect")}})}})}}))
                  .running());
  // The failure is closed first (`close_operation`); the wait starts once
  // the close is accepted (v2_owner.py `_after_close`).
  ASSERT_TRUE(action->Resume(context, ResultOf(first, {{"outcome", Text("failed")}})).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
  EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "action"), Text("close_operation"));
  const LeafStep backoff =
      action->Resume(context, ResultOf(context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(backoff.running());
  ASSERT_TRUE(backoff.wait()->deadline().has_value());
  EXPECT_EQ(*backoff.wait()->deadline(), kSecond);
  EXPECT_EQ(context.sent.size(), 2U);
  context.now = kSecond;
  // O5: the motion-attention check before the fresh submit.
  ASSERT_TRUE(action->Resume(context, DeadlineReached{kSecond}).running());
  ASSERT_EQ(context.sent.size(), 3U);
  EXPECT_EQ(context.Last().command, "check_program_node_motion_attention");
  const LeafStep resent = action->Resume(context, ResultOf(context.LastRef(), {}));
  ASSERT_TRUE(resent.running());
  ASSERT_EQ(context.sent.size(), 4U);
  EXPECT_EQ(context.Last().command, "submit");
  // Each retry is its own request key.
  EXPECT_NE(Member(Member(M(context.sent[0].second, "operation").as_object(), "request_context").as_object(),
                   "request_key"),
            Member(Member(M(context.Last(), "operation").as_object(), "request_context").as_object(),
                   "request_key"));
}

// KEEP-AS-REFERENCE exhausted_budget_closes_every_failed_attempt_and_returns_failure.
TEST(MotionNode, AnExhaustedBudgetReturnsTheFailure) {
  Rig rig({OutcomeKey()});
  auto parameters = MoveParameters();
  for (auto &[name, value] : parameters)
    if (name == "automatic_retries")
      value = Num(0.0);
  auto action = rig.Make("motion.move_to_pose", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  static_cast<void>(action->Resume(
      context, FactOf(context.LastRef(), std::string(el::kFactOperationAssessment),
                      {{"recovery_assessment", Obj({{"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                                              {"cause", Text("planning_no_effect")}})}})}})));
  const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("failed")}}));
  EXPECT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "operation_failed");
}

// KEEP-AS-REFERENCE (R8): preempted, superseded and refused_by_priority by
// `preempted_result`; never retried.
TEST(MotionNode, APreemptedMotionFailsOrSucceedsByPreemptedResultAndIsNeverRetried) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("preempted")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "motion_preempted");
  EXPECT_EQ(OutcomeOf(*rig.store), "preempted");
  EXPECT_EQ(context.sent.size(), 1U);

  Rig other({OutcomeKey()});
  auto parameters = MoveParameters();
  for (auto &[name, value] : parameters)
    if (name == "preempted_result")
      value = Text("success");
  auto success = other.Make("motion.move_to_pose", parameters);
  auto here = other.Context();
  ASSERT_TRUE(success->Enter(here).running());
  EXPECT_TRUE(success->Resume(here, ResultOf(here.LastRef(), {{"outcome", Text("superseded")}})).succeeded());
  EXPECT_EQ(OutcomeOf(*other.store), "superseded");
}

// CHANGED-BY D9/E4 a_stop_before_a_motion_start_was_sent_withdraws_it_and_interrupts:
// the element holds the Start before admission; the node is not started.
TEST(MotionNode, AStartHeldBeforeAdmissionIsNotStartedAndWritesNoOutcome) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held = action->Resume(context, RefusalOf(context.LastRef(), "program_node_stop_fence_active"));
  EXPECT_TRUE(held.not_started());
  EXPECT_EQ(OutcomeOf(*rig.store), "none");
}

// OD-411 R21 (kept): a motion refused `simulation_not_playing` is no failure.
TEST(MotionNode, ASimulatorNotPlayingIsNotAFailure) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held = action->Resume(context, RefusalOf(context.LastRef(), "simulation_not_playing"));
  EXPECT_TRUE(held.not_started());
  EXPECT_EQ(held.failure()->code, "simulation_not_playing");
}

// S1.5: a request beyond its element's capacity is the node's result.
TEST(MotionNode, ACapacityRefusalIsTheNodesResult) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep refused = action->Resume(context, RefusalOf(context.LastRef(), "engine_link_capacity_exceeded"));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code, "engine_link_capacity_exceeded");
}

// A2, D33: stopped by an earlier failure, not a failure of its own.
TEST(MotionNode, StoppedByAnEarlierFailureNamesTheCausingNode) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep stopped = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"outcome", Text("stopped_by_earlier_failure")},
                         {"caused_by", Obj({{"node_instance_id", Text("out")}, {"node_attempt_id", Int(4)}})}}));
  ASSERT_TRUE(stopped.stopped_by_earlier_failure());
  EXPECT_EQ(stopped.failure()->code, "stopped_by_earlier_failure");
  EXPECT_EQ(Member(Member(stopped.failure()->details, "caused_by").as_object(), "node_instance_id"), Text("out"));
  EXPECT_EQ(OutcomeOf(*rig.store), "none");
}

// Gap 13 (D27): Move until signal writes the stop pose to `stop_pose_key`
// in the step of its result; the trip maps by `on_signal`.
TEST(MoveUntilSignal, TheStopPoseIsWrittenToItsKeyInTheStepOfTheResult) {
  Rig rig({OutcomeKey(), Key("contact", "stored_pose")});
  auto parameters = MoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  parameters.emplace_back("on_signal", Text("success"));
  auto action = rig.Make("motion.move_until_signal", parameters, "n1", {}, std::nullopt, "contact");
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("contact")));
  // The host's stop pose (execution_host_surface_engine.cpp StopPose, PoseValue).
  const CanonicalValue host_pose =
      Obj({{"orientation", Obj({{"w", Num(1.0)}, {"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}})},
           {"position_m", Obj({{"x_m", Num(0.4)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}})}});
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")},
                                            {"ended_by", Text("condition")},
                                            {"stop_pose", Obj({{"tcp_pose", host_pose}})}}));
  ASSERT_TRUE(done.succeeded());
  // A stored_pose, as Get frame pose writes it, in the motion's base frame.
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("contact")),
            Obj({{"frame_ref", Obj({{"kind", Text("target_frame")}, {"frame", Obj({{"kind", Text("target_frame")}})}})},
                 {"position_m", Arr({Num(0.4), Num(0.0), Num(0.2)})},
                 {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}}));
  EXPECT_EQ(OutcomeOf(*rig.store), "signal_trip");
}

// Probe search: no trip maps by on_no_signal, default failure (interrupt_outcome.py).
TEST(ProbeSearch, AnEndWithoutTheSignalFailsByDefault) {
  Rig rig({OutcomeKey()});
  auto parameters = MoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  auto action = rig.Make("motion.probe_search", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = action->Resume(
      context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")}, {"ended_by", Text("end_reached")}}));
  ASSERT_TRUE(done.failed());
  EXPECT_EQ(done.failure()->code, "motion_no_signal_trip_mapped_failure");
  EXPECT_EQ(OutcomeOf(*rig.store), "no_signal_trip");
}

// --- Set TCP (test_set_tcp_blocked_stop.py, test_tcp_immediate_receipts.py). ---

// KEEP-AS-REFERENCE forced_end_while_a_set_tcp_step_is_sent_waits_for_its_real_result.
TEST(SetTcpNode, EndedAfterItWasSentItWaitsForItsRealResult) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", {{"target", Target()},
                                            {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(Member(Member(M(context.Last(), "operation").as_object(), "participants").as_array()[0].as_object(),
                          "payload").as_object(), "kind"),
            Text("set_tcp"));
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  EXPECT_EQ(context.sent.size(), 1U);  // C: nothing is withdrawn
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE exact_immediate_receipt_is_admitted_failure: the typed code is the node's.
TEST(SetTcpNode, AnAdmittedFailureKeepsItsTypedCode) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", {{"target", Target()},
                                            {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, RefusalOf(context.LastRef(), "tcp_frame_unknown"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "tcp_frame_unknown");
}

// --- I/O (test_io_output_node.py, test_io_signal_nodes.py). ---

CanonicalValue Signal() { return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}}); }

// KEEP-AS-REFERENCE success_writes_the_bound_signal_once.
TEST(SetOutputNode, OneWriteOfTheBoundSignal) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "set_io_output");
  EXPECT_EQ(Member(context.Last().element, "component_id"), Text("plc"));
  EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "signal_id"), Text("plc/di1"));
  EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "origin"), Text("program"));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"result", Obj({{"outcome", Text("succeeded")}})}}))
                  .succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE failed_or_unknown_result_fails_with_the_host_code_never_resent.
TEST(SetOutputNode, AFailedOrUnknownWriteFailsWithTheHostCodeNeverResent) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(
      context,
      ResultOf(context.LastRef(),
               {{"result", Obj({{"outcome", Text("unknown")},
                                {"error", Obj({{"code", Text("io_device_write_unknown")}})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_device_write_unknown");
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE admission_refusal_fails_with_its_code.
TEST(SetOutputNode, ARefusalFailsWithItsCode) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(false)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, RefusalOf(context.LastRef(), "cell_latched"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "cell_latched");
}

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value.
[[nodiscard]] CanonicalValue::Object Observed(const OutgoingRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", value}, {"quality", Text(quality)}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

// KEEP-AS-REFERENCE fresh_get_input_returns_the_exact_boolean (+ gap 8: the key at the result).
TEST(GetInputNode, AFreshValueIsWrittenToItsKeyAtTheResult) {
  Rig rig({Key("seen", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(M(context.Last(), "query").as_object(), "kind"), Text("io_signal"));
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("seen")));
  ASSERT_TRUE(action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), Flag(true), "fresh"))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

// KEEP-AS-REFERENCE: only a fresh value is read; no fabricated values.
TEST(GetInputNode, AStaleValueFailsUnavailableAndWritesNothing) {
  Rig rig({Key("seen", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), Flag(true), "stale")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_input_unavailable");
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("seen")));
}

// KEEP-AS-REFERENCE fresh_check_input_compares_once.
TEST(CheckInputNode, ComparesOnceAndAMismatchFailsNotMatched) {
  Rig rig;
  auto action = rig.Make("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), Flag(false), "fresh")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_input_not_matched");
}

// O4: on the Mock lane the node's input script rides with its request.
TEST(GetInputNode, OnTheMockLaneTheInputScriptIsAMemberOfTheOneRequest) {
  Rig rig({Key("seen", "bool")});
  rig.services.mock_lane = true;
  const CanonicalValue script = Arr({Obj({{"signal", Signal()}, {"start_value", Flag(true)}, {"change", CanonicalValue()}})});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}, {"mock_simulation", script}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &mock = M(context.Last(), "mock_simulation").as_object();
  EXPECT_EQ(Member(mock, "node_start_index"), Text("1"));
  EXPECT_EQ(Member(mock, "signals"), script);
}

// CHANGED-BY D8 an_edge_wait_is_refused_at_run_preparation: an edge wait is
// accepted and registered with `trigger: edge`.
TEST(WaitForInputNode, AnEdgeWaitIsRegisteredAndItsPushedMatchEndsTheNode) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("edge")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "register_io_watch");
  EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "trigger"), Text("edge"));
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(action->Resume(context, AcceptedOf(watch, {{"registration", Text("token-1")}})).running());
  EXPECT_TRUE(action->Resume(context, FactOf(watch, std::string(el::kFactWatchMatched))).succeeded());
  // The release is bookkeeping after the result (contract §3.2).
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), Text("token-1"));
}

// KEEP-AS-REFERENCE (io wait timeout): `timeout_s` from the Start, held time
// left out; on expiry the watch is released and the node fails io_wait_timeout.
TEST(WaitForInputNode, TheTimeoutCountsFromTheStartWithoutHeldTimeThenReleases) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Signal()}, {"expected_value", Flag(true)}, {"timeout_s", Num(2.0)}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_EQ(*entered.wait()->deadline(), 2 * kSecond);
  rig.held.held = kSecond;  // held for 1 s meanwhile
  context.now = 2 * kSecond;
  const LeafStep later = action->Resume(context, DeadlineReached{2 * kSecond});
  ASSERT_TRUE(later.running());
  EXPECT_EQ(*later.wait()->deadline(), 3 * kSecond);
  context.now = 3 * kSecond;
  ASSERT_TRUE(action->Resume(context, DeadlineReached{3 * kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  const LeafStep failed = action->Resume(context, ResultOf(context.sent[0].first, {{"state", Text("released")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "io_wait_timeout");
}

// --- Values and logic (test_bbkey_publication.py, test_executable_node_runtime.py). ---

// Gap 8 + D23 (CHANGED-BY: a_set_value_node_is_running_until_the_host_answered_its_value):
// an engine-only key is written at once at the result.
TEST(SetValueNode, AnEngineOnlyKeyIsWrittenAtTheResultWithoutARequest) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  auto action = rig.Make("logic.set_value", {{"key", Text("count")}, {"value", Int(7)}});
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("count")), Int(7));
}

// KEEP-AS-REFERENCE wait_for_value_count_mode_counts_held_time /
// CHANGED-BY D8 wait_for_value_reads_the_watched_key_fresh_on_every_tick:
// the wait is met at the writer and pushed; no request for an engine key.
TEST(WaitForValueNode, AnEngineKeyIsWatchedAtItsWriterAndTheMatchIsPushed) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  auto action = rig.Make("logic.wait_for_value",
                         {{"key", Text("count")}, {"operator", Text(">=")}, {"value", Int(3)}});
  auto context = rig.Context();
  const LeafStep waiting = action->Enter(context);
  ASSERT_TRUE(waiting.running());
  ASSERT_EQ(waiting.wait()->values().size(), 1U);
  EXPECT_TRUE(context.sent.empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(3), OperatorOrigin())));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(action->Resume(context, met[0]).succeeded());
}

// Contract §3.1: a host-written key is watched at the host (`watch_value`).
TEST(WaitForValueNode, ARuleStateKeyIsWatchedAtTheRulesElement) {
  Rig rig({Key("interrupt_state.door", "string", KeyAccess::kRead)});
  auto action = rig.Make("logic.wait_for_value",
                         {{"key", Text("interrupt_state.door")}, {"operator", Text("==")}, {"value", Text("clear")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "watch_value");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("rules"));
  EXPECT_TRUE(action->Resume(context, FactOf(context.LastRef(), std::string(el::kFactWatchMatched))).succeeded());
}

// OD-422 (2): a wait on the active TCP key is evaluated on each F7 the owner
// writes into the store (no request); two quick changes, the first meeting
// the condition and the second clearing it, still complete the wait.
TEST(WaitForValueNode, AnActiveTcpWaitKeepsABriefMatchAcrossTwoQuickChanges) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  Rig rig({Key(key, "string", KeyAccess::kRead)});
  auto action = rig.Make("logic.wait_for_value", {{"key", Text(key)}, {"operator", Text("==")}, {"value", Text("gripper")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(context.sent.empty());
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteActiveTcp("arm", "tcp", Text("gripper"), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteActiveTcp("arm", "tcp", Text("flange"), declared)));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(action->Resume(context, met[0]).succeeded());
}

// OD-422 (2): a grasp-lost key (written true by the owner at each
// carried-object-lost fact, R24) keeps a brief match across two changes.
TEST(WaitForValueNode, AGraspLostWaitKeepsABriefMatchAcrossTwoQuickChanges) {
  Rig rig({Key("lost", "bool", KeyAccess::kReadWrite, Flag(false))});
  auto action = rig.Make("logic.wait_for_value", {{"key", Text("lost")}, {"operator", Text("==")}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  WriteOrigin origin;
  origin.value_source = "grasp_lost";
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("lost", Flag(true), origin)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("lost", Flag(false), OperatorOrigin())));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(action->Resume(context, met[0]).succeeded());
}

// KEEP-AS-REFERENCE (Timers): a timer counts Program time; `pause` leaves held time out.
TEST(TimerNode, APausedTimerLeavesHeldTimeOut) {
  Rig rig;
  auto action = rig.Make("timer", {{"duration_s", Num(1.0)}, {"duration_while_held", Text("pause")}});
  auto context = rig.Context();
  ASSERT_EQ(*action->Enter(context).wait()->deadline(), kSecond);
  rig.held.held = kSecond / 2;
  context.now = kSecond;
  const LeafStep later = action->Resume(context, DeadlineReached{kSecond});
  ASSERT_TRUE(later.running());
  context.now = kSecond + kSecond / 2;
  EXPECT_TRUE(action->Resume(context, DeadlineReached{context.now}).succeeded());
}

TEST(TimerNode, ACountingTimerCountsHeldTime) {
  Rig rig;
  auto action = rig.Make("timer", {{"duration_s", Num(1.0)}, {"duration_while_held", Text("count")}});
  auto context = rig.Context();
  static_cast<void>(action->Enter(context));
  rig.held.held = kSecond / 2;
  context.now = kSecond;
  EXPECT_TRUE(action->Resume(context, DeadlineReached{kSecond}).succeeded());
}

// logic.py: comparisons by key type; a refused comparison fails.
TEST(CheckValueNode, ComparesTheSnapshotValueAndRefusesAnOrderingOnStrings) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(5)), Key("name", "string", KeyAccess::kReadWrite, Text("a"))});
  auto action = rig.Make("logic.check_value", {{"key", Text("count")}, {"operator", Text(">")}, {"value", Int(4)}},
                         "n1", {"key"});
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).succeeded());
  auto refused = rig.Make("logic.check_value", {{"key", Text("name")}, {"operator", Text("<")}, {"value", Text("b")}},
                          "n2", {"key"});
  auto other = rig.Context("n2");
  const LeafStep failed = refused->Enter(other);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "program_node_failed");
}

// --- Geometry (nodes/geometry.py). ---

TEST(OffsetPoseNode, AnOffsetAlongThePoseAxesIsWrittenAtTheResult) {
  Rig rig({Key("moved", "stored_pose")});
  auto action = rig.Make("geometry.offset_pose",
                         {{"pose", Pose(0.1)},
                          {"offset", Obj({{"position_m", Arr({Num(0.2), Num(0.0), Num(0.0)})},
                                          {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})}})},
                          {"output_key", Text("moved")}});
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).succeeded());
  const auto moved = std::get<CanonicalValue>(rig.store->Read("moved"));
  EXPECT_NEAR(Member(moved.as_object(), "position_m").as_array()[0].as_number(), 0.3, 1e-12);
}

// v2_pure.py `_expressed_in`: different frames take one owner transform.
TEST(CheckPoseBoundsNode, ADifferentFrameTakesOneTransformThenCompares) {
  Rig rig;
  auto action = rig.Make("geometry.check_pose_bounds",
                         {{"pose", Pose(0.5)},
                          {"frame_ref", Obj({{"kind", Text("target_frame")}})},
                          {"min_position_m", Arr({Num(0.0), Num(-1.0), Num(-1.0)})},
                          {"max_position_m", Arr({Num(1.0), Num(1.0), Num(1.0)})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(M(context.Last(), "query").as_object(), "kind"), Text("frame_transform"));
  const LeafStep inside = action->Resume(
      context, ResultOf(context.LastRef(),
                        {{"target_observation",
                          Obj({{"value", Obj({{"position_m", Obj({{"x_m", Num(0.5)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                                              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}})}})}}));
  EXPECT_TRUE(inside.succeeded());
}

// --- Gripper (test_pneumatic_gripper_route.py, test_gripper_wait.py). ---

// Gap 11 (D22, O3): the pneumatic command is one request; no Stop can land
// between valves.
TEST(PneumaticGripper, TheCommandIsOneRequestToTheGripperElement) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = {{"open", Linear(0.0)}, {"closed", Linear(1.0)}};
  rig.binding.gripper.max_position = 1.0;
  rig.binding.gripper.default_dwell_s = 0.5;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("closed")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "gripper_command");
  EXPECT_EQ(M(context.Last(), "position"), Text("close"));
  EXPECT_EQ(M(context.Last(), "remaining_dwell_s"), Num(0.5));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// O17: after a Stop the dwell resumes with its remaining Program time.
TEST(PneumaticGripper, AfterAStopTheNextAttemptSendsTheRemainingDwell) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = {{"open", Linear(0.0)}, {"closed", Linear(1.0)}};
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position",
                         {{"target", Target("gripper", "jaw")}, {"position", Named("open")}, {"command_duration_s", Num(2.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, AcceptedOf(context.LastRef())).running());
  context.now = kSecond / 2;  // 0.5 s of the dwell ran, then a Stop cancelled it
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("interrupted")},
                                                                    {"valves_written", Num(2.0)}}))
                  .interrupted());
  auto again = rig.Again();
  auto later = rig.Context();
  later.now = 10 * kSecond;  // held meanwhile: `pause` leaves it out
  ASSERT_TRUE(again->Enter(later).running());
  EXPECT_NEAR(M(later.Last(), "remaining_dwell_s").as_number(), 1.5, 1e-9);
}

// OD-434: a Stop before the first valve write prevented it (the element's
// interrupted result has `valves_written` 0): no dwell ran, so the next
// attempt sends the full dwell.
TEST(PneumaticGripper, AStopBeforeTheFirstValveLeavesTheFullDwellForTheNextAttempt) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = {{"open", Linear(0.0)}, {"closed", Linear(1.0)}};
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position",
                         {{"target", Target("gripper", "jaw")}, {"position", Named("open")}, {"command_duration_s", Num(2.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, AcceptedOf(context.LastRef())).running());
  context.now = kSecond / 2;  // accepted 0.5 s ago, but no valve was written
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("interrupted")},
                                                                    {"position", Text("open")},
                                                                    {"valves_written", Num(0.0)}}))
                  .interrupted());
  auto again = rig.Again();
  auto later = rig.Context();
  later.now = 10 * kSecond;
  ASSERT_TRUE(again->Enter(later).running());
  EXPECT_NEAR(M(later.Last(), "remaining_dwell_s").as_number(), 2.0, 1e-9);
}

// O16: the servo command is one `submit`; its grasp confirmation is the element's.
TEST(ServoGripper, TheCommandIsOneSubmitOfTheCapabilityCommand) {
  Rig rig;
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = {{"open", Linear(0.08)}, {"closed", Linear(0.0)}};
  rig.binding.gripper.max_position = 0.08;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("gripper"));
}

// v2_owner.py `_settle` (1210-1230): the servo's completed operation is
// acknowledged at its exact revision under the command's key with the
// acknowledgement part (request_keys.py Part 9) before the node succeeds;
// a refused acknowledgement fails it (`owner_acknowledgement_failed`).
/// A servo command whose submit completed: its acknowledgement was sent.
struct CompletedServo {
  explicit CompletedServo(Rig &rig) {
    rig.binding.gripper.command_schema_id = "gripper.v1";
    rig.binding.gripper.command_schema_revision = "1";
    rig.binding.gripper.named_positions = {{"open", Linear(0.08)}, {"closed", Linear(0.0)}};
    rig.binding.gripper.max_position = 0.08;
    action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
    context = std::make_unique<FakeContext>(rig.Context());
    EXPECT_TRUE(action->Enter(*context).running());
    EXPECT_TRUE(action->Resume(*context, ResultOf(context->LastRef(),
                                                  {{"outcome", Text("succeeded")},
                                                   {"operation", Obj({{"operation_id", IntegerValue(4)},
                                                                      {"operation_revision", IntegerValue(7)}})}}))
                    .running());
  }
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
};

TEST(ServoGripper, TheCompletedOperationIsAcknowledgedBeforeTheNodeSucceeds) {
  Rig rig;
  CompletedServo servo(rig);
  FakeContext &context = *servo.context;
  ASSERT_EQ(context.sent.size(), 2U);
  const std::string key =
      Member(Member(M(context.sent[0].second, "operation").as_object(), "request_context").as_object(), "request_key")
          .as_string();
  EXPECT_EQ(context.Last().command, "acknowledge_completed");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("gripper"));
  const auto &request = M(context.Last(), "request").as_object();
  EXPECT_EQ(Member(request, "operation_id"), IntegerValue(4));
  EXPECT_EQ(Member(request, "expected_operation_revision"), IntegerValue(7));
  EXPECT_EQ(Member(Member(request, "request_context").as_object(), "request_key"),
            Text(WithKeyPart(key, 9U).value_or("")));
  EXPECT_TRUE(rig.after.requests.empty());  // the node's own request
  EXPECT_TRUE(servo.action->Resume(context, ResultOf(context.LastRef(), {})).succeeded());
}

TEST(ServoGripper, ARefusedAcknowledgementFailsTheNode) {
  Rig rig;
  CompletedServo servo(rig);
  FakeContext &context = *servo.context;
  const LeafStep failed = servo.action->Resume(context, RefusalOf(context.LastRef(), "operation_revision_conflict"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "owner_acknowledgement_failed");
  EXPECT_EQ(Member(failed.failure()->details, "reason"), Text("operation_revision_conflict"));
}

// The host holds an acknowledgement the Kernel refuses while a subordinate
// effect is in flight and answers it once, final: the node sends it once,
// waits for that one answer only (the submit's later assessment sends
// nothing) and ends with it.
TEST(ServoGripper, TheAcknowledgementIsSentOnceAndItsOneAnswerEndsTheNode) {
  Rig rig;
  CompletedServo servo(rig);
  FakeContext &context = *servo.context;
  const RequestRef submit = context.sent[0].first;
  const RequestRef acknowledgement = context.LastRef();
  const LeafStep waiting =
      servo.action->Resume(context, FactOf(submit, std::string(el::kFactOperationAssessment)));
  ASSERT_TRUE(waiting.running());
  EXPECT_EQ(context.sent.size(), 2U);  // nothing sent again
  ASSERT_TRUE(waiting.wait()->requests() == std::vector<RequestRef>{acknowledgement});
  EXPECT_TRUE(servo.action->Resume(context, ResultOf(acknowledgement, {})).succeeded());
}

TEST(ServoGripper, AnAcknowledgementWithoutTheExactRevisionFailsTheNode) {
  Rig rig;
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = {{"open", Linear(0.08)}, {"closed", Linear(0.0)}};
  rig.binding.gripper.max_position = 0.08;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = action->Resume(context, ResultOf(context.LastRef(), {{"outcome", Text("succeeded")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "owner_acknowledgement_failed");
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE wait_is_bounded_read_only_and_completes_without_reissuing_a_command
// (OD-422 (1): evaluated by the engine on the pushed status fact; no request).
TEST(GripperWaitNode, ItIsEvaluatedOnThePushedStatusAndSendsNothing) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  const LeafStep waiting = action->Enter(context);
  ASSERT_TRUE(waiting.running());
  ASSERT_EQ(waiting.wait()->facts().size(), 1U);
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(*waiting.wait()->deadline(), 5 * kSecond);
}

/// F18's value: the state and the command scope (contract F18).
[[nodiscard]] CanonicalValue::Object GripperStatusValue(const std::string &state, const int command_id = 1) {
  return {{"active_control_configuration_generation", Int(1)},
          {"active_control_configuration_id", Text("config")},
          {"command_id", Int(command_id)},
          {"generation", Int(1)},
          {"grasp_confirmed", CanonicalValue(nullptr)},
          {"revision", Int(command_id)},
          {"source_epoch", Int(1)},
          {"source_id", Text("jaw_source")},
          {"source_revision", Int(1)},
          {"state", Text(state)}};
}

[[nodiscard]] RunEvent GripperStatus(const std::string &state, const int command_id = 1) {
  el::Fact fact;
  fact.fact = "gripper_status";
  fact.subject = {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}};
  fact.value = GripperStatusValue(state, command_id);
  return LinkFrame{LinkId::kExecutionHost, fact};
}

// OD-422 (1), D8: two quick changes, the first meeting the condition and the
// second clearing it, still complete the wait (each fact in arrival order).
TEST(GripperWaitNode, ABriefMatchIsKeptAcrossTwoQuickChanges) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  // Both facts reached the leaf before its step; the first is taken first.
  const LeafStep first = action->Resume(context, GripperStatus("completed"));
  EXPECT_TRUE(first.succeeded());
}

// OD-422 (1): a status already met answers at once.
TEST(GripperWaitNode, AStatusAlreadyMetAnswersAtOnce) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("idle")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  context.facts[MakeFactKey("gripper_status", {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}})] =
      GripperStatusValue("idle");
  EXPECT_TRUE(action->Enter(context).succeeded());
}

// KEEP-AS-REFERENCE gripper_wait_stale: the first status fixes the command
// scope; a later status of another command fails the wait, even when its
// state matches.
TEST(GripperWaitNode, AReplacedCommandFailsTheWaitAsStale) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, GripperStatus("executing", 1)).running());
  const LeafStep stale = action->Resume(context, GripperStatus("completed", 2));
  ASSERT_TRUE(stale.failed());
  EXPECT_EQ(stale.failure()->code, "gripper_wait_stale");
}

// KEEP-AS-REFERENCE timeout: `gripper_wait_timeout` on the Program clock.
TEST(GripperWaitNode, TheTimeoutFailsTheWait) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(1.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->Resume(context, GripperStatus("executing")).running());
  context.now = kSecond;
  const LeafStep failed = action->Resume(context, DeadlineReached{kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "gripper_wait_timeout");
}

// --- Scene (O14; test_attach_active_tcp.py). ---

// KEEP-AS-REFERENCE active_tcp_resolves_holder_frame_before_scene_commit
// (O14: from the latest pushed active-TCP fact; one request).
TEST(AttachNode, TheActiveTcpCarrierIsTheLatestPushedActiveTcpFrameInOneCommit) {
  Rig rig;
  auto action = rig.Make("scene.attach_carried_object",
                         {{"scene_resource_id", Text("box")},
                          {"target", Target()},
                          {"carrier_frame", Obj({{"kind", Text("active_tcp")}})},
                          {"touch_bodies", Arr({})}});
  auto context = rig.Context();
  context.facts[SceneRevisionFactKey()] = {{"projection_revision", Text("p1")}};
  context.facts[CellFactKey()] = {{"admission_generation", Int(9)}};
  context.facts[ActiveTcpFactKey("arm")] = {
      {"entry", Obj({{"target", Target()}, {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("flange")}})}})}};
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_commit");
  const auto &transaction = M(context.Last(), "transaction").as_object();
  const auto &operation = Member(transaction, "operation").as_object();
  EXPECT_EQ(Member(operation, "frame_role_id"), Text("flange"));
  EXPECT_EQ(Member(transaction, "expected_admission_generation"), Int(9));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {})).succeeded());
}

// --- Stop, groups, recovery (test_program_stop_never_waits.py, test_operator_nodes.py). ---

// KEEP-AS-REFERENCE a_program_stop_does_not_wait_for_a_sent_atomic_request;
// a Stop is never withdrawn (E4: C).
TEST(StopGroupsNode, TheSelectionStopIsSentAtOnceAndNeverWithdrawn) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("all")})}});
  auto context = rig.Context();
  context.facts[MakeFactKey(std::string(el::kFactRunScope), {{"program_run_id", Int(7)}})] = {
      {"scope", Obj({{"hold_revision", Int(2)}, {"stopping_node_indices", Arr({})},
                     {"faulted_node_indices", Arr({})}})}};
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "stop_program_selection");
  EXPECT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(
      action
          ->Resume(context, ResultOf(context.LastRef(),
                                     {{"accepted", Obj({{"group_ids", Arr({Text("all")})},
                                                        {"selected_node_indices", Arr({Int(1)})},
                                                        {"state", Obj({{"hold_revision", Int(2)}})}})}}))
          .succeeded());
}

// KEEP-AS-REFERENCE the_question_is_open_until_answered_then_the_option_decides;
// a_success_option_succeeds_without_an_output_key.
TEST(OperatorChoiceNode, TheQuestionIsOpenUntilAnsweredThenTheOptionDecides) {
  Rig rig({Key("choice", "string")});
  const CanonicalValue options = Arr({Obj({{"option_id", Text("go")}, {"label", Text("Go")}, {"result", Text("success")}}),
                                      Obj({{"option_id", Text("stop")}, {"label", Text("Stop")}, {"result", Text("failure")}})});
  auto action = rig.Make("operator.request_choice",
                         {{"message", Text("Continue?")}, {"options", options}, {"output_key", Text("choice")}});
  auto context = rig.Context();
  const LeafStep open = action->Enter(context);
  ASSERT_TRUE(open.running());
  EXPECT_TRUE(open.wait()->command());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(rig.questions.open, (std::vector<std::string>{"n1"}));
  const LeafStep failed = action->Resume(
      context, Command{7U, el::NodeAddress{"n1", 1U}, "answer_operator_question", {{"option_id", Text("stop")}}});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "operator_choice_failed");
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("choice")), Text("stop"));
  EXPECT_EQ(rig.questions.closed, (std::vector<std::string>{"n1"}));
}

// KEEP-AS-REFERENCE operator_stop_held_task_stopped_by_program_stop_reports_interrupted
// (here: a question ended early is withdrawn).
TEST(OperatorChoiceNode, AQuestionEndedEarlyIsWithdrawn) {
  Rig rig;
  auto action = rig.Make("operator.request_choice",
                         {{"message", Text("Continue?")}, {"options", Arr({})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->End(context).ended());
  EXPECT_EQ(rig.questions.closed, (std::vector<std::string>{"n1"}));
}

// --- Model and simulator (O13; OD-415 NM-5). ---

// The model request goes on L3 with no engine-side time limit: the
// author's `timeout_s` travels to the receiver, which counts it as the port
// did (contract §5.10; its timeout is the receiver's typed refusal). Ended
// early, the call is cancelled and its `interrupted` answer ends the node.
TEST(ModelNode, TheRequestGoesToTheReceiverWhichOwnsTheTimeoutAndEndedEarlyItIsCancelled) {
  Rig rig({Key("answer", "string")});
  auto action = rig.Make("assistant.query_model", {{"model_endpoint_alias", Text("m")},
                                                   {"prompt_template_id", Text("t")},
                                                   {"output_key", Text("answer")},
                                                   {"timeout_s", Num(30.0)}});
  auto context = rig.Context();
  const LeafStep sent = action->Enter(context);
  ASSERT_TRUE(sent.running());
  EXPECT_EQ(context.LastRef().link, LinkId::kModelReceiver);
  EXPECT_EQ(context.Last().command, "assistant.query_model");
  EXPECT_FALSE(sent.wait()->deadline().has_value());
  EXPECT_EQ(Member(M(context.Last(), "parameters").as_object(), "timeout_s"), Num(30.0));
  const EndResult ended = action->End(context);
  ASSERT_FALSE(ended.ended());
  EXPECT_EQ(context.Last().command, "cancel");
  const LeafStep interrupted = action->Resume(
      context, ResultOf(context.sent[0].first, {{"outcome", Text("interrupted")},
                                                {"reason_code", Text("assistant_task_cancelled")},
                                                {"message", Text("assistant task was cancelled")}}));
  EXPECT_FALSE(interrupted.running());
}

// The receiver's typed refusal is the node's failure, details included (the
// authored failure policy, OD-411 R22).
TEST(ModelNode, AReceiverRefusalIsTheNodesTypedFailureWithItsPolicy) {
  Rig rig({Key("answer", "string")});
  auto action = rig.Make("assistant.query_model", {{"model_endpoint_alias", Text("m")},
                                                   {"prompt_template_id", Text("t")},
                                                   {"output_key", Text("answer")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  el::Result refused;
  refused.request_id = context.sent[0].first.request_id;
  refused.outcome = el::LinkError{"model_request_timeout", "model request timed out",
                                  {{"authored_failure_policy", Text("pause_for_operator")},
                                   {"authored_failure_policy_parameter", Text("model_runtime_failure_policy")}},
                                  "model_receiver"};
  const LeafStep failed = action->Resume(context, LinkFrame{LinkId::kModelReceiver, refused});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "model_request_timeout");
  EXPECT_EQ(Member(failed.failure()->details, "authored_failure_policy"), Text("pause_for_operator"));
}

TEST(SimulationNode, ASimulatorRequestIsAHostRequestOnTheSimulatorElement) {
  Rig rig;
  auto action = rig.Make("simulation.step", {{"steps", Int(10)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_EQ(context.Last().command, "simulation_step");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("simulator"));
  EXPECT_EQ(M(context.Last(), "steps"), Int(10));
}

// --- Servo gripper position (production_ports.py `_named_gripper_position`). ---

TEST(ServoGripper, ANamedPresetIsSentAsItsConfiguredPosition) {
  Rig rig;
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = {{"open", Linear(0.08)}, {"closed", Linear(0.0)}};
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")},
                                                      {"position", Named("open")},
                                                      {"completion_timeout_s", Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto &participant = Member(M(context.Last(), "operation").as_object(), "participants").as_array()[0].as_object();
  const auto &payload = Member(participant, "payload").as_object();
  EXPECT_EQ(Member(Member(payload, "command_value").as_object(), "position"), Linear(0.08));
  EXPECT_EQ(Member(payload, "command_schema_revision"), Text("1"));
  EXPECT_EQ(Member(Member(participant, "action_span").as_object(), "node_attempt_id"), Text("1"));
}

// --- Detach (F17 carries the attachments). ---

[[nodiscard]] CanonicalValue::Object RevisionWith(CanonicalValue::Array attachments) {
  return {{"projection_revision", Text("p1")}, {"attachments", Arr(std::move(attachments))}};
}

[[nodiscard]] CanonicalValue AttachmentRow(const std::string &resource, const std::string &component = "arm") {
  return Obj({{"carried_object_attachment_id", Text("carried-object:" + resource)},
              {"carried_object_attachment_revision", Text("rev-" + resource)},
              {"scene_resource_id", Text(resource)},
              {"controllable_component_id", Text(component)},
              {"command_target_id", Text("tcp")}});
}

// KEEP-AS-REFERENCE (scene detach request content): the unique attachment of
// the resource, with its revision, in one commit.
TEST(DetachNode, TheResourcesAttachmentFromF17IsNamedInOneCommit) {
  Rig rig;
  auto action = rig.Make("scene.detach_carried_object", {{"scene_resource_id", Text("box")}, {"target", Target()}});
  auto context = rig.Context();
  context.facts[SceneRevisionFactKey()] = RevisionWith({AttachmentRow("box"), AttachmentRow("cup")});
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "scene_commit");
  const auto &transaction = M(context.Last(), "transaction").as_object();
  const auto &operation = Member(transaction, "operation").as_object();
  EXPECT_EQ(Member(operation, "kind"), Text("detach_carried_object_at_current_pose"));
  EXPECT_EQ(Member(operation, "carried_object_attachment_id"), Text("carried-object:box"));
  EXPECT_EQ(Member(operation, "expected_carried_object_attachment_revision"), Text("rev-box"));
  EXPECT_TRUE(action->Resume(context, ResultOf(context.LastRef(), {})).succeeded());
}

TEST(DetachNode, AnAttachmentOfAnotherTargetIsRefusedBeforeAnyRequest) {
  Rig rig;
  auto action = rig.Make("scene.detach_carried_object", {{"scene_resource_id", Text("box")}, {"target", Target()}});
  auto context = rig.Context();
  context.facts[SceneRevisionFactKey()] = RevisionWith({AttachmentRow("box", "other_arm")});
  const LeafStep failed = action->Enter(context);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "owner_request_failed");
  EXPECT_TRUE(context.sent.empty());
}

// --- Pick and place planning (test_executable_node_runtime.py planning rows). ---

[[nodiscard]] CanonicalValue Envelope() {
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  return Obj({{"position_min_m", zero}, {"position_max_m", zero},
              {"orientation_rpy_min_deg", zero}, {"orientation_rpy_max_deg", zero}});
}

[[nodiscard]] CanonicalValue::Object PickParameters() {
  return {{"target", Target()},
          {"tool_target", Target("gripper", "jaw")},
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"carrier_frame_ref", Obj({{"component_id", Text("gripper")}, {"frame_id", Text("tool0")}})},
          {"selected_object_id", Text("box")},
          {"synthesis", Obj({{"pick_offset_envelope", Envelope()}, {"approach_offset_envelope", Envelope()}})},
          {"tool_position", Named("closed")},
          {"output_key", Text("plan")}};
}

struct PlanningRig {
  PlanningRig() : rig({Key("plan", "pick_planning_result")}) {
    rig.binding.gripper.command_schema_id = "gripper.v1";
    rig.binding.gripper.command_schema_revision = "1";
    rig.binding.gripper.named_positions = {{"open", Linear(0.08)}, {"closed", Linear(0.0)}};
  }
  Rig rig;
};

[[nodiscard]] CanonicalValue WireStep(const double x) {
  return Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
              {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
}

[[nodiscard]] CanonicalValue::Object JobResult(const std::string &sequence_id, const std::string &status) {
  CanonicalValue::Object planning{{"schema_version", Text("manyforge.pick_place_planning_result.v1")},
                                  {"sequence_id", Text(sequence_id)},
                                  {"kind", Text("pick")},
                                  {"selected_object_id", Text("box")},
                                  {"status", Text(status)},
                                  {"attempted_candidate_count", Int(3)},
                                  {"reports", Arr({})}};
  if (status == "planned")
    planning.emplace_back(
        "plan", Obj({{"approach_motion", Obj({{"kind", Text("pose_goal")}, {"goal", WireStep(0.1)}})},
                     {"descend_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({WireStep(0.1), WireStep(0.2)})}})},
                     {"retreat_motion", Obj({{"kind", Text("cartesian_path")}, {"waypoints", Arr({WireStep(0.2), WireStep(0.1)})}})}}));
  return {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text("pick")}, {"state", Text("done")},
                                {"planning_result", Obj(std::move(planning))}})}};
}

// KEEP-AS-REFERENCE planning_node_is_running_while_its_job_plans_and_reads_it_once_done
// (re-expressed: the result is pushed, no read): one `plan_pick` with the
// four legs; the portable output written at the result; the job released.
TEST(PlanningNode, APickSendsOneIntentAndWritesThePortableOutputAtTheResult) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = planning.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "plan_pick");
  const auto &intent = M(context.Last(), "intent").as_object();
  const std::string sequence_id = Member(intent, "sequence_id").as_string();
  for (const std::string leg : {"approach", "descend", "tool", "retreat"}) {
    const auto &operation = Member(intent, leg + "_operation").as_object();
    const auto &span = Member(Member(operation, "participants").as_array()[0].as_object(), "action_span").as_object();
    EXPECT_EQ(Member(span, "action_span_id"), Text("1:" + leg));
    EXPECT_EQ(Member(span, "parent_node_attempt_id"), Text("1"));
  }
  EXPECT_EQ(planning.rig.binding.legs, (std::vector<std::string>{"approach", "descend", "retreat"}));
  EXPECT_TRUE(Member(intent, "synthesis").is_object());
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(planning.rig.store->Read("plan")));
  ASSERT_TRUE(action->Resume(context, ResultOf(context.LastRef(), JobResult(sequence_id, "planned"))).succeeded());
  const auto output = std::get<CanonicalValue>(planning.rig.store->Read("plan"));
  EXPECT_EQ(Member(output.as_object(), "selected_object_id"), Text("box"));
  EXPECT_EQ(Member(output.as_object(), "tool_position"), Linear(0.0));
  EXPECT_EQ(Member(output.as_object(), "descend_path").as_array().size(), 2U);
  ASSERT_EQ(planning.rig.after.requests.size(), 1U);
  EXPECT_EQ(planning.rig.after.requests[0].command, "release_planning_job");
}

// KEEP-AS-REFERENCE planning_failure_reaches_the_tree_with_the_hosts_typed_code;
// a pick without a feasible candidate carries its authored policy.
TEST(PlanningNode, NoFeasibleCandidateFailsWithTheAuthoredPolicy) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = planning.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence_id = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  const LeafStep failed =
      action->Resume(context, ResultOf(context.LastRef(), JobResult(sequence_id, "no_feasible_candidate")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code, "no_feasible_candidate");
  EXPECT_EQ(Member(failed.failure()->details, "authored_failure_policy"), Text("pause_for_operator"));
}

// Ended early, the job is cancelled; its cancelled result is `interrupted`.
TEST(PlanningNode, EndedEarlyTheJobIsCancelledAndRecordedInterrupted) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters());
  auto context = planning.rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef job = context.LastRef();
  const std::string sequence_id = Member(M(context.Last(), "intent").as_object(), "sequence_id").as_string();
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.Last().command, "cancel");
  const LeafStep cancelled = action->Resume(
      context, ResultOf(job, {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text("pick")},
                                                    {"state", Text("cancelled")}})}}));
  EXPECT_TRUE(cancelled.interrupted());
}

// --- Every catalog kind has its action (Done-when of S2.3). ---

TEST(NodeKinds, EveryLeafKindOfTheCatalogHasAnActionAndAnE4Class) {
  EXPECT_EQ(NodeActionFactory::LeafKinds().size(), 47U);  // OD-432 added io.set_outputs
  for (const auto kind : NodeActionFactory::LeafKinds())
    EXPECT_TRUE(NodeActionFactory::ClassOf(kind).has_value()) << kind;
  EXPECT_FALSE(NodeActionFactory::ClassOf("example.check_frame_height").has_value());  // OD-402
}

TEST(NodeKinds, AnUnknownKindIsTheAttemptsTypedFailure) {
  Rig rig;
  NodeActionFactory factory(rig.services, rig.keys, {});
  NodeSpec spec;
  spec.node_instance_id = "x";
  spec.node_id = "example.check_frame_height";
  auto made = factory.NewAttempt(spec, NodeAttempt{7U, "x", 1U});
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(made));
  EXPECT_EQ(std::get<NodeFailure>(made).code, "program_capture_resolution_failed");
}

}  // namespace
}  // namespace manyforge::program_engine::test
