// S2.8 Round H (batch H13): reference tests of
// manyforge_behavior/tests/test_motion_automatic_retry.py, the interrupt
// adapter's rule mapping (interrupt_outcome.py map_interrupt_result, called
// from v2_owner.py), ported to the engine's interrupt motion (node_actions.cpp
// InterruptResult). The operation read's rule row and participant Stop are
// carried with the pushed operation assessment (F4); the stop chain is the
// robot's qualified stage order. Expectations are the runner's. Frames go
// through the shared typed support (CompleteFactOf / CompleteResultOf).

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

// --- Leaf helpers (copies of test_ref_test_motion_automatic_retry.cpp's). ---

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] std::string OutcomeOf(const ValueStore &store, const std::string &id = "n1") {
  return std::get<CanonicalValue>(store.Read(NodeOutcomeKey(id))).as_string();
}

[[nodiscard]] Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// `parameters` with `name` set to `value` (replaced or added).
[[nodiscard]] Object With(Object parameters, const std::string &name, CanonicalValue value) {
  for (auto &[member, current] : parameters)
    if (member == name) {
      current = std::move(value);
      return parameters;
    }
  parameters.emplace_back(name, std::move(value));
  return parameters;
}

[[nodiscard]] Object InterruptParameters(Object extra = {}) {
  // Move until signal and Probe search have no automatic retry and no
  // preempted_result (node_parameters.fbs MotionMoveUntilSignalParameters).
  Object parameters;
  for (auto &member : MoveParameters())
    if (member.first != "automatic_retries" && member.first != "automatic_retry_delay_s" &&
        member.first != "preempted_result")
      parameters.push_back(std::move(member));
  parameters = With(std::move(parameters), "stop_mode", Text("soft_on_path"));
  for (auto &[name, value] : extra)
    parameters = With(std::move(parameters), name, value);
  return parameters;
}

/// The Kernel's recovery assessment (shared.fbs RecoveryAssessment) of a
/// local failure, every member spelled out (the strict typed view). The
/// closed RecoveryClass has no `planning_failed`: `failed_validation`, a
/// class other than a Stop's, stands for it.
[[nodiscard]] CanonicalValue RecoveryAssessmentOf(const bool eligible, const std::string &status,
                                                  const bool eligible_close, const std::string &execution_state,
                                                  const std::string &effect) {
  return Obj({{"allowed_actions", Arr({Text("close_operation")})}, {"assessed_at_ns", Int(0)},
              {"assessment_revision", Int(1)}, {"backend_stop_confirmed", Flag(false)},
              {"containing_stage_id", Text("")}, {"control_command_epoch", Int(1)},
              {"eligible_close", Flag(eligible_close)}, {"evidence_refs", Arr({})}, {"execution_id", Int(9)},
              {"execution_state", Text(execution_state)}, {"observed_state_at_rest", Flag(true)},
              {"observed_state_authority_profile", Text("")}, {"observed_state_available", Flag(true)},
              {"observed_state_fresh", Flag(true)}, {"observed_state_measured", Flag(true)},
              {"observed_state_sequence", Int(1)}, {"observed_state_source_id", Text("")},
              {"observed_state_valid_until_ns", Int(0)}, {"policy_id", Text("")},
              {"preemption_result", Text("none_required")}, {"reason_code", Text("")},
              {"recovery_class", Text("failed_validation")}, {"retry_admissible", Flag(eligible)},
              {"retry_eligibility", Obj({{"cause", Text(eligible ? "planning_no_effect" : "not_eligible")},
                                         {"effect", Text(effect)},
                                         {"eligible", Flag(eligible)},
                                         {"reason", Text(eligible ? "none" : "not_retryable_state")}})},
              {"schema_version", Text("manyforge.kernel_recovery_assessment.v2")}, {"source_id", Text("")},
              {"status", Text(status)}, {"stop_event_id", Int(0)}, {"stop_owner_active", Flag(false)},
              {"stop_phase", Text("")}, {"stronger_authority_active", Flag(false)}});
}

/// F4's value: the failed operation and its assessment.
[[nodiscard]] Object AssessmentValue(CanonicalValue recovery_assessment) {
  return {{"operation", Obj({{"operation_id", Int(41)}, {"operation_revision", Int(1)}, {"participants", Arr({})},
                             {"program_binding_id", Text("binding-1")}, {"program_run_id", CanonicalValue(nullptr)},
                             {"runtime_scale_generation", CanonicalValue(nullptr)}, {"state", Text("failed")},
                             {"stop_event_id", CanonicalValue(nullptr)}})},
          {"operation_id", Int(41)},
          {"recovery_assessment", std::move(recovery_assessment)},
          {"recovery_participants", Arr({})},
          {"resident", Flag(true)}};
}

