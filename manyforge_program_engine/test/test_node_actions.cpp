// S2.3: node actions per catalog kind (model E3, §2.3; contract §3.1).
// Reference tests cover node semantics and request sending. Each test comment
// gives its reference classification.
// A fake link answers by hand; Program time is set by the test; no sleep.

#include <algorithm>

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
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
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// MoveParameters for motion.move_until_signal / motion.probe_search: their
/// schema has no automatic retry or preempted_result members
/// (node_parameters.fbs MotionMoveUntilSignalParameters, MotionProbeSearchParameters).
[[nodiscard]] CanonicalValue::Object SignalMoveParameters() {
  CanonicalValue::Object parameters;
  for (auto &member : MoveParameters())
    if (member.first != "automatic_retries" && member.first != "automatic_retry_delay_s" &&
        member.first != "preempted_result")
      parameters.push_back(std::move(member));
  return parameters;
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
  EXPECT_EQ(Member(submit.element, "kind"), Text("target"));
  const auto &operation = M(submit, "operation").as_object();
  const auto &payload = Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
  // R7: the authored timeouts travel with this Start.
  EXPECT_EQ(Member(Member(payload, "timeouts").as_object(), "planning_timeout_s"), Num(2.0));
  EXPECT_EQ(Member(Member(payload, "motion").as_object(), "kind"), Text("pose_goal"));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  const LeafStep done = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}}));
  EXPECT_TRUE(done.succeeded());
  EXPECT_EQ(OutcomeOf(*rig.store), "completed");
  // OD-450: the Kernel retires the completed operation itself.
  EXPECT_TRUE(rig.after.requests.empty());
  EXPECT_EQ(context.sent.size(), 1U);
}

TEST(MotionNode, RuntimeObjectBindingsComeFromTheAttemptSnapshot) {
  for (const bool same_key : {true, false}) {
    // The keys hold objects created at runtime, as a node's result writes
    // them (OD-650 (1)).
    Rig rig({OutcomeKey(), Key("selected", "scene_resource"), Key("offset", "scene_resource")});
    WriteNodeResult(*rig.store, "selected", Text("part-1"), "select");
    WriteNodeResult(*rig.store, "offset", Text("fixture"), "select");
    auto parameters = MoveParameters();
    // A relative goal is stated in the base frame (MotionPayloadOf refuses
    // any other goal frame with a relative mode: goal.frame_ref mismatch).
    for (auto &[member, value] : parameters)
      if (member == "goal")
        value = Obj({{"frame_ref", Obj({{"kind", Text("target_frame")},
                                        {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})},
                     {"position_m", Arr({Num(0.1), Num(0.0), Num(0.0)})},
                     {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
    parameters.emplace_back("target_mode", Text("relative"));
    const auto reference = [](const char* key) {
      return Obj({{"type", Text("runtime_object")}, {"runtime_object_id", Text(key)}});
    };
    parameters.emplace_back("target_reference", reference("selected"));
    parameters.emplace_back("offset_reference", reference(same_key ? "selected" : "offset"));
    auto &factory = rig.Register("motion.move_to_pose", parameters, "n1");
    const auto prepared = factory.ResolveMotionPreparation("n1");
    ASSERT_TRUE(prepared.has_value());
    ASSERT_EQ(prepared->payload.runtime_object_bindings.size(), same_key ? 1U : 2U);
    EXPECT_EQ(prepared->payload.runtime_object_bindings.back(),
              (intent::RuntimeObjectBinding{"selected", "part-1"}));
    WriteNodeResult(*rig.store, "selected", Text("part-2"), "select");

    auto action = rig.Again();
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const auto &operation = M(context.Last(), "operation").as_object();
    const auto &payload = Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
    const auto &bindings = Member(payload, "runtime_object_bindings").as_array();
    ASSERT_EQ(bindings.size(), same_key ? 1U : 2U);
    if (!same_key) {
      EXPECT_EQ(bindings.front(), Obj({{"runtime_object_id", Text("offset")}, {"scene_resource_id", Text("fixture")}}));
    }
    EXPECT_EQ(bindings.back(), Obj({{"runtime_object_id", Text("selected")}, {"scene_resource_id", Text("part-2")}}));
    EXPECT_EQ(prepared->payload.runtime_object_bindings.back().scene_resource_id, "part-1");
  }
}

TEST(MotionNode, MissingRuntimeObjectValuesFailBeforeSendingMotion) {
  Rig rig({OutcomeKey(), Key("selected", "scene_resource")});
  auto parameters = MoveParameters();
  parameters.emplace_back("target_mode", Text("relative"));
  parameters.emplace_back("target_reference",
                          Obj({{"type", Text("runtime_object")}, {"runtime_object_id", Text("selected")}}));
  auto action = rig.Make("motion.move_to_pose", parameters);
  auto context = rig.Context();
  const auto step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), codes::kNodeInputUnavailable);
  EXPECT_EQ(Member(PresentedDetails(*step.failure()), "path"), Text("target_reference.runtime_object_id"));
  EXPECT_TRUE(context.sent.empty());
}

TEST(MotionNode, PreparationResolvesWithoutAnAttemptAndIsClaimedAtRealStart) {
  Rig rig({OutcomeKey()});
  auto &factory = rig.Register("motion.move_to_pose", MoveParameters(), "n1");
  const auto initial_outcome = OutcomeOf(*rig.store);
  const auto resolved = factory.ResolveMotionPreparation("n1");
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(rig.attempts, 0U);
  EXPECT_EQ(OutcomeOf(*rig.store), initial_outcome);
  EXPECT_TRUE(rig.after.requests.empty());
  EXPECT_TRUE(resolved->payload.move_id.empty());

  const auto key = rig.keys.Next();
  const auto prepared = factory.MotionPreparationIntent(7U, *resolved, key);
  ASSERT_EQ(prepared.participants.size(), 1U);
  EXPECT_FALSE(prepared.participants.front().action_span.has_value());
  EXPECT_FALSE(prepared.participants.front().execution_scope.has_value());
  EXPECT_EQ(std::get<intent::MotionPayload>(prepared.participants.front().payload).move_id, key);

  auto action = rig.Again();
  auto context = rig.Context();
  unsigned claims = 0U;
  context.consume_preparation = [&](const TargetBinding &target, const intent::MotionPayload &start, bool allow_consume) {
    EXPECT_TRUE(allow_consume);
    ++claims;
    EXPECT_EQ(target.component_id, resolved->target.component_id);
    EXPECT_EQ(target.command_target_id, resolved->target.command_target_id);
    auto normalized = start;
    EXPECT_FALSE(normalized.move_id.empty());
    normalized.move_id.clear();
    EXPECT_EQ(normalized, resolved->payload);
    return 17U;
  };
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(claims, 1U);
  EXPECT_EQ(M(context.Last(), "preparation_id"), Num(17.0));
  EXPECT_TRUE(context.Last().facts_follow_result);
}

// KEEP-AS-REFERENCE the_node_outcome_key_receives_completed_or_failed_once;
// the_node_outcome_is_none_again_when_a_new_attempt_starts (E3).
TEST(MotionNode, TheNodeOutcomeIsWrittenOnceAtTheResultAndNoneAgainAtTheNextAttempt) {
  Rig rig({OutcomeKey()});
  auto first = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(first->Enter(context).running());
  EXPECT_EQ(OutcomeOf(*rig.store), "none");  // RUNNING: nothing written yet.
  const LeafStep failed = JudgeAct(*first,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")},
                                           {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                   {"details", Obj({})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "planning_failed");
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
  std::vector<bool> may_consume;
  context.consume_preparation = [&](const TargetBinding &, const intent::MotionPayload &, bool allow_consume) {
    may_consume.push_back(allow_consume);
    return allow_consume ? std::optional<std::uint64_t>(17U) : std::nullopt;
  };
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  EXPECT_EQ(M(context.Last(), "preparation_id"), Num(17.0));
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(first, "operation_assessment",
                                           {{"recovery_assessment",
                                             Obj({{"execution_state", Text("Failed")},
                                                  {"eligible_close", Flag(true)},
                                                  {"assessment_revision", Num(7.0)},
                                                  {"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                                             {"cause", Text("planning_no_effect")}})}})}}))
                  .running());
  // The failure is closed first (`close_operation`); the wait starts once
  // the close is accepted (v2_owner.py `_after_close`).
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, first, {{"outcome", Text("failed")}})).running());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "close_operation");
  // The retry was decided on this assessment, so its close names it.
  EXPECT_EQ(M(context.Last(), "expected_assessment_revision"), Num(7.0));
  const LeafStep backoff =
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(true)}})}}));
  ASSERT_TRUE(backoff.running());
  ASSERT_TRUE(backoff.wait()->deadline().has_value());
  EXPECT_EQ(*backoff.wait()->deadline(), kSecond);
  EXPECT_EQ(context.sent.size(), 2U);
  context.now = kSecond;
  // O5: the motion-attention check before the fresh submit.
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).running());
  ASSERT_EQ(context.sent.size(), 3U);
  EXPECT_EQ(context.Last().command, "check_program_node_motion_attention");
  const LeafStep resent = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {}));
  ASSERT_TRUE(resent.running());
  ASSERT_EQ(context.sent.size(), 4U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_EQ(may_consume, (std::vector<bool>{true, false}));
  EXPECT_EQ(link::json_view::FindMember(context.Last().members, "preparation_id"), nullptr);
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
  static_cast<void>(JudgeAct(*action,
      context, CompleteFactOf(context.LastRef(), "operation_assessment",
                      {{"recovery_assessment", Obj({{"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                                              {"cause", Text("planning_no_effect")}})}})}})));
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")}}));
  EXPECT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "operation_failed");
}

// KEEP-AS-REFERENCE (R8): preempted, superseded and refused_by_priority by
// `preempted_result`; never retried.
TEST(MotionNode, APreemptedMotionFailsOrSucceedsByPreemptedResultAndIsNeverRetried) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("preempted")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_preempted");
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
  EXPECT_TRUE(JudgeAct(*success, here, CompleteResultOf(here, here.LastRef(), {{"outcome", Text("superseded")}})).succeeded());
  EXPECT_EQ(OutcomeOf(*other.store), "superseded");
}

// CHANGED-BY D9/E4 a_stop_before_a_motion_start_was_sent_withdraws_it_and_interrupts:
// the element holds the Start before admission; the node is not started.
TEST(MotionNode, AStartHeldBeforeAdmissionIsNotStartedAndWritesNoOutcome) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held = JudgeAct(*action, context, RefusalOf(context.LastRef(), "program_node_stop_fence_active"));
  EXPECT_TRUE(held.not_started());
  EXPECT_EQ(OutcomeOf(*rig.store), "none");
}

// OD-411 R21 (kept): a motion refused `simulation_not_playing` is no failure.
TEST(MotionNode, ASimulatorNotPlayingIsNotAFailure) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held = JudgeAct(*action, context, RefusalOf(context.LastRef(), "simulation_not_playing"));
  EXPECT_TRUE(held.not_started());
  EXPECT_EQ(held.failure()->code(), "simulation_not_playing");
}

// S1.5: a request beyond its element's capacity is the node's result.
TEST(MotionNode, ACapacityRefusalIsTheNodesResult) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep refused = JudgeAct(*action, context, RefusalOf(context.LastRef(), "engine_link_capacity_exceeded",
                                                               {{"bound", Int(64)}, {"element", Text("target")}}));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "engine_link_capacity_exceeded");
}

// A2, D33: stopped by an earlier failure, not a failure of its own.
TEST(MotionNode, StoppedByAnEarlierFailureNamesTheCausingNode) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep stopped = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(),
                        {{"outcome", Text("stopped_by_earlier_failure")},
                         {"caused_by", Obj({{"node_instance_id", Text("out")}, {"node_attempt_id", Int(4)}})}}));
  ASSERT_TRUE(stopped.stopped_by_earlier_failure());
  EXPECT_EQ(stopped.failure()->code(), "stopped_by_earlier_failure");
  EXPECT_EQ(Member(Member(PresentedDetails(*stopped.failure()), "caused_by").as_object(), "node_instance_id"), Text("out"));
  // Spec 400 §7.4.5: its outcome key says so (D33), not `failed`.
  EXPECT_EQ(OutcomeOf(*rig.store), "stopped_by_earlier_failure");
}

// Gap 13 (D27): Move until signal writes the stop pose to `stop_pose_key`
// in the step of its result; the trip maps by `on_signal`.
TEST(MoveUntilSignal, TheStopPoseIsWrittenToItsKeyInTheStepOfTheResult) {
  Rig rig({OutcomeKey(), Key("contact", "stored_pose")});
  auto parameters = SignalMoveParameters();
  // OD-470 (x): the base frame as a v5 direct reference, so the written stop
  // pose names a frame 0.3.1's frame rules accept.
  for (auto &[name, value] : parameters)
    if (name == "base_frame")
      value = Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}});
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  parameters.emplace_back("on_signal", Text("success"));
  parameters.emplace_back("stop_pose_key", Text("contact"));
  auto action = rig.Make("motion.move_until_signal", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("contact")));
  // The host's stop pose (execution_host_surface_engine.cpp StopPose, PoseValue).
  const CanonicalValue host_pose =
      Obj({{"orientation", Obj({{"w", Num(1.0)}, {"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}})},
           {"position_m", Obj({{"x_m", Num(0.4)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}})}});
  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")},
                                            {"ended_by", Text("condition")},
                                            {"stop_pose", Obj({{"tcp_pose", host_pose}})}}));
  ASSERT_TRUE(done.succeeded());
  // A stored_pose, as Get frame pose writes it, in the motion's base frame.
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("contact")),
            Obj({{"frame_ref", Obj({{"kind", Text("target_frame")},
                                    {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})},
                 {"position_m", Arr({Num(0.4), Num(0.0), Num(0.2)})},
                 {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}}));
  EXPECT_EQ(OutcomeOf(*rig.store), "signal_trip");
}

