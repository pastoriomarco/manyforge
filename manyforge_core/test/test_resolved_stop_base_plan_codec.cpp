#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/motion_interrupt/stop_profile_mapper.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <string>
#include <utility>

#include "resolved_stop_base_plan_fixture.hpp"

namespace manyforge::core {
namespace {

using namespace stop_base_plan_fixture;

[[nodiscard]] RuntimeResourceBindingDTO Resource(std::string joint, std::string resource_id) {
  return {ResourceRoleId("role." + joint), ResourceId(std::move(resource_id)), std::move(joint),
          "compiled.joint", CoordinateKind::kAngular};
}

[[nodiscard]] std::vector<RuntimeResourceBindingDTO> Resources() {
  return {Resource("joint_1", "joint.1"), Resource("joint_2", "joint.2")};
}

[[nodiscard]] std::vector<HardStopResourceLimitDTO> DefaultLimits() {
  return {{ResourceId("joint.1"), AngularVelocityDTO{0.02}},
          {ResourceId("joint.2"), AngularVelocityDTO{0.02}}};
}

[[nodiscard]] MotionInterruptStopProfileDTO StopProfile() {
  MotionInterruptStopProfileDTO profile;
  profile.profile_id = "scope.soft.v1";
  profile.jerk_limits_enabled = false;
  profile.stop_mode = MotionInterruptStopMode::kSoftOnPath;
  profile.deceleration_time_s = 0.25;
  profile.per_joint_max_deceleration = {
      {"joint_1", AngularAccelerationDTO{2.0}},
      {"joint_2", AngularAccelerationDTO{2.0}},
  };
  profile.allow_natural_completion_on_short_path = true;
  profile.fallback_stop_modes = {MotionInterruptStopMode::kSpringBackHold};
  return profile;
}

[[nodiscard]] PreparedParticipantStopPlanContextDTO PreparedContext() {
  return {OperationNumber(1001U),
          OperationRevision(3U),
          OperationParticipantId{OperationNumber(901U), 1U},
          ProgramRevision(Digest('1')),
          ProgramBindingId(Digest('2')),
          ProgramRunNumber(124U),
          StopProfile(),
          ParticipantStopProfilePurposeDTO::kMotionInterruptScope,
          std::string("scope.contact"),
          MotionInterruptNodeCategory::kGeneric};
}

[[nodiscard]] ProviderContractRefDTO MotionContract() {
  return {ProviderContractRoleId("stop.command"),
          SchemaId(std::string(kMotionControlledStopContractSchemaId)),
          SchemaRevision(std::string(kMotionControlledStopContractSchemaRevision))};
}

[[nodiscard]] ResolvedStopEvidenceRequirementDTO ResolvedProviderEvidence(std::string evidence_id) {
  StopEvidenceRequirementDTO requirement{
      StopEvidenceItemId(std::move(evidence_id)),
      StopEvidenceRequirementKind::kIoSafeOutput,
      Contract(),
      std::nullopt,
      {StopEvidenceSourceKind::kProviderEvidence,
       250'000'000LL,
       EndpointRoleId("evidence.stop"),
       {}},
      {StopEvidenceObservationKind::kPostCommandSample, std::nullopt}};
  return {requirement,
          {StopEvidenceSourceKind::kProviderEvidence, Target("evidence.stop", "evidence.stop"),
           std::nullopt, std::nullopt, Contract()}};
}

[[nodiscard]] ResolvedStopEscalationStageDTO SafetyStage() {
  return {2U,
          StopEscalationStageId("stage.safety"),
          StopEscalationStageKind::kSafetySystemRequest,
          ContainmentGranularity::kControllerSet,
          {StopContainmentCommandKind::kRegistered,
           Contract(), RegisteredStopCommandKindId("manyforge.stop.safety.protective_request")},
          JsonObjectDTO{},
          {StopActionClass::kSafetySystemRequest, std::nullopt,
           SafetySystemRequestActionClass::kProtectiveStopRequest,
           CommissionedStopInterfaceId("stop.interface.protective"),
           CommissionedStopInterfaceRevision(Digest('5')),
           Artifact(std::string(kStopInterfaceCommissioningArtifactRole),
                    std::string(kStopInterfaceCommissioningMediaType), '5')},
          Target("command.stop", "command.stop"),
          ResolvedStopControllerSetContainmentScopeDTO{
              ActivationSetId("activation.main"),
              {{ControllerRoleId("controller.arm"), "controller.arm"}}},
          StopEvidenceConjunction::kAllOf,
          {ResolvedMotionRest("evidence.safety.rest")}};
}

[[nodiscard]] ResolvedStopBasePlanDTO Plan() {
  auto made = MakeResolvedStopBasePlan(Candidate());
  EXPECT_TRUE(made.ok()) << (made.ok() ? std::string() : ErrorJson(made.error()));
  return made.value();
}

[[nodiscard]] ResolvedStopBasePlanDTO PreparedBasePlan() {
  auto candidate = Candidate();
  auto& nominal = candidate.escalation_stages.front();
  nominal.containment_command.provider_contract_ref = MotionContract();
  nominal.command_qualification.controlled_substitution_contract->provider_contract_ref =
      MotionContract();
  JsonValueDTO::Array limits;
  for (const auto& resource : {std::string("joint.1"), std::string("joint.2")}) {
    limits.emplace_back(JsonObjectDTO{
        {"resource_id", JsonValueDTO{resource}},
        {"max_deceleration", JsonValueDTO{JsonObjectDTO{
                                 {"coordinate_kind", JsonValueDTO{std::string("angular_rad_s2")}},
                                 {"value_rad_s2", JsonValueDTO{2.0}}}}},
        {"settle_velocity_threshold",
         JsonValueDTO{JsonObjectDTO{{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s")}},
                                    {"value_rad_s", JsonValueDTO{0.02}}}}},
    });
  }
  nominal.default_contract_parameters = JsonObjectDTO{
      {"stop_mode", JsonValueDTO{std::string("soft_on_path")}},
      {"jerk_limits_enabled", JsonValueDTO{false}},
      {"deceleration_time_s", JsonValueDTO{0.5}},
      {"per_resource_limits", JsonValueDTO{std::move(limits)}},
      {"allow_natural_completion_on_short_path", JsonValueDTO{true}},
      {"fallback_stop_modes",
       JsonValueDTO{JsonValueDTO::Array{JsonValueDTO{std::string("spring_back_hold")}}}},
  };
  auto made = MakeResolvedStopBasePlan(std::move(candidate));
  EXPECT_TRUE(made.ok()) << (made.ok() ? std::string() : ErrorJson(made.error()));
  return made.value();
}

[[nodiscard]] std::string GoldenBytes() {
  const auto path =
      std::filesystem::path(MANYFORGE_CORE_TEST_GOLDEN_DIR) / "resolved_stop_base_plan.v1.json";
  std::ifstream stream(path, std::ios::binary);
  EXPECT_TRUE(stream.is_open()) << path;
  std::string bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
  EXPECT_TRUE(bytes.ends_with('\n')) << path;
  if (bytes.ends_with('\n')) {
    bytes.pop_back();
  }
  return bytes;
}

TEST(ResolvedStopBasePlanCodec, EmitsStableCanonicalBytesAndOwnIdentity) {
  const auto plan = Plan();
  ASSERT_TRUE(VerifyResolvedStopBasePlan(plan).ok());
  const auto encoded = EncodeResolvedStopBasePlan(plan);
  ASSERT_TRUE(encoded.ok());
  EXPECT_EQ(GoldenBytes(), encoded.value());
  EXPECT_TRUE(encoded.value().starts_with(
      "{\"activation_set_id\":\"activation.main\",\"active_control_configuration_generation\":7"));
  EXPECT_NE(encoded.value().find("\"api_version\":\"manyforge.resolved_stop_base_plan.v1\""),
            std::string::npos);
  EXPECT_NE(encoded.value().find("\"resolved_stop_base_plan_id\":\"" +
                                 plan.resolved_stop_base_plan_id.value() + "\""),
            std::string::npos);

  // These two constants are the cross-language normalized-byte/ID golden.
  EXPECT_EQ(plan.resolved_stop_base_plan_id.value(),
            "sha256:7fce11a5a4d9b14157cfd341eeefd7c1f34a4ca88cdef384a2b517600a050662");
  EXPECT_EQ(content_identity::sha256_digest(encoded.value()),
            "sha256:9d76981b81e07bf90cf983988df44250948fd45bf553057e7daa0b48674620fa");
}

TEST(ResolvedStopBasePlanCodec, OwnIdIsOmittedAndEverySemanticJoinRotatesIt) {
  auto different_placeholder = Candidate();
  different_placeholder.resolved_stop_base_plan_id = ResolvedStopBasePlanId(Digest('0'));
  auto remade = MakeResolvedStopBasePlan(std::move(different_placeholder));
  ASSERT_TRUE(remade.ok());
  EXPECT_EQ(remade.value().resolved_stop_base_plan_id, Plan().resolved_stop_base_plan_id);

  auto changed = Candidate();
  changed.escalation_stages.front().command_target.runtime_unit_epoch =
      RuntimeEpoch("runtime.epoch.2");
  auto changed_plan = MakeResolvedStopBasePlan(std::move(changed));
  ASSERT_TRUE(changed_plan.ok());
  EXPECT_NE(changed_plan.value().resolved_stop_base_plan_id, Plan().resolved_stop_base_plan_id);

  auto forged = Plan();
  forged.resolved_stop_base_plan_id = ResolvedStopBasePlanId(Digest('0'));
  EXPECT_FALSE(VerifyResolvedStopBasePlan(forged).ok());
  EXPECT_FALSE(EncodeResolvedStopBasePlan(forged).ok());
}

TEST(ResolvedStopBasePlanCodec, RejectsConditionalEndpointAndOverlayFields) {
  auto focused_target = Candidate();
  focused_target.escalation_stages.front().command_target.endpoint_role_id.reset();
  focused_target.escalation_stages.front().command_target.logical_endpoint_symbol.reset();
  EXPECT_TRUE(MakeResolvedStopBasePlan(std::move(focused_target)).ok());

  auto partial_endpoint = Candidate();
  partial_endpoint.escalation_stages.front().command_target.logical_endpoint_symbol.reset();
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(partial_endpoint)).ok());

