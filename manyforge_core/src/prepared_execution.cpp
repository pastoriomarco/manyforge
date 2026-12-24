#include <algorithm>
#include <cmath>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/program_frame_identity.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_core/types/prepared_execution.hpp>

namespace manyforge::core {
namespace {

constexpr std::uint64_t kMaximumIJsonInteger = 9'007'199'254'740'991ULL;

template <typename Identity>
[[nodiscard]] bool identity(const Identity& value) noexcept {
  return !value.empty() && value.value().size() <= kMaximumStopIdentityBytes &&
         value.value().find('\0') == std::string::npos;
}

template <typename Counter>
[[nodiscard]] bool counter(const Counter& value) noexcept {
  return value.nonzero() && value.value() <= kMaximumIJsonInteger;
}

[[nodiscard]] bool identity(const OperationParticipantId& value) noexcept {
  return value.nonzero() && value.operation_id.value() <= kMaximumIJsonInteger;
}

[[nodiscard]] bool identity(const ControllerGoalId& value) noexcept {
  return value.nonzero() && value.operation_id.value() <= kMaximumIJsonInteger;
}

/// A backend's typed error: its code is a stable identity (the schema's
/// identity capacity); every other member is bounded by its typed shape.
[[nodiscard]] bool stable_error(const ErrorDTO& value) noexcept {
  return !value.code.empty() && value.code.size() <= 128U &&
         value.code.find('\0') == std::string::npos;
}

[[nodiscard]] bool digest(const ContentDigest& value) noexcept {
  return content_identity::is_sha256_digest(value.value());
}

[[nodiscard]] bool capability_provider_pair_valid(
    const std::optional<CapabilityProviderBindingId>& id,
    const std::optional<CapabilityProviderBindingRevision>& revision) noexcept {
  return id.has_value() == revision.has_value() &&
         (!id.has_value() || (identity(*id) && identity(*revision)));
}

[[nodiscard]] bool canonical_resources(const std::vector<ResourceId>& resources) noexcept {
  if (resources.empty() || resources.size() > kMaximumStopSelectorTargets) {
    return false;
  }
  for (std::size_t index = 0U; index < resources.size(); ++index) {
    if (!identity(resources[index]) ||
        (index > 0U && !(resources[index - 1U] < resources[index]))) {
      return false;
    }
  }
  return true;
}

template <typename Available, typename Selected, typename Matches>
[[nodiscard]] bool unambiguous_subset(
    const std::vector<Available>& available, const std::vector<Selected>& selected,
    Matches matches) noexcept {
  return std::all_of(selected.begin(), selected.end(), [&](const auto& value) {
    return std::count_if(available.begin(), available.end(), [&](const auto& candidate) {
             return matches(candidate, value);
           }) == 1;
  });
}

[[nodiscard]] bool participant_identity_shape(
    const PreparedOperationParticipantDTO& participant) noexcept {
  return digest(participant.prepared_contract_digest) && participant.operation_id.nonzero() &&
         counter(participant.operation_revision) && identity(participant.participant_id) &&
         identity(participant.controllable_component_id) &&
         identity(participant.command_target_id) && identity(participant.capability_id) &&
         identity(participant.binding_identity.control_domain_id) && identity(participant.binding_identity.control_domain_revision) &&
         identity(participant.binding_identity.controller.control_binding_id) &&
         identity(participant.binding_identity.controller.control_binding_revision) &&
         identity(participant.controller().active_control_configuration_id) &&
         counter(participant.controller().active_control_configuration_generation) &&
         capability_provider_pair_valid(
             participant.controller().capability_provider
                 ? std::optional(participant.controller().capability_provider->capability_provider_binding_id)
                 : std::nullopt,
             participant.controller().capability_provider
                 ? std::optional(
                       participant.controller().capability_provider->capability_provider_binding_revision)
                 : std::nullopt) &&
         identity(participant.controller().controller_topology_id) && identity(participant.controller().topology_revision) &&
         identity(participant.controller().control_route_id) &&
         identity(participant.controller().control_provider.runtime_epoch) &&
         canonical_resources(participant.resources);
}

[[nodiscard]] std::vector<ResourceId> binding_resources(
    const RuntimeParticipantBindingDTO& binding) {
  std::vector<ResourceId> resources;
  resources.reserve(binding.resources.size());
  for (const auto& resource : binding.resources) {
    resources.push_back(resource.resource_id);
  }
  std::sort(resources.begin(), resources.end());
  return resources;
}

[[nodiscard]] PreparedProviderRuntimeOccurrenceDTO provider(const RuntimeControlPathDTO& path) {
  return PreparedProviderRuntimeOccurrenceDTO{
      path.provider_instance_id, path.provider_manifest_id, path.provider_manifest_revision,
      path.provider_runtime_unit_id, path.provider_runtime_epoch};
}

[[nodiscard]] PreparedCapabilityProviderRuntimeOccurrenceDTO provider(
    const RuntimeCapabilityProviderPathDTO& path) {
  return PreparedCapabilityProviderRuntimeOccurrenceDTO{
      path.capability_provider_binding_id, path.capability_provider_binding_revision,
      PreparedProviderRuntimeOccurrenceDTO{
          path.provider_instance_id, path.provider_manifest_id, path.provider_manifest_revision,
          path.provider_runtime_unit_id, path.provider_runtime_epoch}};
}

[[nodiscard]] bool prepare_identity_matches(
    const PrepareParticipantResultDTO& result,
    const PreparedOperationParticipantDTO& participant) noexcept {
  const auto expected_provider_id =
      participant.controller().capability_provider
          ? std::optional(participant.controller().capability_provider->capability_provider_binding_id)
          : std::nullopt;
  const auto expected_provider_revision =
      participant.controller().capability_provider
          ? std::optional(participant.controller().capability_provider->capability_provider_binding_revision)
          : std::nullopt;
  return result.operation_id == participant.operation_id &&
         result.operation_revision == participant.operation_revision &&
         result.participant_id == participant.participant_id &&
         result.controllable_component_id == participant.controllable_component_id &&
         result.command_target_id == participant.command_target_id &&
         result.capability_id == participant.capability_id &&
         result.control_domain_id == participant.binding_identity.control_domain_id &&
         result.control_domain_revision == participant.binding_identity.control_domain_revision &&
         result.control_binding_id == participant.binding_identity.controller.control_binding_id &&
         result.control_binding_revision == participant.binding_identity.controller.control_binding_revision &&
         result.active_control_configuration_id == participant.controller().active_control_configuration_id &&
         result.active_control_configuration_generation ==
             participant.controller().active_control_configuration_generation &&
         result.capability_provider_binding_id == expected_provider_id &&
         result.capability_provider_binding_revision == expected_provider_revision &&
         result.controller_topology_id == participant.controller().controller_topology_id &&
         result.topology_revision == participant.controller().topology_revision &&
         result.control_route_id == participant.controller().control_route_id &&
         result.provider_runtime_epoch == participant.controller().control_provider.runtime_epoch &&
         result.payload_kind == prepared_participant_payload_kind(participant);
}

[[nodiscard]] bool backend_identity_matches(
    const ExecutionBackendStatusDTO& status, const PreparedOperationParticipantDTO& participant,
    const ControllerGoalId& controller_goal_id) noexcept {
  return status.operation_id == participant.operation_id &&
         status.operation_revision == participant.operation_revision &&
         status.participant_id == participant.participant_id &&
         status.controllable_component_id == participant.controllable_component_id &&
         status.command_target_id == participant.command_target_id &&
         status.capability_id == participant.capability_id &&
         status.control_domain_id == participant.binding_identity.control_domain_id &&
         status.control_domain_revision == participant.binding_identity.control_domain_revision &&
         status.control_binding_id == participant.binding_identity.controller.control_binding_id &&
         status.control_binding_revision == participant.binding_identity.controller.control_binding_revision &&
         status.controller_topology_id == participant.controller().controller_topology_id &&
         status.topology_revision == participant.controller().topology_revision &&
         status.control_route_id == participant.controller().control_route_id &&
         status.active_control_configuration_id == participant.controller().active_control_configuration_id &&
         status.active_control_configuration_generation ==
             participant.controller().active_control_configuration_generation &&
         status.controller_goal_id == controller_goal_id &&
         status.provider_runtime_epoch == participant.controller().control_provider.runtime_epoch &&
         status.resources == participant.resources;
}

[[nodiscard]] ErrorDTO invalid_projection(const ErrorReason reason) {
  return MakeError(ErrorCode::kInvalidRequest, reason);
}

[[nodiscard]] bool stop_plan_matches_participant(
    const PreparedOperationParticipantDTO& participant) noexcept {
  const auto& stop_plan = *participant.controller().ordinary_stop_plan;
  const bool ordinary_plan =
      stop_plan.participant_stop_profile_purpose ==
          ParticipantStopProfilePurposeDTO::kOrdinary &&
      !stop_plan.participant_stop_profile.has_value();
  const bool operator_plan =
      std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload) &&
      stop_plan.participant_stop_profile_purpose ==
          ParticipantStopProfilePurposeDTO::kOperator &&
      stop_plan.participant_stop_profile.has_value();
  return stop_plan.operation_id == participant.operation_id &&
         stop_plan.operation_revision == participant.operation_revision &&
         stop_plan.participant_id == participant.participant_id &&
         stop_plan.program_revision == participant.program_revision &&
         stop_plan.program_binding_id == participant.program_binding_id &&
         stop_plan.program_run_id == participant.program_run_id &&
         (ordinary_plan || operator_plan) &&
         !stop_plan.motion_interrupt_scope_id.has_value();
}

}  // namespace