// Probe search: no trip maps by on_no_signal, default failure (interrupt_outcome.py).
TEST(ProbeSearch, AnEndWithoutTheSignalFailsByDefault) {
  Rig rig({OutcomeKey()});
  auto parameters = SignalMoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  auto action = rig.Make("motion.probe_search", parameters);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep done = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}, {"ended_by", Text("end_reached")}}));
  ASSERT_TRUE(done.failed());
  EXPECT_EQ(done.failure()->code(), "motion_no_signal_trip_mapped_failure");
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
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
}

// KEEP-AS-REFERENCE exact_immediate_receipt_is_admitted_failure: the typed code is the node's.
TEST(SetTcpNode, AnAdmittedFailureKeepsItsTypedCode) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", {{"target", Target()},
                                            {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "tcp_frame_unknown"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "tcp_frame_unknown");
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
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"outcome", Text("succeeded")}})}}))
                  .succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

/// Whether a JSON object has the member.
[[nodiscard]] bool Has(const CanonicalValue::Object &object, const std::string &name) {
  return std::any_of(object.begin(), object.end(), [&](const auto &member) { return member.first == name; });
}

// A write node's retries (0 unless it asks) and its reaction override ride on the request.
TEST(SetOutputNode, TheRequestCarriesTheNodesRetriesAndReactions) {
  {
    Rig rig;
    auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const auto &request = M(context.Last(), "request").as_object();
    EXPECT_EQ(Member(request, "automatic_retries"), Num(0.0));
    EXPECT_FALSE(Has(request, "reactions"));
  }
  Rig rig;
  auto action = rig.Make("io.set_output",
                         {{"signal", Signal()},
                          {"value", Flag(true)},
                          {"automatic_retries", Num(3.0)},
                          {"anomaly_reactions", Obj({{"output_overwritten", Text("fail_node")},
                                                     {"wrong_io_seq_number", Text("alarm")}})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto &request = M(context.Last(), "request").as_object();
  EXPECT_EQ(Member(request, "automatic_retries"), Num(3.0));
  const auto &reactions = Member(request, "reactions").as_object();
  EXPECT_EQ(Member(reactions, "output_overwritten"), Text("fail_node"));
  EXPECT_EQ(Member(reactions, "wrong_io_seq_number"), Text("alarm"));
  // An anomaly the node leaves out is not named.
  EXPECT_FALSE(Has(reactions, "output_externally_set"));
}

TEST(SetOutputsNode, TheRequestCarriesTheNodesRetriesAndReactions) {
  Rig rig;
  auto action = rig.Make("io.set_outputs",
                         {{"outputs", Arr({Obj({{"signal", Signal()}, {"value", Flag(true)}})})},
                          {"automatic_retries", Num(2.0)},
                          {"anomaly_reactions", Obj({{"output_externally_set", Text("fail_node")}})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "set_io_outputs");
  const auto &request = M(context.Last(), "request").as_object();
  EXPECT_EQ(Member(request, "automatic_retries"), Num(2.0));
  EXPECT_EQ(Member(Member(request, "reactions").as_object(), "output_externally_set"), Text("fail_node"));
}

// KEEP-AS-REFERENCE failed_or_unknown_result_fails_with_the_host_code_never_resent.
TEST(SetOutputNode, AFailedOrUnknownWriteFailsWithTheHostCodeNeverResent) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action,
      context,
      CompleteResultOf(context, context.LastRef(),
               {{"result", Obj({{"outcome", Text("unknown")},
                                {"error", Obj({{"code", Text("io_device_write_unknown")}, {"details", Obj({})}, {"producer", Text("kernel")}})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_device_write_unknown");
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE admission_refusal_fails_with_its_code.
TEST(SetOutputNode, ARefusalFailsWithItsCode) {
  Rig rig;
  auto action = rig.Make("io.set_output", {{"signal", Signal()}, {"value", Flag(false)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), "cell_latched"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "cell_latched");
}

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

/// The host's frame transform observation for the query `request` sent: it
/// echoes the query and carries the transformed pose `value`.
[[nodiscard]] CanonicalValue::Object TransformObserved(const SentRequest &request, CanonicalValue value) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", std::move(value));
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
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed(context.Last(), Flag(true), "fresh"))).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

// KEEP-AS-REFERENCE: only a fresh value is read; no fabricated values.
TEST(GetInputNode, AStaleValueFailsUnavailableAndWritesNothing) {
  Rig rig({Key("seen", "bool")});
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed(context.Last(), Flag(true), "stale")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_input_unavailable");
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(rig.store->Read("seen")));
}

// KEEP-AS-REFERENCE fresh_check_input_compares_once.
TEST(CheckInputNode, ComparesOnceAndAMismatchFailsNotMatched) {
  Rig rig;
  auto action = rig.Make("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Observed(context.Last(), Flag(false), "fresh")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_input_not_matched");
}

// O4: on the Mock lane the node's input script rides with its request.
TEST(GetInputNode, OnTheMockLaneTheInputScriptIsAMemberOfTheOneRequest) {
  Rig rig({Key("seen", "bool")});
  rig.services.mock_lane = true;
  const CanonicalValue script = Arr({Obj({{"signal", Signal()}, {"start_value", Flag(true)}})});  // `change` omittable, not nullable
  auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}, {"mock_simulation", script}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto &mock = M(context.Last(), "mock_simulation").as_object();
  EXPECT_EQ(Member(mock, "node_start_index"), Text("1"));
  // The row on the wire (shared.fbs MockSignalRow: `change` nullable, so an
  // authored row without a change travels with `change: null`).
  const CanonicalValue wire =
      Arr({Obj({{"change", CanonicalValue()}, {"signal", Signal()}, {"start_value", Flag(true)}})});
  EXPECT_EQ(content_identity::canonical_json(Member(mock, "signals")), content_identity::canonical_json(wire));
}

/// The host's registration of an I/O watch (its acceptance names it; the
/// release sends it back).
[[nodiscard]] CanonicalValue Registration() {
  return Obj({{"catalog_generation", Text("1")},
              {"registration_id", Text("1")},
              {"scope", Obj({{"program_run_id", Int(7)},
                             {"node", Obj({{"node_instance_id", Text("n1")}, {"node_attempt_id", Int(1)}})}})}});
}

// CHANGED-BY D8 an_edge_wait_is_refused_at_run_preparation: the authored
// `edge` is `level` (OD-499 (62) B2: the catalog and the schema accept only
// `level`, node_parameters.fbs:57; the product never accepted `edge`); the
// wait is registered with `trigger: level` and its pushed match ends it.
TEST(WaitForInputNode, AnAuthoredLevelWaitIsRegisteredAndItsPushedMatchEndsTheNode) {
  Rig rig;
  auto action = rig.Make("io.wait_for_input",
                         {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "register_io_watch");
  EXPECT_EQ(Member(M(context.Last(), "request").as_object(), "trigger"), Text("level"));
  const RequestRef watch = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, watch, {{"registration", Registration()}})).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(watch, "watch_matched", NoSampleMatch())).succeeded());
  // The release is bookkeeping after the result (contract §3.2).
  ASSERT_EQ(rig.after.requests.size(), 1U);
  EXPECT_EQ(rig.after.requests[0].command, "release_io_watch");
  EXPECT_EQ(Member(rig.after.requests[0].members, "registration"), Registration());
}

// OD-673: a wait whose watch the host found met when it armed it
// (`matched_when_armed` on its accepted) and that completes on that match
// says so to History; one met later does not, and neither does one a Halt
// held (it registered again).
TEST(WaitForInputNode, AWatchMetWhenArmedIsTheAttemptsHistoryFactUnlessAHaltHeldIt) {
  for (const bool armed : {true, false}) {
    SCOPED_TRACE(armed);
    Rig rig;
    auto action = rig.Make("io.wait_for_input", {{"signal", Signal()}, {"expected_value", Flag(true)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef watch = context.LastRef();
    ASSERT_TRUE(JudgeAct(*action, context,
                         CompleteAcceptedOf(context, watch,
                                            {{"registration", Registration()}, {"matched_when_armed", Flag(armed)}}))
                    .running());
    EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(watch, "watch_matched", NoSampleMatch())).succeeded());
    EXPECT_EQ(action->HistoryFacts().matched_when_armed, armed);
  }
  Rig rig;
  auto action = rig.Make("io.wait_for_input", {{"signal", Signal()}, {"expected_value", Flag(true)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(action->ResumeAfterHalt(context).running());  // registered again
  const RequestRef again = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteAcceptedOf(context, again,
                                          {{"registration", Registration()}, {"matched_when_armed", Flag(true)}}))
                  .running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(again, "watch_matched", NoSampleMatch())).succeeded());
  EXPECT_FALSE(action->HistoryFacts().matched_when_armed);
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
  const LeafStep later = JudgeAct(*action, context, DeadlineReached{2 * kSecond});
  ASSERT_TRUE(later.running());
  EXPECT_EQ(*later.wait()->deadline(), 3 * kSecond);
  context.now = 3 * kSecond;
  ASSERT_TRUE(JudgeAct(*action, context, DeadlineReached{3 * kSecond}).running());
  EXPECT_EQ(context.Last().command, "release_io_watch");
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.sent[0].first, {{"released_by", Text("release_io_watch")}, {"outcome", Text("interrupted")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_wait_timeout");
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

// OD-673: whether a write acted is the commit's fact, not its inputs': two
// nodes alternating on one key each change it although each writes what it
// wrote before; a write of the value already held changes nothing.
TEST(SetValueNode, AWriteActedExactlyWhenItChangedTheStoredValue) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  const auto write = [&rig](const std::string &node, const std::int64_t value) {
    auto action = rig.Make("logic.set_value", {{"key", Text("count")}, {"value", Int(value)}}, node);
    auto context = rig.Context(node);
    EXPECT_TRUE(action->Enter(context).succeeded());
    EXPECT_TRUE(context.sent.empty());
    return action->HistoryFacts().changed_values;
  };
  EXPECT_TRUE(write("a", 1));   // 0 -> 1
  EXPECT_TRUE(write("b", 0));   // 1 -> 0
  EXPECT_TRUE(write("a", 1));   // a's inputs as before; the value changed again
  EXPECT_FALSE(write("a", 1));  // already 1
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("count")), Int(1));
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
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

// Contract §3.1: a host-written key is watched at the host (`watch_value`).
TEST(WaitForValueNode, ARuleStateKeyIsWatchedAtTheRulesElement) {
  // The rule's state is known (a rule fact wrote it): a host-written key
  // without a value is the separate finding on `missing_key: wait`.
  Rig rig({Key("interrupt_state.door", "string", KeyAccess::kRead, Text("blocked"))});
  auto action = rig.Make("logic.wait_for_value",
                         {{"key", Text("interrupt_state.door")}, {"operator", Text("==")}, {"value", Text("clear")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running()) << (entered.failure().has_value() ? std::string(entered.failure()->code()) + " " + content_identity::canonical_json(CanonicalValue(PresentedDetails(*entered.failure()))) : std::string());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "watch_value");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("rules"));
  // CHANGED-BY OD-467 (n): the comparison is nested under `condition`, like
  // the I/O watch request and interrupt rules (l1_values.fbs WatchValueMembers;
  // was flat, contract §5.4 as released in 0.4.0).
  EXPECT_EQ(Member(context.Last().members, "key"), Text("interrupt_state.door"));
  EXPECT_EQ(Member(context.Last().members, "condition"), Obj({{"operator", Text("==")}, {"value", Text("clear")}}));
  EXPECT_EQ(Member(context.Last().members, "trigger"), Text("level"));
  EXPECT_TRUE(std::none_of(context.Last().members.begin(), context.Last().members.end(),
                           [](const auto &member) { return member.first == "operator" || member.first == "value"; }));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(context.LastRef(), "watch_matched", NoSampleMatch())).succeeded());
}

// OD-422 (2): a wait on the active TCP key is evaluated on each F7 the owner
// writes into the store (no request); two quick changes, the first meeting
// the condition and the second clearing it, still complete the wait.
// OD-470 (ae): the key's value is the F7 entry {target, frame}.
TEST(WaitForValueNode, AnActiveTcpWaitKeepsABriefMatchAcrossTwoQuickChanges) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  const auto entry = [](const std::string &tool) {
    return Obj({{"target", Target()}, {"frame", Obj({{"component_id", Text(tool)}, {"frame_id", Text("tcp")}})}});
  };
  // The F7 snapshot wrote the key before the wait (C8).
  Rig rig({Key(key, "tcp_entry", KeyAccess::kRead, entry("flange"))});
  auto action = rig.Make("logic.wait_for_value", {{"key", Text(key)}, {"operator", Text("==")}, {"value", entry("gripper")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running()) << (entered.failure().has_value() ? std::string(entered.failure()->code()) + " " + content_identity::canonical_json(CanonicalValue(PresentedDetails(*entered.failure()))) : std::string());
  EXPECT_TRUE(context.sent.empty());
  bool declared = false;
  const OwnedTable gripper("TcpEntryReference", entry("gripper"));
  const OwnedTable flange("TcpEntryReference", entry("flange"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.store->WriteActiveTcp("arm", "tcp", gripper.as<link::TcpEntryReference>(), declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.store->WriteActiveTcp("arm", "tcp", flange.as<link::TcpEntryReference>(), declared)));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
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
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

// KEEP-AS-REFERENCE (Timers): a timer counts Program time; `pause` leaves held time out.
TEST(TimerNode, APausedTimerLeavesHeldTimeOut) {
  Rig rig;
  auto action = rig.Make("timer", {{"duration_s", Num(1.0)}, {"duration_while_held", Text("pause")}});
  auto context = rig.Context();
  ASSERT_EQ(*action->Enter(context).wait()->deadline(), kSecond);
  rig.held.held = kSecond / 2;
  context.now = kSecond;
  const LeafStep later = JudgeAct(*action, context, DeadlineReached{kSecond});
  ASSERT_TRUE(later.running());
  context.now = kSecond + kSecond / 2;
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).succeeded());
}

TEST(TimerNode, ACountingTimerCountsHeldTime) {
  Rig rig;
  auto action = rig.Make("timer", {{"duration_s", Num(1.0)}, {"duration_while_held", Text("count")}});
  auto context = rig.Context();
  static_cast<void>(action->Enter(context));
  rig.held.held = kSecond / 2;
  context.now = kSecond;
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{kSecond}).succeeded());
}

// logic.py: comparisons by key type; a refused comparison fails.
TEST(CheckValueNode, ComparesTheSnapshotValueAndRefusesAnOrderingOnStrings) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(5)), Key("name", "string", KeyAccess::kReadWrite, Text("a"))});
  auto action = rig.Make("logic.check_value", {{"key", Text("count")}, {"operator", Text(">")}, {"value", Int(4)}});
  auto context = rig.Context();
  EXPECT_TRUE(action->Enter(context).succeeded());
  auto refused = rig.Make("logic.check_value", {{"key", Text("name")}, {"operator", Text("<")}, {"value", Text("b")}},
                          "n2");
  auto other = rig.Context("n2");
  const LeafStep failed = refused->Enter(other);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "program_node_failed");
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
                          {"frame_ref", Obj({{"kind", Text("target_frame")},
                                             {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})},
                          {"min_position_m", Arr({Num(0.0), Num(-1.0), Num(-1.0)})},
                          {"max_position_m", Arr({Num(1.0), Num(1.0), Num(1.0)})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(Member(M(context.Last(), "query").as_object(), "kind"), Text("frame_transform"));
  const LeafStep inside = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(),
                        TransformObserved(context.Last(),
                                          Obj({{"position_m", Obj({{"x_m", Num(0.5)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                                               {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}}))));
  EXPECT_TRUE(inside.succeeded());
}

// --- Gripper (test_pneumatic_gripper_route.py, test_gripper_wait.py). ---

// Gap 11 (D22, O3): the pneumatic command is one request; no Stop can land
// between valves.
TEST(PneumaticGripper, TheCommandIsOneRequestToTheGripperElement) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  rig.binding.gripper.default_dwell_s = 0.5;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("closed")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "gripper_command");
  EXPECT_EQ(M(context.Last(), "position"), Text("close"));
  EXPECT_EQ(M(context.Last(), "remaining_dwell_s"), Num(0.5));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
}

// O17: after a Stop the dwell resumes with its remaining Program time.
TEST(PneumaticGripper, AfterAStopTheNextAttemptSendsTheRemainingDwell) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position",
                         {{"target", Target("gripper", "jaw")}, {"position", Named("open")}, {"command_duration_s", Num(2.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  context.now = kSecond / 2;  // 0.5 s of the dwell ran, then a Stop cancelled it
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("interrupted")},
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
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  auto action = rig.Make("gripper.command_position",
                         {{"target", Target("gripper", "jaw")}, {"position", Named("open")}, {"command_duration_s", Num(2.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  context.now = kSecond / 2;  // accepted 0.5 s ago, but no valve was written
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("interrupted")},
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
  rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
  rig.binding.gripper.max_position = 0.08;
  auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("target"));
}

// OD-450 (1): a servo command succeeds on its result; the Kernel retires
// the completed operation itself, so nothing is sent after it, with or
// without the operation's revision in the result.
TEST(ServoGripper, TheNodeSucceedsOnTheCommandsResultWithNothingSentAfter) {
  for (const bool with_revision : {true, false}) {
    Rig rig;
    rig.binding.gripper.command_schema_id = "gripper.v1";
    rig.binding.gripper.command_schema_revision = "1";
    rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
    rig.binding.gripper.max_position = 0.08;
    auto action = rig.Make("gripper.command_position", {{"target", Target("gripper", "jaw")}, {"position", Named("open")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    CanonicalValue::Object result{{"outcome", Text("succeeded")}};
    if (with_revision)
      result.emplace_back("operation", Obj({{"operation_id", IntegerValue(4)}, {"operation_revision", IntegerValue(7)}}));
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), std::move(result))).succeeded());
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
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
          {"source_epoch", Text("1")},
          {"source_id", Text("jaw_source")},
          {"source_revision", Text("1")},
          {"state", Text(state)}};
}

[[nodiscard]] CanonicalValue::Object JawSubject() {
  return {{"component_id", Text("gripper")}, {"command_target_id", Text("jaw")}};
}

[[nodiscard]] HeldEvent GripperStatus(const std::string &state, const int command_id = 1) {
  return CompleteFactFrameOf(LinkId::kExecutionHost, "gripper_status", JawSubject(), GripperStatusValue(state, command_id));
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
  const LeafStep first = JudgeAct(*action, context, GripperStatus("completed"));
  EXPECT_TRUE(first.succeeded());
}

// OD-422 (1): a status already met answers at once.
TEST(GripperWaitNode, AStatusAlreadyMetAnswersAtOnce) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("idle")}, {"timeout_s", Num(5.0)}});
  auto context = rig.Context();
  context.Keep(GripperStatusFactKey("gripper", "jaw"), "gripper_status", JawSubject(),
               CompletedFactValue(LinkId::kExecutionHost, "gripper_status", GripperStatusValue("idle")));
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
  ASSERT_TRUE(JudgeAct(*action, context, GripperStatus("executing", 1)).running());
  const LeafStep stale = JudgeAct(*action, context, GripperStatus("completed", 2));
  ASSERT_TRUE(stale.failed());
  EXPECT_EQ(stale.failure()->code(), "gripper_wait_stale");
}

