#pragma once

// The reference resolved Stop base plan as a typed C++ value. It is exactly
// the value test/golden/resolved_stop_base_plan.v1.json encodes;
// test_resolved_stop_base_plan_codec.cpp asserts that EncodeResolvedStopBasePlan
// of this value equals the golden bytes. Fixtures that need a base plan start
// from this value (there is no decoder: a base plan is made, never read back).

#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/types/stop_control.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <stdexcept>
#include <string>
#include <utility>

namespace manyforge::core::stop_base_plan_fixture {

[[nodiscard]] inline std::string Digest(const char digit) {
  return "sha256:" + std::string(64U, digit);
}

[[nodiscard]] inline RetainedArtifactRefDTO Artifact(std::string role, std::string media_type,
                                                     const char digest_digit) {
  const std::string digest = Digest(digest_digit);
  return {ArtifactRoleId(std::move(role)), std::move(media_type), 17U, ContentDigest(digest),
          ContentAddressedStoreKey("sha256/" + digest.substr(7U))};
}

[[nodiscard]] inline ProviderContractRefDTO Contract() {
  return {ProviderContractRoleId("stop.command"),
          SchemaId("manyforge.value_schema.stop.command.v1"), SchemaRevision(Digest('1'))};
}

[[nodiscard]] inline ResolvedStopRuntimeTargetDTO Target(std::string endpoint_role,
                                                         std::string endpoint_symbol) {
  return {ProviderInstanceId("provider.instance"),
          ProviderManifestId("provider.manifest"),
          ProviderManifestRevision(Digest('2')),
          RuntimeUnitId("runtime.unit"),
          ProductId("runtime.product"),
          ProductContractId("runtime.contract"),
          ProductContractRevision(Digest('3')),
          ContentDigest(Digest('4')),
          RuntimeEpoch("provider.epoch"),
          RuntimeEpoch("runtime.epoch"),
          EndpointRoleId(std::move(endpoint_role)),
          std::move(endpoint_symbol),
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt};
}

[[nodiscard]] inline StopEvidenceRequirementDTO MotionRestRequirement(std::string evidence_id) {
  return {StopEvidenceItemId(std::move(evidence_id)),
          StopEvidenceRequirementKind::kMotionRest,
          Contract(),
          std::nullopt,
          {StopEvidenceSourceKind::kBindingStateAuthority,
           250'000'000LL,
           EndpointRoleId("state.stop"),
           {StateAuthorityClass::kMeasured}},
          {StopEvidenceObservationKind::kPostCommandDwell, 100'000'000LL}};
}

[[nodiscard]] inline ResolvedStopEvidenceRequirementDTO ResolvedMotionRest(
    std::string evidence_id) {
  const auto requirement = MotionRestRequirement(std::move(evidence_id));
  return {requirement,
          {StopEvidenceSourceKind::kBindingStateAuthority, Target("state.stop", "state.stop"),
           StateAuthorityId("state.measured"), StateAuthorityClass::kMeasured, std::nullopt}};
}

[[nodiscard]] inline ControlledStopSubstitutionContractDTO Substitution() {
  return {Contract(),
          MotionControlledStopMode::kSoftOnPath,
          {MotionControlledStopMode::kSpringBackHold}};
}

[[nodiscard]] inline ResolvedStopEscalationStageDTO NominalStage() {
  JsonObjectDTO parameters;
  parameters.emplace("stop_mode", JsonValueDTO{std::string("soft_on_path")});
  return {0U,
          StopEscalationStageId("stage.nominal"),
          StopEscalationStageKind::kNominal,
          ContainmentGranularity::kResource,
          {StopContainmentCommandKind::kMotionControlledStop, Contract(), std::nullopt},
          std::move(parameters),
          {StopActionClass::kControlled, Substitution(), std::nullopt, std::nullopt, std::nullopt,
           std::nullopt},
          Target("command.stop", "command.stop"),
          ResolvedStopResourceContainmentScopeDTO{ActivationSetId("activation.main"),
                                                  {ResourceId("joint.1"), ResourceId("joint.2")}},
          StopEvidenceConjunction::kAllOf,
          {ResolvedMotionRest("evidence.nominal.rest")}};
}

[[nodiscard]] inline ResolvedStopEscalationStageDTO HardStage() {
  return {1U,
          StopEscalationStageId("stage.hard"),
          StopEscalationStageKind::kSoftwareHard,
          ContainmentGranularity::kControllerSet,
          {StopContainmentCommandKind::kRegistered, Contract(),
           RegisteredStopCommandKindId("manyforge.stop.software_hard")},
          JsonObjectDTO{},
          {StopActionClass::kSoftwareHard, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
           std::nullopt},
          Target("command.stop", "command.stop"),
          ResolvedStopControllerSetContainmentScopeDTO{
              ActivationSetId("activation.main"),
              {{ControllerRoleId("controller.arm"), "controller.arm"}}},
          StopEvidenceConjunction::kAllOf,
          {ResolvedMotionRest("evidence.hard.rest")}};
}

/// The candidate before Make (own id still a placeholder).
[[nodiscard]] inline ResolvedStopBasePlanDTO Candidate() {
  return {ResolvedStopBasePlanId("pending"),
          CellId("cell.main"),
          RetainedBundleId(Digest('8')),
          GraphRevision(Digest('9')),
          {ProductId("control.product"), ProductContractId("control.contract"),
           ProductContractRevision(Digest('a')),
           Artifact("resolved_stop_template",
                    "application/vnd.manyforge.resolved-stop-template.v1+json", 'b'),
           "stop.main"},
          ControlDomainId("domain.arm"),
          ControlDomainRevision(Digest('c')),
          ControlBindingId("binding.arm"),
          ControlBindingRevision(Digest('d')),
          ControllerTopologyId("topology.arm"),
          TopologyRevision(Digest('e')),
          ControlRouteId("route.arm"),
          ActivationSetId("activation.main"),
          ActiveControlConfigurationId("active.arm"),
          ActiveControlConfigurationGeneration(7U),
          RuntimeUnitId("runtime.cclc"),
          RuntimeEpoch("runtime.cclc.epoch"),
          11U,
          StopEvidencePolicyId("policy.arm"),
          StopEvidencePolicyRevision(Digest('f')),
          ContainmentGranularity::kControllerSet,
          {NominalStage(), HardStage()}};
}

/// The made (verified, own-id) reference base plan the golden file encodes.
[[nodiscard]] inline ResolvedStopBasePlanDTO GoldenResolvedStopBasePlan() {
  auto made = MakeResolvedStopBasePlan(Candidate());
  if (!made.ok()) {
    throw std::logic_error(ErrorJson(made.error()));
  }
  return std::move(made.value());
}

/// The reference base plan prepared for the current typed controlled-Stop
/// contract: the nominal stage selects the motion-controlled Stop schema and
/// carries complete deployment defaults for joint.1 and joint.2.
[[nodiscard]] inline ResolvedStopBasePlanDTO MotionStopBasePlan(
    const double deceleration_time_s = 1.0) {
  auto base = GoldenResolvedStopBasePlan();
  auto& nominal = base.escalation_stages.front();
  const ProviderContractRefDTO contract{
      ProviderContractRoleId("stop.command"),
      SchemaId(std::string(kMotionControlledStopContractSchemaId)),
      SchemaRevision(std::string(kMotionControlledStopContractSchemaRevision))};
  nominal.containment_command.provider_contract_ref = contract;
  nominal.command_qualification.controlled_substitution_contract->provider_contract_ref = contract;
  JsonValueDTO::Array limits;
  for (const auto& resource : {std::string("joint.1"), std::string("joint.2")}) {
    limits.emplace_back(JsonObjectDTO{
        {"resource_id", JsonValueDTO{resource}},
        {"max_deceleration", JsonValueDTO{JsonObjectDTO{
                                 {"coordinate_kind", JsonValueDTO{std::string("angular_rad_s2")}},
                                 {"value_rad_s2", JsonValueDTO{2.0}}}}},
        {"settle_velocity_threshold",
         JsonValueDTO{JsonObjectDTO{{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s")}},
                                    {"value_rad_s", JsonValueDTO{0.02}}}}}});
  }
  nominal.default_contract_parameters =
      JsonObjectDTO{{"stop_mode", JsonValueDTO{std::string("soft_on_path")}},
                    {"jerk_limits_enabled", JsonValueDTO{false}},
                    {"deceleration_time_s", JsonValueDTO{deceleration_time_s}},
                    {"allow_natural_completion_on_short_path", JsonValueDTO{true}},
                    {"per_resource_limits", JsonValueDTO{std::move(limits)}}};
  auto made = MakeResolvedStopBasePlan(std::move(base));
  if (!made.ok()) {
    throw std::logic_error(ErrorJson(made.error()));
  }
  return std::move(made.value());
}

}  // namespace manyforge::core::stop_base_plan_fixture