PreparedParticipantPayloadKindDTO prepared_participant_payload_kind(
    const PreparedOperationParticipantDTO& participant) noexcept {
  return std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload)
             ? PreparedParticipantPayloadKindDTO::kMotionExecution
             : PreparedParticipantPayloadKindDTO::kCapabilityCommand;
}

std::optional<ErrorReason> prepared_participant_backend_binding_field_error(
    const PreparedOperationParticipantDTO& participant,
    const RuntimeParticipantBinding& backend_binding,
    PreparedParticipantPayloadKindDTO expected_payload_kind) noexcept {
  const auto& binding = backend_binding.value();
  if (!participant_identity_shape(participant) || !binding.control_path.has_value() ||
      prepared_participant_payload_kind(participant) != expected_payload_kind) {
    return ErrorReason::prepared_participant_backend_shape_invalid;
  }
  const auto& path = *binding.control_path;
  const auto expected_capability_provider =
      binding.capability_provider_path ? std::optional(provider(*binding.capability_provider_path))
                                       : std::nullopt;
  if (participant.program_revision != binding.program_revision)
    return ErrorReason::prepared_participant_backend_program_revision_mismatch;
  if (participant.program_binding_id != binding.program_binding_id)
    return ErrorReason::prepared_participant_backend_program_binding_id_mismatch;
  if (participant.retained_bundle_id != binding.retained_bundle_id)
    return ErrorReason::prepared_participant_backend_retained_bundle_id_mismatch;
  if (participant.graph_revision != binding.graph_revision)
    return ErrorReason::prepared_participant_backend_graph_revision_mismatch;
  if (participant.controllable_component_id != binding.controllable_component_id)
    return ErrorReason::prepared_participant_backend_component_id_mismatch;
  if (participant.component_type_id != binding.component_type_id)
    return ErrorReason::prepared_participant_backend_component_type_id_mismatch;
  if (participant.component_type_revision != binding.component_type_revision)
    return ErrorReason::prepared_participant_backend_component_type_revision_mismatch;
  if (participant.command_target_id != binding.command_target_id)
    return ErrorReason::prepared_participant_backend_command_target_id_mismatch;
  if (participant.capability_id != binding.capability_id)
    return ErrorReason::prepared_participant_backend_capability_id_mismatch;
  if (participant.capability_definition_revision != binding.capability_definition_revision)
    return ErrorReason::prepared_participant_backend_capability_revision_mismatch;
  if (participant.model_bindings != binding.model_bindings)
    return ErrorReason::prepared_participant_backend_model_bindings_mismatch;
  if (participant.frame_bindings != binding.frame_bindings)
    return ErrorReason::prepared_participant_backend_frame_bindings_mismatch;
  if (participant.binding_identity.control_domain_id != path.control_domain_id)
    return ErrorReason::prepared_participant_backend_control_domain_id_mismatch;
  if (participant.binding_identity.control_domain_revision != path.control_domain_revision)
    return ErrorReason::prepared_participant_backend_control_domain_revision_mismatch;
  if (participant.binding_identity.controller.control_binding_id != path.control_binding_id)
    return ErrorReason::prepared_participant_backend_control_binding_id_mismatch;
  if (participant.binding_identity.controller.control_binding_revision != path.control_binding_revision)
    return ErrorReason::prepared_participant_backend_control_binding_revision_mismatch;
  if (participant.controller().control_interface_contract_id != path.control_interface_contract_id)
    return ErrorReason::prepared_participant_backend_interface_contract_id_mismatch;
  if (participant.controller().control_interface_revision != path.control_interface_revision)
    return ErrorReason::prepared_participant_backend_interface_revision_mismatch;
  if (participant.controller().controller_topology_id != path.controller_topology_id)
    return ErrorReason::prepared_participant_backend_controller_topology_id_mismatch;
  if (participant.controller().topology_revision != path.topology_revision)
    return ErrorReason::prepared_participant_backend_topology_revision_mismatch;
  if (participant.controller().control_route_id != path.control_route_id)
    return ErrorReason::prepared_participant_backend_control_route_id_mismatch;
  if (participant.controller().activation_set_id != path.activation_set_id)
    return ErrorReason::prepared_participant_backend_activation_set_id_mismatch;
  if (participant.controller().control_provider != provider(path))
    return ErrorReason::prepared_participant_backend_control_provider_mismatch;
  if (participant.controller().capability_provider != expected_capability_provider)
    return ErrorReason::prepared_participant_backend_capability_provider_mismatch;
  if (participant.resources != binding_resources(binding))
    return ErrorReason::prepared_participant_backend_resources_mismatch;
  if (participant.controller().active_control_configuration_id != path.active_control_configuration_id)
    return ErrorReason::prepared_participant_backend_active_configuration_id_mismatch;
  if (participant.controller().active_control_configuration_generation !=
      path.active_control_configuration_generation)
    return ErrorReason::prepared_participant_backend_active_configuration_generation_mismatch;
  if (participant.runtime_unit_epochs != binding.runtime_unit_epochs)
    return ErrorReason::prepared_participant_backend_runtime_unit_epochs_mismatch;
  if (participant.controller().stop_evidence_policy_id != path.stop_evidence_policy_id)
    return ErrorReason::prepared_participant_backend_stop_evidence_policy_id_mismatch;
  if (participant.controller().stop_evidence_policy_revision != path.stop_evidence_policy_revision)
    return ErrorReason::prepared_participant_backend_stop_evidence_policy_revision_mismatch;
  if (!stop_plan_matches_participant(participant)) {
    return ErrorReason::prepared_participant_backend_stop_plan_mismatch;
  }
  return std::nullopt;
}