// KEEP-AS-REFERENCE timeout: `gripper_wait_timeout` on the Program clock.
TEST(GripperWaitNode, TheTimeoutFailsTheWait) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status",
                         {{"target", Target("gripper", "jaw")}, {"expected_state", Text("reached")}, {"timeout_s", Num(1.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, GripperStatus("executing")).running());
  context.now = kSecond;
  const LeafStep failed = JudgeAct(*action, context, DeadlineReached{kSecond});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "gripper_wait_timeout");
}

// --- Scene (O14; test_attach_active_tcp.py). ---

/// F8's value with `admission_generation` (an idle cell, as the host pushes it).
[[nodiscard]] CanonicalValue::Object CellValue(const std::int64_t admission_generation) {
  return {{"admission_generation", Int(admission_generation)},
          {"authoring_allowed", Flag(true)},
          {"cell_latch", Obj({{"causes", Arr({})}, {"latched", Flag(false)}})},
          {"component_states", Arr({})},
          {"execution_blocks", Arr({})},
          {"rule_holds", Arr({})},
          {"runtime_faults", Obj({})}};
}

/// F17's value (L2 `scene_revision`) with its projection revision.
[[nodiscard]] CanonicalValue::Object RevisionWith(CanonicalValue::Array attachments) {
  return {{"attachments", Arr(std::move(attachments))},
          {"projection_revision",
           Obj({{"graph_revision", Text("graph-1")},
                {"retained_bundle_id", Text("bundle-1")},
                {"scene_revision", Obj({{"content_hash", Text("p1")}, {"revision_id", Int(1)}, {"scene_id", Text("cell")}})}})},
          {"scene_revision_id", Int(1)}};
}

void KeepSceneRevision(FakeContext &context, CanonicalValue::Object value) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               CompletedFactValue(LinkId::kManager, "scene_revision", std::move(value)), LinkId::kManager);
}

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
  KeepSceneRevision(context, RevisionWith({}));
  context.Keep(CellFactKey(), "cell", {}, CompletedFactValue(LinkId::kExecutionHost, "cell", CellValue(9)));
  context.Keep(ActiveTcpFactKey("arm"), "system_value",
               {{"kind", Text("active_tcp")}, {"target", Obj({{"component_id", Text("arm")}})}},
               {{"entry", Obj({{"target", Target()}, {"frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("flange")}})}})},
                {"registration_generation", Int(1)},
                {"sequence", Int(1)}});
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_commit");
  const auto &transaction = M(context.Last(), "transaction").as_object();
  const auto &operation = Member(transaction, "operation").as_object();
  EXPECT_EQ(Member(operation, "frame_role_id"), Text("flange"));
  EXPECT_EQ(Member(transaction, "expected_admission_generation"), Int(9));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).succeeded());
}

// --- Stop, groups, recovery (test_program_stop_never_waits.py, test_operator_nodes.py). ---

/// F3's value: the scope at `hold_revision` with these faulted nodes.
[[nodiscard]] CanonicalValue::Object RunScopeValue(const std::int64_t run, const double hold_revision,
                                                   CanonicalValue::Array faulted) {
  return {{"last_stop_event_id", CanonicalValue()},
          {"program_run_hold", CanonicalValue()},
          {"scope", Obj({{"schema_version", Text("manyforge.program_execution_scope.v4")},
                         {"claim_generation", Int(1)},
                         {"program_run_id", Int(run)},
                         {"hold_revision", Num(hold_revision)},
                         {"ready_node_indices", Arr({})},
                         {"held_node_indices", Arr({})},
                         {"stopping_node_indices", Arr({})},
                         {"faulted_node_indices", Arr(std::move(faulted))},
                         {"selection_release_block_reason", CanonicalValue()},
                         {"group_release_block_reasons", Arr({})},
                         {"stopped_by", CanonicalValue()},
                         {"rule_id", CanonicalValue()},
                         {"program_held_nodes", Arr({})},
                         {"frozen", Text("none")},
                         {"frozen_by", CanonicalValue()},
                         {"all_groups_held", Flag(false)}})},
          {"stop_progress_sequence", Int(0)}};
}

// KEEP-AS-REFERENCE a_program_stop_does_not_wait_for_a_sent_atomic_request;
// a Stop is never withdrawn (E4: C).
TEST(StopGroupsNode, TheSelectionStopIsSentAtOnceAndNeverWithdrawn) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("all")})}});
  auto context = rig.Context();
  context.Keep(RunScopeFactKey(7U), "run_scope", {{"program_run_id", Int(7)}},
               CompletedFactValue(LinkId::kExecutionHost, "run_scope", RunScopeValue(7, 2, {})));
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_EQ(context.Last().command, "stop_program_selection");
  EXPECT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.sent.size(), 1U);
  // The selection's acceptance is its `accepted` frame (l1_values.fbs
  // L1Accepted run_stop_program_selection: RunStopProgramSelectionAccepted); its
  // result (StopResult) carries no `accepted` (R5).
  EXPECT_TRUE(JudgeAct(*action, context,
                       CompleteAcceptedOf(context, context.LastRef(),
                                          {{"hold_revision", Int(2)},
                                           {"selected_node_indices", Arr({Int(1)})}}))
                  .running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef())).succeeded());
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
  const LeafStep failed = JudgeAct(*action,
      context, Command{7U, NodeAddress{"n1", 1U}, "answer_operator_question", {{"option_id", Text("stop")}}});
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "operator_choice_failed");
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
  const LeafStep interrupted = JudgeAct(*action,
      context, CompleteResultOf(context, context.sent[0].first,
                                {{"outcome", Text("interrupted")},
                                 {"reason_code", Text("assistant_task_cancelled")}}));
  ASSERT_TRUE(interrupted.interrupted());
  EXPECT_EQ(interrupted.failure()->code(), "assistant_task_cancelled");
  EXPECT_EQ(interrupted.failure()->reason(), std::nullopt);
  EXPECT_EQ(interrupted.failure()->external_text(), nullptr);
}

// The receiver's typed refusal is the node's failure, as it came (OD-411
// R22): its code, no reason (the code allows none), the code's arm without
// members, its producer and its outside text.
TEST(ModelNode, AReceiverRefusalIsTheNodesTypedFailureAsItCame) {
  Rig rig({Key("answer", "string")});
  auto action = rig.Make("assistant.query_model", {{"model_endpoint_alias", Text("m")},
                                                   {"prompt_template_id", Text("t")},
                                                   {"output_key", Text("answer")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(
      *action, context,
      RefusalFrame(LinkId::kModelReceiver, context.sent[0].first.request_id, "model_request_timeout", {},
                   std::nullopt, "model_receiver", "model request timed out"));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "model_request_timeout");
  EXPECT_EQ(failed.failure()->reason(), std::nullopt);
  EXPECT_TRUE(PresentedDetails(*failed.failure()).empty());
  EXPECT_EQ(failed.failure()->producer(), "model_receiver");
  ASSERT_NE(failed.failure()->external_text(), nullptr);
  EXPECT_EQ(failed.failure()->external_text()->text()->string_view(), "model request timed out");
  EXPECT_FALSE(failed.failure()->external_text()->cut());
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
  rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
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
  KeepSceneRevision(context, RevisionWith({AttachmentRow("box"), AttachmentRow("cup")}));
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "scene_commit");
  const auto &transaction = M(context.Last(), "transaction").as_object();
  const auto &operation = Member(transaction, "operation").as_object();
  EXPECT_EQ(Member(operation, "kind"), Text("detach_carried_object_at_current_pose"));
  EXPECT_EQ(Member(operation, "carried_object_attachment_id"), Text("carried-object:box"));
  EXPECT_EQ(Member(operation, "expected_carried_object_attachment_revision"), Text("rev-box"));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {})).succeeded());
}

TEST(DetachNode, AnAttachmentOfAnotherTargetIsRefusedBeforeAnyRequest) {
  Rig rig;
  auto action = rig.Make("scene.detach_carried_object", {{"scene_resource_id", Text("box")}, {"target", Target()}});
  auto context = rig.Context();
  KeepSceneRevision(context, RevisionWith({AttachmentRow("box", "other_arm")}));
  const LeafStep failed = action->Enter(context);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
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
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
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
    rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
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
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), JobResult(sequence_id, "planned"))).succeeded());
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
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), JobResult(sequence_id, "no_feasible_candidate")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "no_feasible_candidate");
  EXPECT_EQ(Member(PresentedDetails(*failed.failure()), "authored_failure_policy"), Text("pause_for_operator"));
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
  const LeafStep cancelled = JudgeAct(*action,
      context, CompleteResultOf(context, job, {{"planning_job", Obj({{"job_id", Text(sequence_id)}, {"kind", Text("pick")},
                                                    {"state", Text("cancelled")}})}}));
  EXPECT_TRUE(cancelled.interrupted());
}

