#include "native_stop_qualification_fixture.hpp"
#include "resolved_stop_base_plan_fixture.hpp"

#include <gtest/gtest.h>

#include <sys/types.h>
#include <unistd.h>

#include <manyforge_core/execution_port_participant.hpp>
#include <manyforge_core/motion_interrupt/stop_profile_mapper.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/testing/addressed_request_fixtures.hpp>
#include <manyforge_core/testing/fake_execution_port.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/types/prepared_execution.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

namespace fixture = qualification_fixture;

[[nodiscard]] std::string Digest(const char digit) {
  return "sha256:" + std::string(64U, digit);
}

// The qualification binding with the content-addressed revisions a made Stop
// plan carries (its runtime target, Program revision and binding).
[[nodiscard]] core::RuntimeParticipantBinding
seam_binding(bool distinct_compiled_joint_names = false) {
  auto value = fixture::make_binding(distinct_compiled_joint_names).value();
  value.program_revision = core::ProgramRevision(Digest('0'));
  value.program_binding_id = core::ProgramBindingId(Digest('1'));
  value.control_path->provider_manifest_revision =
      core::ProviderManifestRevision(Digest('2'));
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok())
    throw std::logic_error(sealed.error().code);
  return std::move(sealed.value());
}

// A Stop stage refers to its plan; a test that varies the plan gives the
// stage a changed copy.
template <typename Mutation>
void MutatePlan(core::ResolvedParticipantStopStageDTO &stage,
                Mutation &&mutate) {
  auto plan = *stage.participant_stop_plan;
  mutate(plan);
  stage.participant_stop_plan =
      std::make_shared<const core::PreparedParticipantStopPlanDTO>(
          std::move(plan));
}

// Motion-rest evidence from the binding's predicted state authority.
[[nodiscard]] core::ResolvedStopEvidenceRequirementDTO
motion_rest_evidence(std::string evidence_id,
                     const core::ProviderContractRefDTO &contract,
                     core::ResolvedStopRuntimeTargetDTO target,
                     const core::RuntimeControlPathDTO &path) {
  target.endpoint_role_id = core::EndpointRoleId("state");
  target.logical_endpoint_symbol = "state";
  return {core::StopEvidenceRequirementDTO{
              core::StopEvidenceItemId(std::move(evidence_id)),
              core::StopEvidenceRequirementKind::kMotionRest, contract,
              std::nullopt,
              core::StopEvidenceSourceRequirementDTO{
                  core::StopEvidenceSourceKind::kBindingStateAuthority,
                  100'000'000,
                  core::EndpointRoleId("state"),
                  {core::StateAuthorityClass::kPredicted}},
              core::StopEvidenceObservationDTO{
                  core::StopEvidenceObservationKind::kPostCommandDwell,
                  10'000'000}},
          core::ResolvedStopEvidenceSourceDTO{
              core::StopEvidenceSourceKind::kBindingStateAuthority,
              std::move(target), path.state_authority_id,
              path.state_authority_class, std::nullopt}};
}

[[nodiscard]] core::ResolvedParticipantStopStageDTO direct_stage_fixture() {
  const core::OperationNumber operation_id(905U);
  const core::OperationRevision operation_revision(1U);
  const core::OperationParticipantId participant_id{core::OperationNumber(905U), 1U};
  const auto binding = seam_binding();
  const auto &value = binding.value();
  const auto &path = *value.control_path;
  std::vector<core::ResourceId> resources;
  resources.reserve(value.resources.size());
  for (const auto &resource : value.resources) {
    resources.push_back(resource.resource_id);
  }
  std::sort(resources.begin(), resources.end());
  core::ResolvedStopRuntimeTargetDTO target{
      path.provider_instance_id,
      path.provider_manifest_id,
      path.provider_manifest_revision,
      path.provider_runtime_unit_id,
      core::ProductId("product.native"),
      core::ProductContractId("product.contract.native"),
      core::ProductContractRevision(Digest('3')),
      core::ContentDigest(Digest('4')),
      path.provider_runtime_epoch,
      path.provider_runtime_epoch,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt};
  core::ResolvedStopEscalationStageDTO resolved_command{
      0U,
      core::StopEscalationStageId("stage.cancel"),
      core::StopEscalationStageKind::kNominal,
      core::ContainmentGranularity::kResource,
      core::StopContainmentCommandDTO{
          core::StopContainmentCommandKind::kControllerGoalCancel, std::nullopt,
          std::nullopt},
      std::nullopt,
      core::ResolvedStopCommandQualificationDTO{},
      target,
      core::ResolvedStopResourceContainmentScopeDTO{path.activation_set_id,
                                                    resources},
      core::StopEvidenceConjunction::kAllOf,
      {core::ResolvedStopEvidenceRequirementDTO{
          core::StopEvidenceRequirementDTO{
              core::StopEvidenceItemId("goal.terminal"),
              core::StopEvidenceRequirementKind::kControllerGoalTerminal,
              std::nullopt, std::nullopt,
              core::StopEvidenceSourceRequirementDTO{
                  core::StopEvidenceSourceKind::kControllerGoalStatus,
                  100'000'000,
                  std::nullopt,
                  {}},
              core::StopEvidenceObservationDTO{
                  core::StopEvidenceObservationKind::kPostCommandSample,
                  std::nullopt}},
          core::ResolvedStopEvidenceSourceDTO{
              core::StopEvidenceSourceKind::kControllerGoalStatus, target,
              std::nullopt, std::nullopt, std::nullopt}}}};
  core::PreparedParticipantStopPlanDTO plan{
      core::ContentDigest("plan.digest"),
      core::ResolvedStopBasePlanId("base.plan"),
      operation_id,
      operation_revision,
      participant_id,
      value.program_revision,
      value.program_binding_id,
      core::ProgramRunNumber(106U),
      std::nullopt,
      core::ParticipantStopProfilePurposeDTO::kOrdinary,
      std::nullopt,
      {core::PreparedStopStageCommandDTO{std::move(resolved_command),
                                         std::nullopt, std::nullopt}}};
  return core::ResolvedParticipantStopStageDTO{
      core::StopEventId(1000U),
      operation_id,
      operation_revision,
      participant_id,
      core::ControllerGoalId{core::OperationNumber(901U), 1U, 1U},
      value.controllable_component_id,
      value.command_target_id,
      value.capability_id,
      path.control_domain_id,
      path.control_domain_revision,
      path.control_binding_id,
      path.control_binding_revision,
      path.active_control_configuration_id,
      path.active_control_configuration_generation,
      path.controller_topology_id,
      path.topology_revision,
      path.control_route_id,
      std::nullopt,
      std::nullopt,
      path.provider_runtime_epoch,
      resources,
      core::ContainmentGranularity::kResource,
      path.stop_evidence_policy_id,
      path.stop_evidence_policy_revision,
      std::make_shared<const core::PreparedParticipantStopPlanDTO>(
          std::move(plan)),
      0U};
}

[[nodiscard]] core::ResolvedParticipantStopStageDTO
controlled_stage_fixture(double jerk_limit = 1'000'000.0) {
  auto stage = direct_stage_fixture();
  const auto binding = seam_binding();
  const auto &value = binding.value();
  const auto &path = *value.control_path;
  const core::ProviderContractRefDTO contract{
      core::ProviderContractRoleId("stop_contract"),
      core::SchemaId(std::string(core::kMotionControlledStopContractSchemaId)),
      core::SchemaRevision(
          std::string(core::kMotionControlledStopContractSchemaRevision))};
  core::JsonValueDTO::Array limits;
  for (const auto &resource : value.resources) {
    limits.emplace_back(core::JsonObjectDTO{
        {"resource_id", core::JsonValueDTO{resource.resource_id.value()}},
        {"max_deceleration",
         core::JsonValueDTO{core::JsonObjectDTO{
             {"coordinate_kind", core::JsonValueDTO{"angular_rad_s2"}},
             {"value_rad_s2", core::JsonValueDTO{4.0}},
         }}},
        {"max_jerk",
         core::JsonValueDTO{core::JsonObjectDTO{
             {"coordinate_kind", core::JsonValueDTO{"angular_rad_s3"}},
             {"value_rad_s3", core::JsonValueDTO{jerk_limit}},
         }}},
        {"settle_velocity_threshold",
         core::JsonValueDTO{core::JsonObjectDTO{
             {"coordinate_kind", core::JsonValueDTO{"angular_rad_s"}},
             {"value_rad_s", core::JsonValueDTO{0.01}},
         }}},
    });
  }
  core::JsonObjectDTO parameters{
      {"stop_mode", core::JsonValueDTO{"soft_on_path"}},
      {"jerk_limits_enabled", core::JsonValueDTO{true}},
      {"deceleration_time_s", core::JsonValueDTO{1.0}},
      {"per_resource_limits", core::JsonValueDTO{std::move(limits)}},
      {"allow_natural_completion_on_short_path", core::JsonValueDTO{true}},
  };
  MutatePlan(stage, [&](core::PreparedParticipantStopPlanDTO &plan) {
    auto &prepared = plan.stage_commands.front();
    auto &command = prepared.resolved_stage;
    command.stop_escalation_stage_id =
        core::StopEscalationStageId("motion_controlled_stop");
    command.containment_command = core::StopContainmentCommandDTO{
        core::StopContainmentCommandKind::kMotionControlledStop, contract,
        std::nullopt};
    command.default_contract_parameters = parameters;
    command.evidence_requirements = {motion_rest_evidence(
        "controlled.rest", contract, command.command_target, path)};
    prepared.validated_contract_parameters = std::move(parameters);
    prepared.parameter_source =
        core::StopStageParameterSourceDTO::kDeploymentDefault;
  });
  return stage;
}