  auto partial_overlay = Candidate();
  auto& target = partial_overlay.escalation_stages.front().command_target;
  target.external_resource_alias = ExternalResourceAlias("site.robot");
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(partial_overlay)).ok());

  auto complete_overlay = Candidate();
  auto& complete = complete_overlay.escalation_stages.front().command_target;
  complete.external_resource_alias = ExternalResourceAlias("site.robot");
  complete.external_resource_kind = ExternalResourceKind::kServiceEndpoint;
  complete.site_overlay_id = SiteOverlayId("site.main");
  complete.site_overlay_revision = SiteOverlayRevision(Digest('1'));
  complete.site_overlay_non_secret_digest = ContentDigest(Digest('2'));
  complete.site_overlay_value_ref = SiteOverlayValueRef("robot.service");
  EXPECT_TRUE(MakeResolvedStopBasePlan(std::move(complete_overlay)).ok());
}

TEST(ResolvedStopBasePlanCodec, RejectsSourceAndQualificationConfusion) {
  auto canonical_authorities = Candidate();
  canonical_authorities.escalation_stages.front()
      .evidence_requirements.front()
      .requirement.source_requirement.allowed_authority_classes = {StateAuthorityClass::kCommanded,
                                                                   StateAuthorityClass::kMeasured};
  EXPECT_TRUE(MakeResolvedStopBasePlan(std::move(canonical_authorities)).ok());

  auto reversed_authorities = Candidate();
  reversed_authorities.escalation_stages.front()
      .evidence_requirements.front()
      .requirement.source_requirement.allowed_authority_classes = {StateAuthorityClass::kMeasured,
                                                                   StateAuthorityClass::kCommanded};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(reversed_authorities)).ok());

  auto wrong_source = Candidate();
  wrong_source.escalation_stages.front().evidence_requirements.front().resolved_source.source_kind =
      StopEvidenceSourceKind::kProviderEvidence;
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_source)).ok());

  auto wrong_authority = Candidate();
  wrong_authority.escalation_stages.front()
      .evidence_requirements.front()
      .resolved_source.state_authority_class = StateAuthorityClass::kPredicted;
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_authority)).ok());

  auto false_controlled_floor = Candidate();
  false_controlled_floor.escalation_stages.back().command_qualification = {
      StopActionClass::kControlled,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(false_controlled_floor)).ok());

  auto provider_evidence = Candidate();
  provider_evidence.escalation_stages.front().evidence_requirements = {
      ResolvedProviderEvidence("evidence.nominal.provider")};
  EXPECT_TRUE(MakeResolvedStopBasePlan(std::move(provider_evidence)).ok());

  auto wrong_provider_contract = Candidate();
  wrong_provider_contract.escalation_stages.front().evidence_requirements = {
      ResolvedProviderEvidence("evidence.nominal.provider")};
  wrong_provider_contract.escalation_stages.front()
      .evidence_requirements.front()
      .resolved_source.provider_contract_ref = ProviderContractRefDTO{
      ProviderContractRoleId("stop.other"), SchemaId("manyforge.value_schema.stop.command.v1"),
      SchemaRevision(Digest('1'))};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_provider_contract)).ok());
}