/// The pushed operation assessment (F4) with its retry eligibility.
[[nodiscard]] Object Assessment(const bool eligible, const std::string &status, const bool eligible_close,
                                const std::string &execution_state,
                                const std::string &effect = "known_no_effect") {
  return AssessmentValue(RecoveryAssessmentOf(eligible, status, eligible_close, execution_state, effect));
}

/// The F4 frame, its members the schema requires and the test leaves out
/// completed to their neutral values (typed_values_support.hpp).
[[nodiscard]] HeldEvent AssessmentOf(const RequestRef ref, Object assessment) {
  return CompleteFactOf(ref, "operation_assessment", std::move(assessment));
}

/// The last request sent. An Enter that sent nothing fails the test here
/// (gtest reports the exception) instead of reading past the end.
[[nodiscard]] RequestRef LastSent(const FakeContext &context) {
  if (context.sent.empty())
    throw std::logic_error("no request was sent");
  return context.LastRef();
}

[[nodiscard]] Object Trip() {
  return {{"outcome", Text("succeeded")}, {"ended_by", Text("condition")}};
}

[[nodiscard]] Object NoTrip() {
  return {{"outcome", Text("succeeded")}, {"ended_by", Text("end_reached")}};
}

/// The operation's closes after its result: a failed one closed; a
/// completed one the Kernel retires itself (OD-450).
[[nodiscard]] std::size_t Acknowledged(const Rig &rig) {
  return static_cast<std::size_t>(std::count_if(rig.after.requests.begin(), rig.after.requests.end(),
                                                [](const SentRequest &r) {
                                                  return r.command == "acknowledge_completed" ||
                                                         r.command == "apply_operation_recovery";
                                                }));
}

/// Enters a motion of `node_id` with `parameters`; the test drives its results.
struct Move {
  explicit Move(Object parameters = MoveParameters(), const std::string &node_id = "motion.move_to_pose",
                std::optional<std::vector<std::string>> chain =
                    std::vector<std::string>{"controlled_stop", "controller_goal_cancel", "software_hard_stop"})
      : rig({OutcomeKey()}), action(rig.Make(node_id, std::move(parameters))), context(rig.Context()) {
    rig.binding.stop_chain = std::move(chain);
    entered = action->Enter(context);
  }
  Rig rig;
  std::unique_ptr<LeafAction> action;
  FakeContext context;
  LeafStep entered{LeafStep::Succeeded()};
};

// --- Operation read helpers (`_rule_row`, `_participant_stop`,
// `_interrupt_task`, `_assessment`), carried with the pushed assessment. ---

/// The operation read's rule row: a trip or not, its terminal cause and the
/// rule's Stop result.
[[nodiscard]] Object RuleRow(const std::string &cause, const std::optional<std::string> &stop_result,
                             const bool trip = true) {
  return {{"registration", Obj({{"policy_id", Text("door_rule")},
                                {"scope", Obj({{"kind", Text("operation")}, {"operation_id", Num(1.0)}})}})},
          {"evidence", Obj({{"state", Text("retired")},
                            {"trip", trip ? Obj({{"triggering_acquisition", CanonicalValue()}}) : CanonicalValue()},
                            {"source_losses", Arr({})},
                            {"evaluation_error", CanonicalValue()}})},
          {"stop_event_id", stop_result.has_value() ? Num(1.0) : CanonicalValue()},
          {"stop_result", stop_result.has_value() ? Text(*stop_result) : CanonicalValue()},
          {"terminal_cause", Text(cause)},
          {"error", CanonicalValue()}};
}

/// The arm participant's `stop` object in the operation read
/// (execution_host_responses.cpp `ParticipantStopObservationValue`). `stage` is
/// the containing stage (none when no stage is proven).
[[nodiscard]] CanonicalValue ParticipantStop(const std::optional<std::string> &stage,
                                             const std::string &phase = "stopped",
                                             const std::string &mode = "interrupt") {
  CanonicalValue stage_index;
  if (stage.has_value()) {
    if (*stage == "controlled_stop")
      stage_index = Num(0.0);
    else if (*stage == "controller_goal_cancel")
      stage_index = Num(1.0);
    else if (*stage == "software_hard_stop")
      stage_index = Num(2.0);
  }
  return Obj({{"phase", Text(phase)},
              {"attempt", Num(1.0)},
              {"stop_event_id", Num(1.0)},
              {"mode", Text(mode)},
              {"attribution_class", Text("rule")},
              {"plan_digest", CanonicalValue()},
              {"containing_stage_id", stage.has_value() ? Text(*stage) : CanonicalValue()},
              {"containing_stage_index", std::move(stage_index)},
              {"escalated", Flag(stage.has_value() && *stage != "controlled_stop")}});
}