/// The Kernel's per-robot Stop-time values at the Stop request: a
/// controlled stage carries its own profile deadline, nothing else is shared.
[[nodiscard]] core::RemainingStopBudgetDTO
remaining_budget(const core::ResolvedParticipantStopStageDTO &stage) {
  core::RemainingStopBudgetDTO budget{stage.stop_event_id, 0, std::nullopt};
  const auto &command =
      stage.participant_stop_plan->stage_commands.at(stage.stage_index);
  if (command.resolved_stage.containment_command.command_kind ==
          core::StopContainmentCommandKind::kMotionControlledStop &&
      command.validated_contract_parameters.has_value()) {
    budget.remaining_controlled_deadline_ns =
        core::controlled_stop_deadline_from_contract_parameters(
            *command.validated_contract_parameters);
  }
  return budget;
}

// The software-hard floor every made Stop plan ends with.
void append_software_hard_floor(core::PreparedParticipantStopPlanDTO &plan) {
  const auto binding = seam_binding();
  const auto &path = *binding.value().control_path;
  const core::ProviderContractRefDTO contract{
      core::ProviderContractRoleId("software_hard_stop"),
      core::SchemaId("manyforge.value_schema.provider_contract.empty.v1"),
      core::SchemaRevision(
          "sha256:"
          "fb466dd341076cbdb6fc97558ad28bc46032d25daaf4d4bb9d548bf642b83270")};
  auto command = plan.stage_commands.front().resolved_stage;
  command.stage_index = plan.stage_commands.size();
  command.stop_escalation_stage_id =
      core::StopEscalationStageId("software_hard");
  command.stage_kind = core::StopEscalationStageKind::kSoftwareHard;
  command.containment_command = {
      core::StopContainmentCommandKind::kRegistered, contract,
      core::RegisteredStopCommandKindId("manyforge.stop.software_hard")};
  command.default_contract_parameters = core::JsonObjectDTO{};
  command.command_qualification = {};
  command.command_qualification.stop_action_class =
      core::StopActionClass::kSoftwareHard;
  command.evidence_requirements = {
      motion_rest_evidence("hard.rest", contract, command.command_target, path)};
  plan.stage_commands.push_back(core::PreparedStopStageCommandDTO{
      std::move(command), core::JsonObjectDTO{},
      core::StopStageParameterSourceDTO::kDeploymentDefault});
}

[[nodiscard]] core::ResolvedParticipantStopStageDTO
software_hard_stage_fixture() {
  auto stage = controlled_stage_fixture();
  MutatePlan(stage, append_software_hard_floor);
  stage.stage_index = 1U;
  return stage;
}

// Controlled arm stage requiring fresh reference rest and exact goal-terminal
// observation, with an explicit natural-completion policy.
[[nodiscard]] core::ResolvedParticipantStopStageDTO
controlled_stage_with_goal_terminal(bool allow_natural_completion) {
  auto stage = controlled_stage_fixture();
  MutatePlan(stage, [&](core::PreparedParticipantStopPlanDTO &plan) {
    auto &prepared = plan.stage_commands.front();
    auto &parameters = *prepared.validated_contract_parameters;
    parameters["allow_natural_completion_on_short_path"] =
        core::JsonValueDTO{allow_natural_completion};
    prepared.resolved_stage.default_contract_parameters = parameters;
    prepared.resolved_stage.evidence_requirements.push_back(
        direct_stage_fixture()
            .participant_stop_plan->stage_commands.front()
            .resolved_stage.evidence_requirements.front());
  });
  return stage;
}

// The participant's prepared plan, made the only way a plan is verified
// (OD-497 (31) K3): the stage's rows as a made base plan, then a made
// participant Stop plan. The base plan's own identities are the Core reference
// fixture's; only its rows reach the participant.
[[nodiscard]] core::VerifiedParticipantStopPlan
made_plan(const core::ResolvedParticipantStopStageDTO &stage) {
  const auto binding = seam_binding();
  const auto &path = *binding.value().control_path;
  auto base = core::stop_base_plan_fixture::Candidate();
  base.activation_set_id = path.activation_set_id;
  base.containment_granularity = core::ContainmentGranularity::kResource;
  base.escalation_stages.clear();
  for (const auto &command : stage.participant_stop_plan->stage_commands)
    base.escalation_stages.push_back(command.resolved_stage);
  const auto made_base = core::MakeResolvedStopBasePlan(std::move(base));
  if (!made_base.ok())
    throw std::logic_error(core::ErrorJson(made_base.error()));
  // The retained settle thresholds equal the fixture's controlled defaults.
  std::vector<core::HardStopResourceLimitDTO> retained_limits;
  for (const auto &resource : binding.value().resources)
    retained_limits.push_back(
        {resource.resource_id,
         core::CoordinateVelocityDTO{core::AngularVelocityDTO{0.01}}});
  const auto &plan = *stage.participant_stop_plan;
  auto made = core::MakePreparedParticipantStopPlan(
      made_base.value(),
      {plan.operation_id, plan.operation_revision, plan.participant_id,
       plan.program_revision, plan.program_binding_id, plan.program_run_id,
       plan.participant_stop_profile, plan.participant_stop_profile_purpose,
       plan.motion_interrupt_scope_id,
       core::MotionInterruptNodeCategory::kGeneric},
      binding.value().resources, retained_limits);
  if (!made.ok())
    throw std::logic_error(core::ErrorJson(made.error()));
  return std::move(made.value());
}

// A stage a Core participant prepared: its plan completed with the
// software-hard floor and made, so the stage refers to the participant's plan
// as the Kernel's stages do (K2).
[[nodiscard]] core::ResolvedParticipantStopStageDTO
prepared_stage(core::ResolvedParticipantStopStageDTO stage) {
  if (stage.participant_stop_plan->stage_commands.back()
          .resolved_stage.stage_kind !=
      core::StopEscalationStageKind::kSoftwareHard)
    MutatePlan(stage, append_software_hard_floor);
  stage.participant_stop_plan = made_plan(stage).shared();
  return stage;
}