TEST(ResolvedStopBasePlanCodec, AcceptsOnlyCompleteFinalCommissionedSafetyStage) {
  auto commissioned = Candidate();
  commissioned.escalation_stages.push_back(SafetyStage());
  EXPECT_TRUE(MakeResolvedStopBasePlan(commissioned).ok());

  auto missing_commissioning = commissioned;
  missing_commissioning.escalation_stages.back()
      .command_qualification.commissioning_evidence_artifact_ref.reset();
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(missing_commissioning)).ok());

  auto wrong_action = commissioned;
  wrong_action.escalation_stages.back().command_qualification.safety_system_request_action_class =
      SafetySystemRequestActionClass::kEmergencyStopRequest;
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_action)).ok());

  auto not_final = commissioned;
  auto trailing = HardStage();
  trailing.stage_index = 3U;
  trailing.stop_escalation_stage_id = StopEscalationStageId("stage.trailing");
  not_final.escalation_stages.push_back(std::move(trailing));
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(not_final)).ok());
}

TEST(ResolvedStopBasePlanCodec, RejectsOrderAndNarrowing) {
  auto wrong_index = Candidate();
  wrong_index.escalation_stages.back().stage_index = 0U;
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_index)).ok());

  auto no_hard_floor = Candidate();
  no_hard_floor.escalation_stages.pop_back();
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(no_hard_floor)).ok());

  auto narrow = Candidate();
  narrow.escalation_stages.front().containment_granularity = ContainmentGranularity::kControllerSet;
  narrow.escalation_stages.front().containment_scope = ResolvedStopControllerSetContainmentScopeDTO{
      ActivationSetId("activation.main"),
      {{ControllerRoleId("controller.arm"), "controller.arm"},
       {ControllerRoleId("controller.tool"), "controller.tool"}}};
  narrow.escalation_stages.back().containment_scope = ResolvedStopControllerSetContainmentScopeDTO{
      ActivationSetId("activation.main"), {{ControllerRoleId("controller.arm"), "controller.arm"}}};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(narrow)).ok());

  auto repeated_controller_role = Candidate();
  auto& controller_scope = std::get<ResolvedStopControllerSetContainmentScopeDTO>(
      repeated_controller_role.escalation_stages.back().containment_scope);
  controller_scope.controllers.push_back({ControllerRoleId("controller.arm"), "controller.second"});
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(repeated_controller_role)).ok());

  auto unordered_resources = Candidate();
  auto& resources = std::get<ResolvedStopResourceContainmentScopeDTO>(
      unordered_resources.escalation_stages.front().containment_scope);
  std::reverse(resources.resource_ids.begin(), resources.resource_ids.end());
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(unordered_resources)).ok());

  auto foreign_domain = Candidate();
  foreign_domain.escalation_stages.back().containment_granularity =
      ContainmentGranularity::kControlDomain;
  foreign_domain.escalation_stages.back().containment_scope =
      ResolvedStopControlDomainContainmentScopeDTO{ActivationSetId("activation.main"),
                                                   ControlDomainId("domain.other"),
                                                   ControlDomainRevision(Digest('c'))};
  foreign_domain.containment_granularity = ContainmentGranularity::kControlDomain;
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(foreign_domain)).ok());
}