// --- Every catalog kind has its action (Done-when of S2.3). ---

TEST(NodeKinds, EveryLeafKindOfTheCatalogHasAnActionAndAnE4Class) {
  // OD-567 added data.exchange; content 5.2.0 the three perception nodes (OD-459);
  // OD-608 scene.check_object.
  EXPECT_EQ(NodeActionFactory::LeafKinds().size(), 52U);
  for (const auto kind : NodeActionFactory::LeafKinds())
    EXPECT_TRUE(NodeActionFactory::ClassOf(kind).has_value()) << kind;
  EXPECT_FALSE(NodeActionFactory::ClassOf("example.check_frame_height").has_value());  // OD-402
}

TEST(NodeKinds, AnUnknownKindIsTheAttemptsTypedFailure) {
  Rig rig;
  NodeSpec spec;
  spec.node_instance_id = "x";
  spec.node_id = "example.check_frame_height";
  spec.kind = NodeKind::kLeaf;
  NodeActionFactory factory(rig.services, rig.keys, {}, spec);
  auto made = factory.NewAttempt(spec, NodeAttempt{7U, "x", 1U});
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(made));
  EXPECT_EQ(std::get<NodeFailure>(made).code(), "program_capture_resolution_failed");
}

// ---------------------------------------------------------------------------
// OD-470 (au): every row that arrives while the tree is not scheduled (a
// failure pause: Judge without Act) is judged; a transient one is never
// missed. Two rows of one subject arrive before the leaf acts.
// ---------------------------------------------------------------------------

[[nodiscard]] CanonicalValue::Object GripperWaitParameters() {
  return {{"target", Target("gripper", "jaw")},
          {"expected_state", Text("reached")},
          {"timeout_s", Num(5.0)},
          {"timeout_while_held", Text("pause")}};
}

TEST(EveryRowJudged_OD470au, ABriefGripperMatchDuringAPauseIsKeptThoughALaterRowNoLongerMatches) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  // Paused: both rows are judged, neither is acted on yet.
  // `reached` is the status state `completed`.
  EXPECT_TRUE(Judge(*action, context, GripperStatus("completed")));
  EXPECT_TRUE(Judge(*action, context, GripperStatus("executing")));
  // At the resume: the brief match decides (D8), not the latest row.
  EXPECT_TRUE(action->Act(context).succeeded());
}

TEST(EveryRowJudged_OD470au, TheFirstGripperRowDuringAPauseFixesTheScopeSoAReplacedCommandIsStale) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(Judge(*action, context, GripperStatus("executing", 1)));
  EXPECT_TRUE(Judge(*action, context, GripperStatus("completed", 2)));
  const LeafStep stale = action->Act(context);
  ASSERT_TRUE(stale.failed());
  EXPECT_EQ(stale.failure()->code(), "gripper_wait_stale");
}

TEST(EveryRowJudged_OD470au, ATransientDecidableAssessmentDuringAPauseDecidesTheRetry) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());  // three automatic retries
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  // The failed result before any F4: the node waits for a decidable
  // assessment (scheduled: judged and acted at once).
  CanonicalValue::Object failed{
      {"outcome", Text("failed")},
      {"operation", Obj({{"operation_id", Int(1)}, {"operation_revision", Int(2)}})},
      {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})}};
  ASSERT_TRUE(Judge(*action, context, CompleteResultOf(context, submit, std::move(failed))));
  ASSERT_TRUE(action->Act(context).running());
  const std::size_t sent = context.sent.size();
  const auto assessment = [](const std::string &status, const bool eligible_close) {
    return CanonicalValue::Object{
        {"recovery_assessment",
         Obj({{"recovery_class", Text("failed_validation")},
              {"status", Text(status)},
              {"execution_state", Text("Failed")},
              {"eligible_close", Flag(eligible_close)},
              {"retry_eligibility",
               Obj({{"eligible", Flag(true)}, {"cause", Text("planning_no_effect")}, {"effect", Text("known_no_effect")}})}})}};
  };
  // Paused: a decidable row, then one that is not (the Kernel republished).
  EXPECT_TRUE(Judge(*action, context, CompleteFactOf(submit, "operation_assessment",
                                            assessment("retry_ready", true))));
  EXPECT_TRUE(Judge(*action, context, CompleteFactOf(submit, "operation_assessment",
                                            assessment("waiting", false))));
  // At the resume the decidable row decides: the close before the retry.
  ASSERT_TRUE(action->Act(context).running());
  ASSERT_EQ(context.sent.size(), sent + 1U);
  EXPECT_EQ(context.Last().command, "close_operation");
}

// 0.4.1 (DropHaltReports): a status judged during a failure pause and not
// acted on does not survive a later Halt; the wait is evaluated again on the
// current value at the resume.
TEST(EveryRowJudged_OD470au, AGripperMatchJudgedInAFailurePauseIsDroppedByALaterHalt) {
  Rig rig;
  auto action = rig.Make("gripper.wait_for_status", GripperWaitParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(Judge(*action, context, GripperStatus("completed")));  // failure pause: judged, not acted on
  // The Halt's Execute: no current status, so the wait keeps waiting.
  const LeafStep resumed = action->ResumeAfterHalt(context);
  ASSERT_TRUE(resumed.running());
  EXPECT_TRUE(action->Act(context).running());  // the dropped match decides nothing
  // A replaced command after the Halt is no stale scope: the dropped row fixed none.
  EXPECT_TRUE(Judge(*action, context, GripperStatus("completed", 2)));
  EXPECT_TRUE(action->Act(context).succeeded());
}

[[nodiscard]] CanonicalValue Stop(const std::string &phase) {
  return Obj({{"phase", Text(phase)},
              {"attempt", Int(1)},
              {"stop_event_id", Int(1)},
              {"mode", Text("interrupt")},
              {"attribution_class", Text("rule")},
              {"plan_digest", CanonicalValue()},
              {"containing_stage_id", CanonicalValue()},
              {"containing_stage_index", CanonicalValue()},
              {"escalated", Flag(false)}});
}

[[nodiscard]] CanonicalValue Participants(const std::string &phase) {
  return Arr({Obj({{"participant_id", Obj({{"operation_id", Int(1)}, {"ordinal", Int(1)}})}, {"stop", Stop(phase)}})});
}

// A close permission alone cannot turn waiting into a decided verdict.
static CanonicalValue::Object StopAssessment(const bool pending, const bool close = true) {
  return {{"resident", Flag(true)},
          {"operation", Obj({{"operation_id", Int(1)}, {"state", Text("stopped")}})},
          {"recovery_assessment", Obj({{"execution_state", Text("Stopped")},
                                       {"recovery_class", Text("ordinary_program_stop")},
                                       {"status", Text(pending ? "waiting" : "action_required")},
                                       {"reason_code", Text(pending ? "stronger_authority_active" : "")},
                                       {"eligible_close", Flag(close)}})}};
}

TEST(EveryRowJudged_OD470au, AWaitingProgramStopClosesOnlyOnTheDecidedRow) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  const auto sent = context.sent.size();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment", StopAssessment(true))).running());
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteResultOf(context, submit, {{"outcome", Text("interrupted")},
                           {"operation", Obj({{"operation_id", Int(1)}, {"state", Text("stopped")}})}})).running());
  EXPECT_EQ(context.sent.size(), sent);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment", StopAssessment(false))).running());
  ASSERT_EQ(context.sent.size(), sent + 1U);
  EXPECT_EQ(context.Last().command, "close_operation");
}

TEST(EveryRowJudged_OD470au, InterruptWaitUsesStatusEvenForANonCleanupReason) {
  Rig rig({OutcomeKey()});
  auto parameters = SignalMoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  auto action = rig.Make("motion.move_until_signal", std::move(parameters));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment", StopAssessment(true, false))).running());
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteResultOf(context, submit, {{"outcome", Text("interrupted")},
                           {"ended_by", Text("condition")},
                           {"operation", Obj({{"state", Text("stopped")}})}})).running());
  EXPECT_TRUE(rig.after.requests.empty());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment", StopAssessment(false, false))).succeeded());
}

TEST(EveryRowJudged_OD470au, EndingAnInterruptMotionDoesNotCloseAWaitingRow) {
  Rig rig({OutcomeKey()});
  auto parameters = SignalMoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  auto action = rig.Make("motion.move_until_signal", std::move(parameters));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteFactOf(submit, "operation_assessment", StopAssessment(true))).running());
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("interrupted")}})).interrupted());
  EXPECT_TRUE(rig.after.requests.empty());
}

// Both decided slots in one pause (decision 103): the participant Stops end
// at one row, the assessment settles at the next; a later row that would
// make the wait start again is not what decides.
TEST(EveryRowJudged_OD470au, ParticipantStopsThenASettledAssessmentInOnePauseBothDecide) {
  Rig rig({OutcomeKey()});
  CanonicalValue::Object parameters = SignalMoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  auto action = rig.Make("motion.move_until_signal", std::move(parameters));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  const auto row = [&](const std::string &state, std::optional<std::string> phase) {
    CanonicalValue::Object operation{{"state", Text(state)}};
    if (phase.has_value())
      operation.emplace_back("participants", Participants(*phase));
    return CompleteFactOf(submit, "operation_assessment", {{"operation", Obj(std::move(operation))}});
  };
  // Paused: the result (its participants still stopping), then three rows.
  EXPECT_TRUE(Judge(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("interrupted")},
                                 {"ended_by", Text("condition")},
                                 {"operation", Obj({{"state", Text("stopping")}, {"participants", Participants("stopping")}})}})));
  EXPECT_TRUE(Judge(*action, context, row("stopping", "stopped")));  // Stops ended; not settled yet
  EXPECT_TRUE(Judge(*action, context, row("stopped", std::nullopt)));  // settled
  EXPECT_TRUE(Judge(*action, context, row("stopping", "stopping")));  // later: would wait again
  EXPECT_TRUE(action->Act(context).succeeded());
}

TEST(EveryRowJudged_OD470au, RunScopeRowsBetweenTheSelectionsResultAndItsActAreJudged) {
  Rig rig;
  auto action = rig.Make("motion.stop_groups", {{"groups", Arr({Text("left")})}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef selection = context.LastRef();
  const auto scope = [&](const double revision, CanonicalValue::Array faulted) {
    const auto run = static_cast<std::int64_t>(context.attempt().program_run_id);
    return CompleteFactFrameOf(LinkId::kExecutionHost, "run_scope", {{"program_run_id", Int(run)}},
                       RunScopeValue(run, revision, std::move(faulted)));
  };
  // Paused: the result, then a row that decides (the selection stopped),
  // then one that would fail it (a transient success is not missed).
  // The acceptance is the `accepted` frame (R5: StopResult has no `accepted`).
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteAcceptedOf(context, selection,
                                          {{"hold_revision", Int(3)},
                                           {"selected_node_indices", Arr({Int(1)})}}))
                  .running());
  EXPECT_TRUE(Judge(*action, context, CompleteResultOf(context, selection)));
  static_cast<void>(Judge(*action, context, scope(2.0, {})));  // older revision: decides nothing
  static_cast<void>(Judge(*action, context, scope(3.0, {})));
  static_cast<void>(Judge(*action, context, scope(4.0, {Int(1)})));
  EXPECT_TRUE(action->Act(context).succeeded());
}

// F4 rows judged before the result in one pause: the result reads the latest
// of them (as acting on each in order would).
TEST(EveryRowJudged_OD470au, RowsJudgedBeforeTheResultAreWhatTheResultReads) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  const auto assessment = [&](const std::string &status, const bool eligible_close) {
    return CompleteFactOf(submit, "operation_assessment",
                  {{"recovery_assessment",
                    Obj({{"recovery_class", Text("failed_validation")},
                         {"status", Text(status)},
                         {"execution_state", Text("Failed")},
                         {"eligible_close", Flag(eligible_close)},
                         {"retry_eligibility", Obj({{"eligible", Flag(true)},
                                                    {"cause", Text("planning_no_effect")},
                                                    {"effect", Text("known_no_effect")}})}})}});
  };
  EXPECT_TRUE(Judge(*action, context, assessment("waiting", false)));
  EXPECT_TRUE(Judge(*action, context, assessment("retry_ready", true)));  // the latest before the result
  EXPECT_TRUE(Judge(*action, context, CompleteResultOf(context, submit, {{"outcome", Text("failed")},
                                 {"operation", Obj({{"operation_id", Int(1)}, {"operation_revision", Int(2)}})},
                                 {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                         {"details", Obj({})}})}})));
  // The result read a decidable assessment: its close before the retry.
  const std::size_t sent = context.sent.size();
  ASSERT_TRUE(action->Act(context).running());
  ASSERT_EQ(context.sent.size(), sent + 1U);
  EXPECT_EQ(context.Last().command, "close_operation");
}

