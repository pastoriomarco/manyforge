#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <manyforge_core/io_rule_stop_response.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/runtime_participant_stop_readiness.hpp>
#include <manyforge_core/types/participant_stop_stage.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <span>

#include "resolved_stop_base_plan_fixture.hpp"

namespace manyforge::core {
namespace {

[[nodiscard]] std::vector<std::string> JointIds(const std::size_t joints) {
  std::vector<std::string> ids;
  for (std::size_t index = 1U; index <= joints; ++index) ids.push_back("joint." + std::to_string(index));
  std::sort(ids.begin(), ids.end());
  return ids;
}

[[nodiscard]] ResolvedStopBasePlanDTO BasePlan(const std::size_t joints = 2U) {
  // The reference base plan, prepared with the current typed Stop contract.
  auto base = stop_base_plan_fixture::GoldenResolvedStopBasePlan();
  auto& nominal = base.escalation_stages.front();
  const ProviderContractRefDTO contract{
      ProviderContractRoleId("stop_contract"),
      SchemaId(std::string(kMotionControlledStopContractSchemaId)),
      SchemaRevision(std::string(kMotionControlledStopContractSchemaRevision))};
  nominal.containment_command.provider_contract_ref = contract;
  if (nominal.command_qualification.controlled_substitution_contract)
    nominal.command_qualification.controlled_substitution_contract->provider_contract_ref =
        contract;
  std::vector<ResourceId> scope_resources;
  for (const auto& id : JointIds(joints)) scope_resources.emplace_back(id);
  std::get<ResolvedStopResourceContainmentScopeDTO>(nominal.containment_scope).resource_ids =
      scope_resources;
  JsonValueDTO::Array limits;
  for (const auto& id : JointIds(joints)) {
    limits.emplace_back(JsonObjectDTO{
        {"resource_id", JsonValueDTO{id}},
        {"max_deceleration",
         JsonValueDTO{JsonObjectDTO{{"coordinate_kind", JsonValueDTO{"angular_rad_s2"}},
                                    {"value_rad_s2", JsonValueDTO{2.0}}}}},
        {"settle_velocity_threshold",
         JsonValueDTO{JsonObjectDTO{{"coordinate_kind", JsonValueDTO{"angular_rad_s"}},
                                    {"value_rad_s", JsonValueDTO{0.02}}}}},
    });
  }
  nominal.default_contract_parameters = JsonObjectDTO{
      {"stop_mode", JsonValueDTO{"soft_on_path"}},
      {"deceleration_time_s", JsonValueDTO{0.5}},
      {"jerk_limits_enabled", JsonValueDTO{false}},
      {"allow_natural_completion_on_short_path", JsonValueDTO{true}},
      {"per_resource_limits", JsonValueDTO{std::move(limits)}},
  };
  auto current = MakeResolvedStopBasePlan(std::move(base));
  EXPECT_TRUE(current.ok()) << ErrorJson(current.error());
  return std::move(current.value());
}

[[nodiscard]] std::vector<RuntimeResourceBindingDTO> ResourceBindings(const std::size_t joints) {
  std::vector<RuntimeResourceBindingDTO> rows;
  for (const auto& id : JointIds(joints)) {
    auto name = id;
    std::replace(name.begin(), name.end(), '.', '_');
    rows.push_back(RuntimeResourceBindingDTO{ResourceRoleId(id), ResourceId(id), name, name,
                                             CoordinateKind::kAngular});
  }
  return rows;
}

[[nodiscard]] RuntimeParticipantBinding Binding(const ResolvedStopBasePlanDTO& base,
                                                const std::size_t joints = 2U) {
  const auto& target = base.escalation_stages.front().command_target;
  RuntimeParticipantBindingDTO value{
      ProgramRevision("sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
      ProgramBindingId("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"),
      base.retained_bundle_id,
      base.graph_revision,
      ControllableComponentId("robot.1"),
      ComponentTypeId("robot.type"),
      ComponentTypeRevision("robot.type.revision"),
      CommandTargetId("arm"),
      CapabilityId("execution.trajectory.execute"),
      CapabilityDefinitionRevision("capability.revision"),
      std::nullopt,
      {ProgramModelRoleBindingDTO{ModelRoleId("body"), ModelInstanceId("robot.model"),
                                  ModelRevision("model.revision")}},
      {},
      {ProgramFrameBindingDTO{{ControllableComponentId("robot.1"), FrameRoleId("base")}, ModelInstanceId("robot.model"),
                                  ModelRevision("model.revision"), "robot_base"}},
      ResourceBindings(joints),
      {},
      RuntimeControlPathDTO{base.control_domain_id,
                            base.control_domain_revision,
                            base.control_binding_id,
                            base.control_binding_revision,
                            ControlInterfaceContractId("control.interface"),
                            ControlInterfaceRevision("control.interface.revision"),
                            base.controller_topology_id,
                            base.topology_revision,
                            base.control_route_id,
                            base.activation_set_id,
                            base.active_control_configuration_id,
                            base.active_control_configuration_generation,
                            target.provider_instance_id,
                            target.provider_manifest_id,
                            target.provider_manifest_revision,
                            target.runtime_unit_id,
                            target.provider_runtime_epoch,
                            StateAuthorityId("state.measured"),
                            StateAuthorityClass::kMeasured,
                            base.stop_evidence_policy_id,
                            base.stop_evidence_policy_revision,
                            ContainmentGranularity::kResource,
                            std::nullopt},
      std::nullopt,
      {},
      {RuntimeUnitEpochBindingDTO{base.source_runtime_unit_id, base.source_runtime_epoch},
       RuntimeUnitEpochBindingDTO{target.runtime_unit_id, target.runtime_unit_epoch}},
      {}};
  auto binding = verify_runtime_participant_binding(std::move(value));
  EXPECT_TRUE(binding.ok());
  return std::move(binding.value());
}

[[nodiscard]] ControllerLifecycleExpectedDomain ExpectedDomain(
    const ResolvedStopBasePlanDTO& base, const RuntimeParticipantBinding& binding) {
  const auto& path = *binding.value().control_path;
  std::vector<ControllerInterfaceInstanceDTO> interfaces;
  for (const auto& row : binding.value().resources)
    interfaces.push_back({row.resource_id, "position"});
  const ControllerRoleId controller_role("hardware");
  ControllerLifecycleExpectedDomainDTO value{
      base.control_domain_id,
      base.control_domain_revision,
      base.controller_topology_id,
      base.topology_revision,
      ProductId("product.control.arm"),
      ProductContractId("manyforge.control-domain-control.v2"),
      ProductContractRevision(
          "sha256:1111111111111111111111111111111111111111111111111111111111111111"),
      ContentDigest("sha256:2222222222222222222222222222222222222222222222222222222222222222"),
      ContentDigest("sha256:3333333333333333333333333333333333333333333333333333333333333333"),
      base.source_runtime_unit_id,
      base.source_runtime_epoch,
      {base.controller_topology_id,
       base.topology_revision,
       {{controller_role,
         {{path.control_interface_contract_id,
           path.control_interface_revision,
           {ControllerClaimDirection::kCommand, ControllerClaimDirection::kState}}},
         {},
         {}}},
       {},
       {{base.activation_set_id, {controller_role}, {}}},
       {{base.control_route_id,
         path.control_interface_contract_id,
         path.control_interface_revision,
         {controller_role},
         {base.activation_set_id}}}},
      {base.control_domain_id,
       base.control_domain_revision,
       base.controller_topology_id,
       base.topology_revision,
       base.activation_set_id,
       {{path.control_binding_id, path.control_binding_revision, path.control_route_id}}},
      {{path.control_binding_id, path.control_binding_revision, path.control_interface_contract_id,
        path.control_interface_revision, interfaces, interfaces}},
      {{controller_role,
        ControllerImplementationId("implementation.hardware"),
        ControllerImplementationRevision(
            "sha256:4444444444444444444444444444444444444444444444444444444444444444"),
        "controller_interface.ControllerInterface",
        ContentDigest("sha256:5555555555555555555555555555555555555555555555555555555555555555"),
        interfaces,
        interfaces,
        {},
        {}}},
      {{path.control_binding_id, path.control_binding_revision, path.control_route_id,
        EndpointRoleId("endpoint.command"), "controller.command", true, false}}};
  auto sealed = verify_controller_lifecycle_expected_domain(std::move(value));
  EXPECT_TRUE(sealed.ok()) << ErrorJson(sealed.error());
  return std::move(sealed.value());
}

/// The sealed readiness the Kernel holds: its base plan was verified once, here.
[[nodiscard]] RuntimeParticipantStopReadiness Readiness(const ResolvedStopBasePlanDTO& base,
                                                        const RuntimeParticipantBinding& binding) {
  const auto domain = ExpectedDomain(base, binding);
  auto readiness = verify_runtime_participant_stop_readiness(
      {binding.value().controllable_component_id, ComponentLifecycleGeneration(9U),
       domain.value(), base},
      binding, domain);
  EXPECT_TRUE(readiness.ok()) << ErrorJson(readiness.error());
  return std::move(readiness.value());
}

[[nodiscard]] std::vector<HardStopResourceLimitDTO> Limits(const std::size_t joints) {
  std::vector<HardStopResourceLimitDTO> limits;
  for (const auto& id : JointIds(joints))
    limits.push_back({ResourceId(id), AngularVelocityDTO{0.02}});
  return limits;
}

[[nodiscard]] const std::vector<HardStopResourceLimitDTO>& DefaultLimits() {
  static const std::vector<HardStopResourceLimitDTO> limits = Limits(2U);
  return limits;
}

[[nodiscard]] std::shared_ptr<const PreparedParticipantStopPlanDTO> Plan(
    const ResolvedStopBasePlanDTO& base, const RuntimeParticipantBinding& binding,
    std::optional<MotionInterruptStopProfileDTO> profile = std::nullopt,
    std::span<const HardStopResourceLimitDTO> limits = DefaultLimits()) {
  const auto plan = MakePreparedParticipantStopPlan(
      base,
      PreparedParticipantStopPlanContextDTO{
          OperationNumber(1U), OperationRevision(4U),
          OperationParticipantId{OperationNumber(1U), 1U},
          binding.value().program_revision, binding.value().program_binding_id,
          ProgramRunNumber(101U), profile,
          profile ? ParticipantStopProfilePurposeDTO::kMotionInterruptScope
                  : ParticipantStopProfilePurposeDTO::kOrdinary,
          profile ? std::optional<std::string>("scope.selected") : std::nullopt,
          MotionInterruptNodeCategory::kGeneric},
      binding.value().resources, limits);
  EXPECT_TRUE(plan.ok()) << ErrorJson(plan.error());
  return plan.value().shared();
}

// A stage whose plan differs from the prepared one (a stage is a port
// command; it refers to a plan, it does not own one).
template <typename Mutation>
void MutatePlan(ResolvedParticipantStopStageDTO& stage, Mutation&& mutate) {
  auto plan = *stage.participant_stop_plan;
  mutate(plan);
  stage.participant_stop_plan = std::make_shared<const PreparedParticipantStopPlanDTO>(std::move(plan));
}

[[nodiscard]] bool ControlledCommand(const ResolvedParticipantStopStageDTO& stage) {
  return stage.participant_stop_plan->stage_commands.at(stage.stage_index)
             .resolved_stage.containment_command.command_kind ==
         StopContainmentCommandKind::kMotionControlledStop;
}

// Only this robot's own Stop-time values; a controlled deadline only for
// a controlled-Stop command.
[[nodiscard]] RemainingStopBudgetDTO Budget(const ResolvedParticipantStopStageDTO& stage,
                                            std::int64_t elapsed = 0) {
  RemainingStopBudgetDTO result{stage.stop_event_id, elapsed, std::nullopt};
  if (ControlledCommand(stage)) {
    result.remaining_controlled_deadline_ns = 1'000'000'000LL - elapsed;
  }
  return result;
}

struct ExactFixture final {
  ResolvedStopBasePlanDTO base;
  RuntimeParticipantBinding binding;
  RuntimeParticipantStopReadiness readiness;
  ResolvedParticipantStopStageDTO stage;
};

[[nodiscard]] ExactFixture Fixture(
    const std::size_t stage_index = 0U,
    std::optional<MotionInterruptStopProfileDTO> profile = std::nullopt) {
  auto base = BasePlan();
  if (profile &&
      std::find(profile->fallback_stop_modes.begin(), profile->fallback_stop_modes.end(),
                MotionInterruptStopMode::kSpringBackFast) != profile->fallback_stop_modes.end()) {
    auto& fallbacks =
        base.escalation_stages.front()
            .command_qualification.controlled_substitution_contract->fallback_stop_modes;
    if (std::find(fallbacks.begin(), fallbacks.end(), MotionControlledStopMode::kSpringBackFast) ==
        fallbacks.end())
      fallbacks.push_back(MotionControlledStopMode::kSpringBackFast);
    auto remade = MakeResolvedStopBasePlan(std::move(base));
    EXPECT_TRUE(remade.ok()) << ErrorJson(remade.error());
    base = std::move(remade.value());
  }
  auto binding = Binding(base);
  auto readiness = Readiness(base, binding);
  auto plan = Plan(base, binding, std::move(profile));
  const auto& selected = plan->stage_commands.at(stage_index).resolved_stage;
  ResolvedParticipantStopStageDTO stage{StopEventId(1U),
                                        plan->operation_id,
                                        plan->operation_revision,
                                        plan->participant_id,
                                        ControllerGoalId{OperationNumber(901U), 1U, 3U},
                                        binding.value().controllable_component_id,
                                        binding.value().command_target_id,
                                        binding.value().capability_id,
                                        base.control_domain_id,
                                        base.control_domain_revision,
                                        base.control_binding_id,
                                        base.control_binding_revision,
                                        base.active_control_configuration_id,
                                        base.active_control_configuration_generation,
                                        base.controller_topology_id,
                                        base.topology_revision,
                                        base.control_route_id,
                                        std::nullopt,
                                        std::nullopt,
                                        selected.command_target.provider_runtime_epoch,
                                        {ResourceId("joint.1"), ResourceId("joint.2")},
                                        selected.containment_granularity,
                                        base.stop_evidence_policy_id,
                                        base.stop_evidence_policy_revision,
                                        std::move(plan),
                                        stage_index};
  auto made =
      MakeResolvedParticipantStopStage(stage, Budget(stage), readiness, binding, stage.resources);
  EXPECT_TRUE(made.ok()) << ErrorJson(made.error());
  return ExactFixture{std::move(base), std::move(binding), std::move(readiness),
                      std::move(made.value())};
}

[[nodiscard]] Result<void> ValidateStage(const ExactFixture& fixture,
                                         const ResolvedParticipantStopStageDTO& stage,
                                         const RemainingStopBudgetDTO& budget) {
  return ValidateResolvedParticipantStopStage(stage, budget, fixture.readiness, fixture.binding,
                                              fixture.stage.resources);
}

[[nodiscard]] ParticipantStopStageResultDTO Success(ResolvedParticipantStopStageDTO stage) {
  ParticipantStopStageResultDTO result{std::move(stage),
                                       StopStageAttemptDispositionDTO::kDispatched,
                                       ParticipantStopStageOutcomeDTO::kSucceeded,
                                       MotionControlledStopMode::kSoftOnPath,
                                       std::nullopt,
                                       3U,
                                       RuntimeEpoch("provider.epoch"),
                                       9U,
                                       10'000'000,
                                       {},
                                       std::nullopt};
  const auto& requirements = result.request.participant_stop_plan->stage_commands.front()
                                 .resolved_stage.evidence_requirements;
  result.source_epoch = requirements.front().resolved_source.runtime_target.provider_runtime_epoch;
  for (const auto& requirement : requirements) {
    result.evidence_items.push_back(StopEvidenceItemDTO{
        requirement.requirement.evidence_item_id, requirement.requirement.evidence_kind,
        StopEvidenceItemStateDTO::kSatisfied, requirement.resolved_source,
        requirement.resolved_source.runtime_target.provider_runtime_epoch, 9U, 1'000'000,
        JsonValueDTO{true}, std::nullopt});
  }
  return result;
}

[[nodiscard]] Result<void> ValidateResult(const ExactFixture& fixture,
                                          const ParticipantStopStageResultDTO& result) {
  return ValidateParticipantStopStageResult(result, fixture.readiness, fixture.binding,
                                            fixture.stage.resources);
}

TEST(ParticipantStopStageTest, AcceptsExactVerifiedPreparedStageAndShortenedBudget) {
  const auto fixture = Fixture();
  const auto budget = Budget(fixture.stage);
  EXPECT_TRUE(ValidateStage(fixture, fixture.stage, budget).ok());
  EXPECT_TRUE(ValidateResult(fixture, Success(fixture.stage)).ok());
}

TEST(ParticipantStopStageTest, AcceptsRegisteredControlPathProviderWithoutCapabilityBinding) {
  const auto initial = Fixture();
  const auto registered = std::find_if(
      initial.stage.participant_stop_plan->stage_commands.begin(),
      initial.stage.participant_stop_plan->stage_commands.end(), [](const auto& command) {
        return command.resolved_stage.containment_command.command_kind ==
               StopContainmentCommandKind::kRegistered;
      });
  ASSERT_NE(registered, initial.stage.participant_stop_plan->stage_commands.end());
  const auto stage_index = static_cast<std::size_t>(
      std::distance(initial.stage.participant_stop_plan->stage_commands.begin(), registered));
  const auto fixture = Fixture(stage_index);
  EXPECT_FALSE(fixture.stage.capability_provider_binding_id.has_value());
  EXPECT_TRUE(ValidateStage(fixture, fixture.stage, Budget(fixture.stage)).ok());
  // A controlled deadline belongs to a controlled-Stop command only.
  auto controlled = Budget(fixture.stage);
  controlled.remaining_controlled_deadline_ns = 1'000'000'000LL;
  EXPECT_FALSE(ValidateStage(fixture, fixture.stage, controlled).ok());
}

TEST(ParticipantStopStageTest, AcceptsDirectTargetWhenSupportingProviderIsCoLocated) {
  const auto fixture = Fixture();
  auto value = fixture.binding.value();
  const auto& path = *value.control_path;
  value.supporting_capability_provider_paths = {RuntimeCapabilityProviderPathDTO{
      CapabilityId("planning.motion.pose_goal"),
      CapabilityDefinitionRevision("planning.motion.pose_goal.revision"),
      CapabilityProviderBindingId("planning.motion.pose_goal.provider"),
      CapabilityProviderBindingRevision("planning.motion.pose_goal.provider.revision"),
      path.provider_instance_id,
      path.provider_manifest_id,
      path.provider_manifest_revision,
      path.provider_runtime_unit_id,
      path.provider_runtime_epoch}};
  auto colocated = verify_runtime_participant_binding(std::move(value));
  ASSERT_TRUE(colocated.ok()) << ErrorJson(colocated.error());

  EXPECT_FALSE(fixture.stage.capability_provider_binding_id.has_value());
  EXPECT_TRUE(ValidateResolvedParticipantStopStage(fixture.stage, Budget(fixture.stage),
                                                   fixture.readiness, colocated.value(),
                                                   fixture.stage.resources)
                  .ok());
}

TEST(ParticipantStopStageTest, RejectsForeignOrExtendedBudgetAndExpandedScope) {
  const auto fixture = Fixture();
  ASSERT_TRUE(ControlledCommand(fixture.stage));
  auto foreign = Budget(fixture.stage);
  foreign.stop_event_id = StopEventId(fixture.stage.stop_event_id.value() + 1U);
  EXPECT_FALSE(ValidateStage(fixture, fixture.stage, foreign).ok());
  auto negative = Budget(fixture.stage);
  negative.remaining_controlled_deadline_ns = -1;
  EXPECT_FALSE(ValidateStage(fixture, fixture.stage, negative).ok());
  auto backwards = Budget(fixture.stage);
  backwards.elapsed_since_stop_ns = -1;
  EXPECT_FALSE(ValidateStage(fixture, fixture.stage, backwards).ok());

  auto stage = fixture.stage;
  stage.resources.pop_back();
  EXPECT_FALSE(ValidateStage(fixture, stage, Budget(stage)).ok());
}

TEST(ParticipantStopStageTest, RejectsMutatedReferent) {
  const auto fixture = Fixture();
  auto stage = fixture.stage;
  stage.control_route_id = ControlRouteId("route.foreign");
  EXPECT_FALSE(ValidateStage(fixture, stage, Budget(stage)).ok());

  stage = fixture.stage;
  MutatePlan(stage, [&](PreparedParticipantStopPlanDTO& plan) {
    plan.stage_commands.front().resolved_stage.containment_scope =
        ResolvedStopResourceContainmentScopeDTO{ActivationSetId("activation.foreign"),
                                                stage.resources};
  });
  EXPECT_FALSE(ValidateStage(fixture, stage, Budget(stage)).ok());
}

TEST(ParticipantStopStageTest, RejectsForeignProviderTarget) {
  const auto fixture = Fixture();
  auto stage = fixture.stage;
  MutatePlan(stage, [](PreparedParticipantStopPlanDTO& plan) {
    plan.stage_commands.front().resolved_stage.command_target.provider_manifest_revision =
        ProviderManifestRevision(
            "sha256:ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  });
  EXPECT_FALSE(ValidateStage(fixture, stage, Budget(stage)).ok());

  stage = fixture.stage;
  stage.capability_provider_binding_id = CapabilityProviderBindingId("provider.binding.foreign");
  stage.capability_provider_binding_revision =
      CapabilityProviderBindingRevision("provider.binding.revision.foreign");
  EXPECT_FALSE(ValidateStage(fixture, stage, Budget(stage)).ok());
}

TEST(ParticipantStopStageTest, SupersededNoEffectRequiresCancellationProvenance) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  result.attempt_disposition = StopStageAttemptDispositionDTO::kNotDispatched;
  result.outcome = ParticipantStopStageOutcomeDTO::kSupersededNoEffect;
  result.actual_provider_contract_mode.reset();
  result.recoverable_substitution_reason.reset();
  result.controller_acknowledgement_sequence.reset();
  result.source_epoch.reset();
  result.source_sequence.reset();
  result.error = MakeError("stop_stage_superseded_before_dispatch");
  for (auto& evidence : result.evidence_items) {
    evidence.state = StopEvidenceItemStateDTO::kInapplicable;
    evidence.source_epoch.reset();
    evidence.source_sequence.reset();
    evidence.source_age_at_evaluation_ns.reset();
    evidence.evidence.reset();
    evidence.error = result.error;
  }
  EXPECT_TRUE(ValidateResult(fixture, result).ok());

  result.evidence_items.front().error.reset();
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result = Success(fixture.stage);
  result.evidence_items.front().source_epoch = RuntimeEpoch("foreign.epoch");
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, RejectsClaimedSuccessWithoutFreshTypedEvidence) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  result.evidence_items.front().evidence.reset();
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result = Success(fixture.stage);
  result.evidence_items.front().source_age_at_evaluation_ns =
      result.request.participant_stop_plan->stage_commands.front()
          .resolved_stage.evidence_requirements.front()
          .requirement.source_requirement.freshness_budget_ns +
      1;
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, RejectsFailureWithoutStableErrorOrTerminalEvidence) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  result.outcome = ParticipantStopStageOutcomeDTO::kFailed;
  result.evidence_items.front().state = StopEvidenceItemStateDTO::kFailed;
  result.evidence_items.front().error = MakeError("evidence_failed");
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result.error = MakeError("stop_stage_failed");
  EXPECT_TRUE(ValidateResult(fixture, result).ok());

  result.evidence_items.front().state = StopEvidenceItemStateDTO::kRequiredPending;
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, RequiresAnExplainedDeclaredSubstitution) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  EXPECT_TRUE(ValidateResult(fixture, result).ok());

  ASSERT_TRUE(fixture.base.escalation_stages.front()
                  .command_qualification.controlled_substitution_contract.has_value());

  result.actual_provider_contract_mode = MotionControlledStopMode::kSpringBackHold;
  result.recoverable_substitution_reason = "qualified_spring_back";
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result = Success(fixture.stage);
  result.recoverable_substitution_reason = "reason_without_mode_change";
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, SelectedPrimaryAcceptsItsQualifiedConfiguredLowerFallback) {
  MotionInterruptStopProfileDTO defaults;
  defaults.profile_id = "deployment.arm.stop";
  defaults.stop_mode = MotionInterruptStopMode::kSoftOnPath;
  defaults.deceleration_time_s = 0.5;
  defaults.per_joint_max_deceleration = {{"joint_1", AngularAccelerationDTO{2.0}},
                                         {"joint_2", AngularAccelerationDTO{2.0}}};
  defaults.fallback_stop_modes = {MotionInterruptStopMode::kSpringBackHold,
                                  MotionInterruptStopMode::kSpringBackFast};
  defaults.jerk_limits_enabled = false;
  const auto selected = SelectIoRuleStopProfile(defaults, MotionInterruptStopMode::kSpringBackHold);
  ASSERT_TRUE(selected.ok()) << ErrorJson(selected.error());
  ASSERT_EQ(selected.value().fallback_stop_modes,
            (std::vector{MotionInterruptStopMode::kSpringBackFast}));
  const auto fixture = Fixture(0U, selected.value());
  auto result = Success(fixture.stage);
  result.actual_provider_contract_mode = MotionControlledStopMode::kSpringBackFast;
  result.recoverable_substitution_reason = "selected_hold_unavailable";
  EXPECT_TRUE(ValidateResult(fixture, result).ok());

  result.recoverable_substitution_reason.reset();
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
  result.recoverable_substitution_reason = "mode_above_selected";
  result.actual_provider_contract_mode = MotionControlledStopMode::kSoftOnPath;
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, RequiresActualModeAfterPhysicalDispatch) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  result.actual_provider_contract_mode.reset();
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result.outcome = ParticipantStopStageOutcomeDTO::kFailed;
  result.error = MakeError("stop_stage_failed");
  result.evidence_items.front().state = StopEvidenceItemStateDTO::kFailed;
  result.evidence_items.front().error = MakeError("evidence_failed");
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

TEST(ParticipantStopStageTest, RejectsUnboundedErrorAndNoDispatchLiveEvidence) {
  const auto fixture = Fixture();
  auto result = Success(fixture.stage);
  result.outcome = ParticipantStopStageOutcomeDTO::kFailed;
  // CHANGED-BY: error-text slice (OD-516/518): an error has no free-text detail map;
  // the unbounded part is now an over-long code (the bound `stable_error` checks).
  result.error = MakeError(std::string(129U, 'x'));
  EXPECT_FALSE(ValidateResult(fixture, result).ok());

  result = Success(fixture.stage);
  result.attempt_disposition = StopStageAttemptDispositionDTO::kNotDispatched;
  result.outcome = ParticipantStopStageOutcomeDTO::kFailed;
  result.actual_provider_contract_mode.reset();
  result.controller_acknowledgement_sequence.reset();
  result.source_epoch.reset();
  result.source_sequence.reset();
  result.error = MakeError("stop_stage_refused");
  EXPECT_FALSE(ValidateResult(fixture, result).ok());
}

// OD-496 F1 measurement (not a pass/fail timing gate, rule OD-240): the work
// the Kernel does under its state lock per Stop stage, i.e. stage resolution
// (`resolve_participant_stop_stage` -> MakeResolvedParticipantStopStage, plan
// copy included) and the consumption of its result
// (ValidateParticipantStopStageResult). Run explicitly with
// --gtest_also_run_disabled_tests --gtest_filter='*StopStageWorkTiming*'.
struct TimingFixture final {
  ResolvedStopBasePlanDTO base;
  RuntimeParticipantBinding binding;
  RuntimeParticipantStopReadiness readiness;
  std::vector<HardStopResourceLimitDTO> limits;
  ResolvedParticipantStopStageDTO candidate;
};

[[nodiscard]] TimingFixture MakeTimingFixture(const std::size_t joints) {
  auto base = BasePlan(joints);
  auto binding = Binding(base, joints);
  auto readiness = Readiness(base, binding);
  auto limits = Limits(joints);
  auto plan = Plan(base, binding, std::nullopt, limits);
  const auto& selected = plan->stage_commands.front().resolved_stage;
  std::vector<ResourceId> resources;
  for (const auto& id : JointIds(joints)) resources.emplace_back(id);
  ResolvedParticipantStopStageDTO candidate{StopEventId(1U),
                                            plan->operation_id,
                                            plan->operation_revision,
                                            plan->participant_id,
                                            ControllerGoalId{OperationNumber(901U), 1U, 3U},
                                            binding.value().controllable_component_id,
                                            binding.value().command_target_id,
                                            binding.value().capability_id,
                                            base.control_domain_id,
                                            base.control_domain_revision,
                                            base.control_binding_id,
                                            base.control_binding_revision,
                                            base.active_control_configuration_id,
                                            base.active_control_configuration_generation,
                                            base.controller_topology_id,
                                            base.topology_revision,
                                            base.control_route_id,
                                            std::nullopt,
                                            std::nullopt,
                                            selected.command_target.provider_runtime_epoch,
                                            std::move(resources),
                                            selected.containment_granularity,
                                            base.stop_evidence_policy_id,
                                            base.stop_evidence_policy_revision,
                                            std::move(plan),
                                            0U};
  return TimingFixture{std::move(base), std::move(binding), std::move(readiness),
                       std::move(limits), std::move(candidate)};
}


template <typename Work>
void ReportTiming(const char* label, Work&& work) {
  constexpr std::size_t kWarmup = 100U;
  constexpr std::size_t kSamples = 1000U;
  for (std::size_t index = 0U; index < kWarmup; ++index) work();
  std::vector<std::int64_t> samples;
  samples.reserve(kSamples);
  for (std::size_t index = 0U; index < kSamples; ++index) {
    const auto start = std::chrono::steady_clock::now();
    work();
    samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count());
  }
  std::sort(samples.begin(), samples.end());
  std::printf("[stop-stage-timing] %-44s median %8.1f us  p99 %8.1f us  max %8.1f us\n", label,
              static_cast<double>(samples[kSamples / 2U]) / 1000.0,
              static_cast<double>(samples[kSamples * 99U / 100U]) / 1000.0,
              static_cast<double>(samples.back()) / 1000.0);
}

TEST(ParticipantStopStageTest, DISABLED_StopStageWorkTiming) {
  for (const std::size_t joints : {std::size_t{7U}, std::size_t{6U}, std::size_t{2U}, std::size_t{1U}}) {
    const auto fixture = MakeTimingFixture(joints);
    RemainingStopBudgetDTO budget{fixture.candidate.stop_event_id, 0, 1'000'000'000LL};
    auto made = MakeResolvedParticipantStopStage(
        fixture.candidate, budget, fixture.readiness, fixture.binding, fixture.candidate.resources);
    ASSERT_TRUE(made.ok()) << ErrorJson(made.error());
    const auto result = Success(made.value());
    ASSERT_TRUE(ValidateParticipantStopStageResult(result, fixture.readiness, fixture.binding,
                                                   fixture.candidate.resources)
                    .ok());
    const auto label = std::to_string(joints) + "-resource participant: ";
    ReportTiming((label + "stage resolution").c_str(), [&] {
      auto stage = MakeResolvedParticipantStopStage(
          fixture.candidate, budget, fixture.readiness, fixture.binding,
          fixture.candidate.resources);
      if (!stage.ok()) std::abort();
    });
    // Breakdown of what stays per stage: the stage copy (the plan is
    // referred to, not copied).
    ReportTiming((label + "  of which stage copy").c_str(), [&] {
      auto copy = fixture.candidate;
      if (copy.resources.empty()) std::abort();
    });
    ReportTiming((label + "stage result validation").c_str(), [&] {
      if (!ValidateParticipantStopStageResult(result, fixture.readiness, fixture.binding,
                                              fixture.candidate.resources)
               .ok())
        std::abort();
    });
  }
}

}  // namespace
}  // namespace manyforge::core