/// The operation's interrupt part: the rule row and the participant's Stop
/// (real Host `operation` wire shape, execution_host_responses.cpp).
[[nodiscard]] Object InterruptOperation(const Object &row, const CanonicalValue &stop,
                                        const std::string &state = "stopped") {
  // Every member of shared.fbs OperationParticipant / OperationState (the
  // strict typed view); the arm's identities are the rig binding's.
  Object participant{{"capability_id", Text("execution.trajectory.execute")},
                     {"capability_provider_binding_id", CanonicalValue(nullptr)},
                     {"capability_provider_binding_revision", CanonicalValue(nullptr)},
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
                     {"terminal_error", CanonicalValue(nullptr)},
                     {"io_rule_outcomes", Arr({Obj(row)})},
                     {"stop", stop}};
  return {{"operation_id", Num(1.0)},
          {"operation_revision", Num(2.0)},
          {"participants", Arr({Obj(std::move(participant))})},
          {"program_binding_id", Text("binding-1")},
          {"program_run_id", CanonicalValue(nullptr)},
          {"runtime_scale_generation", CanonicalValue(nullptr)},
          {"state", Text(state)},
          {"stop_event_id", Num(1.0)}};
}

/// The pushed F4 assessment of a stopped interrupt operation carrying the real
/// Host `operation` member (execution_host_surface.cpp `EngineFactOperations`).
[[nodiscard]] Object InterruptAssessment(const Object &row, const CanonicalValue &stop,
                                         const std::string &state = "stopped") {
  Object assessment = Assessment(true, "retry_ready", true, "Stopped");
  for (auto &[member, value] : assessment)
    if (member == "operation")
      value = Obj(InterruptOperation(row, stop, state));
  return assessment;
}

// ===========================================================================
// Interrupt rule mapping (rows 133-137 of the pre-triage list).
// ===========================================================================

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_maps_no_signal_per_node_default
// Natural completion: move_until_signal's default on_no_signal is success
// (no_signal_trip); probe_search's default is failure (the mapped failure).
// The completed operation is retired by the Kernel itself (OD-450). The audit record of the
// reference is not ported (the engine has no node audit sink).
TEST(MotionAutomaticRetryH13, InterruptAdapterMapsNoSignalPerNodeDefault) {
  Move move(InterruptParameters(), "motion.move_until_signal");
  ASSERT_TRUE(move.entered.running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), NoTrip())).succeeded());
  EXPECT_EQ(Acknowledged(move.rig), 0U);
  EXPECT_EQ(OutcomeOf(*move.rig.store), "no_signal_trip");

  Move probe(InterruptParameters(), "motion.probe_search");
  ASSERT_TRUE(probe.entered.running());
  const LeafStep failed = JudgeAct(*probe.action, probe.context, CompleteResultOf(probe.context, LastSent(probe.context), NoTrip()));
  ASSERT_TRUE(failed.failed());
  ASSERT_TRUE(failed.failure().has_value());
  EXPECT_EQ(failed.failure()->code(), "motion_no_signal_trip_mapped_failure");
  EXPECT_EQ(Acknowledged(probe.rig), 0U);
  EXPECT_EQ(OutcomeOf(*probe.rig.store), "no_signal_trip");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_escalated_trip_needs_the_containing_stage
// A trip contained by the success stage is a success; a trip whose Stop
// names no containing stage or whose target has no qualified stop chain is
// unproven: a failure with its own code.
TEST(MotionAutomaticRetryH13, InterruptAdapterEscalatedTripNeedsTheContainingStage) {
  const Object row = RuleRow("signal_trip", "stopped_escalated");
  Move move(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
            "motion.move_until_signal");
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(LastSent(move.context),
                                                      InterruptAssessment(row, ParticipantStop("controller_goal_cancel"))))
                  .running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip())).succeeded());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");

  // No stage contained the participant: unproven, Failure.
  Move unproven(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
                "motion.move_until_signal");
  ASSERT_TRUE(JudgeAct(*unproven.action, unproven.context,
                           AssessmentOf(LastSent(unproven.context),
                                        InterruptAssessment(row, ParticipantStop(std::nullopt))))
                  .running());
  const LeafStep failed = JudgeAct(*unproven.action, unproven.context, CompleteResultOf(unproven.context, LastSent(unproven.context), Trip()));
  ASSERT_TRUE(failed.failed());
  ASSERT_TRUE(failed.failure().has_value());
  EXPECT_EQ(failed.failure()->code(), "motion_interrupt_containing_stage_unproven");
  EXPECT_EQ(OutcomeOf(*unproven.rig.store), "failed");

  // No qualified stop chain from Targets (`stop_response_error` / unreadable):
  // unproven, Failure (production_ports.py:2983-2986).
  Move no_chain(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
                "motion.move_until_signal", std::nullopt);
  ASSERT_TRUE(JudgeAct(*no_chain.action, no_chain.context,
                           AssessmentOf(LastSent(no_chain.context),
                                        InterruptAssessment(row, ParticipantStop("controller_goal_cancel"))))
                  .running());
  const LeafStep no_chain_failed =
      JudgeAct(*no_chain.action, no_chain.context, CompleteResultOf(no_chain.context, LastSent(no_chain.context), Trip()));
  ASSERT_TRUE(no_chain_failed.failed());
  ASSERT_TRUE(no_chain_failed.failure().has_value());
  EXPECT_EQ(no_chain_failed.failure()->code(), "motion_interrupt_containing_stage_unproven");
  EXPECT_EQ(OutcomeOf(*no_chain.rig.store), "failed");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_waits_while_a_participant_is_stopping