// E1, C11: an assessment the Kernel read while its own claim was in flight
// (retry-ready copied from the participant, no close permission, retry
// refused `operation_in_flight`) decides nothing, nor does the waiting one
// the Kernel publishes for it (`operation_close_unavailable`): the failed
// node keeps waiting, with nothing sent, until the republished assessment
// decides; then its close before the retry (never a failure after 1 of 4).
TEST(EveryRowJudged_OD470au, AnAssessmentReadUnderAKernelClaimKeepsTheFailedNodeWaiting) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());  // three automatic retries
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  const auto assessment = [&](const std::string &status, const std::string &reason, const bool eligible_close,
                              const bool in_flight) {
    const CanonicalValue eligibility =
        in_flight ? Obj({{"eligible", Flag(false)},
                         {"cause", Text("not_eligible")},
                         {"effect", Text("effect_uncertain")},
                         {"reason", Text("operation_in_flight")}})
                  : Obj({{"eligible", Flag(true)},
                         {"cause", Text("planning_no_effect")},
                         {"effect", Text("known_no_effect")}});
    // Resident: the Kernel still holds the failed operation.
    return CompleteFactOf(submit, "operation_assessment",
                          {{"resident", Flag(true)},
                           {"recovery_assessment",
                            Obj({{"recovery_class", Text("failed_validation")},
                                 {"status", Text(status)},
                                 {"reason_code", Text(reason)},
                                 {"execution_state", Text("Failed")},
                                 {"eligible_close", Flag(eligible_close)},
                                 {"retry_eligibility", eligibility}})}});
  };
  ASSERT_TRUE(JudgeAct(*action, context,
                       assessment("retry_ready", "failed_validation_retryable", false, true))
                  .running());
  const std::size_t sent = context.sent.size();
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteResultOf(context, submit,
                                        {{"outcome", Text("failed")},
                                         {"operation", Obj({{"operation_id", Int(1)}, {"operation_revision", Int(2)}})},
                                         {"terminal_error", Obj({{"code", Text("planning_failed")},
                                                                 {"details", Obj({})}})}}))
                  .running());
  EXPECT_EQ(context.sent.size(), sent);
  ASSERT_TRUE(JudgeAct(*action, context,
                       assessment("waiting", "operation_close_unavailable", false, false))
                  .running());
  EXPECT_EQ(context.sent.size(), sent);
  // The Kernel's republication once its claim cleared decides.
  ASSERT_TRUE(JudgeAct(*action, context, assessment("retry_ready", "failed_validation_retryable", true, false))
                  .running());
  ASSERT_EQ(context.sent.size(), sent + 1U);
  EXPECT_EQ(context.Last().command, "close_operation");
}

TEST(EveryRowJudged_OD470au, TheFirstOperatorAnswerDuringAPauseDecides) {
  Rig rig({Key("choice", "string")});
  const CanonicalValue options = Arr({Obj({{"option_id", Text("go")}, {"label", Text("Go")}, {"result", Text("success")}}),
                                      Obj({{"option_id", Text("stop")}, {"label", Text("Stop")}, {"result", Text("failure")}})});
  auto action = rig.Make("operator.request_choice",
                         {{"message", Text("Continue?")}, {"options", options}, {"output_key", Text("choice")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(action->Judge(
      context, Command{7U, NodeAddress{"n1", 1U}, "answer_operator_question", {{"option_id", Text("go")}}}));
  EXPECT_TRUE(action->Judge(
      context, Command{8U, NodeAddress{"n1", 1U}, "answer_operator_question", {{"option_id", Text("stop")}}}));
  EXPECT_TRUE(rig.questions.closed.empty());  // judged: no effect yet
  EXPECT_TRUE(action->Act(context).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("choice")), Text("go"));
  EXPECT_EQ(rig.questions.closed, (std::vector<std::string>{"n1"}));
}

// ---------------------------------------------------------------------------
// E-wave2 owed (HANDBACK-050-e-wave2.md "Tests owed"): motion outcomes on the
// typed SubmitResult (OD-498 (a) G3-1), the Mock script of a read and of the
// first interrupt Start (O4, OD-498 (a) G3-2), and the typed interrupt rule
// judgment (JudgeInterruptOperation, OD-498 (a) G3-4).
// ---------------------------------------------------------------------------

// G3-1: held before admission is not started: the stop fence code, no
// outcome written, nothing sent after it.
TEST(MotionOutcomes, HeldBeforeAdmissionIsNotStartedWithTheStopFenceCode) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held =
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("held_before_admission")}}));
  ASSERT_TRUE(held.not_started());
  EXPECT_EQ(held.failure()->code(), "program_node_stop_fence_active");
  EXPECT_EQ(OutcomeOf(*rig.store), "none");
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
}

/// A SubmitResult of `outcome` whose operation names its winner.
[[nodiscard]] CanonicalValue::Object PreemptedBy(const std::string &outcome) {
  return {{"outcome", Text(outcome)},
          {"operation", Obj({{"operation_id", Int(1)},
                             {"preemption", Obj({{"kind", Text("preempted")},
                                                 {"by", Obj({{"operation_id", Int(9)},
                                                             {"node_instance_id", Text("winner")},
                                                             {"node_attempt_id", Int(2)}})}})}})}};
}

// G3-1: refused by priority names the winner as unsigned `winner_*` members;
// the outcome key records it; never retried.
TEST(MotionOutcomes, RefusedByPriorityNamesTheWinnerAndIsNeverRetried) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed =
      JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), PreemptedBy("refused_by_priority")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "refused_by_priority");
  const auto details = PresentedDetails(*failed.failure());
  EXPECT_EQ(Member(details, "winner_operation_id"), Int(9));
  EXPECT_EQ(Member(details, "winner_node_instance_id"), Text("winner"));
  EXPECT_EQ(Member(details, "winner_node_attempt_id"), Int(2));
  EXPECT_EQ(OutcomeOf(*rig.store), "refused_by_priority");
  EXPECT_EQ(context.sent.size(), 1U);
}

// G3-1: a preempted motion names the winner (`by`).
TEST(MotionOutcomes, APreemptedMotionNamesTheWinner) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), PreemptedBy("preempted")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "motion_preempted");
  const auto details = PresentedDetails(*failed.failure());
  ASSERT_TRUE(Member(details, "by").is_object()) << content_identity::canonical_json(CanonicalValue(details));
  const auto &by = Member(details, "by").as_object();
  EXPECT_EQ(Member(by, "operation_id"), Int(9));
  EXPECT_EQ(Member(by, "node_instance_id"), Text("winner"));
  EXPECT_EQ(Member(by, "node_attempt_id"), Int(2));
  EXPECT_EQ(OutcomeOf(*rig.store), "preempted");
}

/// Two Mock rows out of signal order, the second with a change.
[[nodiscard]] CanonicalValue MockRows() {
  return Arr({Obj({{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di2")}})},
                   {"start_value", Flag(false)},
                   {"change", Obj({{"after_ms", Int(50)}, {"value", Flag(true)}})}}),
              Obj({{"signal", Signal()}, {"start_value", Flag(true)}})});
}
/// MockRows() as the request carries them: sorted by signal, `change` null
/// when not authored (node_actions.cpp MockScript).
[[nodiscard]] std::string MockRowsOnTheWire() {
  return content_identity::canonical_json(
      Arr({Obj({{"change", CanonicalValue()}, {"signal", Signal()}, {"start_value", Flag(true)}}),
           Obj({{"change", Obj({{"after_ms", Int(50)}, {"value", Flag(true)}})},
                {"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di2")}})},
                {"start_value", Flag(false)}})}));
}

// O4: a check_input's script rides with its one read on the Mock lane,
// sorted by signal; off the Mock lane the read carries none.
TEST(MockScripts, ACheckInputCarriesItsSortedScriptOnlyOnTheMockLane) {
  for (const bool mock : {true, false}) {
    Rig rig;
    rig.services.mock_lane = mock;
    auto action = rig.Make("io.check_input",
                           {{"signal", Signal()}, {"expected_value", Flag(true)}, {"mock_simulation", MockRows()}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const bool carried = std::any_of(context.Last().members.begin(), context.Last().members.end(),
                                     [](const auto &member) { return member.first == "mock_simulation"; });
    if (!mock) {
      EXPECT_FALSE(carried);
      continue;
    }
    ASSERT_TRUE(carried);
    const auto &script = M(context.Last(), "mock_simulation").as_object();
    EXPECT_EQ(Member(script, "node_start_index"), Text("1"));
    EXPECT_EQ(content_identity::canonical_json(Member(script, "signals")), MockRowsOnTheWire());
  }
}

// O4 (OD-498 (a) G3-2): an interrupt motion's script rides with its first
// Start on the Mock lane.
TEST(MockScripts, AnInterruptMotionsScriptRidesWithItsStart) {
  Rig rig({OutcomeKey()});
  rig.services.mock_lane = true;
  auto parameters = SignalMoveParameters();
  parameters.emplace_back("stop_mode", Text("soft_on_path"));
  parameters.emplace_back("mock_simulation", MockRows());
  auto action = rig.Make("motion.move_until_signal", std::move(parameters));
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  const auto &script = M(context.Last(), "mock_simulation").as_object();
  EXPECT_EQ(Member(script, "node_start_index"), Text("1"));
  EXPECT_EQ(content_identity::canonical_json(Member(script, "signals")), MockRowsOnTheWire());
}

// --- JudgeInterruptOperation (interrupt_outcome.py map_interrupt_result) on
// the typed operation rows (shared.fbs IoRuleOutcome) carried by F4. ---

/// A rule row scoped to operation 1.
[[nodiscard]] CanonicalValue::Object InterruptRow(const std::optional<std::string> &cause,
                                                  const std::optional<std::string> &stop_result, const bool trip,
                                                  CanonicalValue::Array source_losses = {}) {
  return {{"registration", Obj({{"policy_id", Text("door_rule")},
                                {"scope", Obj({{"kind", Text("operation")}, {"operation_id", Num(1.0)}})}})},
          {"evidence", Obj({{"state", Text("retired")},
                            {"trip", trip ? Obj({{"triggering_acquisition", CanonicalValue()}}) : CanonicalValue()},
                            {"source_losses", Arr(std::move(source_losses))},
                            {"evaluation_error", CanonicalValue()}})},
          {"stop_event_id", stop_result.has_value() ? Num(1.0) : CanonicalValue()},
          {"stop_result", stop_result.has_value() ? Text(*stop_result) : CanonicalValue()},
          {"terminal_cause", cause.has_value() ? Text(*cause) : CanonicalValue()},
          {"error", CanonicalValue()}};
}

/// The participant's Stop (ParticipantStopObservationValue), contained at
/// the entry stage by the rule's interrupt plan.
[[nodiscard]] CanonicalValue InterruptStop() {
  return Obj({{"phase", Text("stopped")},
              {"attempt", Num(1.0)},
              {"stop_event_id", Num(1.0)},
              {"mode", Text("interrupt")},
              {"attribution_class", Text("rule")},
              {"plan_digest", CanonicalValue()},
              {"containing_stage_id", Text("controlled_stop")},
              {"containing_stage_index", Num(0.0)},
              {"escalated", Flag(false)}});
}

/// F4 of operation 1 with its arm participant in `state`, carrying `rows`
/// and, when given, its Stop.
[[nodiscard]] CanonicalValue::Object InterruptF4(CanonicalValue::Array rows, const std::optional<CanonicalValue> &stop,
                                                 const std::string &state, const std::size_t participants = 1U) {
  CanonicalValue::Object participant{
      {"capability_id", Text("execution.trajectory.execute")},
      {"capability_provider_binding_id", CanonicalValue()},
      {"capability_provider_binding_revision", CanonicalValue()},
      {"command_target_id", Text("tcp")},
      {"controllable_component_id", Text("arm")},
      {"control_binding_id", Text("arm_binding")},
      {"control_binding_revision", Text("1")},
      {"control_domain_id", Text("arm_domain")},
      {"control_domain_revision", Text("1")},
      {"command_id", Obj({{"generation", Int(1)}, {"operation_id", Int(1)}, {"ordinal", Int(1)}})},
      {"participant_id", Obj({{"operation_id", Num(1.0)}, {"ordinal", Num(1.0)}})},
      {"payload_kind", Text("motion")},
      {"resources", Arr({Text("arm")})},
      {"state", Text(state)},
      {"terminal_error", CanonicalValue()},
      {"io_rule_outcomes", Arr(std::move(rows))}};
  if (stop.has_value())
    participant.emplace_back("stop", *stop);
  return {{"operation_id", Int(1)},
          {"resident", Flag(true)},
          {"operation", Obj({{"operation_id", Num(1.0)},
                             {"operation_revision", Num(2.0)},
                             {"participants", Arr(CanonicalValue::Array(participants, Obj(std::move(participant))))},
                             {"program_binding_id", Text("binding-1")},
                             {"state", Text(state)}})},
          {"recovery_assessment", Obj({{"execution_state", Text("Stopped")},
                                       {"status", Text("retry_ready")},
                                       {"eligible_close", Flag(true)}})}};
}

/// A move_until_signal entered; its F4 `f4`, then its completed result
/// `ended_by` (the operation completed: the Kernel retires it, OD-450).
struct InterruptCase {
  explicit InterruptCase(CanonicalValue::Object f4, const std::string &ended_by = "condition") : rig({OutcomeKey()}) {
    rig.binding.stop_chain = std::vector<std::string>{"controlled_stop", "controller_goal_cancel", "software_hard_stop"};
    auto parameters = SignalMoveParameters();
    parameters.emplace_back("stop_mode", Text("soft_on_path"));
    action = rig.Make("motion.move_until_signal", std::move(parameters));
    context = std::make_unique<FakeContext>(rig.Context());
    if (!action->Enter(*context).running()) {
      ADD_FAILURE() << "the interrupt motion did not start";
      return;
    }
    const RequestRef submit = context->LastRef();
    if (!JudgeAct(*action, *context, CompleteFactOf(submit, "operation_assessment", std::move(f4))).running())
      ADD_FAILURE() << "the F4 before the result ended the node";
    step = JudgeAct(*action, *context,
                    CompleteResultOf(*context, submit, {{"outcome", Text("succeeded")}, {"ended_by", Text(ended_by)}}));
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
  LeafStep step{LeafStep::Succeeded()};
};

[[nodiscard]] std::string FailureCode(const LeafStep &step) {
  return step.failed() && step.failure().has_value() ? std::string(step.failure()->code()) : std::string("(not failed)");
}

// signal_trip with trip evidence, contained `stopped` by the rule's
// interrupt Stop at the entry stage: the mapped trip (on_signal default).
TEST(JudgeInterruptOperation, ASignalTripContainedStoppedIsTheMappedTrip) {
  InterruptCase trip(InterruptF4({Obj(InterruptRow("signal_trip", "stopped", true))}, InterruptStop(), "stopped"));
  EXPECT_TRUE(trip.step.succeeded()) << FailureCode(trip.step);
  EXPECT_EQ(OutcomeOf(*trip.rig.store), "signal_trip");
}

// A lost guard source fails the node interrupt_source_unavailable.
TEST(JudgeInterruptOperation, ASourceLossIsInterruptSourceUnavailable) {
  const CanonicalValue loss = Obj({{"source_id", Text("door")}, {"source_epoch", Text("1")}});
  InterruptCase lost(
      InterruptF4({Obj(InterruptRow("failed", "stopped", false, {loss}))}, InterruptStop(), "stopped"));
  EXPECT_EQ(FailureCode(lost.step), "interrupt_source_unavailable");
}

// no_signal_trip: the mapped no-trip (move_until_signal's on_no_signal
// default is success).
TEST(JudgeInterruptOperation, NoSignalTripIsTheMappedNoTrip) {
  InterruptCase none(InterruptF4({Obj(InterruptRow("no_signal_trip", std::nullopt, false))}, std::nullopt, "completed"),
                     "end_reached");
  EXPECT_TRUE(none.step.succeeded()) << FailureCode(none.step);
  EXPECT_EQ(OutcomeOf(*none.rig.store), "no_signal_trip");
}

// A Stop result still `pending` is not an ended one: malformed.
TEST(JudgeInterruptOperation, APendingStopResultIsInvalid) {
  InterruptCase pending(InterruptF4({Obj(InterruptRow("signal_trip", "pending", true))}, InterruptStop(), "stopped"));
  EXPECT_EQ(FailureCode(pending.step), "motion_interrupt_result_invalid");
}

// Not exactly one rule row for the operation: missing. A participant
// carries at most one row (shared.fbs io_rule_outcomes capacity "1", OD-511;
// a second is a link breach), so two come from two participants.
TEST(JudgeInterruptOperation, TwoRuleRowsAreMissingTheSingleResult) {
  InterruptCase two(InterruptF4({Obj(InterruptRow("signal_trip", "stopped", true))}, InterruptStop(), "stopped", 2U));
  EXPECT_EQ(FailureCode(two.step), "motion_interrupt_result_missing");
}

// Ended before completion with a row that has neither a terminal cause nor
// a Stop result: no rule result, the motion was stopped (interrupted).
TEST(JudgeInterruptOperation, EndedBeforeCompletionWithoutACauseIsInterrupted) {
  InterruptCase ended(InterruptF4({Obj(InterruptRow(std::nullopt, std::nullopt, false))}, std::nullopt, "stopped"));
  EXPECT_TRUE(ended.step.interrupted()) << FailureCode(ended.step);
}

// A row with an escalated Stop result and no terminal cause: missing.
TEST(JudgeInterruptOperation, AnEscalatedRowWithoutACauseIsMissing) {
  InterruptCase uncaused(
      InterruptF4({Obj(InterruptRow(std::nullopt, "stopped_escalated", false))}, InterruptStop(), "completed"));
  EXPECT_EQ(FailureCode(uncaused.step), "motion_interrupt_result_missing");
}

// --- Phase 5 (S5.1-S5.3): a gap's nodes at a commit, values decided ahead
// or confirmed at a blend, and a motion's triggers. ---

/// A motion with one trigger from its start (D30).
[[nodiscard]] CanonicalValue::Object TriggeredMove() {
  auto parameters = MoveParameters();
  parameters.emplace_back(
      "triggers", Arr({Obj({{"signal", Signal()},
                            {"value", Flag(true)},
                            {"point", Obj({{"from", Text("start")}, {"distance_m", Num(0.1)}})},
                            {"point_if_not_blended_in", Obj({{"from", Text("start")}, {"distance_m", Num(0.0)}})}})}));
  return parameters;
}

/// A failed motion result whose trigger 0 fired and which travelled 0.2 m.
[[nodiscard]] CanonicalValue::Object FailedAfterTheTrigger() {
  return {{"outcome", Text("failed")},
          {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})},
          {"triggers", Arr({Obj({{"index", Int(0)}, {"fired", Flag(true)}, {"fired_at_ns", Int(100)},
                                 {"point_used", Text("point")}, {"lag_s", Num(0.0)},
                                 {"fired_at_start_by_lag", Flag(false)}, {"outcome", Text("succeeded")},
                                 {"error", CanonicalValue()}})})},
          {"travelled", Obj({{"distance_m", Num(0.2)}, {"time_s", Num(0.5)}})}};
}

[[nodiscard]] const CanonicalValue::Object &FirstTrigger(const SentRequest &submit) {
  const auto &triggers = M(submit, "triggers").as_array();
  if (triggers.size() != 1U)
    throw std::logic_error("the submit carries not one trigger");
  return triggers.front().as_object();
}

// Gap 21 (D30, contract §3.3): the triggers ride with the Start, values
// fixed then, nothing fired and nothing travelled in a new execution.
TEST(MotionTriggers, TheTriggersRideWithTheStartWithTheirValuesFixed) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", TriggeredMove());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto &trigger = FirstTrigger(context.Last());
  EXPECT_EQ(Member(trigger, "fired"), Flag(false));
  EXPECT_EQ(Member(Member(trigger, "travelled").as_object(), "distance_m"), Num(0.0));
  const auto &authored = Member(trigger, "trigger").as_object();
  EXPECT_EQ(Member(authored, "value"), Flag(true));
  EXPECT_EQ(Member(Member(authored, "point").as_object(), "distance_m"), Num(0.1));
  EXPECT_EQ(Member(Member(authored, "point_if_not_blended_in").as_object(), "distance_m"), Num(0.0));
}