// Core unit seam. The port scripts controller facts; it contains no motion,
// braking, scale, or Stop policy. Production Core owns all those decisions.
class CoreStopSeam final {
public:
  using Port = core::testing::FakeExecutionPort;
  CoreStopSeam()
      : binding(seam_binding(true)),
        trajectory(fixture::trajectory(binding, 5.0)),
        port(std::make_shared<Port>()) {
    clock.set(1'000'000'000);
    core::ExecutionLaneFactsDTO facts;
    facts.joint_names = trajectory.joint_names;
    facts.supports_scale = true;
    facts.has_measured_velocity = true;
    facts.state_rate_hz = 100.0;
    facts.feedback_rate_hz = 100.0;
    facts.controller_update_rate_hz = 100.0;
    port->SetLaneFacts(facts);
    config.resources = binding.value().resources;
    config.trip_authority = core::StateAuthorityClass::kCommanded;
    config.stop_traj_delta_s = 0.05;
    config.sample_period_s = 0.01;
    config.replacement_start_allowance_s = 0.02;
    config.hard_stop_completion_timeout_ns = 1'000'000'000;
    for (const auto &name : trajectory.joint_names)
      config.max_deceleration_on_cancel_rad_s2.emplace(name, 4.0);
    helper = std::make_unique<core::ParticipantStopStageHelper>(
        *port, clock,
        core::StopStageWaiter{[] { return core::WakeGeneration{}; },
        [this](core::WakeGeneration, core::TimePoint deadline, const std::stop_token &) {
          Tick(deadline);
        }, {}},
        [this](auto) -> std::optional<double> { return frozen; }, config);
  }

  void Tick(core::TimePoint deadline) {
    clock.advance(std::max<core::Duration>(
        1, std::min<core::Duration>(10'000'000, deadline - clock.now())));
    ++ticks;
    if (on_tick)
      on_tick();
  }

  static core::ControllerGoalId
  Key(const core::ResolvedParticipantStopStageDTO &stage) {
    return {stage.controller_goal_id};
  }

  void Executing(const core::ControllerGoalId &key) {
    core::ExecutionGoalObservationDTO observation;
    observation.key = key;
    observation.binding_epoch = core::ExecutionBindingEpoch(1U);
    observation.phase = core::ExecutionGoalPhase::kExecuting;
    observation.mechanism_goal_id =
        core::testing::TestMechanismGoalId(key.generation);
    core::ExecutionGoalFeedbackDTO feedback;
    feedback.source_stamp_ns = clock.now() - 1;
    feedback.local_receipt_stamp_ns = clock.now() - 1;
    observation.latest_feedback = feedback;
    port->SetGoal(std::move(observation));
  }

  void Bind(const core::ResolvedParticipantStopStageDTO &stage) {
    const auto &target = stage.participant_stop_plan->stage_commands.front()
                             .resolved_stage.command_target;
    Executing(Key(stage));
    helper->BindDispatchedGoal(
        {Key(stage),
         trajectory,
         stage.operation_id,
         stage.operation_revision,
         stage.participant_id,
         stage.controllable_component_id,
         stage.command_target_id,
         stage.capability_id,
         stage.control_domain_id,
         stage.control_domain_revision,
         stage.control_binding_id,
         stage.control_binding_revision,
         stage.controller_topology_id,
         stage.topology_revision,
         stage.control_route_id,
         stage.active_control_configuration_id,
         stage.active_control_configuration_generation,
         {target.provider_instance_id, target.provider_manifest_id,
          target.provider_manifest_revision, target.runtime_unit_id,
          target.provider_runtime_epoch},
         stage.resources,
         stage.stop_evidence_policy_id,
         stage.stop_evidence_policy_revision,
         {stage.participant_stop_plan}},
        std::make_shared<core::ExecutionSampleAssociation>(
            core::ExecutionBindingEpoch(1U), port->ReadSample(), clock.now()),
        BoundCancel());
  }

  // A dispatched goal carries its owning execution identity, as the Kernel
  // dispatch does.
  static std::shared_ptr<core::GoalCancelAttempt> BoundCancel() {
    auto cancel = std::make_shared<core::GoalCancelAttempt>();
    cancel->execution_id = 1U;
    return cancel;
  }

  void
  Sample(double cursor, const std::vector<double> &position,
         const std::vector<double> &reference_velocity,
         std::optional<std::vector<double>> measured_velocity = std::nullopt,
         std::optional<core::TimePoint> source_stamp = std::nullopt) {
    core::ExecutionControllerSampleDTO sample;
    sample.source_stamp_ns = source_stamp.value_or(clock.now());
    sample.local_receipt_stamp_ns = clock.now();
    sample.local_receipt_count = core::ExecutionReceiptCount(++receipts);
    sample.binding_epoch = core::ExecutionBindingEpoch(1U);
    sample.cursor_s = cursor;
    sample.applied_factor = frozen;
    sample.reference_positions_rad = position;
    sample.command_positions_rad = position;
    sample.measured_positions_rad = position;
    sample.reference_velocities_rad_s = reference_velocity;
    sample.reference_accelerations_rad_s2 =
        std::vector<double>(position.size(), 0.0);
    sample.measured_velocities_rad_s =
        measured_velocity.value_or(reference_velocity);
    sample.error_positions_rad = std::vector<double>(position.size(), 0.0);
    port->SetSample(std::move(sample));
  }

  void PathSample(double cursor) {
    const auto sampled = core::sample_trajectory(trajectory, cursor);
    if (!sampled.ok())
      throw std::logic_error(sampled.error().code);
    Sample(cursor, sampled.value().positions_rad,
           sampled.value().velocities_rad_s);
    auto sample = *port->ReadSample();
    sample.reference_accelerations_rad_s2 =
        sampled.value().accelerations_rad_s2;
    port->SetSample(std::move(sample));
  }

  template <class Call> std::vector<Call> Calls() const {
    std::vector<Call> result;
    for (const auto &command : port->commands())
      if (const auto *call = std::get_if<Call>(&command))
        result.push_back(*call);
    return result;
  }

  void CompleteReplacement(std::size_t finish_tick = 100U) {
    auto count = std::make_shared<std::size_t>(0U);
    on_tick = [this, finish_tick, count] {
      const auto calls = Calls<Port::ReplaceCall>();
      if (calls.empty())
        return;
      const auto &call = calls.back();
      ++*count;
      if (*count == 1U) {
        Executing(call.next_key);
        port->FinishGoal(call.active_key,
                         core::ExecutionGoalResult::kPreemptedBy, call.next_key,
                         clock.now());
      }
      const auto &endpoint = call.trajectory.waypoints.back();
      Sample(0.01 * static_cast<double>(*count), endpoint.positions_rad,
             std::vector<double>(endpoint.positions_rad.size(), 0.0));
      if (*count == finish_tick)
        port->FinishGoal(call.next_key, core::ExecutionGoalResult::kSucceeded,
                         std::nullopt, clock.now());
    };
  }

  core::RuntimeParticipantBinding binding;
  core::TrajectoryDTO trajectory;
  std::shared_ptr<Port> port;
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  core::StopStageHelperConfig config;
  std::unique_ptr<core::ParticipantStopStageHelper> helper;
  std::function<void()> on_tick;
  double frozen{1.0};
  std::size_t ticks{};
  std::uint64_t receipts{};
};

// Backend-validated prepared DTO for the actual Core participant unit seam.
// This is not compiler/sealed-bundle/ROS-controller qualification.
core::PreparedOperationParticipantDTO
CorePreparedParticipant(const CoreStopSeam &world,
                        const core::ResolvedParticipantStopStageDTO &stage) {
  const auto &binding = world.binding.value();
  const auto &path = *binding.control_path;
  auto request = core::testing::make_test_plan_request(
      "move.core-seam", core::ResolvedJointGoalDTO{},
      world.trajectory.joint_names);
  request.operation_id = stage.operation_id;
  request.participant_id = stage.participant_id;
  request.program_revision = binding.program_revision;
  request.program_binding_id = binding.program_binding_id;
  request.program_run_id = stage.participant_stop_plan->program_run_id;
  request.controllable_component_id = binding.controllable_component_id;
  request.component_type_id = binding.component_type_id;
  request.component_type_revision = binding.component_type_revision;
  request.command_target_id = binding.command_target_id;
  request.capability_id = binding.capability_id;
  request.capability_definition_revision =
      binding.capability_definition_revision;
  request.control_domain_id = path.control_domain_id;
  request.control_domain_revision = path.control_domain_revision;
  request.control_binding_id = path.control_binding_id;
  request.control_binding_revision = path.control_binding_revision;
  request.control_interface_contract_id = path.control_interface_contract_id;
  request.control_interface_revision = path.control_interface_revision;
  request.controller_topology_id = path.controller_topology_id;
  request.topology_revision = path.topology_revision;
  request.control_route_id = path.control_route_id;
  request.activation_set_id = path.activation_set_id;
  request.active_control_configuration_id =
      path.active_control_configuration_id;
  request.active_control_configuration_generation =
      path.active_control_configuration_generation;
  request.provider_instance_id = path.provider_instance_id;
  request.provider_manifest_id = path.provider_manifest_id;
  request.provider_manifest_revision = path.provider_manifest_revision;
  request.provider_runtime_epoch = path.provider_runtime_epoch;
  request.resources = stage.resources;
  const auto &planner = binding.supporting_capability_provider_paths.front();
  request.planner_capability_binding = {
      planner.capability_id,
      planner.capability_definition_revision,
      planner.capability_provider_binding_id,
      planner.capability_provider_binding_revision,
      planner.provider_instance_id,
      planner.provider_manifest_id,
      planner.provider_manifest_revision,
      planner.provider_runtime_unit_id,
      planner.provider_runtime_epoch};
  const fixture::StateChannel initial(world.binding);
  const auto state = initial.current_controlled_state();
  if (!state.ok())
    throw std::logic_error(state.error().code);
  request.start_state = state.value();
  const auto digest = core::ContentDigest("sha256:" + std::string(64U, 'a'));
  core::PreparedMotionExecutionDTO motion{
      core::MoveId("move.core-seam"),
      request,
      world.trajectory,
      state.value(),
      {{world.trajectory, std::nullopt,
        request.projection_binding.projection_revision},
       0U,
       request.planner_capability_binding},
      {core::ValidationRevision("validation.core-seam"),
       core::ValidationResultDTO{true, std::nullopt},
       core::CollisionWorldRevision{1U, digest.value()},
       core::CollisionPolicyRevision{1U, digest.value()},
       core::CollisionDecision{}},
      {},
      std::nullopt,
      1.0,
      {},
      10.0};
  std::vector<core::ControllerInterfaceInstanceDTO> interfaces;
  for (const auto &resource : stage.resources)
    interfaces.push_back({resource, "position"});
  auto stop_plan = made_plan(stage);
  if (!stop_plan.matches(stage.participant_stop_plan))
    throw std::logic_error("Core seam stage does not refer to a made plan");
  return core::PreparedOperationParticipantDTO{
      digest,
      stage.operation_id,
      stage.operation_revision,
      stage.participant_id,
      binding.program_revision,
      binding.program_binding_id,
      stage.participant_stop_plan->program_run_id,
      binding.retained_bundle_id,
      binding.graph_revision,
      binding.controllable_component_id,
      core::ComponentLifecycleGeneration(1U),
      binding.component_type_id,
      binding.component_type_revision,
      binding.command_target_id,
      binding.capability_id,
      binding.capability_definition_revision,
      binding.model_bindings,
      binding.frame_bindings,
      path.control_domain_id,
      path.control_domain_revision,
      path.control_binding_id,
      path.control_binding_revision,
      path.control_interface_contract_id,
      path.control_interface_revision,
      path.controller_topology_id,
      path.topology_revision,
      path.control_route_id,
      path.activation_set_id,
      {path.provider_instance_id, path.provider_manifest_id,
       path.provider_manifest_revision, path.provider_runtime_unit_id,
       path.provider_runtime_epoch},
      std::nullopt,
      stage.resources,
      core::PreparedParticipantFocusedPortDTO{path.provider_runtime_unit_id},
      interfaces,
      interfaces,
      path.active_control_configuration_id,
      path.active_control_configuration_generation,
      binding.runtime_unit_epochs,
      path.stop_evidence_policy_id,
      path.stop_evidence_policy_revision,
      std::move(stop_plan),
      std::move(motion),
      std::nullopt};
}

class CoreParticipantSeam final {
public:
  // `generation_wake`: the participant waits on a real `GenerationWake`
  // (production's report wake) instead of advancing the fake clock.
  explicit CoreParticipantSeam(bool generation_wake = false)
      : publication(
            world.trajectory.joint_names,
            {{core::ObservedRobotStateSourceKind::kCommandedState, "core-seam",
              core::ObservedRobotStateAuthorityProfile::kCommandedSimulation,
              0}}) {
    core::ExecutionPortParticipantConfig config;
    config.stop = world.config;
    config.late_cycle_margin_s = 0.5;
    participant = std::make_unique<core::ExecutionPortParticipant>(
        world.binding, world.port, world.clock, world.scheduler,
        generation_wake
            ? core::StopStageWaiter{[this] { return wake.Generation(); },
                                    [this](core::WakeGeneration seen, core::TimePoint deadline,
                                           const std::stop_token &stop) {
                                      // Only waits without a limit block here.
                                      if (deadline == core::kNoWaitDeadline)
                                        waiter_thread.store(::gettid());
                                      (void)wake.WaitAfter(
                                          seen,
                                          deadline == core::kNoWaitDeadline
                                              ? std::nullopt
                                              : std::optional{std::chrono::steady_clock::now()},
                                          stop);
                                    },
                                    [this] { wake.Notify(); }}
            : core::StopStageWaiter{[] { return core::WakeGeneration{}; },
                                    [this](core::WakeGeneration, core::TimePoint deadline,
                                           const std::stop_token &) { world.Tick(deadline); },
                                    {}},
        core::ExecutionPortParticipantStateAuthority{
            &publication, [] { return core::Result<void>::Ok(); }},
        config);
  }