std::optional<ErrorReason>
prepared_participant_backend_physical_binding_field_error(
    const PreparedOperationParticipantDTO& participant,
    const RuntimeParticipantBinding& physical_backend_binding,
    PreparedParticipantPayloadKindDTO expected_payload_kind) noexcept {
  const auto& binding = physical_backend_binding.value();
  if (!participant_identity_shape(participant) || !binding.control_path.has_value() ||
      prepared_participant_payload_kind(participant) != expected_payload_kind) {
    return ErrorReason::prepared_participant_backend_shape_invalid;
  }
  const auto& path = *binding.control_path;
  const auto expected_capability_provider =
      binding.capability_provider_path ? std::optional(provider(*binding.capability_provider_path))
                                       : std::nullopt;
  if (participant.retained_bundle_id != binding.retained_bundle_id)
    return ErrorReason::prepared_participant_backend_retained_bundle_id_mismatch;
  if (participant.graph_revision != binding.graph_revision)
    return ErrorReason::prepared_participant_backend_graph_revision_mismatch;
  if (participant.controllable_component_id != binding.controllable_component_id)
    return ErrorReason::prepared_participant_backend_component_id_mismatch;
  if (participant.component_type_id != binding.component_type_id)
    return ErrorReason::prepared_participant_backend_component_type_id_mismatch;
  if (participant.component_type_revision != binding.component_type_revision)
    return ErrorReason::prepared_participant_backend_component_type_revision_mismatch;
  if (participant.command_target_id != binding.command_target_id)
    return ErrorReason::prepared_participant_backend_command_target_id_mismatch;
  if (participant.capability_id != binding.capability_id)
    return ErrorReason::prepared_participant_backend_capability_id_mismatch;
  if (participant.capability_definition_revision != binding.capability_definition_revision)
    return ErrorReason::prepared_participant_backend_capability_revision_mismatch;
  if (!unambiguous_subset(
          binding.model_bindings, participant.model_bindings,
          [](const auto& available, const auto& selected) {
            return available.model_instance_id == selected.model_instance_id &&
                   available.model_revision == selected.model_revision;
          }))
    return ErrorReason::prepared_participant_backend_model_bindings_mismatch;
  if (!unambiguous_subset(
          binding.frame_bindings, participant.frame_bindings,
          [](const auto& available, const auto& selected) {
            return same_program_frame(available, selected);
          }))
    return ErrorReason::prepared_participant_backend_frame_bindings_mismatch;
  if (participant.binding_identity.control_domain_id != path.control_domain_id)
    return ErrorReason::prepared_participant_backend_control_domain_id_mismatch;
  if (participant.binding_identity.control_domain_revision != path.control_domain_revision)
    return ErrorReason::prepared_participant_backend_control_domain_revision_mismatch;
  if (participant.binding_identity.controller.control_binding_id != path.control_binding_id)
    return ErrorReason::prepared_participant_backend_control_binding_id_mismatch;
  if (participant.binding_identity.controller.control_binding_revision != path.control_binding_revision)
    return ErrorReason::prepared_participant_backend_control_binding_revision_mismatch;
  if (participant.controller().control_interface_contract_id != path.control_interface_contract_id)
    return ErrorReason::prepared_participant_backend_interface_contract_id_mismatch;
  if (participant.controller().control_interface_revision != path.control_interface_revision)
    return ErrorReason::prepared_participant_backend_interface_revision_mismatch;
  if (participant.controller().controller_topology_id != path.controller_topology_id)
    return ErrorReason::prepared_participant_backend_controller_topology_id_mismatch;
  if (participant.controller().topology_revision != path.topology_revision)
    return ErrorReason::prepared_participant_backend_topology_revision_mismatch;
  if (participant.controller().control_route_id != path.control_route_id)
    return ErrorReason::prepared_participant_backend_control_route_id_mismatch;
  if (participant.controller().activation_set_id != path.activation_set_id)
    return ErrorReason::prepared_participant_backend_activation_set_id_mismatch;
  if (participant.controller().control_provider != provider(path))
    return ErrorReason::prepared_participant_backend_control_provider_mismatch;
  if (participant.controller().capability_provider != expected_capability_provider)
    return ErrorReason::prepared_participant_backend_capability_provider_mismatch;
  if (!unambiguous_subset(
          binding.resources, participant.resources,
          [](const auto& available, const auto& selected) {
            return available.resource_id == selected;
          }))
    return ErrorReason::prepared_participant_backend_resources_mismatch;
  if (participant.controller().active_control_configuration_id != path.active_control_configuration_id)
    return ErrorReason::prepared_participant_backend_active_configuration_id_mismatch;
  if (participant.controller().active_control_configuration_generation !=
      path.active_control_configuration_generation)
    return ErrorReason::prepared_participant_backend_active_configuration_generation_mismatch;
  if (participant.runtime_unit_epochs != binding.runtime_unit_epochs)
    return ErrorReason::prepared_participant_backend_runtime_unit_epochs_mismatch;
  if (participant.controller().stop_evidence_policy_id != path.stop_evidence_policy_id)
    return ErrorReason::prepared_participant_backend_stop_evidence_policy_id_mismatch;
  if (participant.controller().stop_evidence_policy_revision != path.stop_evidence_policy_revision)
    return ErrorReason::prepared_participant_backend_stop_evidence_policy_revision_mismatch;
  if (!stop_plan_matches_participant(participant))
    return ErrorReason::prepared_participant_backend_stop_plan_mismatch;
  return std::nullopt;
}