TEST(ResolvedStopBasePlanCodec, RejectsUnsafeAndNonCanonicalValues) {
  auto unsafe_sequence = Candidate();
  unsafe_sequence.source_sequence = static_cast<std::uint64_t>(9'007'199'254'740'992ULL);
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(unsafe_sequence)).ok());

  auto nonfinite = Candidate();
  nonfinite.escalation_stages.front().default_contract_parameters->at("stop_mode") =
      JsonValueDTO{std::numeric_limits<double>::infinity()};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(nonfinite)).ok());

  auto wrong_store_key = Candidate();
  wrong_store_key.source_template.artifact_ref.content_addressed_store_key =
      ContentAddressedStoreKey("sha256/not-the-digest");
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(wrong_store_key)).ok());

  auto control_stage_claims_hard_command = Candidate();
  control_stage_claims_hard_command.escalation_stages.front().containment_command = {
      StopContainmentCommandKind::kRegistered,
      Contract(), RegisteredStopCommandKindId("manyforge.stop.software_hard")};
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(control_stage_claims_hard_command)).ok());

  auto exceeds_parser_ceiling = Candidate();
  JsonValueDTO::Array large_parameters;
  large_parameters.reserve(256U);
  for (std::size_t index = 0U; index < 256U; ++index) {
    large_parameters.emplace_back();
    large_parameters.back().value = std::string(65'536U, 'x');
  }
  exceeds_parser_ceiling.escalation_stages.front().default_contract_parameters->emplace(
      "large", JsonValueDTO{std::move(large_parameters)});
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(exceeds_parser_ceiling)).ok());

  auto exceeds_document_depth = Candidate();
  JsonValueDTO nested;
  nested.value = std::string("leaf");
  for (std::size_t depth = 0U; depth < 30U; ++depth) {
    JsonObjectDTO parent;
    parent.emplace("nested", std::move(nested));
    nested.value = std::move(parent);
  }
  exceeds_document_depth.escalation_stages.front().default_contract_parameters->emplace(
      "deep", std::move(nested));
  EXPECT_FALSE(MakeResolvedStopBasePlan(std::move(exceeds_document_depth)).ok());
}

