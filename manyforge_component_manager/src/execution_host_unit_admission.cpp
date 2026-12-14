#include "manyforge_component_manager/execution_host_unit_admission.hpp"
#include "manager_liveness_rpc_internal.hpp"
#include <manyforge_deployment/execution_runtime_contract.hpp>

#include <algorithm>
#include <manyforge_core/runtime_contract_manifest_codec.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <string>
#include <utility>

// Preserve native-named per-unit admission and launch plumbing for the held multi-unit discussion.
namespace manyforge::component_manager {
namespace {

namespace ros2_control_contract =
    manyforge::deployment::ros2_control_execution_runtime_contract;

constexpr std::string_view kLaunchApiVersion =
    "manyforge.installed_target_launch.v1";

[[nodiscard]] const manyforge::deployment::CanonicalValue::Object &
RequireObject(const manyforge::deployment::CanonicalValue &value,
              const std::string_view path) {
  const auto *object =
      std::get_if<manyforge::deployment::CanonicalValue::Object>(
          &value.storage());
  if (object == nullptr) {
    throw ExecutionHostUnitAdmissionError(std::string(path),
                                          core::ProblemKind::wrong_type);
  }
  return *object;
}

[[nodiscard]] const std::string &
RequireText(const manyforge::deployment::CanonicalValue::Object &object,
            const std::string_view name) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [&](const auto &member) { return member.first == name; });
  if (found == object.end()) {
    throw ExecutionHostUnitAdmissionError(
        "launch_descriptor." + std::string(name), core::ProblemKind::missing);
  }
  const auto *text = std::get_if<std::string>(&found->second.storage());
  if (text == nullptr || text->empty()) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor." + std::string(name),
                                          core::ProblemKind::wrong_type);
  }
  return *text;
}

struct LaunchDescriptor final {
  std::string implementation_revision;
  std::string installed_target_id;
};

struct RuntimeContractFacts final {
  std::string_view product_contract_id;
  std::string_view implementation_id;
  std::string implementation_revision;
  std::string_view installed_target_id;
  std::string_view candidate_worker_installed_target_id;
  std::string_view runtime_role_id;
  std::string_view status_endpoint_role_id;
  std::string_view status_endpoint_contract_id;
  std::string_view process_adapter_contract_id;
  std::string_view retrieval_contract_id;
  std::string_view runtime_contract_offer_digest;
};

[[nodiscard]] std::string_view OfferDigestForFamily(
    const std::string_view implementation_id) {
  const auto &offers =
      manyforge::deployment::runtime_contract_declaration_registry()
          .package_manifest_set()
          .offers;
  const auto found = std::find_if(
      offers.begin(), offers.end(), [&](const auto &offer) {
        return offer.runtime_implementation_id.value() == implementation_id;
      });
  if (found == offers.end()) {
    throw ExecutionHostUnitAdmissionError("runtime_implementation_id",
                                          core::ProblemKind::unknown_reference);
  }
  return found->offer_digest.value();
}

[[nodiscard]] RuntimeContractFacts
RequireRuntimeContract(const std::string_view product_contract_id) {
  if (product_contract_id == ros2_control_contract::kProductContractId) {
    return {ros2_control_contract::kProductContractId,
            ros2_control_contract::kImplementationId,
            ros2_control_contract::implementation_revision(),
            ros2_control_contract::kInstalledTargetId,
            ros2_control_contract::kCandidateWorkerInstalledTargetId,
            ros2_control_contract::kRuntimeRoleId,
            ros2_control_contract::kStatusEndpointRoleId,
            ros2_control_contract::kStatusEndpointContractId,
            ros2_control_contract::kProcessAdapterContractId,
            ros2_control_contract::kRetrievalContractId,
            OfferDigestForFamily(ros2_control_contract::kImplementationId)};
  }
  throw ExecutionHostUnitAdmissionError("product_contract_id",
                                        core::ProblemKind::unsupported);
}

[[nodiscard]] LaunchDescriptor
ParseLaunchDescriptor(const std::string_view bytes,
                      const RuntimeContractFacts &contract) {
  manyforge::deployment::CanonicalValue root;
  try {
    root = manyforge::deployment::parse_strict_json_model_yaml(bytes).root();
  } catch (const std::exception &) {
    // The strict decoder's own problem (DEPLOY's ArtifactCodecError) is the
    // finding; the launch descriptor is refused at `launch_descriptor` as not
    // parsing, its prose is not outside text.
    throw ExecutionHostUnitAdmissionError("launch_descriptor",
                                          core::ProblemKind::syntax);
  }
  if (manyforge::deployment::canonical_json(root) != bytes) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor",
                                          core::ProblemKind::not_canonical);
  }
  const auto &object =
      RequireObject(root, "launch_descriptor");
  if (object.size() != 4U) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor",
                                          core::ProblemKind::cardinality);
  }
  if (RequireText(object, "api_version") != kLaunchApiVersion) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor.api_version",
                                          core::ProblemKind::mismatch);
  }
  if (RequireText(object, "implementation_id") != contract.implementation_id) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor.implementation_id",
                                          core::ProblemKind::mismatch);
  }
  if (RequireText(object, "target_id") != contract.installed_target_id) {
    throw ExecutionHostUnitAdmissionError("launch_descriptor.target_id",
                                          core::ProblemKind::mismatch);
  }
  const auto implementation_revision =
      RequireText(object, "implementation_revision");
  if (implementation_revision != contract.implementation_revision) {
    throw ExecutionHostUnitAdmissionError(
        "launch_descriptor.implementation_revision",
        core::ProblemKind::mismatch);
  }
  return {implementation_revision, RequireText(object, "target_id")};
}

} // namespace