// Gap 21, the Retry row (OD-622): a failure held for intervention is still
// the same execution, so the operator's Retry sends the trigger as fired
// and the travelled distance; a failure the parent receives ends the
// execution, so the node entered again (a loop, a Retry decorator) starts
// with nothing fired.
TEST(MotionTriggers, AnOperatorRetryKeepsTheProgressAndANewExecutionResetsIt) {
  for (const bool held : {true, false}) {
    Rig rig({OutcomeKey()});
    if (held)
      rig.holding_failures.insert("n1");
    auto first = rig.Make("motion.move_to_pose", TriggeredMove());
    auto context = rig.Context();
    ASSERT_TRUE(first->Enter(context).running());
    ASSERT_TRUE(JudgeAct(*first, context, CompleteResultOf(context, context.LastRef(), FailedAfterTheTrigger())).failed());
    auto again = rig.Again();
    auto next = rig.Context();
    ASSERT_TRUE(again->Enter(next).running());
    const auto &trigger = FirstTrigger(next.Last());
    EXPECT_EQ(Member(trigger, "fired"), Flag(held));
    EXPECT_EQ(Member(Member(trigger, "travelled").as_object(), "distance_m"), Num(held ? 0.2 : 0.0));
    EXPECT_EQ(Member(Member(trigger, "travelled").as_object(), "time_s"), Num(held ? 0.5 : 0.0));
  }
}

// The same for a motion stopped because its own trigger's write failed: that
// is this node's failure. One stopped for another node's failure is not held,
// its next entry is a new execution.
TEST(MotionTriggers, AMotionStoppedForItsOwnTriggerKeepsTheProgressForAnOperatorRetry) {
  struct Case {
    bool held;
    const char *cause;
    bool kept;
  };
  for (const Case &with : {Case{true, "n1", true}, Case{false, "n1", false}, Case{true, "other", false}}) {
    Rig rig({OutcomeKey()});
    if (with.held)
      rig.holding_failures.insert("n1");
    auto first = rig.Make("motion.move_to_pose", TriggeredMove());
    auto context = rig.Context();
    ASSERT_TRUE(first->Enter(context).running());
    CanonicalValue::Object stopped;
    for (auto &member : FailedAfterTheTrigger())
      if (member.first != "terminal_error")
        stopped.emplace_back(member.first, member.first == "outcome" ? Text("stopped_by_earlier_failure")
                                                                     : std::move(member.second));
    stopped.emplace_back("caused_by", Obj({{"node_instance_id", Text(with.cause)},
                                           {"node_attempt_id", Int(static_cast<std::int64_t>(rig.attempts))}}));
    ASSERT_TRUE(JudgeAct(*first, context, CompleteResultOf(context, context.LastRef(), stopped))
                    .stopped_by_earlier_failure());
    auto again = rig.Again();
    auto next = rig.Context();
    ASSERT_TRUE(again->Enter(next).running());
    const auto &trigger = FirstTrigger(next.Last());
    EXPECT_EQ(Member(trigger, "fired"), Flag(with.kept)) << with.cause << with.held;
    EXPECT_EQ(Member(Member(trigger, "travelled").as_object(), "distance_m"), Num(with.kept ? 0.2 : 0.0));
  }
}

// Gap 21: a node its parent ends (a Parallel that finished, a Program
// Stop) has ended its execution; a success too.
TEST(MotionTriggers, AnEndedOrSucceededNodeStartsItsNextExecutionWithNothingFired) {
  Rig rig({OutcomeKey()});
  auto first = rig.Make("motion.move_to_pose", TriggeredMove());
  auto context = rig.Context();
  ASSERT_TRUE(first->Enter(context).running());
  CanonicalValue::Object succeeded;
  for (auto &member : FailedAfterTheTrigger())
    if (member.first != "terminal_error")
      succeeded.emplace_back(member.first, member.first == "outcome" ? Text("succeeded") : std::move(member.second));
  ASSERT_TRUE(JudgeAct(*first, context, CompleteResultOf(context, context.LastRef(), succeeded)).succeeded());
  auto second = rig.Again();
  auto next = rig.Context();
  ASSERT_TRUE(second->Enter(next).running());
  EXPECT_EQ(Member(FirstTrigger(next.Last()), "fired"), Flag(false));
  static_cast<void>(second->End(next));
  auto third = rig.Again();
  auto last = rig.Context();
  ASSERT_TRUE(third->Enter(last).running());
  EXPECT_EQ(Member(FirstTrigger(last.Last()), "fired"), Flag(false));
}

// Spec 400 §7.4.5 (D33): the stopped motion's outcome key.
TEST(MotionNode, StoppedByAnEarlierFailureWritesItsOutcome) {
  Rig rig({OutcomeKey()});
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context,
                       CompleteResultOf(context, context.LastRef(),
                                        {{"outcome", Text("stopped_by_earlier_failure")},
                                         {"caused_by", Obj({{"node_instance_id", Text("out")},
                                                            {"node_attempt_id", Int(4)}})}}))
                  .stopped_by_earlier_failure());
  EXPECT_EQ(OutcomeOf(*rig.store), "stopped_by_earlier_failure");
}

// Gap 19, engine part (D35, model §2.5): an `in_flow` output of the gap is
// armed with its request, values fixed at the arm; at A's commit the tree
// passes it as sent without a second write; its answer is judged as the
// node's own.
TEST(GapEffect, AnInFlowOutputIsArmedWithItsWriteAndPassedAsSentAtTheCommit) {
  Rig rig;
  auto &factory = rig.Register("io.set_output", {{"signal", Signal()}, {"value", Flag(true)}}, "out");
  const NodeAttempt attempt{7U, "out", 5U};
  auto armed = factory.GapMemberOf(attempt, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &member = std::get<NodeActionFactory::GapMemberRequest>(armed);
  EXPECT_EQ(member.member.kind, GapMemberKind::kEffect);
  ASSERT_TRUE(member.effect.has_value());
  auto arm = rig.Context("out");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(arm.Send(*member.effect)));
  EXPECT_EQ(arm.Last().command, "set_io_output");
  EXPECT_EQ(Member(M(arm.Last(), "request").as_object(), "signal_id"), Text("plc/di1"));
  factory.CarryOf("out")->commit_pass = CommitPass{GapMemberKind::kEffect, RequestRef{LinkId::kExecutionHost, 40U}, {}};
  auto action = rig.Again("out");
  auto context = rig.Context("out");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  const auto succeeded_answer = CompleteResultFrame(LinkId::kExecutionHost, 40U, "io_set_io_output",
                                                    {{"result", Obj({{"outcome", Text("succeeded")}})}});
  EXPECT_FALSE(factory.GapAnswerOf(attempt, succeeded_answer.frame()).has_value());
  const auto failed_answer = CompleteResultFrame(
      LinkId::kExecutionHost, 40U, "io_set_io_output",
      {{"result", Obj({{"outcome", Text("failed")},
                       {"error", Obj({{"code", Text("io_device_write_failed")}, {"details", Obj({})}})}})}});
  const auto failed = factory.GapAnswerOf(attempt, failed_answer.frame());
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->code(), "io_device_write_failed");
  // Entered again later without a commit, it writes as a blocking node.
  auto later = rig.Again("out");
  auto stop = rig.Context("out");
  ASSERT_TRUE(later->Enter(stop).running());
  EXPECT_EQ(stop.Last().command, "set_io_output");
}

// Gap 20 (D24; model §2.4 "Decide ahead, exactly"): the value is taken once,
// when the look-ahead reaches the node; the node is recorded with it when
// the tree passes it, also if the input changed in between, and it reads
// nothing again.
TEST(DecideAhead, TheValueTakenAheadIsTheOneRecordedAndIsNotReadAgain) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(3))});
  auto &factory = rig.Register("logic.check_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)}}, "check");
  auto taker = rig.Context("check");
  taker.now = 10;
  ASSERT_TRUE(std::holds_alternative<std::monostate>(factory.TakeAhead(taker)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(4), OperatorOrigin())));
  // Taken once: reaching it again keeps the first value.
  taker.now = 20;
  ASSERT_TRUE(std::holds_alternative<std::monostate>(factory.TakeAhead(taker)));
  EXPECT_EQ(factory.CarryOf("check")->ahead->taken_at, 10);
  EXPECT_TRUE(taker.sent.empty());
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "check", 3U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).member.kind, GapMemberKind::kDecidedAhead);
  auto action = rig.Again("check");
  auto context = rig.Context("check");
  EXPECT_TRUE(action->Enter(context).succeeded());
  // Recorded: the next entry evaluates the value then (4 != 3).
  auto again = rig.Again("check");
  auto next = rig.Context("check");
  EXPECT_TRUE(again->Enter(next).failed());
}