TEST(PreparedParticipantStopPlanCodec, FreezesProfileMappingAndDeploymentDefaultsBeforeDispatch) {
  const auto base = PreparedBasePlan();
  const auto resources = Resources();
  const auto defaults = DefaultLimits();
  const auto made = MakePreparedParticipantStopPlan(base, PreparedContext(), resources, defaults);

  ASSERT_TRUE(made.ok()) << (made.ok() ? std::string() : ErrorJson(made.error()));
  const auto& plan = *made.value();
  EXPECT_EQ(plan.resolved_stop_base_plan_id, base.resolved_stop_base_plan_id);
  ASSERT_EQ(plan.stage_commands.size(), base.escalation_stages.size());
  EXPECT_EQ(plan.stage_commands[0].resolved_stage, base.escalation_stages[0]);
  EXPECT_EQ(plan.stage_commands[0].parameter_source,
            StopStageParameterSourceDTO::kParticipantProfileMapping);
  EXPECT_EQ(plan.stage_commands[1].parameter_source,
            StopStageParameterSourceDTO::kDeploymentDefault);
  EXPECT_EQ(plan.stage_commands[1].validated_contract_parameters,
            base.escalation_stages[1].default_contract_parameters);
  // Make writes the plan's canonical bytes once; every holder embeds them.
  const std::string encoded(made.value().canonical_json());
  EXPECT_NE(encoded.find("\"parameter_source\":\"participant_profile_mapping\""),
            std::string::npos);
  EXPECT_NE(encoded.find("\"parameter_source\":\"deployment_default\""), std::string::npos);
  EXPECT_EQ(content_identity::sha256_digest(encoded),
            "sha256:40d2c00a572cbddbb6bbb5410ede98ef9509d4d0e09fd85da0c86e777387238f");
  EXPECT_EQ(plan.participant_stop_invocation_plan_digest.value(),
            "sha256:1b660de536d337d5cdf797972456d5b7abef06cb7b5a804f6577f9cf4d70083d");
}