std::optional<ErrorReason> prepare_participant_result_field_error(
    const PrepareParticipantResultDTO& result,
    const PreparedOperationParticipantDTO& participant) noexcept {
  if (!participant_identity_shape(participant) || !prepare_identity_matches(result, participant) ||
      !capability_provider_pair_valid(result.capability_provider_binding_id,
                                      result.capability_provider_binding_revision)) {
    return ErrorReason::prepare_participant_result_identity_invalid;
  }
  switch (result.state) {
    case PrepareParticipantResultStateDTO::kPrepared:
      if (!result.prepared_contract_digest.has_value() ||
          *result.prepared_contract_digest != participant.prepared_contract_digest ||
          !digest(*result.prepared_contract_digest) || result.error.has_value()) {
        return ErrorReason::prepare_participant_result_presence_invalid;
      }
      return std::nullopt;
    case PrepareParticipantResultStateDTO::kRejected:
      if (result.prepared_contract_digest.has_value() || !result.error.has_value() ||
          !stable_error(*result.error)) {
        return ErrorReason::prepare_participant_result_presence_invalid;
      }
      return std::nullopt;
  }
  return ErrorReason::prepare_participant_result_state_invalid;
}

Result<PrepareParticipantResultDTO> MakePrepareParticipantResult(
    const PreparedOperationParticipantDTO& participant, PrepareParticipantResultStateDTO state,
    std::optional<ErrorDTO> error) {
  const auto provider_id =
      participant.controller().capability_provider
          ? std::optional(participant.controller().capability_provider->capability_provider_binding_id)
          : std::nullopt;
  const auto provider_revision =
      participant.controller().capability_provider
          ? std::optional(participant.controller().capability_provider->capability_provider_binding_revision)
          : std::nullopt;
  PrepareParticipantResultDTO result{participant.operation_id,
                                     participant.operation_revision,
                                     participant.participant_id,
                                     participant.controllable_component_id,
                                     participant.command_target_id,
                                     participant.capability_id,
                                     participant.binding_identity.control_domain_id,
                                     participant.binding_identity.control_domain_revision,
                                     participant.binding_identity.controller.control_binding_id,
                                     participant.binding_identity.controller.control_binding_revision,
                                     participant.controller().active_control_configuration_id,
                                     participant.controller().active_control_configuration_generation,
                                     provider_id,
                                     provider_revision,
                                     participant.controller().controller_topology_id,
                                     participant.controller().topology_revision,
                                     participant.controller().control_route_id,
                                     participant.controller().control_provider.runtime_epoch,
                                     prepared_participant_payload_kind(participant),
                                     state,
                                     state == PrepareParticipantResultStateDTO::kPrepared
                                         ? std::optional(participant.prepared_contract_digest)
                                         : std::nullopt,
                                     std::move(error)};
  if (const auto field_error = prepare_participant_result_field_error(result, participant)) {
    return Result<PrepareParticipantResultDTO>::Err(invalid_projection(*field_error));
  }
  return Result<PrepareParticipantResultDTO>::Ok(std::move(result));
}