  core::ExecutionHandle
  Start(const core::ResolvedParticipantStopStageDTO &stage,
        std::uint64_t execution_id = 1U) {
    const auto prepared = CorePreparedParticipant(world, stage);
    const auto result = participant->Prepare(prepared, execution_id);
    if (result.state != core::PrepareParticipantResultStateDTO::kPrepared)
      throw std::logic_error(result.error ? result.error->code
                                          : "Core Prepare rejected");
    auto handle = participant->Dispatch(prepared, stage.controller_goal_id);
    if (handle.get_snapshot().state == core::ExecutionState::kFailed)
      throw std::logic_error(handle.get_snapshot().error->code);
    world.Executing(CoreStopSeam::Key(stage));
    return handle;
  }

  CoreStopSeam world;
  core::ObservedRobotStatePublication publication;
  core::GenerationWake wake;
  // The thread of the latest wait without a limit, recorded as it parks.
  std::atomic<pid_t> waiter_thread{0};
  std::unique_ptr<core::ExecutionPortParticipant> participant;

  // True once the waiter that entered the wake sleeps in the kernel (its
  // task state `S`): nothing it runs after the record blocks but the futex.
  bool WaiterParked() {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
      if (const auto tid = waiter_thread.load(); tid != 0) {
        std::ifstream stat("/proc/self/task/" + std::to_string(tid) + "/stat");
        std::string line;
        std::getline(stat, line);
        const auto close = line.rfind(')');
        if (close != std::string::npos && close + 2U < line.size() && line[close + 2U] == 'S')
          return true;
      }
      std::this_thread::yield();
    }
    return false;
  }
};

void ExpectSameSnapshot(const core::ExecutionSnapshot &before,
                        const core::ExecutionSnapshot &after) {
  EXPECT_EQ(after.timestamp_ns, before.timestamp_ns);
  EXPECT_EQ(after.sequence_number, before.sequence_number);
  EXPECT_EQ(after.execution_id, before.execution_id);
  EXPECT_EQ(after.move_id, before.move_id);
  EXPECT_EQ(after.state, before.state);
  EXPECT_EQ(after.progress, before.progress);
  EXPECT_EQ(after.joint_positions_rad, before.joint_positions_rad);
  EXPECT_EQ(after.joint_velocities_rad_s, before.joint_velocities_rad_s);
  EXPECT_EQ(after.state_source, before.state_source);
  EXPECT_EQ(after.source_timestamp_ns, before.source_timestamp_ns);
  EXPECT_EQ(after.source_age_ns, before.source_age_ns);
  EXPECT_EQ(after.error, before.error);
  EXPECT_EQ(after.action_span, before.action_span);
  EXPECT_EQ(after.collision_rule_id, before.collision_rule_id);
}

// Items 1/26: controller-reference containment and exact fresh terminal
// observation; no measured physical-rest claim. Kernel owns Reset.
TEST(CoreStopQualificationSeamTest,
     TerminalGoalAcceptsExactHardStopWithOneFreshPostCommandSample) {
  // Native direct-Reset and hard-request counters retire with that port.
  // Genuine controller reference rest does not assert measured physical rest.
  for (const double measured_velocity : {0.0, 0.5}) {
    SCOPED_TRACE(measured_velocity);
    CoreParticipantSeam seam;
    auto &world = seam.world;
    const auto stage = prepared_stage(software_hard_stage_fixture());
    auto handle = seam.Start(stage);
    world.port->FinishGoal(CoreStopSeam::Key(stage),
                           core::ExecutionGoalResult::kSucceeded, std::nullopt,
                           world.clock.now());
    ASSERT_TRUE(handle.wait_for_completion(0));
    ASSERT_EQ(handle.get_snapshot().state, core::ExecutionState::kCompleted);
    const auto before = seam.participant->get_execution_snapshot();
    const auto terminal = world.port->ReadGoal(CoreStopSeam::Key(stage));
    ASSERT_TRUE(terminal);
    const auto commands = world.port->commands().size();
    world.on_tick = [&] {
      world.Sample(5.0, world.trajectory.waypoints.back().positions_rad,
                   {0.0, 0.0},
                   std::vector<double>{measured_velocity, -measured_velocity});
    };
    const auto result = seam.participant->TranslateStopStage(
        stage, remaining_budget(stage), {});
    ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
        << (result.error ? result.error->code : "no diagnostic");
    EXPECT_EQ(result.attempt_disposition,
              core::StopStageAttemptDispositionDTO::kDispatched);
    EXPECT_EQ(world.ticks, 1U);
    EXPECT_EQ(world.port->commands().size(), commands);
    EXPECT_TRUE(world.Calls<CoreStopSeam::Port::ReplaceCall>().empty());
    EXPECT_TRUE(world.Calls<CoreStopSeam::Port::CancelCall>().empty());
    EXPECT_TRUE(world.Calls<CoreStopSeam::Port::SetScaleCall>().empty());
    const auto &payload = std::get<core::JsonObjectDTO>(
        result.evidence_items.front().evidence->value);
    const auto &sample =
        std::get<core::JsonObjectDTO>(payload.at("post_command_sample").value);
    EXPECT_EQ(std::get<std::string>(sample.at("finish_authority").value),
              "controller_reported");
    EXPECT_GE(std::get<double>(sample.at("sample_after_finish_ns").value), 0.0);
    const auto after_goal = world.port->ReadGoal(CoreStopSeam::Key(stage));
    ASSERT_TRUE(after_goal);
    EXPECT_EQ(*after_goal, *terminal);
    EXPECT_EQ(after_goal->key, terminal->key);
    EXPECT_EQ(after_goal->phase, terminal->phase);
    EXPECT_EQ(after_goal->result, terminal->result);
    EXPECT_EQ(after_goal->terminal_local_receipt_stamp,
              terminal->terminal_local_receipt_stamp);
    EXPECT_EQ(after_goal->mechanism_goal_id, terminal->mechanism_goal_id);
    const auto after = seam.participant->get_execution_snapshot();
    ExpectSameSnapshot(before, after);
    EXPECT_EQ(after.state, before.state);
    EXPECT_EQ(after.timestamp_ns, before.timestamp_ns);
    EXPECT_EQ(after.sequence_number, before.sequence_number);
    EXPECT_EQ(after.joint_positions_rad, before.joint_positions_rad);
    ASSERT_TRUE(seam.participant->RetirePreparedExecution(1U).ok());
    auto newer = stage;
    newer.controller_goal_id = core::ControllerGoalId{core::OperationNumber(902U), 1U, 1U};
    newer.controller_goal_id.generation = 2U;
    auto newer_handle = seam.Start(newer, 2U);
    const auto before_stale = world.port->commands().size();
    world.Bind(newer);
    const auto stale =
        world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
    EXPECT_EQ(stale.attempt_disposition,
              core::StopStageAttemptDispositionDTO::kNotDispatched);
    EXPECT_EQ(stale.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
    EXPECT_EQ(world.port->commands().size(), before_stale);
    EXPECT_EQ(newer_handle.get_snapshot().state,
              core::ExecutionState::kExecuting);
    world.port->FinishGoal(CoreStopSeam::Key(newer),
                           core::ExecutionGoalResult::kSucceeded, std::nullopt,
                           world.clock.now());
    ASSERT_TRUE(newer_handle.wait_for_completion(0));
    EXPECT_EQ(newer_handle.get_snapshot().state,
              core::ExecutionState::kCompleted);
    const auto before_ended_stale = world.port->commands().size();
    const auto ended_stale =
        world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
    EXPECT_EQ(ended_stale.attempt_disposition,
              core::StopStageAttemptDispositionDTO::kNotDispatched);
    EXPECT_EQ(ended_stale.outcome,
              core::ParticipantStopStageOutcomeDTO::kFailed);
    EXPECT_EQ(world.port->commands().size(), before_ended_stale);
  }
}

TEST(CoreStopQualificationSeamTest,
     HardStageObservesAlreadyCompletedGoalWithoutRewritingItsTerminalEvent) {
  // Only the old-aged native terminal success assertion retires.
  // Core freshness is unchanged here. Its correction follows separately.
  CoreParticipantSeam seam;
  auto &world = seam.world;
  auto stage = software_hard_stage_fixture();
  MutatePlan(stage, [](core::PreparedParticipantStopPlanDTO &plan) {
    plan.stage_commands.back().resolved_stage.evidence_requirements.push_back(
        direct_stage_fixture()
            .participant_stop_plan->stage_commands.front()
            .resolved_stage.evidence_requirements.front());
  });
  stage = prepared_stage(std::move(stage));
  auto handle = seam.Start(stage);
  world.port->FinishGoal(CoreStopSeam::Key(stage),
                         core::ExecutionGoalResult::kSucceeded, std::nullopt,
                         world.clock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  ASSERT_EQ(handle.get_snapshot().state, core::ExecutionState::kCompleted);
  const auto before = seam.participant->get_execution_snapshot();
  const auto terminal = world.port->ReadGoal(CoreStopSeam::Key(stage));
  ASSERT_TRUE(terminal);
  const auto commands = world.port->commands().size();
  world.on_tick = [&] {
    world.Sample(5.0, world.trajectory.waypoints.back().positions_rad,
                 {0.0, 0.0});
  };
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  ASSERT_EQ(result.evidence_items.size(), 2U);
  EXPECT_EQ(world.port->commands().size(), commands);
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::ReplaceCall>().empty());
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::CancelCall>().empty());
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::SetScaleCall>().empty());
  const auto after_goal = world.port->ReadGoal(CoreStopSeam::Key(stage));
  ASSERT_TRUE(after_goal);
  EXPECT_EQ(*after_goal, *terminal);
  EXPECT_EQ(after_goal->key, terminal->key);
  EXPECT_EQ(after_goal->phase, terminal->phase);
  EXPECT_EQ(after_goal->result, terminal->result);
  EXPECT_EQ(after_goal->terminal_local_receipt_stamp,
            terminal->terminal_local_receipt_stamp);
  EXPECT_EQ(after_goal->mechanism_goal_id, terminal->mechanism_goal_id);
  const auto after = seam.participant->get_execution_snapshot();
  ExpectSameSnapshot(before, after);
  EXPECT_EQ(after.state, before.state);
  EXPECT_EQ(after.timestamp_ns, before.timestamp_ns);
  EXPECT_EQ(after.sequence_number, before.sequence_number);
  EXPECT_EQ(after.joint_positions_rad, before.joint_positions_rad);
}

