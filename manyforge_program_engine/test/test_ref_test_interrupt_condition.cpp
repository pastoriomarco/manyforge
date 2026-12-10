// S2.8: reference tests of manyforge_behavior/tests/test_interrupt_condition.py
// (PHASE0-TEST-INVENTORY.md, area "Interrupts and host rules as seen by the
// run"), ported to the engine's Move until signal and Probe search actions.
//
// The runner's `map_interrupt_result` judged the Kernel's rule rows and each
// participant's Stop object itself. Today the Kernel judges the rule (stage
// threshold, plan, source loss: resource_addressed_kernel_io_rules.cpp) and
// the host reduces its rows to the motion result's `outcome`, `ended_by`
// (condition | end_reached | target) and the operation's terminal error
// (execution_host_surface_engine.cpp MotionEnd; engine_elements.cpp
// MotionOutcome). These tests feed that result to the node and keep the
// reference's node result; the row and Stop-object judgment is the Kernel's.
//
// A contained trip leaves the Kernel's operation `stopped` (the row keeps its
// Stopped state with terminal cause signal_trip), which the host reports as
// outcome `interrupted` with `ended_by: condition`. The trip tests use that
// result. A fake link answers by hand; no sleep.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id = "n1") {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

[[nodiscard]] CanonicalValue::Object InterruptParameters(CanonicalValue::Object extra = {}) {
  CanonicalValue::Object parameters{{"target", Target()},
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
                                    {"stop_mode", Text("soft_on_path")}};
  for (auto &member : extra)
    parameters.push_back(std::move(member));
  return parameters;
}

/// The host's motion result (contract §3.1 motion row): `outcome`,
/// `ended_by` (null when the motion did not succeed or reach a rule end) and
/// the operation's terminal error when it has one.
[[nodiscard]] CanonicalValue::Object HostResult(const std::string &outcome, const CanonicalValue &ended_by,
                                                const std::string &error_code = {}) {
  CanonicalValue::Object result{{"outcome", Text(outcome)}, {"ended_by", ended_by}, {"caused_by", CanonicalValue{}}};
  if (!error_code.empty())
    result.emplace_back("terminal_error",
                        Obj({{"code", Text(error_code)}, {"message", Text("")}, {"details", Obj({})}}));
  return result;
}

const CanonicalValue kNoEnd{};