std::optional<ErrorReason> prepared_execution_handle_field_error(
    const ExecutionHandle& handle, const PreparedOperationParticipantDTO& participant,
    const ControllerGoalId& controller_goal_id) noexcept {
  if (!participant_identity_shape(participant) || !identity(controller_goal_id)) {
    return ErrorReason::prepared_execution_handle_request_identity_invalid;
  }
  if (!handle.wait_for_completion || !handle.get_snapshot) {
    return ErrorReason::prepared_execution_handle_observer_missing;
  }
  if (!handle.controller_goal_id.has_value() || *handle.controller_goal_id != controller_goal_id ||
      !handle.prepared_contract_digest.has_value() ||
      *handle.prepared_contract_digest != participant.prepared_contract_digest) {
    return ErrorReason::prepared_execution_handle_membership_mismatch;
  }
  return std::nullopt;
}

std::optional<ErrorReason> execution_backend_status_field_error(
    const ExecutionBackendStatusDTO& status, const PreparedOperationParticipantDTO& participant,
    const ControllerGoalId& controller_goal_id) noexcept {
  if (!participant_identity_shape(participant) || !identity(controller_goal_id) ||
      !backend_identity_matches(status, participant, controller_goal_id)) {
    return ErrorReason::execution_backend_status_identity_invalid;
  }
  if (!std::isfinite(status.accepted_trajectory_time_s) ||
      status.accepted_trajectory_time_s < 0.0 || !std::isfinite(status.progress) ||
      status.progress < 0.0 || status.progress > 1.0 || status.source_sequence == 0U ||
      status.source_sequence > kMaximumIJsonInteger ||
      status.receiver_local_receipt_timestamp_ns < 0 ||
      (status.error.has_value() && !stable_error(*status.error))) {
    return ErrorReason::execution_backend_status_shape_invalid;
  }
  switch (status.state) {
    case ExecutionBackendStateDTO::kAccepted:
    case ExecutionBackendStateDTO::kExecuting:
    case ExecutionBackendStateDTO::kCompleted:
      return status.error.has_value()
                 ? std::optional(ErrorReason::execution_backend_status_error_invalid)
                 : std::nullopt;
    case ExecutionBackendStateDTO::kFailed:
      return !status.error.has_value()
                 ? std::optional(ErrorReason::execution_backend_status_error_missing)
                 : std::nullopt;
    case ExecutionBackendStateDTO::kCancelled:
      return std::nullopt;
  }
  return ErrorReason::execution_backend_status_state_invalid;
}