TEST(CoreStopQualificationSeamTest,
     ControlledStageAfterRacingNaturalCompletionSettlesAtRestWithoutStop) {
  CoreStopSeam world;
  const auto stage = controlled_stage_with_goal_terminal(true);
  world.Bind(stage);
  world.port->FinishGoal(CoreStopSeam::Key(stage),
                         core::ExecutionGoalResult::kSucceeded, std::nullopt,
                         world.clock.now());
  const auto terminal = world.port->ReadGoal(CoreStopSeam::Key(stage));
  world.on_tick = [&] {
    world.Sample(5.0, world.trajectory.waypoints.back().positions_rad,
                 {0.0, 0.0});
  };
  const auto result =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kDispatched);
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  EXPECT_FALSE(result.error);
  EXPECT_EQ(result.actual_provider_contract_mode,
            core::MotionControlledStopMode::kSoftOnPath);
  ASSERT_EQ(result.evidence_items.size(), 2U);
  EXPECT_TRUE(result.controller_acknowledgement_sequence.has_value());
  EXPECT_EQ(result.controller_acknowledgement_sequence,
            result.evidence_items.back().source_sequence);
  for (const auto &item : result.evidence_items) {
    EXPECT_EQ(item.state, core::StopEvidenceItemStateDTO::kSatisfied);
    ASSERT_TRUE(item.evidence);
    const auto &evidence = std::get<core::JsonObjectDTO>(item.evidence->value);
    EXPECT_TRUE(
        std::get<bool>(evidence.at("completed_by_natural_completion").value));
    const auto &diagnostics = std::get<core::JsonObjectDTO>(
        evidence.at("provider_diagnostics").value);
    EXPECT_EQ(
        std::get<std::string>(diagnostics.at("natural_completion_basis").value),
        "goal_completed_before_stop_stage");
  }
  const auto after = world.port->ReadGoal(CoreStopSeam::Key(stage));
  ASSERT_TRUE(terminal && after);
  EXPECT_EQ(after->result, terminal->result);
  EXPECT_EQ(after->terminal_local_receipt_stamp,
            terminal->terminal_local_receipt_stamp);
  EXPECT_TRUE(world.port->commands().empty());
}

TEST(CoreStopQualificationSeamTest,
     ControlledStageStillFailsForEveryOtherEndOfThePreparedGoal) {
  // Native snapshot diagnostic strings retire; exact refusal and no effects
  // survive.
  for (const int end : {0, 1, 2, 3}) {
    SCOPED_TRACE(end);
    CoreStopSeam world;
    const auto stage = controlled_stage_with_goal_terminal(end != 0);
    world.Bind(stage);
    const auto ended = end == 1 ? core::ExecutionGoalResult::kCanceled
                       : end == 2
                           ? core::ExecutionGoalResult::kAbortedPathTolerance
                           : core::ExecutionGoalResult::kSucceeded;
    world.port->FinishGoal(CoreStopSeam::Key(stage), ended, std::nullopt,
                           world.clock.now());
    if (end == 3) {
      auto newer = stage;
      newer.controller_goal_id.generation = 2U;
      world.Bind(newer);
    }
    const auto before = world.port->ReadGoal(CoreStopSeam::Key(stage));
    const auto result =
        world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
    EXPECT_EQ(result.attempt_disposition,
              core::StopStageAttemptDispositionDTO::kNotDispatched);
    EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
    ASSERT_TRUE(result.error);
    EXPECT_TRUE(core::HasReason(
        *result.error,
        end == 3
            ? core::ErrorReason::resolved_stop_stage_dispatch_membership_unavailable
            : core::ErrorReason::prepared_goal_not_active));
    for (const auto &item : result.evidence_items)
      EXPECT_EQ(item.state, core::StopEvidenceItemStateDTO::kMissing);
    EXPECT_TRUE(world.port->commands().empty());
    const auto after = world.port->ReadGoal(CoreStopSeam::Key(stage));
    ASSERT_TRUE(before && after);
    EXPECT_EQ(after->key, before->key);
    EXPECT_EQ(after->result, before->result);
    EXPECT_EQ(after->terminal_local_receipt_stamp,
              before->terminal_local_receipt_stamp);
  }
}

TEST(CoreStopQualificationSeamTest,
     DirectStageCancellationReturnsExactSupersededNoEffectWithoutDispatch) {
  CoreStopSeam world;
  const auto stage = direct_stage_fixture();
  world.Bind(stage);
  std::stop_source cancellation;
  cancellation.request_stop();
  const auto result = world.helper->TranslateStopStage(
      stage, remaining_budget(stage), cancellation.get_token());
  EXPECT_EQ(result.outcome,
            core::ParticipantStopStageOutcomeDTO::kSupersededNoEffect);
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kNotDispatched);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "stop_stage_superseded_before_dispatch");
  for (const auto &item : result.evidence_items)
    EXPECT_EQ(item.state, core::StopEvidenceItemStateDTO::kInapplicable);
  EXPECT_TRUE(world.port->commands().empty());
}

TEST(CoreStopQualificationSeamTest,
     ZeroOrExpiredRemainingBudgetNeverDispatchesAStopStage) {
  CoreStopSeam world;
  const auto stage = controlled_stage_fixture();
  world.Bind(stage);
  for (const auto remaining : {0LL, -1LL}) {
    auto budget = remaining_budget(stage);
    ASSERT_TRUE(budget.remaining_controlled_deadline_ns);
    budget.remaining_controlled_deadline_ns = remaining;
    const auto result = world.helper->TranslateStopStage(stage, budget, {});
    EXPECT_EQ(result.attempt_disposition,
              core::StopStageAttemptDispositionDTO::kNotDispatched);
    EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
    ASSERT_TRUE(result.error);
    EXPECT_EQ(result.error->code, "motion_interrupt_backend_stop_failed");
    EXPECT_TRUE(core::HasReason(*result.error,
                                core::ErrorReason::resolved_stop_stage_budget_invalid));
    EXPECT_TRUE(world.port->commands().empty());
  }
}