// Gap 20 and Q6 (contract O4): an input decided ahead is read by the node's
// own request under its reserved attempt when the look-ahead reaches it; its
// node sends nothing when the tree passes it. OD-626: a decision taken
// ahead as false is passed at the commit with its result (the look-ahead's
// route already leads from it to B).
TEST(DecideAhead, AnInputIsReadAheadAndItsNodeSendsNothing) {
  Rig rig;
  auto &factory = rig.Register("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(true)}}, "ahead");
  auto reader = rig.Context("ahead");
  auto taken = factory.TakeAhead(reader);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(taken));
  const RequestRef read = std::get<RequestRef>(taken);
  ASSERT_EQ(reader.sent.size(), 1U);
  EXPECT_EQ(reader.Last().command, "query_target");
  // Before its answer the node cannot be passed at a commit.
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(factory.GapMemberOf(NodeAttempt{7U, "ahead", 2U}, std::nullopt)));
  {
    const auto answer = CompleteResultOf(reader, read, Observed(reader.Last(), Flag(false), "fresh"));
    factory.AheadAnswerOf(reader, read, answer.frame());
  }
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "ahead", 2U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).member.kind, GapMemberKind::kDecidedAhead);
  auto action = rig.Again("ahead");
  auto context = rig.Context("ahead");
  const LeafStep step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "io_input_not_matched");
  EXPECT_TRUE(context.sent.empty());
}

// Q6 (contract O4): on the Mock lane the read taken ahead carries the
// node's input script (its clock starts then); the tree passes the node
// with the read's answer, writing its key then (E3) and sending nothing.
TEST(DecideAhead, AReadTakenAheadCarriesTheInputScriptAndWritesItsKeyWhenPassed) {
  Rig rig({Key("seen", "bool")});
  rig.services.mock_lane = true;
  const CanonicalValue script = Arr({Obj({{"signal", Signal()}, {"start_value", Flag(true)}})});
  auto &factory = rig.Register("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}, {"mock_simulation", script}},
                               "read");
  auto reader = rig.Context("read");
  auto taken = factory.TakeAhead(reader);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(taken));
  const auto &mock = M(reader.Last(), "mock_simulation").as_object();
  EXPECT_EQ(Member(mock, "node_start_index"), Text("1"));
  EXPECT_EQ(Member(mock, "node_instance_id"), Text("read"));
  const RequestRef read = std::get<RequestRef>(taken);
  {
    const auto answer = CompleteResultOf(reader, read, Observed(reader.Last(), Flag(true), "fresh"));
    factory.AheadAnswerOf(reader, read, answer.frame());
  }
  // Not written before the tree passes the node (E3).
  const auto before = rig.store->Read("seen");
  EXPECT_FALSE(std::holds_alternative<CanonicalValue>(before) && std::get<CanonicalValue>(before) == Flag(true));
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "read", 1U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).member.kind, GapMemberKind::kDecidedAhead);
  auto action = rig.Again("read");
  auto context = rig.Context("read");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
  // An answer to a read no longer held (taken again after a Stop) is not kept.
  {
    const auto answer = CompleteResultOf(reader, read, Observed(reader.Last(), Flag(false), "fresh"));
    factory.AheadAnswerOf(reader, read, answer.frame());
  }
  EXPECT_FALSE(factory.CarryOf("read")->ahead.has_value());
}

// OD-627: a read taken ahead and refused is the node's result: held, passed
// at a commit, and recorded when the tree reaches the node; it is not read
// again (its Fallback or Retry decides).
TEST(DecideAhead, ARefusedReadTakenAheadIsHeldAsTheNodesResult) {
  Rig rig({Key("seen", "bool")});
  auto &factory = rig.Register("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(true)}}, "ahead");
  auto reader = rig.Context("ahead");
  auto taken = factory.TakeAhead(reader);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(taken));
  const RequestRef read = std::get<RequestRef>(taken);
  {
    const auto answer = RefusalOf(read, "cell_latched");
    factory.AheadAnswerOf(reader, read, answer.frame());
  }
  ASSERT_TRUE(factory.CarryOf("ahead")->ahead.has_value());
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "ahead", 2U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).member.kind, GapMemberKind::kDecidedAhead);
  auto action = rig.Again("ahead");
  auto context = rig.Context("ahead");
  const LeafStep step = action->Enter(context);
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "cell_latched");
  EXPECT_TRUE(context.sent.empty());

  // Refused at its send: held the same way.
  auto &other = rig.Register("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}}, "read");
  auto refused = rig.Context("read");
  refused.refusal = TypedError::Make("engine_link_capacity_exceeded");
  ASSERT_TRUE(std::holds_alternative<std::monostate>(other.TakeAhead(refused)));
  auto read_again = rig.Again("read");
  auto entered = rig.Context("read");
  const LeafStep held = read_again->Enter(entered);
  ASSERT_TRUE(held.failed());
  EXPECT_EQ(held.failure()->code(), "engine_link_capacity_exceeded");
  EXPECT_TRUE(entered.sent.empty());
}

// OD-626: a read taken ahead is judged on its answer: its values are known
// (the look-ahead routes by them; OD-631: the arm computes with them) but
// written only when the tree passes the node (E3); a read that fails on its
// answer holds that failure (OD-627).
TEST(DecideAhead, AReadTakenAheadIsJudgedOnItsAnswerAndWrittenWhenPassed) {
  Rig rig({Key("seen", "bool", KeyAccess::kReadWrite, Flag(true))});
  auto &factory = rig.Register("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}}, "read");
  auto reader = rig.Context("read");
  auto taken = factory.TakeAhead(reader);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(taken));
  const RequestRef read = std::get<RequestRef>(taken);
  {
    const auto answer = CompleteResultOf(reader, read, Observed(reader.Last(), Flag(false), "fresh"));
    factory.AheadAnswerOf(reader, read, answer.frame());
  }
  const auto &ahead = factory.CarryOf("read")->ahead;
  ASSERT_TRUE(ahead.has_value());
  EXPECT_FALSE(ahead->step.has_value());
  EXPECT_FALSE(ahead->answer.empty());
  EXPECT_EQ(ahead->writes, (ValueWrites{{"seen", Flag(false)}}));
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));  // not written yet
  const auto computed = factory.GapWriteOf(NodeAttempt{7U, "read", 1U}, nullptr);
  ASSERT_TRUE(std::holds_alternative<ValueWrites>(computed));
  EXPECT_EQ(std::get<ValueWrites>(computed), (ValueWrites{{"seen", Flag(false)}}));
  auto action = rig.Again("read");
  auto context = rig.Context("read");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(false));

  // A stale answer: the read fails, held as its result.
  auto &stale = rig.Register("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}}, "late");
  auto late_reader = rig.Context("late");
  const RequestRef late = std::get<RequestRef>(stale.TakeAhead(late_reader));
  const auto stale_answer = CompleteResultOf(late_reader, late, Observed(late_reader.Last(), Flag(true), "stale"));
  stale.AheadAnswerOf(late_reader, late, stale_answer.frame());
  const auto &held = stale.CarryOf("late")->ahead;
  ASSERT_TRUE(held.has_value() && held->step.has_value());
  EXPECT_EQ(held->step->failure()->code(), "io_input_unavailable");
  // L4: a read held as failed writes nothing (the arm computes on without
  // it), not a gap that cannot be armed.
  const auto failed = stale.GapWriteOf(NodeAttempt{7U, "late", 1U}, nullptr);
  ASSERT_TRUE(std::holds_alternative<ValueWrites>(failed));
  EXPECT_TRUE(std::get<ValueWrites>(failed).empty());
}

// L2 (OD-626): a decision that needs a read is not decided now and its
// Begin is not run (on the Mock lane the read taken ahead later is still
// the node's first start).
TEST(DecideAhead, ADecisionThatNeedsAReadIsNotEnteredToDecideNow) {
  Rig rig;
  rig.services.mock_lane = true;
  const CanonicalValue script = Arr({Obj({{"signal", Signal()}, {"start_value", Flag(true)}})});
  auto &factory = rig.Register("io.check_input",
                               {{"signal", Signal()}, {"expected_value", Flag(true)}, {"mock_simulation", script}}, "ahead");
  auto probe = rig.Context("ahead");
  EXPECT_EQ(factory.DecideNow(probe), std::nullopt);
  EXPECT_TRUE(probe.sent.empty());
  auto reader = rig.Context("ahead");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(factory.TakeAhead(reader)));
  EXPECT_EQ(Member(M(reader.Last(), "mock_simulation").as_object(), "node_start_index"), Text("1"));
}

// H2 (D32), OD-651: a guard on a store key: `key == its value now`, carried
// inline as the confirm item's key source; a key whose type has no host
// comparison gets none.
TEST(DecideAhead, AGuardConfirmsAStoreKeyExpectingItsValueNow) {
  const auto pose = Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
                         {"position_m", Arr({Num(0.4), Num(0.0), Num(0.2)})},
                         {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(3)), Key("where", "stored_pose", KeyAccess::kReadWrite, pose)});
  auto &factory = rig.Register("logic.check_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)}}, "check");
  const auto held = factory.GuardValueOf("count");
  ASSERT_TRUE(held.has_value());
  EXPECT_EQ(held->first, "int64");
  EXPECT_EQ(held->second, Int(3));
  link_input::Arena arena(1024U);
  const ArmedGap::Guard guard{0U, "count", held->first, held->second};
  const auto source = NodeActionFactory::GuardSourceIn(guard, arena);
  ASSERT_EQ(source.type, link::ArmConfirmSource::key);
  const auto *key = static_cast<const link::ConfirmKeySourceIn *>(source.value);
  EXPECT_EQ(key->key, "count");
  ASSERT_NE(key->condition, nullptr);
  EXPECT_EQ(key->condition->operator_, link::ComparisonOperator::eq);
  ASSERT_EQ(key->condition->value.type, link::ComparisonValue::int64_value);
  EXPECT_EQ(static_cast<const link::Int64ValueIn *>(key->condition->value.value)->value, 3);
  EXPECT_FALSE(factory.GuardValueOf("where").has_value());
  EXPECT_FALSE(factory.GuardValueOf("undeclared").has_value());
}

// OD-631: a decision on Program values evaluated on values computed at the
// arm, in place of the store's.
TEST(DecideAhead, ADecisionIsEvaluatedOnComputedValues) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(3))});
  auto &factory = rig.Register("logic.check_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(4)}}, "check");
  EXPECT_EQ(factory.DecideWith("check", KeyValues{}), std::optional<bool>(false));
  EXPECT_EQ(factory.DecideWith("check", KeyValues{{"count", Int(4)}}), std::optional<bool>(true));
}

// OD-627: a read taken ahead still in flight when the tree reaches its node
// is the node's one read: the node waits for its answer and sends nothing.
TEST(DecideAhead, AReadStillInFlightIsTheNodesOneRead) {
  Rig rig;
  auto &factory = rig.Register("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(true)}}, "ahead");
  auto reader = rig.Context("ahead");
  auto taken = factory.TakeAhead(reader);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(taken));
  const RequestRef read = std::get<RequestRef>(taken);
  auto action = rig.Again("ahead");
  ASSERT_TRUE(action->Enter(reader).running());
  ASSERT_EQ(reader.sent.size(), 1U);  // nothing sent again
  const LeafStep step = JudgeAct(*action, reader, CompleteResultOf(reader, read, Observed(reader.Last(), Flag(true), "fresh")));
  EXPECT_TRUE(step.succeeded());
  EXPECT_FALSE(factory.CarryOf("ahead")->ahead.has_value());
}

// Q3 (spec 410 §4.11): a pose check offered `decide_ahead` is decided when
// the look-ahead reaches it (two poses in one frame need no read) and
// recorded with that result, though a pose changed since.
TEST(DecideAhead, APoseCheckIsDecidedWhenTakenAndRecordedWithThatResult) {
  const auto pose = [](const double x) {
    return Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
                {"position_m", Arr({Num(x), Num(0.0), Num(0.2)})},
                {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  };
  Rig rig({Key("a", "stored_pose", KeyAccess::kReadWrite, pose(0.4)), Key("b", "stored_pose", KeyAccess::kReadWrite, pose(0.4))});
  auto &factory = rig.Register("geometry.check_pose_distance",
                               {{"pose_key_a", Text("a")}, {"pose_key_b", Text("b")},
                                {"translation_threshold_m", Num(0.001)}, {"rotation_threshold_rad", Num(0.001)}},
                               "near");
  auto taker = rig.Context("near");
  ASSERT_TRUE(std::holds_alternative<std::monostate>(factory.TakeAhead(taker)));
  EXPECT_TRUE(taker.sent.empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("b", pose(0.9), OperatorOrigin())));
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "near", 1U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).member.kind, GapMemberKind::kDecidedAhead);
  auto action = rig.Again("near");
  auto context = rig.Context("near");
  EXPECT_TRUE(action->Enter(context).succeeded());
}