/// One attempt of `node_id` answered with `result`.
struct Answered {
  Answered(const std::string &node_id, CanonicalValue::Object result, CanonicalValue::Object extra = {})
      : rig({OutcomeKey()}) {
    action = rig.Make(node_id, InterruptParameters(std::move(extra)));
    auto context = rig.Context();
    // A refused Enter sends nothing: stop before reading a request that is absent.
    const bool running = action->Enter(context).running();
    EXPECT_TRUE(running);
    if (!running)
      return;
    step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), std::move(result)));
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  LeafStep step{LeafStep::Succeeded()};
};

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_typed_results_map_to_node_results
// (the trip rows): a trip contained by the Kernel maps by `on_signal`
// (default success), with the outcome `signal_trip`.
TEST(InterruptConditionReference, TypedResultsMapToNodeResultsATripMapsByOnSignal) {
  const CanonicalValue condition = Text("condition");
  {
    Answered move("motion.move_until_signal", HostResult("interrupted", condition));
    EXPECT_TRUE(move.step.succeeded());
    EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
  }
  {
    Answered probe("motion.probe_search", HostResult("interrupted", condition));
    EXPECT_TRUE(probe.step.succeeded());
    EXPECT_EQ(OutcomeOf(*probe.rig.store), "signal_trip");
  }
  {
    Answered probe("motion.probe_search", HostResult("interrupted", condition), {{"on_signal", Text("failure")}});
    EXPECT_TRUE(probe.step.failed());
    EXPECT_EQ(OutcomeOf(*probe.rig.store), "signal_trip");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_typed_results_map_to_node_results
// (the natural-completion rows): no trip maps by `on_no_signal` (Move until
// signal: success, Probe search: failure), outcome `no_signal_trip`.
TEST(InterruptConditionReference, TypedResultsMapToNodeResultsANaturalCompletionMapsByOnNoSignal) {
  const CanonicalValue end = Text("end_reached");
  {
    Answered move("motion.move_until_signal", HostResult("succeeded", end));
    EXPECT_TRUE(move.step.succeeded());
    EXPECT_EQ(OutcomeOf(*move.rig.store), "no_signal_trip");
  }
  {
    Answered probe("motion.probe_search", HostResult("succeeded", end));
    EXPECT_TRUE(probe.step.failed());
    EXPECT_EQ(OutcomeOf(*probe.rig.store), "no_signal_trip");
  }
  {
    Answered probe("motion.probe_search", HostResult("succeeded", end), {{"on_no_signal", Text("success")}});
    EXPECT_TRUE(probe.step.succeeded());
    EXPECT_EQ(OutcomeOf(*probe.rig.store), "no_signal_trip");
  }
  {
    Answered move("motion.move_until_signal", HostResult("succeeded", end), {{"on_no_signal", Text("failure")}});
    EXPECT_TRUE(move.step.failed());
    EXPECT_EQ(OutcomeOf(*move.rig.store), "no_signal_trip");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_typed_results_map_to_node_results
// (the failed rows: escalated beyond the threshold, failed containment, a
// source loss): failure with the outcome `failed`, never success.
TEST(InterruptConditionReference, TypedResultsMapToNodeResultsAFailedRuleEndFails) {
  for (const std::string code : {"motion_interrupt_backend_stop_failed", "interrupt_source_unavailable"}) {
    Answered move("motion.move_until_signal", HostResult("failed", kNoEnd, code),
                  {{"success_through_stage_id", Text("controller_goal_cancel")}});
    ASSERT_TRUE(move.step.failed());
    EXPECT_EQ(move.step.failure()->code(), code);
    EXPECT_EQ(OutcomeOf(*move.rig.store), "failed");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_rule_own_plan_maps_nominal_and_escalated_trips:
// a trip contained within the threshold (nominal or escalated) succeeds as
// `signal_trip`; contained beyond it fails `motion_interrupt_stop_failed`.
// The Kernel judges the stage; beyond the threshold it keeps the row Stopped
// with its error (motion_interrupt_backend_stop_failed,
// io_rule_success_through_exceeded), so the host reports `interrupted`
// without an `ended_by`.
TEST(InterruptConditionReference, RuleOwnPlanMapsNominalAndEscalatedTrips) {
  const CanonicalValue::Object threshold{{"success_through_stage_id", Text("controller_goal_cancel")}};
  {
    Answered within("motion.move_until_signal", HostResult("interrupted", Text("condition")), threshold);
    EXPECT_TRUE(within.step.succeeded());
    EXPECT_EQ(OutcomeOf(*within.rig.store), "signal_trip");
  }
  {
    Answered beyond("motion.move_until_signal",
                    HostResult("interrupted", kNoEnd, "motion_interrupt_backend_stop_failed"), threshold);
    ASSERT_TRUE(beyond.step.failed());
    EXPECT_EQ(beyond.step.failure()->code(), "motion_interrupt_stop_failed");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_operator_attribution_is_an_operator_hold_not_a_rule_outcome:
// an operator Stop of an interrupt move is the ordinary Stop (interrupted,
// for the run's hold), never a rule outcome.
TEST(InterruptConditionReference, OperatorAttributionIsAnOperatorHoldNotARuleOutcome) {
  Answered move("motion.move_until_signal", HostResult("interrupted", kNoEnd),
                {{"success_through_stage_id", Text("controller_goal_cancel")}});
  EXPECT_TRUE(move.step.interrupted());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_a_failed_participant_fails_with_the_rows_error_code:
// failed containment fails with the Kernel's typed code.
TEST(InterruptConditionReference, AFailedParticipantFailsWithTheRowsErrorCode) {
  Answered move("motion.move_until_signal", HostResult("failed", kNoEnd, "participant_stop_cascade_exhausted"),
                {{"success_through_stage_id", Text("controller_goal_cancel")}});
  ASSERT_TRUE(move.step.failed());
  EXPECT_EQ(move.step.failure()->code(), "participant_stop_cascade_exhausted");
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_failure_reasons_and_effect_uncertainty
// (the reasons; `effect_uncertain` was the runner's history flag): a source
// loss fails `interrupt_source_unavailable`, an uncontained Stop with the
// Kernel's code.
TEST(InterruptConditionReference, FailureReasonsAreTheKernelsTypedCodes) {
  {
    Answered loss("motion.move_until_signal", HostResult("failed", kNoEnd, "interrupt_source_unavailable"));
    ASSERT_TRUE(loss.step.failed());
    EXPECT_EQ(loss.step.failure()->code(), "interrupt_source_unavailable");
  }
  {
    Answered uncontained("motion.move_until_signal",
                         HostResult("failed", kNoEnd, "motion_interrupt_backend_stop_failed"));
    ASSERT_TRUE(uncontained.step.failed());
    EXPECT_EQ(uncontained.step.failure()->code(), "motion_interrupt_backend_stop_failed");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_an_ordinary_stop_keeps_the_existing_stop_handling
TEST(InterruptConditionReference, AnOrdinaryStopKeepsTheExistingStopHandling) {
  Answered move("motion.move_until_signal", HostResult("interrupted", kNoEnd));
  EXPECT_TRUE(move.step.interrupted());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_a_stop_before_the_rule_was_armed_keeps_the_ordinary_stop_handling:
// stopped, cancelled before dispatch or interrupted (all `interrupted` from
// the host), with no rule result: the ordinary Stop, for both kinds.
TEST(InterruptConditionReference, AStopBeforeTheRuleWasArmedKeepsTheOrdinaryStopHandling) {
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"}) {
    Answered move(node_id, HostResult("interrupted", kNoEnd));
    EXPECT_TRUE(move.step.interrupted()) << node_id;
    EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_a_refused_arm_keeps_the_motions_own_failure:
// intervention required or failed with no rule row: the motion's own
// failure and code.
TEST(InterruptConditionReference, ARefusedArmKeepsTheMotionsOwnFailure) {
  for (const std::string node_id : {"motion.move_until_signal", "motion.probe_search"}) {
    Answered move(node_id, HostResult("failed", kNoEnd, "io_rule_signal_already_active"));
    ASSERT_TRUE(move.step.failed()) << node_id;
    EXPECT_EQ(move.step.failure()->code(), "io_rule_signal_already_active");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_a_cancelled_takeovers_removed_rule_keeps_the_ordinary_handling:
// a removed rule with neither end cause nor Stop result: stopped is the
// ordinary Stop, failed the motion's own failure.
TEST(InterruptConditionReference, ACancelledTakeoversRemovedRuleKeepsTheOrdinaryHandling) {
  {
    Answered stopped("motion.move_until_signal", HostResult("interrupted", kNoEnd));
    EXPECT_TRUE(stopped.step.interrupted());
  }
  {
    Answered failed("motion.move_until_signal", HostResult("failed", kNoEnd, "operation_failed_by_owner"));
    ASSERT_TRUE(failed.step.failed());
    EXPECT_EQ(failed.step.failure()->code(), "operation_failed_by_owner");
  }
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_a_completed_motion_without_a_rule_result_is_still_missing:
// a completed interrupt move that left no rule end (it would have run
// unwatched; the host's `ended_by` is `target`) fails
// `motion_interrupt_result_missing`, never success.
TEST(InterruptConditionReference, ACompletedMotionWithoutARuleResultIsStillMissing) {
  Answered move("motion.move_until_signal", HostResult("succeeded", Text("target")));
  ASSERT_TRUE(move.step.failed());
  EXPECT_EQ(move.step.failure()->code(), "motion_interrupt_result_missing");
}

// KEEP-AS-REFERENCE test_interrupt_condition.py::test_interrupted_fault_is_a_failure_never_a_trip_success:
// a higher-priority fault rule over the move fails the node with its code,
// outcome `failed`, whatever the Stop result.
TEST(InterruptConditionReference, InterruptedFaultIsAFailureNeverATripSuccess) {
  Answered move("motion.move_until_signal", HostResult("failed", kNoEnd, "motion_interrupted_fault"),
                {{"success_through_stage_id", Text("software_hard_stop")}});
  ASSERT_TRUE(move.step.failed());
  EXPECT_EQ(move.step.failure()->code(), "motion_interrupted_fault");
  EXPECT_EQ(OutcomeOf(*move.rig.store), "failed");
}

}  // namespace
}  // namespace manyforge::program_engine::test