TEST(PreparedParticipantStopPlanCodec, AcceptsFastFaultProfileAndPreservesClosedPlan) {
  const auto base = PreparedBasePlan();
  auto context = PreparedContext();
  context.participant_stop_profile->profile_id = "fault_spring_back_fast";
  context.participant_stop_profile->stop_mode = MotionInterruptStopMode::kSpringBackFast;
  context.participant_stop_profile->fallback_stop_modes.clear();
  context.participant_stop_profile->allow_natural_completion_on_short_path = false;
  context.participant_stop_profile_purpose = ParticipantStopProfilePurposeDTO::kFault;
  context.motion_interrupt_scope_id.reset();
  const auto made = MakePreparedParticipantStopPlan(base, context, Resources(), DefaultLimits());
  ASSERT_TRUE(made.ok()) << ErrorJson(made.error());
  EXPECT_EQ(made.value()->participant_stop_profile, context.participant_stop_profile);
  EXPECT_EQ(made.value()->participant_stop_profile_purpose,
            ParticipantStopProfilePurposeDTO::kFault);
  const auto& parameters = *made.value()->stage_commands.front().validated_contract_parameters;
  EXPECT_EQ(parameters.at("stop_mode"), JsonValueDTO{std::string("spring_back_fast")});
  EXPECT_FALSE(made.value().canonical_json().empty());
}

TEST(PreparedParticipantStopPlanCodec, KeepsOrdinaryAndScopePlansDistinct) {
  const auto base = PreparedBasePlan();
  const auto resources = Resources();
  const auto defaults = DefaultLimits();
  auto profiled = MakePreparedParticipantStopPlan(base, PreparedContext(), resources, defaults);
  ASSERT_TRUE(profiled.ok());

  auto ordinary_context = PreparedContext();
  ordinary_context.participant_stop_profile.reset();
  ordinary_context.participant_stop_profile_purpose = ParticipantStopProfilePurposeDTO::kOrdinary;
  ordinary_context.motion_interrupt_scope_id.reset();
  auto ordinary =
      MakePreparedParticipantStopPlan(base, std::move(ordinary_context), resources, defaults);
  ASSERT_TRUE(ordinary.ok());
  EXPECT_NE(ordinary.value()->participant_stop_invocation_plan_digest,
            profiled.value()->participant_stop_invocation_plan_digest);
  EXPECT_FALSE(ordinary.value() == profiled.value());
  EXPECT_TRUE(std::all_of(ordinary.value()->stage_commands.begin(),
                          ordinary.value()->stage_commands.end(), [](const auto& stage) {
                            return !stage.parameter_source.has_value() ||
                                   stage.parameter_source ==
                                       StopStageParameterSourceDTO::kDeploymentDefault;
                          }));

  auto other_scope = PreparedContext();
  other_scope.motion_interrupt_scope_id = "scope.other";
  auto other = MakePreparedParticipantStopPlan(base, std::move(other_scope), resources, defaults);
  ASSERT_TRUE(other.ok());
  EXPECT_NE(other.value()->participant_stop_invocation_plan_digest,
            profiled.value()->participant_stop_invocation_plan_digest);

  // The same referents make an equal plan.
  auto again = MakePreparedParticipantStopPlan(base, PreparedContext(), resources, defaults);
  ASSERT_TRUE(again.ok());
  EXPECT_TRUE(again.value() == profiled.value());
  EXPECT_TRUE(profiled.value().matches(again.value().shared()));
  EXPECT_EQ(again.value().canonical_json(), profiled.value().canonical_json());
}

TEST(PreparedParticipantStopPlanCodec, FreezesJerkPolicyInProfileContractAndIdentity) {
  const auto base = PreparedBasePlan();
  const auto resources = Resources();
  const auto defaults = DefaultLimits();
  auto context = PreparedContext();
  context.participant_stop_profile->jerk_limits_enabled = true;
  const auto on = MakePreparedParticipantStopPlan(base, context, resources, defaults);
  ASSERT_TRUE(on.ok()) << ErrorJson(on.error());
  // Only authored jerk is frozen; the default is derived per Stop phase.
  EXPECT_TRUE(on.value()->participant_stop_profile->per_joint_max_jerk.empty());
  context.participant_stop_profile->jerk_limits_enabled = false;
  const auto off = MakePreparedParticipantStopPlan(base, context, resources, defaults);
  ASSERT_TRUE(off.ok());
  EXPECT_TRUE(off.value()->participant_stop_profile->per_joint_max_jerk.empty());
  EXPECT_NE(on.value()->participant_stop_invocation_plan_digest,
            off.value()->participant_stop_invocation_plan_digest);
}

