#include <manyforge_deployment/resolved_stop_base_plan_resolver.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <manyforge_core/types/typed_error.hpp>
#include <memory>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <manyforge_core/resolved_stop_base_plan_codec.hpp>

#include "control_domain_control_internal.hpp"
#include "verified_retained_bundle_internal.hpp"
#include "ros2_control_execution_runtime_unit_internal.hpp"

namespace manyforge::deployment {
namespace {

[[nodiscard]] std::string child_path(std::string_view parent,
                                     std::string_view child) {
  return std::string(parent) + "." + std::string(child);
}

/// One ManyForge validation finding: the path of the checked fact and its
/// closed kind (OD-518 D1/D2); the boundary names the wrapper code.
[[noreturn]] void fail(const std::string_view path, const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

template <typename Value>
[[nodiscard]] core::Result<Value> readiness_error(const core::ErrorReason reason,
                                                  std::string path,
                                                  const core::ProblemKind kind) {
  link::ErrorDetailsValidationProblemT details;
  details.problem = std::make_unique<core::ValidationProblem>(
      core::ProblemError::Problem(std::move(path), kind));
  return core::Result<Value>::Err(core::MakeError(
      "invariant_violation", reason, std::move(details)));
}

[[nodiscard]] const CanonicalValue &member(const CanonicalValue &value,
                                           std::string_view name,
                                           std::string_view path) {
  if (!value.is_object()) {
    fail(path, core::ProblemKind::wrong_type);
  }
  const auto *result = value.find_object_member(name);
  if (result == nullptr) {
    fail(child_path(path, name), core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const CanonicalValue::Array &array(const CanonicalValue &value,
                                                 std::string_view path) {
  if (!value.is_array()) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return value.as_array();
}

[[nodiscard]] const std::string &text(const CanonicalValue &value,
                                      std::string_view path) {
  if (!value.is_string()) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return value.as_string();
}

[[nodiscard]] std::int64_t integer(const CanonicalValue &value,
                                   std::string_view path) {
  if (!value.is_number()) {
    fail(path, core::ProblemKind::wrong_type);
  }
  const double number = value.as_number();
  if (!std::isfinite(number) || std::trunc(number) != number ||
      number < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
      number > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return static_cast<std::int64_t>(number);
}

[[nodiscard]] std::uint64_t unsigned_integer(const CanonicalValue &value,
                                             std::string_view path) {
  const auto number = integer(value, path);
  if (number < 0) {
    fail(path, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] bool is_null(const CanonicalValue &value) noexcept {
  return value.is_null();
}

template <typename Strong>
[[nodiscard]] std::optional<Strong> optional_strong(const CanonicalValue &value,
                                                    std::string_view path) {
  if (is_null(value)) {
    return std::nullopt;
  }
  return Strong(text(value, path));
}

[[nodiscard]] core::ProviderContractRefDTO
parse_contract(const CanonicalValue &value, std::string_view path) {
  return {
      core::ProviderContractRoleId(
          text(member(value, "provider_contract_role_id", path), path)),
      core::SchemaId(text(member(value, "contract_schema_id", path), path)),
      core::SchemaRevision(
          text(member(value, "contract_schema_revision", path), path)),
  };
}

[[nodiscard]] std::optional<core::ProviderContractRefDTO>
optional_contract(const CanonicalValue &value, std::string_view path) {
  if (is_null(value)) {
    return std::nullopt;
  }
  return parse_contract(value, path);
}

[[nodiscard]] core::RetainedArtifactRefDTO
parse_artifact(const CanonicalValue &value, std::string_view path) {
  return {
      core::ArtifactRoleId(text(member(value, "artifact_role_id", path), path)),
      text(member(value, "media_type", path), path),
      unsigned_integer(member(value, "byte_size", path), path),
      core::ContentDigest(text(member(value, "content_digest", path), path)),
      core::ContentAddressedStoreKey(
          text(member(value, "content_addressed_store_key", path), path)),
  };
}

[[nodiscard]] core::JsonValueDTO parse_json_value(const CanonicalValue &value,
                                                  std::size_t depth = 0U) {
  if (depth > 32U) {
    fail("stage.parameters", core::ProblemKind::too_large);
  }
  core::JsonValueDTO result;
  if (value.is_null()) {
    result.value = nullptr;
  } else if (value.is_bool()) {
    result.value = value.as_bool();
  } else if (value.is_number()) {
    result.value = value.as_number();
  } else if (value.is_string()) {
    result.value = value.as_string();
  } else if (value.is_array()) {
    core::JsonValueDTO::Array items;
    items.reserve(value.as_array().size());
    for (const auto &item : value.as_array()) {
      items.push_back(parse_json_value(item, depth + 1U));
    }
    result.value = std::move(items);
  } else {
    core::JsonObjectDTO object;
    for (const auto &[name, item] : value.as_object()) {
      object.emplace(name, parse_json_value(item, depth + 1U));
    }
    result.value = std::move(object);
  }
  return result;
}

[[nodiscard]] core::JsonObjectDTO parse_json_object(const CanonicalValue &value,
                                                    std::string_view path) {
  if (!value.is_object()) {
    fail(path, core::ProblemKind::wrong_type);
  }
  auto parsed = parse_json_value(value);
  return std::get<core::JsonObjectDTO>(std::move(parsed.value));
}

[[nodiscard]] core::ContainmentGranularity
parse_granularity(std::string_view value) {
  if (value == "resource") {
    return core::ContainmentGranularity::kResource;
  }
  if (value == "controller_set") {
    return core::ContainmentGranularity::kControllerSet;
  }
  if (value == "control_domain") {
    return core::ContainmentGranularity::kControlDomain;
  }
  fail("stage.containment_granularity", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopEscalationStageKind
parse_stage_kind(std::string_view value) {
  if (value == "nominal") {
    return core::StopEscalationStageKind::kNominal;
  }
  if (value == "controlled_fallback") {
    return core::StopEscalationStageKind::kControlledFallback;
  }
  if (value == "software_hard") {
    return core::StopEscalationStageKind::kSoftwareHard;
  }
  if (value == "safety_system_request") {
    return core::StopEscalationStageKind::kSafetySystemRequest;
  }
  fail("stage.stage_kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopContainmentCommandKind
parse_command_kind(std::string_view value) {
  if (value == "controller_goal_cancel") {
    return core::StopContainmentCommandKind::kControllerGoalCancel;
  }
  if (value == "motion_controlled_stop") {
    return core::StopContainmentCommandKind::kMotionControlledStop;
  }
  if (value == "capability_command_cancel") {
    return core::StopContainmentCommandKind::kCapabilityCommandCancel;
  }
  if (value == "safe_output_command") {
    return core::StopContainmentCommandKind::kSafeOutputCommand;
  }
  if (value == "logical_cancel") {
    return core::StopContainmentCommandKind::kLogicalCancel;
  }
  if (value == "registered") {
    return core::StopContainmentCommandKind::kRegistered;
  }
  fail("stage.containment_command.command_kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopEvidenceRequirementKind
parse_evidence_kind(std::string_view value) {
  if (value == "controller_goal_terminal") {
    return core::StopEvidenceRequirementKind::kControllerGoalTerminal;
  }
  if (value == "motion_rest") {
    return core::StopEvidenceRequirementKind::kMotionRest;
  }
  if (value == "discrete_acknowledgement") {
    return core::StopEvidenceRequirementKind::kDiscreteAcknowledgement;
  }
  if (value == "io_safe_output") {
    return core::StopEvidenceRequirementKind::kIoSafeOutput;
  }
  if (value == "logical_cancellation_no_continuing_effect") {
    return core::StopEvidenceRequirementKind::
        kLogicalCancellationNoContinuingEffect;
  }
  if (value == "registered") {
    return core::StopEvidenceRequirementKind::kRegistered;
  }
  fail("stop_evidence.kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopEvidenceSourceKind
parse_source_kind(std::string_view value) {
  if (value == "controller_goal_status") {
    return core::StopEvidenceSourceKind::kControllerGoalStatus;
  }
  if (value == "binding_state_authority") {
    return core::StopEvidenceSourceKind::kBindingStateAuthority;
  }
  if (value == "command_target_status") {
    return core::StopEvidenceSourceKind::kCommandTargetStatus;
  }
  if (value == "provider_evidence") {
    return core::StopEvidenceSourceKind::kProviderEvidence;
  }
  fail("stop_evidence.source_kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopEvidenceObservationKind
parse_observation_kind(std::string_view value) {
  if (value == "command_result") {
    return core::StopEvidenceObservationKind::kCommandResult;
  }
  if (value == "post_command_sample") {
    return core::StopEvidenceObservationKind::kPostCommandSample;
  }
  if (value == "post_command_dwell") {
    return core::StopEvidenceObservationKind::kPostCommandDwell;
  }
  fail("stop_evidence.observation_kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StateAuthorityClass
parse_authority_class(std::string_view value) {
  if (value == "commanded") {
    return core::StateAuthorityClass::kCommanded;
  }
  if (value == "measured") {
    return core::StateAuthorityClass::kMeasured;
  }
  if (value == "predicted") {
    return core::StateAuthorityClass::kPredicted;
  }
  fail("state_authority.class", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::SafetySystemRequestActionClass
parse_safety_action(std::string_view value) {
  if (value == "protective_stop_request") {
    return core::SafetySystemRequestActionClass::kProtectiveStopRequest;
  }
  if (value == "emergency_stop_request") {
    return core::SafetySystemRequestActionClass::kEmergencyStopRequest;
  }
  fail("safety_system_request.action", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::ExternalResourceKind
parse_external_kind(std::string_view value) {
  if (value == "model_endpoint") {
    return core::ExternalResourceKind::kModelEndpoint;
  }
  if (value == "content_store") {
    return core::ExternalResourceKind::kContentStore;
  }
  if (value == "data_source") {
    return core::ExternalResourceKind::kDataSource;
  }
  if (value == "service_endpoint") {
    return core::ExternalResourceKind::kServiceEndpoint;
  }
  fail("external_resource.kind", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::StopContainmentCommandDTO
parse_command(const CanonicalValue &value, std::string_view path) {
  return {
      parse_command_kind(text(member(value, "command_kind", path), path)),
      optional_contract(member(value, "provider_contract_ref", path), path),
      optional_strong<core::RegisteredStopCommandKindId>(
          member(value, "registered_command_kind_id", path), path),
  };
}

[[nodiscard]] core::StopEvidenceRequirementDTO
parse_evidence(const CanonicalValue &value, std::string_view path) {
  const auto &source = member(value, "source_requirement", path);
  const auto &observation = member(value, "observation_semantics", path);
  std::vector<core::StateAuthorityClass> allowed;
  for (const auto &authority :
       array(member(source, "allowed_authority_classes", path), path)) {
    allowed.push_back(parse_authority_class(text(authority, path)));
  }
  const auto &dwell = member(observation, "minimum_dwell_ns", path);
  return {
      core::StopEvidenceItemId(
          text(member(value, "evidence_item_id", path), path)),
      parse_evidence_kind(text(member(value, "evidence_kind", path), path)),
      optional_contract(member(value, "provider_contract_ref", path), path),
      optional_strong<core::RegisteredStopEvidenceKindId>(
          member(value, "registered_evidence_kind_id", path), path),
      core::StopEvidenceSourceRequirementDTO{
          parse_source_kind(text(member(source, "source_kind", path), path)),
          integer(member(source, "freshness_budget_ns", path), path),
          optional_strong<core::EndpointRoleId>(
              member(source, "endpoint_role_id", path), path),
          std::move(allowed)},
      core::StopEvidenceObservationDTO{
          parse_observation_kind(
              text(member(observation, "observation_kind", path), path)),
          is_null(dwell) ? std::nullopt
                         : std::optional<std::int64_t>(integer(dwell, path))},
  };
}

struct RuntimeProduct final {
  const core::RetainedProductDTO *product{};
  core::ContentDigest content_digest;
  core::RuntimeEpoch runtime_epoch;
};

[[nodiscard]] RuntimeProduct
require_runtime_product(const RetainedBundle &retained_bundle,
                        const core::RuntimeParticipantBindingDTO &binding,
                        const core::RuntimeControlPathDTO &control_path) {
  const core::RetainedRuntimeUnitProductsDTO *group = nullptr;
  for (const auto &candidate :
       retained_bundle.value().compiled_products.runtime_unit_products) {
    if (candidate.runtime_unit_id == control_path.provider_runtime_unit_id) {
      if (group != nullptr) {
        fail("provider_runtime_unit", core::ProblemKind::duplicate);
      }
      group = &candidate;
    }
  }
  if (group == nullptr || group->products.size() != 1U ||
      group->products.front().product_kind !=
          core::RetainedProductKind::kRuntimeUnitConfiguration) {
    fail("runtime_product", core::ProblemKind::ambiguous_reference);
  }

  const core::RetainedOutputRecordDTO *output = nullptr;
  for (const auto &candidate :
       retained_bundle.value().provenance.output_records) {
    if (candidate.product_id == group->products.front().product_id &&
        candidate.product_kind == group->products.front().product_kind) {
      if (output != nullptr) {
        fail("runtime_product", core::ProblemKind::duplicate);
      }
      output = &candidate;
    }
  }
  const core::RuntimeUnitEpochBindingDTO *epoch = nullptr;
  for (const auto &candidate : binding.runtime_unit_epochs) {
    if (candidate.runtime_unit_id == control_path.provider_runtime_unit_id) {
      if (epoch != nullptr) {
        fail("runtime_product", core::ProblemKind::duplicate);
      }
      epoch = &candidate;
    }
  }
  if (output == nullptr || epoch == nullptr) {
    fail("runtime_product", core::ProblemKind::missing);
  }
  return {&group->products.front(), output->content_digest,
          epoch->runtime_epoch};
}

[[nodiscard]] const core::RetainedProductDTO &
require_control_product(const RetainedBundle &retained_bundle,
                        const core::ControlDomainId &control_domain_id) {
  const core::RetainedProductDTO *result = nullptr;
  for (const auto &group :
       retained_bundle.value().compiled_products.control_domain_products) {
    if (group.control_domain_id != control_domain_id) {
      continue;
    }
    for (const auto &product : group.products) {
      if (product.product_kind ==
          core::RetainedProductKind::kControlDomainControl) {
        if (result != nullptr) {
          fail("control_domain_product", core::ProblemKind::duplicate);
        }
        result = &product;
      }
    }
  }
  if (result == nullptr) {
    fail("control_domain_product", core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const core::RetainedArtifactRefDTO &
require_control_artifact(const core::RetainedProductDTO &product) {
  const core::RetainedArtifactRefDTO *result = nullptr;
  for (const auto &artifact : product.artifact_refs) {
    if (artifact.artifact_role_id.value() ==
        detail::kControlDomainControlArtifactRole) {
      if (result != nullptr) {
        fail("control_domain_product.artifact_refs", core::ProblemKind::duplicate);
      }
      result = &artifact;
    }
  }
  if (result == nullptr) {
    fail("control_domain_product.artifact_refs", core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] core::ResolvedStopRuntimeTargetDTO make_runtime_target(
    const core::RuntimeControlPathDTO &control_path,
    const RuntimeProduct &runtime_product,
    std::optional<core::EndpointRoleId> endpoint_role_id = std::nullopt,
    std::optional<std::string> logical_endpoint_symbol = std::nullopt) {
  return {
      control_path.provider_instance_id,
      control_path.provider_manifest_id,
      control_path.provider_manifest_revision,
      control_path.provider_runtime_unit_id,
      runtime_product.product->product_id,
      runtime_product.product->product_contract_id,
      runtime_product.product->product_contract_revision,
      runtime_product.content_digest,
      control_path.provider_runtime_epoch,
      runtime_product.runtime_epoch,
      std::move(endpoint_role_id),
      std::move(logical_endpoint_symbol),
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
  };
}

void require_endpoint(
    const core::ControllerLifecycleExpectedDomainDTO &expected,
    const core::RuntimeControlPathDTO &control_path,
    const core::EndpointRoleId &role, std::string_view symbol,
    bool command_endpoint) {
  const auto count = std::count_if(
      expected.expected_endpoints.begin(), expected.expected_endpoints.end(),
      [&](const auto &endpoint) {
        return endpoint.control_binding_id == control_path.control_binding_id &&
               endpoint.control_binding_revision ==
                   control_path.control_binding_revision &&
               endpoint.control_route_id == control_path.control_route_id &&
               endpoint.endpoint_role_id == role &&
               endpoint.logical_endpoint_symbol == symbol &&
               (command_endpoint ? endpoint.is_command_endpoint
                                 : endpoint.is_state_endpoint);
      });
  if (count != 1) {
    fail("stop_endpoint", core::ProblemKind::mismatch);
  }
}

void require_active_configuration(
    const core::ActiveControlConfigurationDTO &active,
    const core::ControllerLifecycleExpectedDomainDTO &expected,
    const core::RuntimeParticipantBindingDTO &binding,
    const core::RuntimeControlPathDTO &control_path) {
  if (!active.locally_valid() ||
      active.state != core::ActiveControlConfigurationStateDTO::kReconciled ||
      active.control_domain_id != expected.control_domain_id ||
      active.control_domain_revision != expected.control_domain_revision ||
      active.controller_topology_id != expected.controller_topology_id ||
      active.topology_revision != expected.topology_revision ||
      active.activation_set_id !=
          expected.desired_configuration.activation_set_id ||
      active.source_runtime_unit_id != expected.source_runtime_unit_id ||
      active.source_runtime_epoch != expected.source_runtime_epoch ||
      active.active_control_configuration_id !=
          control_path.active_control_configuration_id ||
      active.active_control_configuration_generation !=
          control_path.active_control_configuration_generation ||
      active.binding_routes.size() !=
          expected.desired_configuration.binding_routes.size()) {
    fail("active_configuration", core::ProblemKind::mismatch);
  }
  for (std::size_t index = 0U; index < active.binding_routes.size(); ++index) {
    const auto &actual = active.binding_routes[index];
    const auto &desired = expected.desired_configuration.binding_routes[index];
    if (actual.control_binding_id != desired.control_binding_id ||
        actual.control_binding_revision != desired.control_binding_revision ||
        actual.control_route_id != desired.control_route_id) {
      fail("active_configuration.binding_routes", core::ProblemKind::mismatch);
    }
  }
  if (std::count_if(active.binding_routes.begin(), active.binding_routes.end(),
                    [&](const auto &route) {
                      return route.control_binding_id ==
                                 control_path.control_binding_id &&
                             route.control_binding_revision ==
                                 control_path.control_binding_revision &&
                             route.control_route_id ==
                                 control_path.control_route_id;
                    }) != 1) {
    fail("active_configuration.binding_routes", core::ProblemKind::unknown_reference);
  }

  for (const auto &resource : binding.resources) {
    const auto projection =
        std::find_if(active.kinematic_resource_source_projections.begin(),
                     active.kinematic_resource_source_projections.end(),
                     [&](const auto &candidate) {
                       return candidate.resource_id == resource.resource_id;
                     });
    if (projection == active.kinematic_resource_source_projections.end() ||
        projection->provider_instance_id != control_path.provider_instance_id ||
        projection->provider_manifest_id != control_path.provider_manifest_id ||
        projection->provider_manifest_revision !=
            control_path.provider_manifest_revision ||
        projection->state_authority_id != control_path.state_authority_id ||
        projection->state_authority_class !=
            control_path.state_authority_class ||
        std::count_if(projection->contributing_control_bindings.begin(),
                      projection->contributing_control_bindings.end(),
                      [&](const auto &source) {
                        return source.control_binding_id ==
                                   control_path.control_binding_id &&
                               source.control_binding_revision ==
                                   control_path.control_binding_revision;
                      }) != 1) {
      fail("active_configuration.state_authority", core::ProblemKind::missing);
    }
  }
}

[[nodiscard]] core::ResolvedStopContainmentScopeDTO
parse_scope(const CanonicalValue &value, std::string_view path,
            const core::RuntimeParticipantBindingDTO &binding,
            const core::ControllerLifecycleExpectedDomainDTO &expected,
            const core::RuntimeControlPathDTO &control_path) {
  const core::ActivationSetId activation_set_id(
      text(member(value, "activation_set_id", path), path));
  if (activation_set_id != control_path.activation_set_id) {
    fail("stage.scope", core::ProblemKind::mismatch);
  }
  const auto kind = text(member(value, "scope_kind", path), path);
  if (kind == "resource") {
    std::vector<core::ResourceId> resources;
    for (const auto &item : array(member(value, "resource_ids", path), path)) {
      resources.emplace_back(text(item, path));
    }
    std::vector<core::ResourceId> participant_resources;
    for (const auto &row : binding.resources) {
      participant_resources.push_back(row.resource_id);
    }
    std::sort(participant_resources.begin(), participant_resources.end());
    if (resources != participant_resources) {
      fail("stage.scope", core::ProblemKind::mismatch);
    }
    return core::ResolvedStopResourceContainmentScopeDTO{activation_set_id,
                                                         std::move(resources)};
  }
  if (kind == "controller_set") {
    const auto &role_values =
        array(member(value, "active_controller_role_ids", path), path);
    const auto &symbol_values =
        array(member(value, "logical_controller_symbols", path), path);
    if (role_values.size() != symbol_values.size()) {
      fail("stage.scope", core::ProblemKind::cardinality);
    }
    std::vector<core::ResolvedStopControllerContainmentRowDTO> rows;
    for (std::size_t index = 0U; index < role_values.size(); ++index) {
      core::ResolvedStopControllerContainmentRowDTO row{
          core::ControllerRoleId(text(role_values[index], path)),
          text(symbol_values[index], path)};
      const auto controller = std::find_if(
          expected.expected_controllers.begin(),
          expected.expected_controllers.end(), [&](const auto &candidate) {
            return candidate.controller_role_id == row.controller_role_id;
          });
      const auto topology_controller = std::find_if(
          expected.controller_topology.controllers.begin(),
          expected.controller_topology.controllers.end(),
          [&](const auto &candidate) {
            return candidate.controller_role_id == row.controller_role_id;
          });
      if (controller == expected.expected_controllers.end() ||
          topology_controller ==
              expected.controller_topology.controllers.end()) {
        fail("stage.scope", core::ProblemKind::mismatch);
      }
      rows.push_back(std::move(row));
    }
    return core::ResolvedStopControllerSetContainmentScopeDTO{activation_set_id,
                                                              std::move(rows)};
  }
  if (kind == "control_domain") {
    core::ResolvedStopControlDomainContainmentScopeDTO result{
        activation_set_id,
        core::ControlDomainId(
            text(member(value, "control_domain_id", path), path)),
        core::ControlDomainRevision(
            text(member(value, "control_domain_revision", path), path))};
    if (result.control_domain_id != control_path.control_domain_id ||
        result.control_domain_revision !=
            control_path.control_domain_revision) {
      fail("stage.scope", core::ProblemKind::mismatch);
    }
    return result;
  }
  fail("stage.scope", core::ProblemKind::invalid_value);
}

[[nodiscard]] core::CommissionedStopInterfaceDTO
parse_commissioned(const CanonicalValue &value, std::string_view path) {
  const auto &kind = member(value, "external_resource_kind", path);
  return {
      core::CommissionedStopInterfaceId(
          text(member(value, "commissioned_stop_interface_id", path), path)),
      core::CommissionedStopInterfaceRevision(text(
          member(value, "commissioned_stop_interface_revision", path), path)),
      core::ControlDomainId(
          text(member(value, "control_domain_id", path), path)),
      core::ControlDomainRevision(
          text(member(value, "control_domain_revision", path), path)),
      core::ControlBindingId(
          text(member(value, "control_binding_id", path), path)),
      core::ControlBindingRevision(
          text(member(value, "control_binding_revision", path), path)),
      core::ControlRouteId(text(member(value, "control_route_id", path), path)),
      core::ProviderInstanceId(
          text(member(value, "provider_instance_id", path), path)),
      core::ProviderManifestId(
          text(member(value, "provider_manifest_id", path), path)),
      core::ProviderManifestRevision(
          text(member(value, "provider_manifest_revision", path), path)),
      core::RegisteredStopCommandKindId(
          text(member(value, "registered_command_kind_id", path), path)),
      parse_contract(member(value, "provider_contract_ref", path), path),
      core::EndpointRoleId(text(member(value, "endpoint_role_id", path), path)),
      core::StopActionClass::kSafetySystemRequest,
      parse_safety_action(text(
          member(value, "safety_system_request_action_class", path), path)),
      optional_strong<core::ExternalResourceAlias>(
          member(value, "external_resource_alias", path), path),
      is_null(kind) ? std::nullopt
                    : std::optional<core::ExternalResourceKind>(
                          parse_external_kind(text(kind, path))),
      optional_strong<core::SiteOverlayValueRef>(
          member(value, "site_overlay_value_ref", path), path),
      parse_artifact(member(value, "commissioning_evidence_artifact_ref", path),
                     path),
  };
}

} // namespace

core::ResolvedStopBasePlanDTO resolve_verified_stop_base_plan(
    const RetainedBundle &retained_bundle,
    const IVerifiedRetainedProductArtifactSource &artifact_source,
    const core::ControllerLifecycleExpectedDomain &expected_domain,
    const core::ActiveControlConfigurationDTO &active_configuration,
    const core::RuntimeParticipantBinding &participant_binding) {
  if (!verify_retained_bundle_identity(retained_bundle)) {
    fail("retained_bundle", core::ProblemKind::integrity_failed);
  }
  const auto &binding = participant_binding.value();
  if (!binding.control_path.has_value() ||
      binding.retained_bundle_id != retained_bundle.retained_bundle_id() ||
      binding.graph_revision !=
          retained_bundle.value().cell_graph.graph_revision) {
    fail("retained_bundle", core::ProblemKind::mismatch);
  }
  const auto &control_path = *binding.control_path;
  const auto &expected = expected_domain.value();
  if (expected.control_domain_id != control_path.control_domain_id ||
      expected.control_domain_revision !=
          control_path.control_domain_revision ||
      expected.controller_topology_id != control_path.controller_topology_id ||
      expected.topology_revision != control_path.topology_revision ||
      expected.desired_configuration.activation_set_id !=
          control_path.activation_set_id) {
    fail("participant_binding.control_path", core::ProblemKind::mismatch);
  }
  require_active_configuration(active_configuration, expected, binding,
                               control_path);

  const auto &product =
      require_control_product(retained_bundle, control_path.control_domain_id);
  const auto &artifact = require_control_artifact(product);
  if (product.product_id != expected.product_id ||
      product.product_contract_id != expected.product_contract_id ||
      product.product_contract_revision != expected.product_contract_revision ||
      artifact.content_digest != expected.control_artifact_digest) {
    fail("retained_artifact", core::ProblemKind::mismatch);
  }
  const RetainedProductArtifactQuery query{
      retained_bundle.retained_bundle_id(), product.product_id,
      product.product_kind, artifact.artifact_role_id};
  const auto loaded = artifact_source.get_verified(query);
  if (!loaded.has_value() || loaded->query() != query ||
      loaded->product_contract_id() != product.product_contract_id ||
      loaded->product_contract_revision() !=
          product.product_contract_revision ||
      loaded->artifact_ref() != artifact) {
    fail("retained_artifact", core::ProblemKind::unknown_reference);
  }
  const auto model_map = detail::RetainedModelMapVerificationAuthority::verify(
      retained_bundle, artifact_source);
  if (!model_map.has_value())
    fail("retained_model_map", core::ProblemKind::missing);
  const auto &coordinate_maps = model_map->control_bindings();
  detail::require_control_domain_control_matches_retained_bundle(
      loaded->bytes(), retained_bundle.value(), control_path.control_domain_id,
      {}, {}, {}, coordinate_maps);
  const auto root = detail::parse_and_verify_control_domain_control(
      loaded->bytes(), &retained_bundle.value().cell_graph, coordinate_maps);
  const auto runtime_product =
      require_runtime_product(retained_bundle, binding, control_path);

  const CanonicalValue *selected_stop = nullptr;
  for (const auto &candidate :
       array(member(root, "stop_applicability", "control"), "control")) {
    if (text(member(candidate, "control_binding_id", "stop"), "stop") ==
            control_path.control_binding_id.value() &&
        text(member(candidate, "control_binding_revision", "stop"), "stop") ==
            control_path.control_binding_revision.value() &&
        text(member(candidate, "control_route_id", "stop"), "stop") ==
            control_path.control_route_id.value()) {
      if (selected_stop != nullptr) {
        fail("control_artifact.stop_applicability", core::ProblemKind::duplicate);
      }
      selected_stop = &candidate;
    }
  }
  if (selected_stop == nullptr ||
      text(member(*selected_stop, "disposition", "stop"), "stop") !=
          "stoppable") {
    fail("control_artifact.stop_applicability", core::ProblemKind::missing);
  }

  std::vector<core::CommissionedStopInterfaceDTO> commissioned;
  for (const auto &row :
       array(member(root, "commissioned_stop_interfaces", "control"),
             "control")) {
    commissioned.push_back(parse_commissioned(row, "commissioned"));
  }

  core::ResolvedStopBasePlanDTO plan{
      core::ResolvedStopBasePlanId("pending"),
      retained_bundle.value().cell_graph.cell_id,
      retained_bundle.retained_bundle_id(),
      retained_bundle.value().cell_graph.graph_revision,
      core::ResolvedStopTemplateRefDTO{
          product.product_id, product.product_contract_id,
          product.product_contract_revision, artifact,
          text(member(*selected_stop, "logical_stop_symbol", "stop"), "stop")},
      control_path.control_domain_id,
      control_path.control_domain_revision,
      control_path.control_binding_id,
      control_path.control_binding_revision,
      control_path.controller_topology_id,
      control_path.topology_revision,
      control_path.control_route_id,
      control_path.activation_set_id,
      active_configuration.active_control_configuration_id,
      active_configuration.active_control_configuration_generation,
      active_configuration.source_runtime_unit_id,
      active_configuration.source_runtime_epoch,
      active_configuration.source_sequence,
      core::StopEvidencePolicyId(text(
          member(*selected_stop, "stop_evidence_policy_id", "stop"), "stop")),
      core::StopEvidencePolicyRevision(
          text(member(*selected_stop, "stop_evidence_policy_revision", "stop"),
               "stop")),
      parse_granularity(text(
          member(*selected_stop, "containment_granularity", "stop"), "stop")),
      {},
  };
  const auto selected_expected_binding = std::find_if(
      expected.expected_bindings.begin(), expected.expected_bindings.end(),
      [&](const auto &candidate) {
        return candidate.control_binding_id ==
                   control_path.control_binding_id &&
               candidate.control_binding_revision ==
                   control_path.control_binding_revision;
      });
  const auto &source_graph = retained_bundle.value().cell_graph;
  const auto source_binding = std::find_if(
      source_graph.control_bindings.begin(),
      source_graph.control_bindings.end(), [&](const auto &candidate) {
        return candidate.control_binding_id ==
                   control_path.control_binding_id &&
               candidate.control_binding_revision ==
                   control_path.control_binding_revision;
      });
  if (selected_expected_binding == expected.expected_bindings.end() ||
      source_binding == source_graph.control_bindings.end() ||
      source_binding->controllable_component_id !=
          binding.controllable_component_id ||
      source_binding->command_target_id != binding.command_target_id ||
      source_binding->provider_runtime_unit_id !=
          control_path.provider_runtime_unit_id)
    fail("stop_base_plan.actuation", core::ProblemKind::mismatch);
  const auto source_kind = detail::classify_ros_gripper_actuation_kind(
      source_graph, *source_binding, coordinate_maps);
  const std::optional<core::GripperActuationKind> retained_kind =
      source_kind == core::GripperActuationKind::kPneumatic ? source_kind
                                                            : std::nullopt;
  if (selected_expected_binding->gripper_actuation_kind != retained_kind)
    fail("stop_base_plan.actuation", core::ProblemKind::mismatch);
  plan.gripper_actuation_kind =
      selected_expected_binding->gripper_actuation_kind;
  if (plan.stop_evidence_policy_id != control_path.stop_evidence_policy_id ||
      plan.stop_evidence_policy_revision !=
          control_path.stop_evidence_policy_revision ||
      plan.containment_granularity != control_path.containment_granularity) {
    fail("stop_base_plan.policy", core::ProblemKind::mismatch);
  }

  const auto &stages =
      array(member(*selected_stop, "escalation_stages", "stop"), "stop");
  plan.escalation_stages.reserve(stages.size());
  for (std::size_t index = 0U; index < stages.size(); ++index) {
    const auto &source = stages[index];
    const auto stage_id = core::StopEscalationStageId(
        text(member(source, "stop_escalation_stage_id", "stage"), "stage"));
    auto command = parse_command(member(source, "containment_command", "stage"),
                                 "stage.command");
    std::optional<core::EndpointRoleId> command_endpoint_role;
    std::optional<std::string> command_endpoint_symbol;
    const auto &command_endpoint =
        member(source, "provider_command_endpoint", "stage");
    if (!is_null(command_endpoint)) {
      const auto endpoint_contract = parse_contract(
          member(command_endpoint, "provider_contract_ref", "command endpoint"),
          "command endpoint");
      command_endpoint_role = core::EndpointRoleId(
          text(member(command_endpoint, "endpoint_role_id", "command endpoint"),
               "command endpoint"));
      command_endpoint_symbol =
          text(member(command_endpoint, "logical_endpoint_symbol",
                      "command endpoint"),
               "command endpoint");
      if (!command.provider_contract_ref.has_value() ||
          endpoint_contract != *command.provider_contract_ref) {
        fail("stage.containment_command", core::ProblemKind::mismatch);
      }
      require_endpoint(expected, control_path, *command_endpoint_role,
                       *command_endpoint_symbol, true);
    }
    auto command_target =
        make_runtime_target(control_path, runtime_product,
                            command_endpoint_role, command_endpoint_symbol);

    core::ResolvedStopCommandQualificationDTO qualification;
    const auto stage_kind =
        parse_stage_kind(text(member(source, "stage_kind", "stage"), "stage"));
    qualification.stop_action_class =
        stage_kind == core::StopEscalationStageKind::kSoftwareHard
            ? core::StopActionClass::kSoftwareHard
        : stage_kind == core::StopEscalationStageKind::kSafetySystemRequest
            ? core::StopActionClass::kSafetySystemRequest
            : core::StopActionClass::kControlled;

    const auto &default_parameters =
        member(source, "default_contract_parameters", "stage");
    std::optional<core::JsonObjectDTO> parameters;
    if (!is_null(default_parameters)) {
      parameters = parse_json_object(default_parameters, "stage parameters");
      if (stage_kind == core::StopEscalationStageKind::kNominal &&
          command.command_kind ==
              core::StopContainmentCommandKind::kMotionControlledStop) {
        const auto selected = parameters->find("fallback_stop_modes");
        std::vector<core::MotionControlledStopMode> fallbacks;
        const auto parse_mode = [&](const core::JsonValueDTO &value) {
          const auto *mode = std::get_if<std::string>(&value.value);
          if (mode && *mode == "soft_on_path")
            return core::MotionControlledStopMode::kSoftOnPath;
          if (mode && *mode == "spring_back_hold")
            return core::MotionControlledStopMode::kSpringBackHold;
          if (mode && *mode == "spring_back_fast")
            return core::MotionControlledStopMode::kSpringBackFast;
          if (mode && *mode == "hard_deceleration")
            return core::MotionControlledStopMode::kHardDeceleration;
          fail("stage.parameters.stop_mode", core::ProblemKind::invalid_value);
        };
        const auto primary = parse_mode(parameters->at("stop_mode"));
        if (selected != parameters->end()) {
          const auto *modes =
              std::get_if<core::JsonValueDTO::Array>(&selected->second.value);
          if (!modes || modes->size() > 2U)
            fail("stage.parameters.fallback_outcomes", core::ProblemKind::cardinality);
          for (const auto &item : *modes)
            fallbacks.push_back(parse_mode(item));
        }
        if (!core::motion_controlled_stop_fallbacks_valid(primary, fallbacks))
          fail("stage.parameters.fallback_outcomes", core::ProblemKind::not_canonical);
        if (!fallbacks.empty()) {
          if (!command.provider_contract_ref)
            fail("stage.parameters", core::ProblemKind::missing);
          qualification.controlled_substitution_contract =
              core::ControlledStopSubstitutionContractDTO{
                  *command.provider_contract_ref, primary,
                  std::move(fallbacks)};
        }
      }
    }

    if (stage_kind == core::StopEscalationStageKind::kSafetySystemRequest) {
      const auto &interface =
          member(source, "commissioned_stop_interface", "stage");
      if (is_null(interface)) {
        fail("stage.commissioned_stop_interface", core::ProblemKind::missing);
      }
      const auto interface_id = core::CommissionedStopInterfaceId(
          text(member(interface, "commissioned_stop_interface_id", "stage"),
               "stage"));
      const auto found = std::find_if(
          commissioned.begin(), commissioned.end(), [&](const auto &candidate) {
            return candidate.commissioned_stop_interface_id == interface_id;
          });
      if (found == commissioned.end() ||
          std::find_if(
              std::next(found), commissioned.end(), [&](const auto &candidate) {
                return candidate.commissioned_stop_interface_id == interface_id;
              }) != commissioned.end()) {
        fail("stage.commissioned_stop_interface", core::ProblemKind::ambiguous_reference);
      }
      qualification.safety_system_request_action_class =
          found->safety_system_request_action_class;
      qualification.commissioned_stop_interface_id =
          found->commissioned_stop_interface_id;
      qualification.commissioned_stop_interface_revision =
          found->commissioned_stop_interface_revision;
      qualification.commissioning_evidence_artifact_ref =
          found->commissioning_evidence_artifact_ref;
      if (found->provider_instance_id != control_path.provider_instance_id ||
          found->provider_manifest_id != control_path.provider_manifest_id ||
          found->provider_manifest_revision !=
              control_path.provider_manifest_revision ||
          found->control_domain_id != control_path.control_domain_id ||
          found->control_domain_revision !=
              control_path.control_domain_revision ||
          found->control_binding_id != control_path.control_binding_id ||
          found->control_binding_revision !=
              control_path.control_binding_revision ||
          found->control_route_id != control_path.control_route_id ||
          found->endpoint_role_id != command_target.endpoint_role_id) {
        fail("stage.commissioned_stop_interface", core::ProblemKind::unknown_reference);
      }
      if (found->external_resource_alias.has_value()) {
        const auto external =
            std::find_if(retained_bundle.value().external_resources.begin(),
                         retained_bundle.value().external_resources.end(),
                         [&](const auto &candidate) {
                           return candidate.external_resource_alias ==
                                  *found->external_resource_alias;
                         });
        if (external == retained_bundle.value().external_resources.end() ||
            !retained_bundle.value().selected_site_overlay_ref.has_value() ||
            external->resource_kind != found->external_resource_kind ||
            external->provider_instance_id != found->provider_instance_id ||
            external->provider_manifest_id != found->provider_manifest_id ||
            external->provider_manifest_revision !=
                found->provider_manifest_revision ||
            external->endpoint_role_id != found->endpoint_role_id ||
            external->site_overlay_value_ref != found->site_overlay_value_ref) {
          fail("stage.commissioned_stop_interface", core::ProblemKind::unknown_reference);
        }
        command_target.external_resource_alias =
            external->external_resource_alias;
        command_target.external_resource_kind = external->resource_kind;
        command_target.site_overlay_id =
            retained_bundle.value().selected_site_overlay_ref->site_overlay_id;
        command_target.site_overlay_revision =
            retained_bundle.value()
                .selected_site_overlay_ref->site_overlay_revision;
        command_target.site_overlay_non_secret_digest =
            retained_bundle.value()
                .selected_site_overlay_ref->non_secret_digest;
        command_target.site_overlay_value_ref =
            external->site_overlay_value_ref;
      }
    }

    const auto &scopes =
        array(member(source, "containment_scopes", "stage"), "stage");
    if (scopes.size() != 1U) {
      fail("stage.scope", core::ProblemKind::cardinality);
    }
    auto scope = parse_scope(scopes.front(), "stage.scope", binding, expected,
                             control_path);

    std::map<std::string, const CanonicalValue *> binding_sources;
    for (const auto &row :
         array(member(source, "binding_state_authority_sources", "stage"),
               "stage")) {
      const auto key = text(member(row, "evidence_item_id", "stage"), "stage");
      if (!binding_sources.emplace(key, &row).second) {
        fail("stage.evidence", core::ProblemKind::duplicate);
      }
    }
    std::map<std::string, const CanonicalValue *> provider_sources;
    for (const auto &row : array(
             member(source, "provider_evidence_endpoints", "stage"), "stage")) {
      const auto key = text(member(row, "evidence_item_id", "stage"), "stage");
      if (!provider_sources.emplace(key, &row).second) {
        fail("stage.evidence", core::ProblemKind::duplicate);
      }
    }

    std::vector<core::ResolvedStopEvidenceRequirementDTO> evidence;
    for (const auto &row :
         array(member(source, "all_of_evidence_requirements", "stage"),
               "stage")) {
      auto requirement = parse_evidence(row, "stage.evidence");
      auto resolved_target = make_runtime_target(control_path, runtime_product);
      std::optional<core::StateAuthorityId> state_authority_id;
      std::optional<core::StateAuthorityClass> state_authority_class;
      std::optional<core::ProviderContractRefDTO> provider_contract_ref;
      if (requirement.source_requirement.source_kind ==
          core::StopEvidenceSourceKind::kBindingStateAuthority) {
        const auto found =
            binding_sources.find(requirement.evidence_item_id.value());
        if (found == binding_sources.end()) {
          fail("stage.evidence", core::ProblemKind::unknown_reference);
        }
        const auto &source_row = *found->second;
        const auto endpoint = core::EndpointRoleId(text(
            member(source_row, "state_endpoint_role_id", "evidence source"),
            "evidence source"));
        const auto symbol = text(
            member(source_row, "logical_endpoint_symbol", "evidence source"),
            "evidence source");
        require_endpoint(expected, control_path, endpoint, symbol, false);
        resolved_target.endpoint_role_id = endpoint;
        resolved_target.logical_endpoint_symbol = symbol;
        state_authority_id = core::StateAuthorityId(
            text(member(source_row, "state_authority_id", "evidence source"),
                 "evidence source"));
        state_authority_class = parse_authority_class(
            text(member(source_row, "state_authority_class", "evidence source"),
                 "evidence source"));
        if (*state_authority_id != control_path.state_authority_id ||
            *state_authority_class != control_path.state_authority_class) {
          fail("stage.evidence", core::ProblemKind::mismatch);
        }
      } else if (requirement.source_requirement.source_kind ==
                 core::StopEvidenceSourceKind::kProviderEvidence) {
        const auto found =
            provider_sources.find(requirement.evidence_item_id.value());
        if (found == provider_sources.end()) {
          fail("stage.evidence", core::ProblemKind::unknown_reference);
        }
        const auto &source_row = *found->second;
        const auto endpoint = core::EndpointRoleId(
            text(member(source_row, "endpoint_role_id", "evidence source"),
                 "evidence source"));
        const auto symbol = text(
            member(source_row, "logical_endpoint_symbol", "evidence source"),
            "evidence source");
        require_endpoint(expected, control_path, endpoint, symbol, false);
        resolved_target.endpoint_role_id = endpoint;
        resolved_target.logical_endpoint_symbol = symbol;
        provider_contract_ref = parse_contract(
            member(source_row, "provider_contract_ref", "evidence source"),
            "evidence source");
      }
      const auto source_kind = requirement.source_requirement.source_kind;
      evidence.push_back({
          std::move(requirement),
          core::ResolvedStopEvidenceSourceDTO{
              source_kind, std::move(resolved_target),
              std::move(state_authority_id), std::move(state_authority_class),
              std::move(provider_contract_ref)},
      });
    }

    plan.escalation_stages.push_back({
        static_cast<std::uint64_t>(index),
        stage_id,
        stage_kind,
        parse_granularity(
            text(member(source, "containment_granularity", "stage"), "stage")),
        std::move(command),
        std::move(parameters),
        std::move(qualification),
        std::move(command_target),
        std::move(scope),
        core::StopEvidenceConjunction::kAllOf,
        std::move(evidence),
    });
  }

  auto made = core::MakeResolvedStopBasePlan(std::move(plan));
  if (!made.ok()) {
    throw core::TypedError(made.error());
  }
  return std::move(made.value());
}

core::Result<core::RuntimeParticipantStopReadiness>
seal_runtime_participant_stop_readiness(
    const RetainedBundle &retained_bundle, core::ResolvedStopBasePlanDTO plan,
    core::ComponentLifecycleGeneration component_lifecycle_generation,
    const core::ControllerLifecycleExpectedDomain &expected_domain,
    const core::RuntimeParticipantBinding &participant_binding,
    const core::Duration hard_stop_completion_timeout_ns) {
  if (!verify_retained_bundle_identity(retained_bundle) ||
      plan.retained_bundle_id != retained_bundle.retained_bundle_id())
    return readiness_error<core::RuntimeParticipantStopReadiness>(
        core::ErrorReason::stop_readiness_retained_timing_mismatch,
        "retained_bundle", core::ProblemKind::stale);
  const auto verified = core::VerifyResolvedStopBasePlan(plan);
  if (!verified.ok()) {
    return core::Result<core::RuntimeParticipantStopReadiness>::Err(
        verified.error());
  }
  return core::verify_runtime_participant_stop_readiness(
      core::RuntimeParticipantStopReadinessDTO{
          participant_binding.value().controllable_component_id,
          component_lifecycle_generation, expected_domain.value(),
          std::move(plan), hard_stop_completion_timeout_ns},
      participant_binding, expected_domain);
}

} // namespace manyforge::deployment
