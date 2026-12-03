#include "cell_admission_command_codec.hpp"
#include "execution_host_engine_elements.hpp"
#include "execution_host_engine_facts.hpp"
#include "execution_host_planning_jobs.hpp"
#include "execution_host_simulation_requests.hpp"
#include "execution_host_responses.hpp"
#include <manyforge_core/tcp_selector_codec.hpp>

#include <iostream>
#include <stdexcept>

namespace manyforge::roboplan_backend::host_detail {
namespace {

namespace el = engine_link;
namespace ef = engine_facts;
using Object = CanonicalValue::Object;

void Emit(const std::string_view name, const std::string_view producer, const auto &frame) {
  std::cout << name << '\t' << producer << '\t' << el::EncodeFrame(frame) << '\n';
}

class FixtureSimulation final : public ISimulationRequests {
 public:
  SimulationRequestResult RequestReset() override { return {true, {}}; }
  SimulationRequestResult RequestState(const SimulationState state) override {
    return {state == SimulationState::kPaused, "expected paused"};
  }
  SimulationRequestResult RequestStep(const std::uint64_t steps) override {
    return {steps == 7U, "expected seven steps"};
  }
  SimulationRequestResult RequestEntityState(const SimulationEntityState &state) override {
    return {state.entity == "part" && state.frame_id == "world", "expected part in world"};
  }
};

void EmitRobotResetFixtures(core::OperationStateDTO operation, const core::StopEventId stop_id,
                            std::uint64_t &sequence) {
  constexpr std::uint64_t reset_request_id = 14U;
  const auto reset_key = core::ParseRequestKey("c0000000000000000000000000000b02").value();
  const core::OperationControlAcceptedDTO reset{
      reset_key, core::RequestReplayStatusDTO::kAcceptedNew, operation.operation_id, core::OperationRevision(4U),
      core::OperationControlKind::kReset, core::OperationRevision(5U), 180};
  const auto revision = reset.operation_revision_after_acceptance.value();
  Emit("robot_reset_accepted", "OperationControlResponseValue/AnswerOf",
       el::Accepted{++sequence, reset_request_id, std::get<Object>(
           engine_elements::AnswerOf(OperationControlResponseValue(reset, 21U)))});

  using Read = core::Result<core::OperationReadProjectionDTO>;
  operation.state = core::OperationStateKind::kStopped;
  operation.stop_event_id = stop_id;
  operation.operation_revision = reset.operation_revision_after_acceptance;
  core::OperationReadProjectionDTO projection{std::move(operation), true, reset, true};
  if (EngineControlEndValue(Read::Ok(projection), reset_key, revision).has_value())
    throw std::logic_error("a pending Reset must not generate a terminal fixture");
  const auto emit_reset = [&](const char *name, const Read &read) {
    Emit(name, "EngineControlEndValue",
         el::Result{++sequence, reset_request_id, EngineControlEndValue(read, reset_key, revision).value()});
  };
  projection.control_pending = false;
  emit_reset("robot_reset_retained", Read::Ok(projection));
  projection.resident = false;
  emit_reset("robot_reset_succeeded", Read::Ok(projection));
  projection.last_control->operation_revision_after_acceptance = core::OperationRevision(revision + 1U);
  emit_reset("robot_reset_superseded", Read::Ok(projection));
  emit_reset("robot_reset_unknown", Read::Err(
      {"missing_reference", "operation is not resident or retained", {{"reason", "operation_not_resident"}}}));
}

// BC-4: `read_manual_handover` with and without a held Program's proof.
void EmitManualHandoverFixtures(std::uint64_t &sequence) {
  constexpr std::uint64_t read_request_id = 15U;
  const auto key = core::ParseRequestKey("c0000000000000000000000000000b03").value();
  const core::ContentDigest digest("sha256:" + std::string(64U, 'a'));
  core::ResolvedManualControlAvailability availability;
  availability.available = false;
  availability.cleanup_required = true;
  availability.unavailable_reason = "program_hold_cleanup_required";
  availability.handover = core::ResolvedManualProgramHandover{
      core::ProgramRunExecutionCaptureDTO{core::CellAdmissionClaimGeneration(5U), core::ProgramRunNumber(7U),
                                          core::ProgramRevision("sha256:" + std::string(64U, 'b')),
                                          core::ProgramBindingId("sha256:" + std::string(64U, 'c')),
                                          core::RetainedBundleId("sha256:" + std::string(64U, 'd')),
                                          core::GraphRevision("sha256:" + std::string(64U, 'e')), {}},
      4U, {1U}};
  Emit("read_manual_handover_held", "ManualHandoverResponseValue/AnswerOf",
       el::Result{++sequence, read_request_id,
                  std::get<Object>(engine_elements::AnswerOf(ManualHandoverResponseValue(availability, digest, key)))});
  availability.available = true;
  availability.cleanup_required = false;
  availability.unavailable_reason.reset();
  availability.handover->producer_node_indices.clear();
  Emit("read_manual_handover_clear", "ManualHandoverResponseValue/AnswerOf",
       el::Result{++sequence, read_request_id,
                  std::get<Object>(engine_elements::AnswerOf(ManualHandoverResponseValue(availability, digest, key)))});
}

void Generate() {
  const core::OperationNumber operation_id(41U);
  const core::ProgramRunNumber run(7U);
  const core::StopEventId stop_id(2U);
  constexpr std::uint64_t submit_id = 1U;

  core::ProgramExecutionScopeStateDTO scope;
  scope.claim_generation = core::CellAdmissionClaimGeneration(5U);
  scope.program_run_id = run;
  scope.hold_revision = 4U;
  scope.held_nodes = {{0U, core::ProgramNodeHoldStateDTO::kReady},
                      {1U, core::ProgramNodeHoldStateDTO::kHeld},
                      {2U, core::ProgramNodeHoldStateDTO::kStopping},
                      {3U, core::ProgramNodeHoldStateDTO::kFaulted}};
  scope.stopped_by_rule_id = "part_lost";
  scope.program_held_nodes = {{1U, 0U}};

  core::StopStreamFactsDTO stream{core::ProgramRunHoldFactsDTO{run, scope.hold_revision},
                                  stop_id, 3U};
  core::StopEventStatusDTO stop;
  stop.event_id = stop_id;
  stop.request_key = core::ParseRequestKey("c0000000000000000000000000000b01").value();
  stop.requested = core::StopKind::kOperation;
  stop.applied = core::StopKind::kOperation;
  stop.accepted_at_ns = 100;
  stop.covered = {{operation_id, 1U, true, false, core::StopPhase::kStopping,
                   std::nullopt, false, false, std::nullopt}};

  core::OperationStateDTO operation{operation_id, core::OperationRevision(4U),
                                    core::ProgramBindingId("binding.fixture"), run,
                                    core::OperationStateKind::kExecuting, {}, 105,
                                    std::nullopt, std::nullopt};
  operation.state = core::OperationStateKind::kExecuting;
  core::KernelRecoveryAssessmentDTO assessment;
  assessment.assessment_revision = 6U;
  assessment.control_command_epoch = 3U;
  assessment.execution_id = 19U;
  assessment.execution_state = core::ExecutionState::kStopped;
  assessment.recovery_class = core::RecoveryClass::kOrdinaryOperatorStop;
  assessment.status = core::RecoveryAssessmentStatus::kActionRequired;
  assessment.stop_event_id = stop_id.value();
  assessment.stop_phase = "stopped";
  assessment.containing_stage_id = "controlled";
  assessment.backend_stop_confirmed = true;
  assessment.observed_state_available = true;
  assessment.observed_state_fresh = true;
  assessment.observed_state_at_rest = true;
  assessment.observed_state_measured = true;
  assessment.observed_state_sequence = 12U;
  assessment.observed_state_source_id = "mock.fixture";
  assessment.observed_state_valid_until_ns = 500;
  assessment.eligible_close = true;
  assessment.allowed_actions = {core::RecoveryAction::kCloseOperation,
                                core::RecoveryAction::kReplanFromStoppedState};
  assessment.evidence_refs = {"stop.fixture"};
  const auto recovery = RecoveryAssessmentValue(assessment);
  const auto participants = RecoveryParticipantsValue({
      {{operation_id, 1U}, core::ControllableComponentId("arm"), core::CommandTargetId("arm"),
       core::CapabilityId("execution.trajectory.execute"), core::ControlDomainId("arm_domain"),
       core::ControlBindingId("arm_binding"), std::nullopt, core::ControlRouteId("arm_route"),
       core::ActiveControlConfigurationId("arm_configuration"),
       core::ActiveControlConfigurationGeneration(11U), {core::ResourceId("arm_resource")}}});

  std::uint64_t sequence = 0;
  std::string_view variant = "pending";
  bool resident = true;
  bool available = true;
  const core::IoRuleStateFactDTO rule{core::InterruptPolicyId("part_lost"), core::IoGlobalRuleState::kTripped,
                                      12U, 109, {"machine.ready"}};
  const CanonicalValue deployment(Object{
      {"application_start_id", CanonicalValue("fixture-start")},
      {"active_publication_generation", CanonicalValue(8.0)},
      {"retained_bundle_id", CanonicalValue("bundle.fixture")},
      {"graph_revision", CanonicalValue("graph.fixture")}});
  const auto read_cell = [&]() -> std::optional<Object> {
    const auto latch = available ? core::CellLatch{false, {}}
                                 : core::CellLatch{true, {{"arm", core::CellLatchCauseKind::kFault, std::nullopt}}};
    return EngineCellFactValue({available, core::AdmissionGeneration(available ? 5U : 6U)},
                               CanonicalValue(CanonicalValue::Array{}),
                               {{"cell_latch", CellLatchValue(latch)},
                                {"component_states", CanonicalValue(CanonicalValue::Array{})},
                                {"rule_holds", RuleHoldsValue({})},
                                {"execution_blocks", CanonicalValue(CanonicalValue::Array{})}});
  };
  const auto read_rules = [&] {
    std::vector<std::pair<std::string, Object>> rows;
    if (available)
      rows.emplace_back(rule.rule_id.value(), EngineRuleStateValue(rule));
    return rows;
  };
  const auto read_capability = [&]() -> std::optional<Object> {
    if (available)
      return EngineResetPositionCapabilityValue(true, std::nullopt, deployment);
    return EngineResetPositionCapabilityValue(false, std::string("The execution host has no active composition"),
                                              CanonicalValue(nullptr));
  };
  const auto read_system_values = [&] {
    const core::TcpEntryReferenceDTO tcp{
        {core::ControllableComponentId("arm"), core::CommandTargetId("arm")},
        {core::ControllableComponentId("gripper"), core::FrameRoleId("tcp")}};
    return std::vector<ef::SubjectValue>{
        EngineActiveTcpFact(CanonicalValue("arm"),
                            available ? core::EncodeTcpEntryReference(tcp) : CanonicalValue(nullptr),
                            CanonicalValue(7.0), CanonicalValue(available ? 1.0 : 2.0)),
        EngineGraspLostFact(CanonicalValue("arm"), CanonicalValue("gripper"),
                           CanonicalValue("part"), CanonicalValue("loss.fixture"))};
  };
  const auto read_gripper_statuses = [&] {
    using Backend = ros2_control_execution::Ros2GripperCommandBackend;
    const Backend::GripperStatusIdentity identity{"gripper", "fixture-source", "fixture-revision",
                                                    "fixture-epoch", "fixture-configuration", 8U};
    return std::vector<ef::SubjectValue>{GripperStatusFact(
        {identity, "jaw", available ? core::GripperCommandState::kExecuting : core::GripperCommandState::kCompleted,
         available ? 4U : 5U, 9U, 6U, available ? std::nullopt : std::optional(true)})};
  };
  const auto read_operations = [&](const std::vector<std::uint64_t> &ids) {
    std::vector<std::pair<std::uint64_t, Object>> rows;
    if (!ids.empty()) {
      const bool stopped = operation.stop_event_id.has_value();
      rows.emplace_back(operation_id.value(), EngineOperationAssessmentValue(
                                                operation, resident, stopped ? &recovery : nullptr,
                                                stopped ? &participants : nullptr));
    }
    return rows;
  };
  ef::EngineFactPublisher publisher(
      ef::Source{read_cell,
                 [&] { return ef::RunScopeRead{run.value(), EngineRunScopeValue(scope, stream), stop_id.value()}; },
                 [&](std::uint64_t id) -> std::optional<Object> {
                   if (id != stop_id.value()) return std::nullopt;
                   return StopEventStatusValue(stop).as_object();
                 },
                 read_operations,
                 read_rules,
                 read_system_values,
                 [&] {
                   return EnginePlanningJobFactValues(PlanningJobsStreamValue(
                       {{"pick.fixture", true, available ? PlanningJobState::kPlanning : PlanningJobState::kDone, run}})
                                                          .as_array());
                 },
                 read_gripper_statuses, read_capability},
      ef::Sink{{}, {}, {},
               [&](std::string kind, Object subject, Object value) {
                 std::string name = kind;
                 if (kind == el::kFactSystemValue)
                   name += "_" + CanonicalValue(subject).find_object_member("kind")->as_string();
                 if (kind == el::kFactWatchMatched)
                   name += CanonicalValue(subject).find_object_member("request_id")->as_number() == 9.0 ? "_io" : "_rule";
                 if (kind == el::kFactValueSourceReady)
                   name += CanonicalValue(subject).find_object_member("program_run_id")->is_null() ? "_cell" : "_run";
                 name += "_" + std::string(variant);
                 const std::string_view producer =
                     kind == el::kFactRunScope ? "EngineRunScopeValue/EngineFactPublisher" :
                     kind == el::kFactOperationAssessment ? "EngineOperationAssessmentValue/EngineFactPublisher" :
                     kind == el::kFactCell ? "EngineCellFactValue/EngineFactPublisher" :
                     kind == el::kFactRuleState ? "EngineRuleStateValue/EngineFactPublisher" :
                     kind == el::kFactResetPositionCapability ? "EngineResetPositionCapabilityValue/EngineFactPublisher" :
                     kind == el::kFactSystemValue ? "EngineActiveTcpFact/EngineGraspLostFact/EngineFactPublisher" :
                     kind == el::kFactGripperStatus ? "GripperStatusFact/EngineFactPublisher" :
                     kind == el::kFactWatchMatched ? "EngineIoWatchMatchValue/EngineRuleWatchMatchValue/EngineFactPublisher" :
                     kind == el::kFactJob ? "EnginePlanningJobFactValues/EngineFactPublisher" :
                     kind == el::kFactValueSourceReady ? "EngineValueSourceReadyValue/EngineFactPublisher" :
                                                        "StopEventStatusValue/EngineFactPublisher";
                 Emit(name, producer, el::Fact{++sequence, std::move(kind), std::move(subject), std::move(value)});
                 return true;
               }});
  publisher.BindOperation(submit_id, operation_id.value());
  const core::IoSignalId signal_id{core::ControllableComponentId("plc"), "sensor"};
  const core::InterruptSourceId source_id("source.fixture");
  const core::IoSourceIncarnation incarnation("incarnation.fixture");
  const core::IoSignalSampleDTO sample{
      {signal_id, source_id, incarnation, 8U, core::IoSampleValidity::kValid, true, std::nullopt}, 100};
  const core::IoSignalDescriptorDTO descriptor{signal_id, source_id, core::IoSignalValueType::kBoolean,
      core::IoSignalDirection::kInput, core::IoSignalUpdateMode::kSampled, core::IoTransitionCapability::kCaptured,
      {core::IoFreshnessMode::kSampleAge, 300}, std::nullopt, core::IoSignalLivenessMode::kPeriodic};
  const core::IoSignalObservationDTO observation{
      descriptor, core::IoSignalAvailability::kFresh, sample, incarnation, {7U, source_id, 18U}, 0U, std::nullopt, 110};
  publisher.BindWatch(9U, [&] {
    return EngineIoWatchMatchValue({{"result", IoWatchResultValue({core::IoWatchState::kMatched, observation, sample})}});
  });
  publisher.BindWatch(10U, [&] { return EngineRuleWatchMatchValue(rule); });
  publisher.BindPlanningJob(11U, "pick.fixture");
  publisher.NoteValueSourcePending(0U, [] { return EngineValueSourceReadyValue(0U); });
  publisher.NoteValueSourcePending(run.value(), [&] { return EngineValueSourceReadyValue(run.value()); });
  publisher.RunOnce();

  variant = "settled";
  operation.state = core::OperationStateKind::kStopped;
  operation.stop_event_id = stop_id;
  stop.complete = true;
  stop.result = core::StopEventResult::kStopped;
  stop.covered.front().done = true;
  stop.covered.front().phase = core::StopPhase::kStopped;
  stop.completed_at_ns = 175;
  scope.held_nodes = {{0U, core::ProgramNodeHoldStateDTO::kReady},
                      {1U, core::ProgramNodeHoldStateDTO::kHeld}};
  core::execution_fact_marks().Post(core::kFactMarkAll);  // the sources changed (OD-456)
  publisher.RunOnce();

  variant = "retired";
  resident = false;
  available = false;
  auto tcp_cleared = EngineActiveTcpFact(CanonicalValue("arm"), CanonicalValue(),
                                         CanonicalValue(7.0), CanonicalValue(2.0));
  publisher.PushChange(el::kFactSystemValue, std::move(tcp_cleared.subject), std::move(tcp_cleared.value));
  core::execution_fact_marks().Post(core::kFactMarkAll);  // the sources changed (OD-456)
  publisher.RunOnce();

  core::ProgramExecutionSelectionAcceptedDTO accepted;
  accepted.state = scope;
  accepted.selected_node_indices = {2U, 3U};
  accepted.stop.event_id = stop_id;
  Emit("stop_program_selection_accepted", "ProgramSelectionAcceptedValue",
       el::Accepted{++sequence, 2U, {{"accepted", ProgramSelectionAcceptedValue(accepted, {"arm"})}}});
  Emit("stop_result_contained", "EngineStopResultValue",
       el::Result{++sequence, 2U, EngineStopResultValue(stop)});
  stop.result = core::StopEventResult::kSomeFailed;
  Emit("stop_result_uncontained", "EngineStopResultValue",
       el::Result{++sequence, 2U, EngineStopResultValue(stop)});
  Emit("motion_interrupted_resident", "EngineMotionEndValue",
       el::Result{++sequence, submit_id, EngineMotionEndValue(
           operation, OperationStateValue(operation), engine_elements::MotionOutcome("stopped", ""), "stopped", true)});
  Emit("motion_interrupted_retired", "EngineMotionEndValue",
       el::Result{++sequence, submit_id, EngineMotionEndValue(
           operation, OperationStateValue(operation), engine_elements::MotionOutcome("stopped", ""), "stopped", false)});
  operation.state = core::OperationStateKind::kCompleted;
  operation.stop_event_id.reset();
  Emit("motion_succeeded", "EngineMotionEndValue",
       el::Result{++sequence, submit_id, EngineMotionEndValue(
           operation, OperationStateValue(operation), engine_elements::MotionOutcome("completed", ""), "completed", true)});
  Emit("plan_pick_accepted", "PlanningJobValue",
       el::Accepted{++sequence, 11U, {{"planning_job", PlanningJobValue(
           {"pick.fixture", true, PlanningJobState::kAccepted, {}})}}});
  Emit("plan_place_failed", "PlanningJobValue",
       el::Result{++sequence, 11U, Object{{"planning_job", PlanningJobValue(
           {"place.fixture", false, PlanningJobState::kFailed, std::make_shared<CanonicalValue>(
               ErrorValue({"no_feasible_candidate", "no planning candidate", {}}))})}}});
  const auto emit_native_result = [&](const char *name, const char *producer, const CanonicalValue &response) {
    Emit(name, producer, el::Result{++sequence, submit_id, engine_elements::AnswerOf(response)});
  };
  emit_native_result("set_io_output_succeeded", "IoOutputWriteResponseValue/AnswerOf",
                     IoOutputWriteResponseValue({core::ActionOutcome::kSucceeded, std::nullopt}));
  emit_native_result("set_io_output_unknown", "IoOutputWriteResponseValue/AnswerOf",
                     IoOutputWriteResponseValue({core::ActionOutcome::kUnknown,
                         core::ActionError{"io_device_stalled", "the device has not settled", {}, {}}}));
  const TargetObservationQuery io_query{core::ProgramBindingId("binding-1"), {}, {}, {}, {},
                                         core::ProgramSignalReferenceDTO{signal_id.controllable_component_id, signal_id.name}};
  emit_native_result("query_target_io_fresh", "IoSignalResponseValue/AnswerOf",
                     IoSignalResponseValue(io_query, observation, "query_target"));
  auto stale = observation;
  stale.availability = core::IoSignalAvailability::kStale;
  emit_native_result("query_target_io_stale", "IoSignalResponseValue/AnswerOf",
                     IoSignalResponseValue(io_query, stale, "query_target"));
  Emit("open_run_with_scope", "EngineOpenRunValue",
       el::Result{++sequence, 13U, EngineOpenRunValue(
           run.value(), scope.claim_generation,
           {run.value(), EngineRunScopeValue(scope, stream), stop_id.value()})});
  Emit("open_run_waits_for_scope", "EngineOpenRunValue",
       el::Result{++sequence, 13U, EngineOpenRunValue(run.value(), scope.claim_generation, {})});

  core::KernelRecoveryActionResultDTO action{stop.request_key, core::RecoveryAction::kCloseOperation,
                                            true, assessment, {}};
  emit_native_result("apply_operation_recovery_accepted", "ApplyOperationRecoveryResponseValue/AnswerOf",
                     ApplyOperationRecoveryResponseValue(action));
  action.accepted = false;
  action.error = core::ErrorDTO{"recovery_rejected", "request was superseded", {}};
  emit_native_result("apply_operation_recovery_refused", "ApplyOperationRecoveryResponseValue/AnswerOf",
                     ApplyOperationRecoveryResponseValue(action));
  core::CellAdmissionClaimIntentDTO claim;
  claim.claim_kind = core::CellAdmissionClaimKindDTO::kProgramCycle;
  claim.owner_role = core::ApplicationRole::kProgramRunner;
  claim.owner_transaction_id = run;
  claim.request_key = stop.request_key;
  claim.expected_admission_generation = core::AdmissionGeneration(5U);
  claim.program_cycle_evidence = core::ProgramCycleAdmissionEvidenceDTO{
      core::ProgramRevision("draft.fixture"), core::ProgramRevision("applied.fixture")};
  emit_native_result("cell_admission_acquire_claim", "CellAdmissionResponseValue/AnswerOf",
                     detail::CellAdmissionResponseValue("cell_admission_acquire",
                         core::CellAdmissionClaimDTO{claim, scope.claim_generation, core::AdmissionGeneration(5U), 120}));
  emit_native_result("cell_admission_release", "CellAdmissionResponseValue/AnswerOf",
                     detail::CellAdmissionResponseValue("cell_admission_release",
                         core::AuthoringAdmissionDTO{true, core::AdmissionGeneration(6U)}));

  FixtureSimulation simulation;
  const auto emit_simulator = [&](const char *name, std::string_view command, const Object &members,
                                  std::stop_token token = {}) {
    Emit(name, "ServeSimulationRequest",
         el::Result{++sequence, 12U, engine_elements::ServeSimulationRequest(&simulation, command, members, token)});
  };
  emit_simulator("simulation_reset_succeeded", "simulation_reset", {});
  emit_simulator("simulation_set_state_succeeded", "simulation_set_state", {{"state", CanonicalValue("paused")}});
  emit_simulator("simulation_step_succeeded", "simulation_step", {{"steps", CanonicalValue(7.0)}});
  emit_simulator("simulation_step_failed", "simulation_step", {{"steps", CanonicalValue(8.0)}});
  emit_simulator("simulation_set_entity_pose_succeeded", "simulation_set_entity_pose",
                 {{"entity", CanonicalValue("part")},
                  {"pose", CanonicalValue(Object{
                      {"frame_id", CanonicalValue("world")},
                      {"position_m", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0),
                          CanonicalValue(0.1), CanonicalValue(0.2)})},
                      {"orientation_xyzw", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0),
                          CanonicalValue(0.0), CanonicalValue(0.0), CanonicalValue(1.0)})}})}});
  std::stop_source cancelled;
  cancelled.request_stop();
  emit_simulator("simulation_reset_interrupted", "simulation_reset", {}, cancelled.get_token());

  const auto error = engine_elements::HostRefusal("operation_effect_in_flight", "a Stop is settling",
                                                 {{"effect_disposition", CanonicalValue("known_no_effect")}});
  Emit("host_refusal", "HostRefusal", el::Result{++sequence, 2U, error});
  EmitRobotResetFixtures(operation, stop_id, sequence);
  EmitManualHandoverFixtures(sequence);
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail

int main() {
  try {
    manyforge::roboplan_backend::host_detail::Generate();
    return std::cout ? 0 : 1;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