std::vector<std::string> ExecutionHostUnitAdmission::launch_arguments(
    const int inherited_channel_fd,
    const manyforge::core::RuntimeEpoch &runtime_epoch) const {
  if (inherited_channel_fd < 0) {
    throw ExecutionHostUnitAdmissionError("inherited_channel_fd",
                                          core::ProblemKind::out_of_range);
  }
  if (runtime_epoch.empty()) {
    throw ExecutionHostUnitAdmissionError("runtime_epoch",
                                          core::ProblemKind::empty);
  }
  return {
      "--manyforge-managed-runtime-channel-fd",
      std::to_string(inherited_channel_fd),
      "--runtime-unit-id",
      product_.runtime_unit_id().value(),
      // The 16-hex application-start identity (contract 1.1).
      "--application-start-id",
      runtime_epoch.value(),
      "--product-identity",
      product_.product_identity().value(),
      "--configuration-identity",
      product_.configuration_identity().value(),
  };
}

bool ExecutionHostUnitAdmission::ready_matches(
    const manyforge::core::RuntimeEpoch &runtime_epoch,
    const manyforge::link::HostReady &ready) const {
  if (runtime_epoch.empty()) {
    throw ExecutionHostUnitAdmissionError("runtime_epoch",
                                          core::ProblemKind::empty);
  }
  return detail::HelloMatches(*ready.hello(), manyforge::link::Role::execution_host,
                              runtime_epoch.value(),
                              manyforge::link::catalog::kHostManagementFrameSchemaVersion) &&
         ready.runtime_unit_id()->str() == product_.runtime_unit_id().value() &&
         ready.runtime_contract_offer_digest()->str() ==
             runtime_contract_offer_digest_ &&
         ready.product_identity()->str() == product_.product_identity().value() &&
         ready.configuration_identity()->str() ==
             product_.configuration_identity().value();
}

RuntimeUnitSourceReport ExecutionHostUnitAdmission::read_status(
    const manyforge::core::RuntimeEpoch &runtime_epoch,
    const manyforge::link::HostStatus &status) const {
  if (runtime_epoch.empty()) {
    throw ExecutionHostUnitAdmissionError("runtime_epoch",
                                          core::ProblemKind::empty);
  }
  // The one status value this host serves (host_management.fbs HostStatus):
  // every member is checked, none defaulted.
  if (status.source_report_sequence() == 0U ||
      status.runtime_unit_id()->str() != product_.runtime_unit_id().value() ||
      status.runtime_epoch()->str() != runtime_epoch.value() ||
      status.critical_progress_sequence() != 1U ||
      status.local_phase() != manyforge::link::RuntimeSourcePhase::serving ||
      status.source_health() != manyforge::link::RuntimeSourceHealth::healthy ||
      status.runtime_contract_offer_digest()->str() !=
          runtime_contract_offer_digest_ ||
      status.product_identity()->str() != product_.product_identity().value() ||
      status.configuration_identity()->str() !=
          product_.configuration_identity().value() ||
      status.ready_runtime_role_id()->str() != product_.runtime_role_id() ||
      status.command_surface_state() !=
          manyforge::link::CommandSurfaceState::closed_no_active_effect) {
    throw ExecutionHostUnitAdmissionError("status",
                                          core::ProblemKind::invalid_value);
  }
  std::optional<std::uint64_t> lines;
  std::optional<std::uint64_t> bytes;
  if (const auto *drops = status.notice_drops()) {
    lines = drops->dropped_host_notice_lines();
    bytes = drops->dropped_host_notice_bytes();
  }
  return source_report(runtime_epoch, status.source_report_sequence(), lines,
                       bytes);
}

RuntimeUnitSourceReport ExecutionHostUnitAdmission::source_report(
    const manyforge::core::RuntimeEpoch &runtime_epoch,
    const std::uint64_t source_report_sequence,
    const std::optional<std::uint64_t> dropped_host_notice_lines,
    const std::optional<std::uint64_t> dropped_host_notice_bytes) const {
  return RuntimeUnitSourceReport(
      product_.runtime_unit_id().value(), runtime_epoch.value(),
      source_report_sequence, 1U, RuntimeSourcePhase::kServing,
      RuntimeSourceHealth::kHealthy, product_.product_identity().value(),
      product_.configuration_identity().value(),
      {std::string(product_.runtime_role_id())},
      ManagedCommandSurfaceState::kClosedNoActiveEffect, {},
      runtime_contract_offer_digest_, dropped_host_notice_lines,
      dropped_host_notice_bytes);
}