TEST(CoreStopQualificationSeamTest,
     ExactPreparedGoalCancelStopsOnlyItsActiveNativeExecution) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(direct_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  world.on_tick = [&] {
    if (world.Calls<CoreStopSeam::Port::CancelCall>().empty())
      return;
    const auto key = CoreStopSeam::Key(stage);
    world.port->MarkCancelSent(key, world.clock.now() - 1);
    world.port->AcknowledgeCancel(key, world.clock.now());
    world.port->FinishGoal(key, core::ExecutionGoalResult::kCanceled,
                           std::nullopt, world.clock.now());
    world.Sample(0.001, {0.05, -0.05}, {0.0, 0.0});
  };
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kDispatched);
  ASSERT_EQ(result.evidence_items.size(), 1U);
  EXPECT_EQ(result.evidence_items.front().state,
            core::StopEvidenceItemStateDTO::kSatisfied);
  EXPECT_TRUE(result.controller_acknowledgement_sequence);
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kStopped);
  const auto cancels = world.Calls<CoreStopSeam::Port::CancelCall>();
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, CoreStopSeam::Key(stage));
  ASSERT_TRUE(seam.participant->RetirePreparedExecution(1U).ok());
  auto newer = stage;
  newer.controller_goal_id = core::ControllerGoalId{core::OperationNumber(903U), 1U, 1U};
  auto newer_handle = seam.Start(newer, 2U);
  const auto before = world.port->commands().size();
  world.Bind(newer);
  const auto crossed =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  EXPECT_EQ(crossed.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kNotDispatched);
  EXPECT_EQ(crossed.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  EXPECT_EQ(world.port->commands().size(), before);
  EXPECT_EQ(newer_handle.get_snapshot().state,
            core::ExecutionState::kExecuting);
  world.port->FinishGoal(CoreStopSeam::Key(newer),
                         core::ExecutionGoalResult::kSucceeded, std::nullopt,
                         world.clock.now());
  ASSERT_TRUE(newer_handle.wait_for_completion(0));
  EXPECT_EQ(newer_handle.get_snapshot().state,
            core::ExecutionState::kCompleted);
}

TEST(CoreStopQualificationSeamTest,
     ExactPreparedArmStageExecutesOneSecondControlledStopExactlyOnce) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(controlled_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  EXPECT_FALSE(
      seam.participant->stopped_trajectory_time_s(handle.execution_generation));
  world.CompleteReplacement();
  const auto started = world.clock.now();
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kDispatched);
  EXPECT_EQ(result.actual_provider_contract_mode,
            core::MotionControlledStopMode::kSoftOnPath);
  EXPECT_FALSE(result.recoverable_substitution_reason);
  const auto calls = world.Calls<CoreStopSeam::Port::ReplaceCall>();
  ASSERT_EQ(calls.size(), 1U);
  EXPECT_EQ(calls.front().active_key, CoreStopSeam::Key(stage));
  EXPECT_EQ(calls.front().trajectory.joint_names, world.trajectory.joint_names);
  EXPECT_GE(world.clock.now() - started, 900'000'000);
  EXPECT_LT(world.clock.now() - started, 1'500'000'000);
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kStopped);
  const auto cursor =
      seam.participant->stopped_trajectory_time_s(handle.execution_generation);
  ASSERT_TRUE(cursor);
  EXPECT_GT(*cursor, 1.0);
  EXPECT_LT(*cursor, 5.0);
  const auto original = core::sample_trajectory(world.trajectory, *cursor);
  ASSERT_TRUE(original.ok());
  const auto snapshot = seam.participant->get_execution_snapshot();
  ASSERT_EQ(snapshot.joint_positions_rad.size(),
            original.value().positions_rad.size());
  for (std::size_t joint = 0; joint < snapshot.joint_positions_rad.size();
       ++joint)
    EXPECT_NEAR(snapshot.joint_positions_rad[joint],
                original.value().positions_rad[joint], 1e-8);
  EXPECT_FALSE(seam.participant->stopped_trajectory_time_s(
      handle.execution_generation + 1U));
  const auto &payload = std::get<core::JsonObjectDTO>(
      result.evidence_items.front().evidence->value);
  EXPECT_EQ(std::get<std::string>(payload.at("profile_id").value),
            "operator_soft_on_path");
  // Authored enabled jerk/deceleration and 4.0/16.0 motion bounds stay
  // positive.
  const auto &parameters = *stage.participant_stop_plan->stage_commands.front()
                                .validated_contract_parameters;
  EXPECT_TRUE(std::get<bool>(parameters.at("jerk_limits_enabled").value));
  for (const auto &row : std::get<core::JsonValueDTO::Array>(
           parameters.at("per_resource_limits").value)) {
    const auto &value = std::get<core::JsonObjectDTO>(row.value);
    EXPECT_DOUBLE_EQ(std::get<double>(std::get<core::JsonObjectDTO>(
                                          value.at("max_deceleration").value)
                                          .at("value_rad_s2")
                                          .value),
                     4.0);
    EXPECT_DOUBLE_EQ(std::get<double>(std::get<core::JsonObjectDTO>(
                                          value.at("max_jerk").value)
                                          .at("value_rad_s3")
                                          .value),
                     1'000'000.0);
  }
  ASSERT_TRUE(world.trajectory.runtime_scale_bounds);
  EXPECT_DOUBLE_EQ(world.trajectory.runtime_scale_bounds->max_rate_per_s, 4.0);
  EXPECT_DOUBLE_EQ(
      world.trajectory.runtime_scale_bounds->max_rate_change_per_s2, 16.0);
}

TEST(CoreStopQualificationSeamTest,
     HardStageMidPathRetainsTheLastObservedPathPositionForResume) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(software_hard_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  ASSERT_FALSE(handle.wait_for_completion(0));
  // At this speed the brake would end before it could take over, so the
  // stage cancels the goal.
  world.on_tick = [&] {
    if (world.Calls<CoreStopSeam::Port::CancelCall>().empty())
      return;
    const auto key = CoreStopSeam::Key(stage);
    world.port->MarkCancelSent(key, world.clock.now() - 1);
    world.port->AcknowledgeCancel(key, world.clock.now());
    world.port->FinishGoal(key, core::ExecutionGoalResult::kCanceled,
                           std::nullopt, world.clock.now());
    world.Sample(0.001, {0.05, -0.05}, {0.0, 0.0});
  };
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  ASSERT_EQ(world.Calls<CoreStopSeam::Port::CancelCall>().size(), 1U);
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kStopped);
  const auto cursor =
      seam.participant->stopped_trajectory_time_s(handle.execution_generation);
  ASSERT_TRUE(cursor);
  EXPECT_GE(*cursor, 1.0);
  EXPECT_LT(*cursor, 5.0);
}

TEST(CoreStopQualificationSeamTest,
     CancelledReplacementDoesNotRetainItsPlannedPathEndpoint) {
  CoreStopSeam world;
  const auto stage = controlled_stage_fixture();
  world.Bind(stage);
  world.PathSample(1.0);
  std::stop_source cancellation;
  world.on_tick = [&] {
    if (!world.Calls<CoreStopSeam::Port::ReplaceCall>().empty())
      cancellation.request_stop();
  };
  const auto result = world.helper->TranslateStopStage(
      stage, remaining_budget(stage), cancellation.get_token());
  EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(core::HasReason(*result.error,
                              core::ErrorReason::stop_stage_cancelled_after_dispatch));
  EXPECT_FALSE(world.helper->OriginalPathCursor(std::nullopt));
  ASSERT_EQ(world.Calls<CoreStopSeam::Port::ReplaceCall>().size(), 1U);
}

TEST(CoreStopQualificationSeamTest,
     PlannerDiagnosticOverflowProjectsOneStableStopStageFailure) {
  CoreStopSeam world;
  const auto stage = controlled_stage_fixture(0.01);
  world.Bind(stage);
  world.PathSample(1.0);
  const auto result =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kNotDispatched);
  EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "motion_interrupt_backend_stop_failed");
  EXPECT_TRUE(core::HasReason(*result.error,
                              core::ErrorReason::controlled_stop_planner_failed));
  const auto* stage_details =
      core::DetailsOf<link::ErrorDetailsStopFailureT>(*result.error);
  ASSERT_NE(stage_details, nullptr);
  using StopDisposition =
      decltype(link::ErrorDetailsStopFailureT::stop_disposition)::value_type;
  ASSERT_TRUE(stage_details->stop_disposition.has_value());
  EXPECT_EQ(*stage_details->stop_disposition, StopDisposition::planner_selected_hard_stop);
  ASSERT_NE(result.error->cause, nullptr);
  const auto planner = core::ErrorOf(*result.error->cause);
  EXPECT_TRUE(core::HasReason(
      planner, core::ErrorReason::soft_on_path_retimer_not_dispatchable));
  // The planner's details (recommended disposition, handoff path time) are
  // not on the cause (OD-547 (3)): its writer's record holds them.
  // CHANGED-BY: sx-3045 (typed errors): the planner's diagnostics are the
  // retimer error's typed cause; `details_truncated` and the 8-entry map bound
  // no longer exist (the arm is typed and schema-bounded).
  EXPECT_TRUE(world.port->commands().empty());
}