// The operation is terminal while a covered participant is still stopping:
// the node stays RUNNING and writes nothing; once the participant stopped
// under the success stage, the trip takes its normal result.
TEST(MotionAutomaticRetryH13, InterruptAdapterWaitsWhileAParticipantIsStopping) {
  const Object row = RuleRow("signal_trip", "stopped_escalated");
  Move move(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
            "motion.move_until_signal");
  const RequestRef ref = LastSent(move.context);
  ASSERT_TRUE(JudgeAct(*move.action, move.context,
                           AssessmentOf(ref, InterruptAssessment(row, ParticipantStop(std::nullopt, "stopping"))))
                  .running());
  EXPECT_TRUE(JudgeAct(*move.action, move.context, CompleteResultOf(move.context, ref, Trip())).running());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "none");
  EXPECT_TRUE(JudgeAct(*move.action, move.context,
                           AssessmentOf(ref, InterruptAssessment(row, ParticipantStop("controller_goal_cancel"))))
                  .succeeded());
  EXPECT_EQ(OutcomeOf(*move.rig.store), "signal_trip");
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_fails_a_trip_stopped_by_a_non_interrupt_plan
// (both modes). A participant stopped by an ordinary or fault Stop, not an
// interrupt plan, fails the trip with interrupt_fault.
TEST(MotionAutomaticRetryH13, InterruptAdapterFailsATripStoppedByANonInterruptPlan) {
  for (const std::string mode : {"ordinary", "fault"}) {
    const Object row = RuleRow("signal_trip", "stopped_escalated");
    Move move(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
              "motion.move_until_signal");
    ASSERT_TRUE(JudgeAct(*move.action, move.context,
                             AssessmentOf(LastSent(move.context),
                                          InterruptAssessment(row, ParticipantStop("controller_goal_cancel",
                                                                                   "stopped", mode))))
                    .running());
    const LeafStep failed = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip()));
    ASSERT_TRUE(failed.failed());
    ASSERT_TRUE(failed.failure().has_value());
    EXPECT_EQ(failed.failure()->code(), "interrupt_fault") << mode;
    EXPECT_EQ(OutcomeOf(*move.rig.store), "failed") << mode;
  }
}

// KEEP-AS-REFERENCE test_motion_automatic_retry.py::test_interrupt_adapter_fails_a_trip_contained_beyond_its_success_limit
// A trip contained only by a stage after the rule's success threshold fails
// the node (motion_interrupt_stop_failed) and is not retried.
TEST(MotionAutomaticRetryH13, InterruptAdapterFailsATripContainedBeyondItsSuccessLimit) {
  const Object row = RuleRow("signal_trip", "stopped_escalated");
  Move move(InterruptParameters({{"success_through_stage_id", Text("controller_goal_cancel")}}),
            "motion.move_until_signal");
  ASSERT_TRUE(JudgeAct(*move.action, move.context, AssessmentOf(LastSent(move.context),
                                                      InterruptAssessment(row, ParticipantStop("software_hard_stop"))))
                  .running());
  const LeafStep failed = JudgeAct(*move.action, move.context, CompleteResultOf(move.context, LastSent(move.context), Trip()));
  ASSERT_TRUE(failed.failed());
  ASSERT_TRUE(failed.failure().has_value());
  EXPECT_EQ(failed.failure()->code(), "motion_interrupt_stop_failed");
  EXPECT_EQ(OutcomeOf(*move.rig.store), "failed");
  EXPECT_EQ(move.context.sent.size(), 1U);  // the submit only: not retried
}

// --- Not ported here (rows 138-141 of the pre-triage list), see the report:
// the takeover fallback records (138, 139, 140) are the reference's audit
// events, which the engine does not emit; row 141 is covered in part by
// test_run_owner.cpp Simulation.AMotionNotStartedBecauseTheSimulationIsNotPlayingStopsItsGroups.

}  // namespace
}  // namespace manyforge::program_engine::test