Result<ExecutionBackendStatusDTO> MakeExecutionBackendStatus(
    const PreparedOperationParticipantDTO& participant, const ControllerGoalId& controller_goal_id,
    ExecutionBackendStateDTO state,
    double accepted_trajectory_time_s, double progress, std::uint64_t source_sequence,
    std::int64_t receiver_local_receipt_timestamp_ns, std::optional<ErrorDTO> error) {
  ExecutionBackendStatusDTO status{participant.operation_id,
                                   participant.operation_revision,
                                   participant.participant_id,
                                   participant.controllable_component_id,
                                   participant.command_target_id,
                                   participant.capability_id,
                                   participant.binding_identity.control_domain_id,
                                   participant.binding_identity.control_domain_revision,
                                   participant.binding_identity.controller.control_binding_id,
                                   participant.binding_identity.controller.control_binding_revision,
                                   participant.controller().controller_topology_id,
                                   participant.controller().topology_revision,
                                   participant.controller().control_route_id,
                                   participant.controller().active_control_configuration_id,
                                   participant.controller().active_control_configuration_generation,
                                   controller_goal_id,
                                   participant.controller().control_provider.runtime_epoch,
                                   participant.resources,
                                   state,
                                   accepted_trajectory_time_s,
                                   progress,
                                   source_sequence,
                                   receiver_local_receipt_timestamp_ns,
                                   std::move(error)};
  if (const auto field_error = execution_backend_status_field_error(
          status, participant, controller_goal_id)) {
    return Result<ExecutionBackendStatusDTO>::Err(invalid_projection(*field_error));
  }
  return Result<ExecutionBackendStatusDTO>::Ok(std::move(status));
}

}  // namespace manyforge::core