TEST(PreparedParticipantStopPlanCodec, DeploymentDefaultFreezesTheJerkChoiceButNoDefaultJerk) {
  auto candidate = PreparedBasePlan();
  candidate.escalation_stages.front().default_contract_parameters->at("jerk_limits_enabled") =
      JsonValueDTO{true};
  const auto base = MakeResolvedStopBasePlan(candidate);
  ASSERT_TRUE(base.ok());
  auto context = PreparedContext();
  context.participant_stop_profile.reset();
  context.participant_stop_profile_purpose = ParticipantStopProfilePurposeDTO::kOrdinary;
  context.motion_interrupt_scope_id.reset();
  const auto prepared =
      MakePreparedParticipantStopPlan(base.value(), context, Resources(), DefaultLimits());
  ASSERT_TRUE(prepared.ok()) << ErrorJson(prepared.error());
  const auto& stage = prepared.value()->stage_commands.front();
  EXPECT_EQ(stage.parameter_source, StopStageParameterSourceDTO::kDeploymentDefault);
  const auto decoded = map_motion_controlled_stop_contract_parameters_to_profile(
      *stage.validated_contract_parameters, Resources(), "default.profile");
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value().jerk_limits_enabled, true);
  // No default jerk is frozen before dispatch; the planner derives it
  // per Stop phase from the lane's lead-in (main's formula).
  EXPECT_TRUE(decoded.value().per_joint_max_jerk.empty());
  candidate.escalation_stages.front().default_contract_parameters->erase("jerk_limits_enabled");
  const auto legacy = MakeResolvedStopBasePlan(candidate);
  ASSERT_TRUE(legacy.ok());
  EXPECT_FALSE(
      MakePreparedParticipantStopPlan(legacy.value(), context, Resources(), DefaultLimits()).ok());
}

TEST(PreparedParticipantStopPlanCodec, RejectsPurposeCoverageAndSubstitutionConfusion) {
  const auto base = PreparedBasePlan();
  const auto resources = Resources();
  const auto defaults = DefaultLimits();

  auto missing_scope = PreparedContext();
  missing_scope.motion_interrupt_scope_id.reset();
  EXPECT_FALSE(
      MakePreparedParticipantStopPlan(base, std::move(missing_scope), resources, defaults).ok());

  auto incomplete = Resources();
  incomplete.pop_back();
  EXPECT_FALSE(MakePreparedParticipantStopPlan(base, PreparedContext(), incomplete, defaults).ok());

  auto unqualified_base = PreparedBasePlan();
  unqualified_base.escalation_stages.front()
      .command_qualification.controlled_substitution_contract.reset();
  auto made_unqualified = MakeResolvedStopBasePlan(std::move(unqualified_base));
  ASSERT_TRUE(made_unqualified.ok());
  EXPECT_FALSE(MakePreparedParticipantStopPlan(made_unqualified.value(), PreparedContext(),
                                               resources, defaults)
                   .ok());

  auto precision = PreparedContext();
  precision.node_category = MotionInterruptNodeCategory::kPrecisionContact;
  // Precision-contact is editor guidance, not a Core refusal.
  EXPECT_TRUE(
      MakePreparedParticipantStopPlan(base, std::move(precision), resources, defaults).ok());
}

}  // namespace

TEST(ResolvedStopBasePlanCodec, PneumaticFactSealsZeroFloorWithoutChangingAbsentGolden) {
  const auto ordinary = Plan();
  EXPECT_FALSE(ordinary.gripper_actuation_kind);
  ASSERT_TRUE(EncodeResolvedStopBasePlan(ordinary).ok());
  EXPECT_EQ(EncodeResolvedStopBasePlan(ordinary).value(), GoldenBytes());
  auto candidate = Candidate();
  candidate.gripper_actuation_kind = GripperActuationKind::kPneumatic;
  candidate.escalation_stages.erase(candidate.escalation_stages.begin() + 1,
                                    candidate.escalation_stages.end());
  candidate.containment_granularity = candidate.escalation_stages.back().containment_granularity;
  const auto made = MakeResolvedStopBasePlan(candidate);
  ASSERT_TRUE(made.ok()) << ErrorJson(made.error());
  const auto encoded = EncodeResolvedStopBasePlan(made.value());
  ASSERT_TRUE(encoded.ok());
  EXPECT_NE(encoded.value().find("\"gripper_actuation_kind\":\"pneumatic\""), std::string::npos);
  EXPECT_NE(made.value().resolved_stop_base_plan_id, ordinary.resolved_stop_base_plan_id);
  auto absent = candidate;
  absent.gripper_actuation_kind.reset();
  EXPECT_FALSE(MakeResolvedStopBasePlan(absent).ok());
  auto position = candidate;
  position.gripper_actuation_kind = GripperActuationKind::kPositionCommanded;
  EXPECT_FALSE(MakeResolvedStopBasePlan(position).ok());
  auto unknown = candidate;
  unknown.gripper_actuation_kind = static_cast<GripperActuationKind>(255);
  EXPECT_FALSE(MakeResolvedStopBasePlan(unknown).ok());
  auto malformed = candidate;
  malformed.escalation_stages.front().stage_index = 1U;
  EXPECT_FALSE(MakeResolvedStopBasePlan(malformed).ok());
  auto foreign_scope = candidate;
  foreign_scope.containment_granularity = ContainmentGranularity::kControllerSet;
  EXPECT_FALSE(MakeResolvedStopBasePlan(foreign_scope).ok());
  auto foreign_class = candidate;
  foreign_class.escalation_stages.front().command_qualification.stop_action_class =
      StopActionClass::kSoftwareHard;
  EXPECT_FALSE(MakeResolvedStopBasePlan(foreign_class).ok());
  auto forged = made.value();
  forged.resolved_stop_base_plan_id = ordinary.resolved_stop_base_plan_id;
  EXPECT_FALSE(VerifyResolvedStopBasePlan(forged).ok());
}