std::optional<ExecutionHostUnitAdmission>
VerifyExecutionHostUnitForHost(
    const manyforge::deployment::RetainedBundle &bundle,
    const manyforge::core::RuntimeUnitId &runtime_unit_id,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source,
    const std::string_view operating_system,
    const std::string_view launch_environment_contract) {
  const std::vector<std::string> launch_environment_contracts{
      std::string(launch_environment_contract)};
  return VerifyExecutionHostUnitForHost(
      bundle, runtime_unit_id, artifact_source, operating_system,
      launch_environment_contracts);
}

std::optional<ExecutionHostUnitAdmission>
VerifyExecutionHostUnitForHost(
    const manyforge::deployment::RetainedBundle &bundle,
    const manyforge::core::RuntimeUnitId &runtime_unit_id,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source,
    const std::string_view operating_system,
    const std::span<const std::string> launch_environment_contracts) {
  auto product = manyforge::deployment::verify_runtime_unit_product(
      bundle, runtime_unit_id, artifact_source);
  if (!product.has_value()) {
    return std::nullopt;
  }
  const RuntimeContractFacts contract =
      RequireRuntimeContract(product->product_contract_id().value());
  const auto runtime_unit = std::find_if(
      bundle.value().cell_graph.runtime_units.begin(),
      bundle.value().cell_graph.runtime_units.end(),
      [&](const auto &candidate) {
        return candidate.runtime_unit_id == runtime_unit_id;
      });
  const auto requirement = std::find_if(
      bundle.value().runtime_contract_requirements.begin(),
      bundle.value().runtime_contract_requirements.end(),
      [&](const auto &candidate) {
        return candidate.runtime_unit_id == runtime_unit_id;
      });
  const auto *qualified =
      runtime_unit == bundle.value().cell_graph.runtime_units.end()
          ? nullptr
          : manyforge::deployment::runtime_contract_declaration_registry()
                .find(runtime_unit->runtime_profile_id,
                      runtime_unit->runtime_profile_revision,
                      product->product_contract_id(),
                      product->product_contract_revision());
  if (qualified == nullptr) {
    throw ExecutionHostUnitAdmissionError("runtime_profile_id",
                                          core::ProblemKind::unknown_reference);
  }
  if (requirement == bundle.value().runtime_contract_requirements.end()) {
    throw ExecutionHostUnitAdmissionError("runtime_contract_requirements",
                                          core::ProblemKind::missing);
  }
  if (qualified->offer().offer_digest.value() !=
      contract.runtime_contract_offer_digest) {
    throw ExecutionHostUnitAdmissionError("runtime_contract_offer_digest",
                                          core::ProblemKind::mismatch);
  }
  if (!manyforge::core::CheckRuntimeContractCompatibility(
           qualified->offer(), requirement->requirement)
           .ok()) {
    throw ExecutionHostUnitAdmissionError("runtime_contract_requirement",
                                          core::ProblemKind::mismatch);
  }
  if (operating_system != product->operating_system()) {
    throw ExecutionHostUnitAdmissionError("operating_system",
                                          core::ProblemKind::mismatch);
  }
  if (std::find(launch_environment_contracts.begin(),
                launch_environment_contracts.end(),
                product->launch_environment_contract()) ==
      launch_environment_contracts.end()) {
    throw ExecutionHostUnitAdmissionError("launch_environment_contract",
                                          core::ProblemKind::unsupported);
  }
  if (product->runtime_role_id() != contract.runtime_role_id) {
    throw ExecutionHostUnitAdmissionError("runtime_role_id",
                                          core::ProblemKind::mismatch);
  }
  if (product->status_endpoint_role_id() != contract.status_endpoint_role_id) {
    throw ExecutionHostUnitAdmissionError("status_endpoint_role_id",
                                          core::ProblemKind::mismatch);
  }
  if (product->status_endpoint_contract_id() !=
      contract.status_endpoint_contract_id) {
    throw ExecutionHostUnitAdmissionError("status_endpoint_contract_id",
                                          core::ProblemKind::mismatch);
  }
  if (product->status_transport() != "adapter_private") {
    throw ExecutionHostUnitAdmissionError("status_transport",
                                          core::ProblemKind::unsupported);
  }
  if (product->process_adapter_contract_id() !=
      contract.process_adapter_contract_id) {
    throw ExecutionHostUnitAdmissionError("process_adapter_contract_id",
                                          core::ProblemKind::mismatch);
  }
  if (product->retrieval_contract_id() != contract.retrieval_contract_id) {
    throw ExecutionHostUnitAdmissionError("retrieval_contract_id",
                                          core::ProblemKind::mismatch);
  }
  auto descriptor = ParseLaunchDescriptor(product->launchable_bytes(), contract);
  return ExecutionHostUnitAdmission(
      std::move(*product), std::move(descriptor.implementation_revision),
      std::move(descriptor.installed_target_id),
      std::string(contract.candidate_worker_installed_target_id),
      std::string(contract.runtime_contract_offer_digest));
}

} // namespace manyforge::component_manager