TEST(CoreStopQualificationSeamTest,
     PreparedOffChoiceIgnoresInactiveJerkValues) {
  for (const bool enabled : {true, false}) {
    SCOPED_TRACE(enabled);
    CoreStopSeam world;
    auto stage = controlled_stage_fixture(0.000001);
    MutatePlan(stage, [&](core::PreparedParticipantStopPlanDTO &plan) {
      auto &prepared = plan.stage_commands.front();
      (*prepared.validated_contract_parameters)["jerk_limits_enabled"] =
          core::JsonValueDTO{enabled};
      prepared.resolved_stage.default_contract_parameters =
          prepared.validated_contract_parameters;
    });
    world.Bind(stage);
    world.PathSample(1.0);
    world.CompleteReplacement();
    const auto result =
        world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
    if (enabled) {
      EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
      EXPECT_TRUE(world.port->commands().empty());
    } else {
      EXPECT_EQ(result.outcome,
                core::ParticipantStopStageOutcomeDTO::kSucceeded)
          << (result.error ? result.error->code : "no diagnostic");
      ASSERT_EQ(world.Calls<CoreStopSeam::Port::ReplaceCall>().size(), 1U);
    }
  }
}

TEST(CoreStopQualificationSeamTest,
     NearEndpointNaturalCompletionUsesTheOriginalGoalWithoutReplacement) {
  CoreStopSeam world;
  auto stage = controlled_stage_with_goal_terminal(true);
  world.Bind(stage);
  world.PathSample(4.95);
  world.on_tick = [&] {
    if (world.ticks == 5U)
      world.port->FinishGoal(CoreStopSeam::Key(stage),
                             core::ExecutionGoalResult::kSucceeded,
                             std::nullopt, world.clock.now());
    world.PathSample(5.0);
  };
  const auto result =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kDispatched);
  EXPECT_EQ(result.actual_provider_contract_mode,
            core::MotionControlledStopMode::kSoftOnPath);
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::ReplaceCall>().empty());
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::CancelCall>().empty());
  ASSERT_EQ(result.evidence_items.size(), 2U);
  for (const auto &item : result.evidence_items) {
    EXPECT_EQ(item.state, core::StopEvidenceItemStateDTO::kSatisfied);
    ASSERT_TRUE(item.evidence);
    const auto &evidence = std::get<core::JsonObjectDTO>(item.evidence->value);
    EXPECT_TRUE(
        std::get<bool>(evidence.at("completed_by_natural_completion").value));
  }
  ASSERT_TRUE(world.port->ReadGoal(CoreStopSeam::Key(stage)));
  EXPECT_EQ(world.port->ReadGoal(CoreStopSeam::Key(stage))->result,
            core::ExecutionGoalResult::kSucceeded);
}

TEST(CoreStopQualificationSeamTest,
     RuntimeScaleChangeIsDeferredUntilTheControlledStopFinishes) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(controlled_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  world.CompleteReplacement();
  const auto script = world.on_tick;
  bool retargeted = false;
  world.on_tick = [&] {
    if (!retargeted &&
        !world.Calls<CoreStopSeam::Port::ReplaceCall>().empty()) {
      seam.participant->set_runtime_velocity_scale(0.25);
      EXPECT_DOUBLE_EQ(
          seam.participant->runtime_velocity_scale_status().commanded_scale,
          0.25);
      retargeted = true;
    }
    world.scheduler.advance_to(world.clock.now());
    EXPECT_TRUE(world.Calls<CoreStopSeam::Port::SetScaleCall>().empty());
    script();
  };
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  ASSERT_TRUE(retargeted);
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kStopped);
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::SetScaleCall>().empty());
  EXPECT_DOUBLE_EQ(
      seam.participant->runtime_velocity_scale_status().commanded_scale, 0.25);
  // Actual surviving participant releases publication at next Dispatch.
  ASSERT_TRUE(seam.participant->RetirePreparedExecution(1U).ok());
  auto next = stage;
  next.controller_goal_id = core::ControllerGoalId{core::OperationNumber(904U), 1U, 1U};
  auto next_handle = seam.Start(next, 2U);
  world.clock.advance(10'000'000);
  world.scheduler.advance_to(world.clock.now());
  const auto scales = world.Calls<CoreStopSeam::Port::SetScaleCall>();
  ASSERT_EQ(scales.size(), 1U);
  EXPECT_NEAR(scales.front().value, 0.96, 1e-12);
  world.port->FinishGoal(CoreStopSeam::Key(next),
                         core::ExecutionGoalResult::kSucceeded, std::nullopt,
                         world.clock.now());
  ASSERT_TRUE(next_handle.wait_for_completion(0));
  EXPECT_EQ(next_handle.get_snapshot().state, core::ExecutionState::kCompleted);
}

// OD-524 (1), BX-63: the handle's wait keeps the caller's generation and
// stop token. A wake or a stop after the caller read the generation (before
// its own checks) ends the wait, whether it came before the handle's entry
// or while the wait is parked; the execution stays running.
TEST(CoreStopQualificationSeamTest, HandleWaitEndsOnAWakeOrStopBeforeEntryAndWhileParked) {
  CoreParticipantSeam seam(true);
  auto handle = seam.Start(prepared_stage(controlled_stage_fixture()));
  seam.world.PathSample(1.0);
  ASSERT_FALSE(handle.wait_for_completion(0));
  enum class Signal { kWake, kStop };
  for (const auto signal : {Signal::kWake, Signal::kStop}) {
    for (const bool before_entry : {true, false}) {
      SCOPED_TRACE(std::string(signal == Signal::kWake ? "wake" : "stop") +
                   (before_entry ? " before entry" : " while parked"));
      std::stop_source stop;
      seam.waiter_thread.store(0);
      const auto seen = seam.participant->ReadWakeGeneration();
      const auto raise = [&] {
        if (signal == Signal::kWake)
          seam.participant->WakeWaiters();
        else
          stop.request_stop();
      };
      if (before_entry) raise();
      auto waited = std::async(std::launch::async, [&handle, wait = core::ExecutionWait{
                                                              core::kWaitWithoutLimit, seen,
                                                              stop.get_token()}] {
        return handle.wait_for_completion(wait);
      });
      if (!before_entry) {
        EXPECT_TRUE(seam.WaiterParked());
        raise();
      }
      const bool ended = waited.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
      EXPECT_TRUE(ended);
      // A lost wake parks the waiter: free it before the next case.
      if (!ended) seam.participant->WakeWaiters();
      EXPECT_FALSE(waited.get());
    }
  }
}

TEST(CoreStopQualificationSeamTest,
     DelayedPublicationCannotRefreshOldStateOrBackdateNewScale) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(controlled_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto before = handle.get_snapshot();
  const auto sample = world.port->ReadSample();
  ASSERT_TRUE(sample);
  world.clock.advance(100'000'000);
  const auto scale_accepted_at = world.clock.now();
  seam.participant->set_runtime_velocity_scale(0.2);
  EXPECT_FALSE(handle.wait_for_completion(0));
  const auto delayed = handle.get_snapshot();
  EXPECT_GE(delayed.source_age_ns, 100'000'000);
  EXPECT_EQ(delayed.source_timestamp_ns, before.source_timestamp_ns);
  EXPECT_EQ(delayed.joint_positions_rad, before.joint_positions_rad);
  EXPECT_DOUBLE_EQ(seam.participant->runtime_velocity_scale_status()
                       .virtual_trajectory_time_s,
                   1.0);
  EXPECT_DOUBLE_EQ(
      seam.participant->runtime_velocity_scale_status().applied_scale, 1.0);
  // OD-499 (45) W7: the new target's first ramp step is sent at acceptance
  // (the previous step is more than one period back), stepping one
  // controller period's rate (100 Hz, 4/s).
  const auto first_scales = world.Calls<CoreStopSeam::Port::SetScaleCall>();
  ASSERT_EQ(first_scales.size(), 1U);
  constexpr double kFirstStep = 1.0 - 4.0 * 10'000'000.0 / 1e9;
  EXPECT_NEAR(first_scales.front().value, kFirstStep, 1e-12);
  world.clock.advance(10'000'000);
  const auto scale_published_at = world.clock.now();
  ASSERT_EQ(scale_published_at - scale_accepted_at, 10'000'001);
  world.scheduler.advance_to(scale_published_at);
  const auto scales = world.Calls<CoreStopSeam::Port::SetScaleCall>();
  // OD-499 (45) W7: the next step one period after the first, never sooner.
  ASSERT_EQ(scales.size(), 2U);
  // The intervening nonterminal wait advances the fixture clock by 1 ns.
  // The next step slews from the first step's time (acceptance), using the
  // actual publication interval.
  const double expected_scale =
      std::max(0.2, kFirstStep - 4.0 * static_cast<double>(scale_published_at -
                                                         scale_accepted_at) /
                                     1e9);
  EXPECT_NEAR(scales.back().value, expected_scale, 1e-12);
  EXPECT_EQ(world.port->ReadSample()->local_receipt_stamp_ns,
            sample->local_receipt_stamp_ns);
  world.port->FinishGoal(CoreStopSeam::Key(stage),
                         core::ExecutionGoalResult::kSucceeded, std::nullopt,
                         world.clock.now());
  ASSERT_TRUE(handle.wait_for_completion(0));
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kCompleted);
}