TEST(ResolvedStopBasePlanCodec, ActuationKindIsSealedAndPositionKeepsHardFloor) {
  auto position = Candidate();
  position.gripper_actuation_kind = GripperActuationKind::kPositionCommanded;
  const auto made = MakeResolvedStopBasePlan(position);
  ASSERT_TRUE(made.ok()) << ErrorJson(made.error());
  EXPECT_NE(made.value().resolved_stop_base_plan_id, Plan().resolved_stop_base_plan_id);
  const auto bytes = EncodeResolvedStopBasePlan(made.value());
  ASSERT_TRUE(bytes.ok());
  EXPECT_NE(bytes.value().find("\"gripper_actuation_kind\":\"position_commanded\""),
            std::string::npos);
  auto forged = made.value();
  forged.gripper_actuation_kind = GripperActuationKind::kPneumatic;
  EXPECT_FALSE(VerifyResolvedStopBasePlan(forged).ok());
  auto pneumatic_with_floor = Candidate();
  pneumatic_with_floor.gripper_actuation_kind = GripperActuationKind::kPneumatic;
  EXPECT_FALSE(MakeResolvedStopBasePlan(pneumatic_with_floor).ok());
}

TEST(PreparedParticipantStopPlanCodec, OrderedFallbacksKeepNewBaseAndInvocationReferencesExact) {
  auto candidate = PreparedBasePlan();
  candidate.escalation_stages.front()
      .command_qualification.controlled_substitution_contract->fallback_stop_modes = {
      MotionControlledStopMode::kSpringBackHold, MotionControlledStopMode::kSpringBackFast};
  const auto base = MakeResolvedStopBasePlan(std::move(candidate));
  ASSERT_TRUE(base.ok());
  auto context = PreparedContext();
  context.participant_stop_profile->fallback_stop_modes = {
      MotionInterruptStopMode::kSpringBackHold, MotionInterruptStopMode::kSpringBackFast};
  const auto plan =
      MakePreparedParticipantStopPlan(base.value(), context, Resources(), DefaultLimits());
  ASSERT_TRUE(plan.ok()) << ErrorJson(plan.error());
  EXPECT_EQ(plan.value()->resolved_stop_base_plan_id, base.value().resolved_stop_base_plan_id);
  EXPECT_NE(plan.value().canonical_json().find("\"fallback_stop_modes\":[\"spring_back_hold\",\"spring_back_fast\"]"),
            std::string::npos);
  auto unqualified = context;
  auto limited_base = base.value();
  limited_base.escalation_stages.front()
      .command_qualification.controlled_substitution_contract->fallback_stop_modes = {
      MotionControlledStopMode::kSpringBackHold};
  const auto limited = MakeResolvedStopBasePlan(std::move(limited_base));
  ASSERT_TRUE(limited.ok());
  EXPECT_FALSE(
      MakePreparedParticipantStopPlan(limited.value(), unqualified, Resources(), DefaultLimits())
          .ok());
}

}  // namespace manyforge::core