// Gap 20 and the model's §2.10 exception 3 (D39), OD-651: a confirm-at-blend
// decision is armed with its source inline (the key's comparison) and
// expecting its result; the node is recorded once, with the value confirmed
// when B was sent, though the store now says otherwise.
TEST(ConfirmAtBlend, TheDecisionIsRecordedOnceWithTheValueConfirmedAtTheCommit) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(3))});
  auto &factory = rig.Register("logic.check_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(3)}}, "check");
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "check", 3U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &request = std::get<NodeActionFactory::GapMemberRequest>(armed);
  ASSERT_EQ(request.source.type, link::ArmConfirmSource::key);
  const auto *key = static_cast<const link::ConfirmKeySourceIn *>(request.source.value);
  EXPECT_EQ(key->key, "count");
  EXPECT_EQ(static_cast<const link::Int64ValueIn *>(key->condition->value.value)->value, 3);
  const GapMember &member = request.member;
  EXPECT_EQ(member.kind, GapMemberKind::kConfirmed);
  ASSERT_TRUE(member.confirm.has_value());
  EXPECT_EQ(std::get<bool>(member.confirm->expected), true);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(4), OperatorOrigin())));
  factory.CarryOf("check")->commit_pass = CommitPass{GapMemberKind::kConfirmed, std::nullopt, true};
  auto action = rig.Again("check");
  auto context = rig.Context("check");
  EXPECT_TRUE(action->Enter(context).succeeded());
}

// Gap 20 (spec 420 §9.2), OD-651: a wait confirmed met when B was sent has
// passed; its input's level is the confirm item's source (read by the
// element at B's send), expecting `true`, and nothing is read at the arm.
TEST(ConfirmAtBlend, AWaitMetWhenBWasSentHasPassedAndItsInputIsTheItemsSource) {
  Rig rig;
  auto &factory = rig.Register("io.wait_for_input",
                               {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}}, "wait");
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "wait", 2U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &request = std::get<NodeActionFactory::GapMemberRequest>(armed);
  ASSERT_EQ(request.source.type, link::ArmConfirmSource::io);
  const auto *io = static_cast<const link::ConfirmIoSourceIn *>(request.source.value);
  EXPECT_EQ(io->signal->component_id, "plc");
  EXPECT_EQ(io->condition->kind, link::IoWatchConditionKind::level);
  EXPECT_TRUE(io->condition->expected_value);
  EXPECT_EQ(std::get<bool>(request.member.confirm->expected), true);
  factory.CarryOf("wait")->commit_pass = CommitPass{GapMemberKind::kConfirmed, std::nullopt, true};
  auto action = rig.Again("wait");
  auto context = rig.Context("wait");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

// Model §2.5: a decision whose source the host cannot read (a key with no
// declared type) and no value taken ahead, or a kind the arm cannot carry,
// makes the gap unarmable (B's miss `tree_not_there_yet`).
TEST(GapMember, ANodeThatCannotRunAtTheCommitInstantIsRefused) {
  Rig rig;
  auto &factory = rig.Register("logic.check_value", {{"key", Text("undeclared")}, {"operator", Text("==")}, {"value", Int(3)}}, "check");
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(factory.GapMemberOf(NodeAttempt{7U, "check", 1U}, std::nullopt)));
  auto &timer = rig.Register("timer", {{"duration_s", Num(1.0)}, {"duration_while_held", Text("pause")}}, "pause");
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(timer.GapMemberOf(NodeAttempt{7U, "pause", 2U}, std::nullopt)));
}

// Q1 (D39; catalog: Get input offers confirm_at_blend), OD-651: a read
// feeding B is armed confirming the value B was prepared with (read once at
// B's preparation; none: not armable), its input's level the item's source;
// the tree passes it with the value confirmed when B was sent, writing its
// key then and sending nothing.
TEST(ConfirmAtBlend, AReadIsArmedWithThePreparedValueAndWritesTheConfirmedOne) {
  Rig rig({Key("seen", "bool")});
  auto &factory = rig.Register("io.get_input", {{"signal", Signal()}, {"output_key", Text("seen")}}, "read");
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(factory.GapMemberOf(NodeAttempt{7U, "read", 1U}, std::nullopt)));
  auto armed = factory.GapMemberOf(NodeAttempt{7U, "read", 1U}, std::variant<bool, CanonicalValue>(true));
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  EXPECT_EQ(std::get<NodeActionFactory::GapMemberRequest>(armed).source.type, link::ArmConfirmSource::io);
  const GapMember &member = std::get<NodeActionFactory::GapMemberRequest>(armed).member;
  EXPECT_EQ(member.kind, GapMemberKind::kConfirmed);
  ASSERT_TRUE(member.confirm.has_value());
  EXPECT_EQ(std::get<bool>(member.confirm->expected), true);
  auto read = factory.GapMemberOf(NodeAttempt{7U, "read", 1U},
                                  std::variant<bool, CanonicalValue>(CanonicalValue(Flag(false))));
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(read));
  const auto &reading = std::get<NodeActionFactory::GapMemberRequest>(read).member.confirm->expected;
  ASSERT_TRUE(std::holds_alternative<ConfirmExpectation::Read>(reading));
  EXPECT_EQ(std::get<ConfirmExpectation::Read>(reading).prepared, Flag(false));
  factory.CarryOf("read")->commit_pass = CommitPass{GapMemberKind::kConfirmed, std::nullopt, true};
  auto action = rig.Again("read");
  auto context = rig.Context("read");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("seen")), Flag(true));
}

// Q3 (spec 410 §4.11; contract §3.4): a Kernel call set to `in_flow` is an
// effect of the arm, values fixed now; the tree passes it as sent; its
// answer is judged as the node's (a refusal is its failure).
TEST(GapEffect, AKernelCallIsArmedAsAnEffectAndPassedAsSent) {
  Rig rig;
  auto &factory = rig.Register("rules.set_active", {{"rule_id", Text("door")}, {"active", Flag(true)}}, "rule");
  const NodeAttempt attempt{7U, "rule", 1U};
  auto armed = factory.GapMemberOf(attempt, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &member = std::get<NodeActionFactory::GapMemberRequest>(armed);
  EXPECT_EQ(member.member.kind, GapMemberKind::kEffect);
  auto arm = rig.Context("rule");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(arm.Send(*member.effect)));
  EXPECT_EQ(arm.Last().command, "set_rule_active");
  EXPECT_EQ(M(arm.Last(), "rule_id"), Text("door"));
  EXPECT_EQ(M(arm.Last(), "active"), Flag(true));
  factory.CarryOf("rule")->commit_pass = CommitPass{GapMemberKind::kEffect, RequestRef{LinkId::kExecutionHost, 40U}, {}};
  auto action = rig.Again("rule");
  auto context = rig.Context("rule");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  const auto refusal = RefusalOf(RequestRef{LinkId::kExecutionHost, 40U}, "cell_latched");
  const auto refused = factory.GapAnswerOf(attempt, refusal.frame());
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code(), "cell_latched");

  auto &clear = rig.Register("io.clear_outside_change", {{"signal", Signal()}}, "clear");
  auto cleared = clear.GapMemberOf(NodeAttempt{7U, "clear", 2U}, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(cleared));
  auto send = rig.Context("clear");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(send.Send(*std::get<NodeActionFactory::GapMemberRequest>(cleared).effect)));
  EXPECT_EQ(send.Last().command, "clear_outside_change");
  EXPECT_EQ(M(send.Last(), "signal_name"), Text("di1"));
}

// Q3 (contract §3.4 `target_gripper_command`): a pneumatic command set to
// `in_flow` is an arm effect with its full dwell (a servo gripper's is its
// `submit`: ServoCommandIsArmedAsItsSubmit).
TEST(GapEffect, APneumaticCommandIsArmedAsAnEffect) {
  Rig rig;
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
  rig.binding.gripper.max_position = 1.0;
  rig.binding.gripper.default_dwell_s = 0.5;
  auto &factory = rig.Register("gripper.command_position",
                               {{"target", Target("gripper", "jaw")}, {"position", Named("closed")}}, "grip");
  const NodeAttempt attempt{7U, "grip", 1U};
  auto armed = factory.GapMemberOf(attempt, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &member = std::get<NodeActionFactory::GapMemberRequest>(armed);
  EXPECT_EQ(member.member.kind, GapMemberKind::kEffect);
  auto arm = rig.Context("grip");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(arm.Send(*member.effect)));
  EXPECT_EQ(arm.Last().command, "gripper_command");
  EXPECT_EQ(M(arm.Last(), "position"), Text("close"));
  EXPECT_EQ(M(arm.Last(), "remaining_dwell_s"), Num(0.5));
  const auto gripper_answer = CompleteResultFrame(LinkId::kExecutionHost, 40U, "target_gripper_command",
                                                  {{"outcome", Text("succeeded")}});
  EXPECT_FALSE(factory.GapAnswerOf(attempt, gripper_answer.frame()).has_value());
  factory.CarryOf("grip")->commit_pass = CommitPass{GapMemberKind::kEffect, RequestRef{LinkId::kExecutionHost, 40U}, {}};
  auto action = rig.Again("grip");
  auto context = rig.Context("grip");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  // A dwell owed from a Stop (O17) runs at the node's entry.
  factory.CarryOf("grip")->dwell_elapsed = Nanoseconds{100'000'000};
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(factory.GapMemberOf(NodeAttempt{7U, "grip", 2U}, std::nullopt)));
}

// Contract §3.4 `ArmEffectBody.target_submit` (sx-p5-arm-effects): a servo
// gripper's command set to `in_flow` is an arm effect, its one `submit`
// with the configured position (grasp confirmation in it, O16); the tree
// passes it as sent; its answer is judged as the node's.
TEST(GapEffect, AServoCommandIsArmedAsItsSubmit) {
  Rig rig;
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
  auto &factory = rig.Register("gripper.command_position",
                               {{"target", Target("gripper", "jaw")}, {"position", Named("open")},
                                {"completion_timeout_s", Num(5.0)}},
                               "grip");
  const NodeAttempt attempt{7U, "grip", 3U};
  auto armed = factory.GapMemberOf(attempt, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &member = std::get<NodeActionFactory::GapMemberRequest>(armed);
  EXPECT_EQ(member.member.kind, GapMemberKind::kEffect);
  auto arm = rig.Context("grip");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(arm.Send(*member.effect)));
  EXPECT_EQ(arm.Last().command, "submit");
  const auto &participant = Member(M(arm.Last(), "operation").as_object(), "participants").as_array()[0].as_object();
  EXPECT_EQ(Member(Member(Member(participant, "payload").as_object(), "command_value").as_object(), "position"),
            Linear(0.08));
  EXPECT_EQ(Member(Member(participant, "action_span").as_object(), "node_attempt_id"), Text("3"));
  const auto submit_ok = CompleteResultFrame(LinkId::kExecutionHost, 40U, "target_submit",
                                             {{"outcome", Text("succeeded")}});
  EXPECT_FALSE(factory.GapAnswerOf(attempt, submit_ok.frame()).has_value());
  const auto submit_interrupted = CompleteResultFrame(LinkId::kExecutionHost, 40U, "target_submit",
                                                      {{"outcome", Text("interrupted")}});
  EXPECT_TRUE(factory.GapAnswerOf(attempt, submit_interrupted.frame()).has_value());
  factory.CarryOf("grip")->commit_pass = CommitPass{GapMemberKind::kEffect, RequestRef{LinkId::kExecutionHost, 40U}, {}};
  auto action = rig.Again("grip");
  auto context = rig.Context("grip");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

// Q3 (O9): a value write a host rule reads is the arm's publication, its
// value fixed now; the store is written when the tree passes the node, the
// publication's answer goes to the publisher.
TEST(GapEffect, APublishedValueWriteIsArmedAsItsPublicationAndWrittenWhenPassed) {
  Rig rig({Key("part_lost", "bool", KeyAccess::kReadWrite, Flag(false))});
  PublicationScope scope;
  scope.program_run_id = 7U;
  scope.claim_generation = 3U;
  scope.program_binding_id = "binding-1";
  scope.active_publication_generation = 1U;
  scope.cycle_generation = 1U;
  ValuePublisher publisher(scope, 1U, nullptr);
  ASSERT_FALSE(rig.store->Subscribe({"part_lost"}, publisher).has_value());
  const auto ack = [](const std::string &sequence) -> CanonicalValue::Object {
    return {{"status", Text("accepted")},           {"program_binding_id", Text("binding-1")},
            {"active_publication_generation", Int(1)}, {"cycle_generation", Int(1)},
            {"program_run_id", Int(7)},             {"source_epoch", Text("source-1")},
            {"accepted_sequence", Text(sequence)}};
  };
  std::vector<PublicationFrame> next;
  const auto first_ack = CompleteResultFrame(LinkId::kExecutionHost, 1U, "values_publish_program_bbkeys", ack("1"));
  ASSERT_EQ(publisher.OnResult(rig.frames.frames.at(0),
                               *first_ack.frame().l1_result(),
                               next),
            FrameOutcome::kAccepted);
  auto &factory = rig.Register("logic.set_value", {{"key", Text("part_lost")}, {"value", Flag(true)}}, "lost");
  const NodeAttempt attempt{7U, "lost", 1U};
  auto armed = factory.GapMemberOf(attempt, std::nullopt);
  ASSERT_TRUE(std::holds_alternative<NodeActionFactory::GapMemberRequest>(armed));
  const auto &member = std::get<NodeActionFactory::GapMemberRequest>(armed);
  EXPECT_EQ(member.member.kind, GapMemberKind::kEffect);
  auto arm = rig.Context("lost");
  ASSERT_TRUE(std::holds_alternative<RequestRef>(arm.Send(*member.effect)));
  EXPECT_EQ(arm.Last().command, "publish_program_bbkeys");
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_lost")), Flag(false));
  factory.CarryOf("lost")->commit_pass = CommitPass{GapMemberKind::kEffect, RequestRef{LinkId::kExecutionHost, 40U}, {}};
  auto action = rig.Again("lost");
  auto context = rig.Context("lost");
  EXPECT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_lost")), Flag(true));
  const auto second_ack = CompleteResultFrame(LinkId::kExecutionHost, 40U, "values_publish_program_bbkeys", ack("2"));
  EXPECT_FALSE(factory.GapAnswerOf(attempt, second_ack.frame()).has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test