TEST(CoreStopQualificationSeamTest,
     StopFreezeDoesNotConsumeAnAlreadyPendingScaleTarget) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(controlled_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  seam.participant->set_runtime_velocity_scale(0.2);
  ASSERT_EQ(
      world.scheduler.pending_count(core::SchedulerPriority::ControllerCommand),
      1U);
  // OD-499 (45) W7: the first ramp step is sent at acceptance; the rest of
  // the target is the one pending ramp tick.
  const auto accepted_scales = world.Calls<CoreStopSeam::Port::SetScaleCall>();
  ASSERT_EQ(accepted_scales.size(), 1U);
  EXPECT_NEAR(accepted_scales.front().value, 1.0 - 4.0 * 10'000'000.0 / 1e9, 1e-12);
  // OD-499 (45): the controller applies the step it was sent and reports it
  // in its next sample; the Stop freezes at that factor and the sample
  // confirms it.
  const double accepted_step = accepted_scales.front().value;
  world.frozen = accepted_step;
  world.PathSample(1.0);
  world.CompleteReplacement();
  const auto script = world.on_tick;
  world.on_tick = [&] {
    world.scheduler.advance_to(world.clock.now());
    // OD-499 (45): nothing beyond the acceptance step while stopping.
    EXPECT_EQ(world.Calls<CoreStopSeam::Port::SetScaleCall>().size(), 1U);
    const auto status = seam.participant->runtime_velocity_scale_status();
    EXPECT_DOUBLE_EQ(status.commanded_scale, 0.2);
    // OD-499 (45): the applied factor is the acceptance step the controller
    // reports, never a value toward the pending target.
    EXPECT_DOUBLE_EQ(status.applied_scale, accepted_step);
    script();
  };
  const auto result =
      seam.participant->TranslateStopStage(stage, remaining_budget(stage), {});
  ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
      << (result.error ? result.error->code : "no diagnostic");
  EXPECT_EQ(handle.get_snapshot().state, core::ExecutionState::kStopped);
  EXPECT_EQ(
      world.scheduler.pending_count(core::SchedulerPriority::ControllerCommand),
      0U);
  // OD-499 (45): the freeze consumed nothing beyond the acceptance step.
  EXPECT_EQ(world.Calls<CoreStopSeam::Port::SetScaleCall>().size(), 1U);
  EXPECT_DOUBLE_EQ(
      seam.participant->runtime_velocity_scale_status().commanded_scale, 0.2);
  // Native virtual-clock advancement retires with its worker. The actual
  // participant consumes the controller cursor through its sample association.
}

TEST(CoreStopQualificationSeamTest,
     DelayedStopDispatchCannotReplayAnExpiredLeadIn) {
  CoreStopSeam world;
  const auto stage = controlled_stage_fixture();
  world.Bind(stage);
  world.PathSample(1.0);
  // No own feedback/result arrives within the exact lane lead-in.
  const auto result =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(core::HasReason(*result.error,
                              core::ErrorReason::soft_on_path_stop_delta_budget_exceeded));
  const auto replaces = world.Calls<CoreStopSeam::Port::ReplaceCall>();
  const auto cancels = world.Calls<CoreStopSeam::Port::CancelCall>();
  ASSERT_EQ(replaces.size(), 1U);
  ASSERT_EQ(cancels.size(), 1U);
  EXPECT_EQ(cancels.front().key, replaces.front().next_key);
  EXPECT_FALSE(world.helper->OriginalPathCursor(std::nullopt));
}

TEST(CoreStopQualificationSeamTest,
     ControlledStopStartedAfterHardIssueCannotResurrectTheExecution) {
  CoreStopSeam world;
  const auto stage = controlled_stage_fixture();
  world.Bind(stage);
  world.port->FinishGoal(CoreStopSeam::Key(stage),
                         core::ExecutionGoalResult::kCanceled, std::nullopt,
                         world.clock.now());
  const auto before = world.port->ReadGoal(CoreStopSeam::Key(stage));
  const auto result =
      world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
  EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  EXPECT_EQ(result.attempt_disposition,
            core::StopStageAttemptDispositionDTO::kNotDispatched);
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(core::HasReason(*result.error, core::ErrorReason::prepared_goal_not_active));
  EXPECT_TRUE(world.Calls<CoreStopSeam::Port::ReplaceCall>().empty());
  const auto after = world.port->ReadGoal(CoreStopSeam::Key(stage));
  ASSERT_TRUE(before && after);
  EXPECT_EQ(after->phase, core::ExecutionGoalPhase::kTerminal);
  EXPECT_EQ(after->result, before->result);
  EXPECT_EQ(after->terminal_local_receipt_stamp,
            before->terminal_local_receipt_stamp);
}

TEST(CoreStopQualificationSeamTest,
     HardStopInControlledHandoffIsAcceptedAndPreventsReplacementRearm) {
  CoreParticipantSeam seam;
  auto &world = seam.world;
  const auto stage = prepared_stage(controlled_stage_fixture());
  auto handle = seam.Start(stage);
  world.PathSample(1.0);
  std::stop_source cancellation;
  bool hard_issued = false;
  world.on_tick = [&] {
    if (hard_issued || world.Calls<CoreStopSeam::Port::ReplaceCall>().empty())
      return;
    const auto hard = seam.participant->stop();
    EXPECT_TRUE(hard.accepted);
    hard_issued = true;
    cancellation.request_stop();
    const auto cancels = world.Calls<CoreStopSeam::Port::CancelCall>();
    for (const auto &call : cancels)
      world.port->FinishGoal(call.key, core::ExecutionGoalResult::kCanceled,
                             std::nullopt, world.clock.now());
  };
  const auto result = seam.participant->TranslateStopStage(
      stage, remaining_budget(stage), cancellation.get_token());
  ASSERT_TRUE(hard_issued);
  EXPECT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(core::HasReason(*result.error,
                              core::ErrorReason::stop_stage_cancelled_after_dispatch));
  ASSERT_EQ(world.Calls<CoreStopSeam::Port::ReplaceCall>().size(), 1U);
  EXPECT_FALSE(world.Calls<CoreStopSeam::Port::CancelCall>().empty());
  // Native worker state/rearm phases retire. A canceled wait does not prove
  // the replacement physically stopped; it must not publish a stopped cursor.
  EXPECT_FALSE(
      seam.participant->stopped_trajectory_time_s(handle.execution_generation));
  const auto commands = world.port->commands().size();
  (void)handle.get_snapshot();
  EXPECT_EQ(world.port->commands().size(), commands);
}

TEST(CoreStopQualificationSeamTest,
     RealLateSoftOnPathSelectsSpringBackBeforeDispatchWithoutScopeDrift) {
  for (const bool explicit_spring : {false, true}) {
    SCOPED_TRACE(explicit_spring);
    CoreStopSeam world;
    world.trajectory = fixture::trajectory(world.binding, 1.0);
    world.frozen = 0.75;
    auto stage = controlled_stage_fixture();
    MutatePlan(stage, [&](core::PreparedParticipantStopPlanDTO &plan) {
      auto &prepared = plan.stage_commands.front();
      auto &parameters = *prepared.validated_contract_parameters;
      parameters["deceleration_time_s"] = core::JsonValueDTO{0.15};
      parameters["allow_natural_completion_on_short_path"] =
          core::JsonValueDTO{false};
      if (explicit_spring) {
        parameters["stop_mode"] =
            core::JsonValueDTO{std::string("spring_back_hold")};
      } else {
        parameters["fallback_stop_modes"] = core::JsonValueDTO{
            core::JsonValueDTO::Array{
                core::JsonValueDTO{std::string("spring_back_hold")}}};
      }
      prepared.resolved_stage.default_contract_parameters = parameters;
    });
    const auto resources = stage.resources;
    world.Bind(stage);
    world.PathSample(0.95);
    const auto trip = world.port->ReadSample();
    ASSERT_TRUE(trip);
    world.CompleteReplacement(20U);
    const auto result =
        world.helper->TranslateStopStage(stage, remaining_budget(stage), {});
    ASSERT_EQ(result.outcome, core::ParticipantStopStageOutcomeDTO::kSucceeded)
        << (result.error ? result.error->code : "no diagnostic");
    EXPECT_EQ(result.actual_provider_contract_mode,
              core::MotionControlledStopMode::kSpringBackHold);
    const auto replaces = world.Calls<CoreStopSeam::Port::ReplaceCall>();
    ASSERT_EQ(replaces.size(), 1U);
    const auto &endpoint = replaces.front().trajectory.waypoints.back();
    for (std::size_t joint = 0; joint < endpoint.positions_rad.size(); ++joint)
      EXPECT_NEAR(endpoint.positions_rad[joint],
                  trip->reference_positions_rad[joint], 1e-6);
    const auto cursor = world.helper->OriginalPathCursor(std::nullopt);
    ASSERT_TRUE(cursor);
    EXPECT_NEAR(*cursor, trip->cursor_s, 1e-9);
    if (explicit_spring)
      EXPECT_FALSE(result.recoverable_substitution_reason);
    else
      EXPECT_EQ(result.recoverable_substitution_reason,
                "soft_on_path_remaining_time_short");
    const auto &evidence = std::get<core::JsonObjectDTO>(
        result.evidence_items.front().evidence->value);
    EXPECT_FALSE(
        std::get<bool>(evidence.at("completed_by_natural_completion").value));
    EXPECT_EQ(stage.resources, resources);
    EXPECT_EQ(replaces.front().trajectory.resources, resources);
  }
}

} // namespace
} // namespace manyforge::roboplan_backend
