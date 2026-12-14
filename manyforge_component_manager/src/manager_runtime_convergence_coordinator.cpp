#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include "runtime_unit_steps_internal.hpp"

#include <algorithm>
#include <exception>
#include <manyforge_core/runtime_contract_manifest_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/execution_runtime_contract.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace manyforge::component_manager {
namespace {

using manyforge::core::ActiveBundlePublicationGeneration;
using manyforge::core::ActiveBundlePublicationReceiptDTO;
using manyforge::core::ContentDigest;
using manyforge::core::RuntimeEpoch;
using manyforge::core::RuntimeRoleId;
using manyforge::core::RuntimeUnitId;
using manyforge::deployment::RetainedBundle;

[[nodiscard]] bool SameDeploymentRevision(
    const manyforge::core::ProjectionRevisionDTO &left,
    const manyforge::core::ProjectionRevisionDTO &right) noexcept {
  return left.retained_bundle_id == right.retained_bundle_id &&
         left.graph_revision == right.graph_revision;
}

using Error = ManagerRuntimeConvergenceCoordinatorError;

[[noreturn]] void Fail(std::string path, const core::ProblemKind kind,
                       std::optional<core::ErrorDTO> cause = std::nullopt) {
  throw Error(std::move(path), kind, std::nullopt, {}, std::move(cause));
}

void VerifyApplyInputs(const ManagerApplyIntentDTO &apply_intent,
                       const RetainedBundle &predecessor,
                       const RetainedBundle &candidate) {
  if (!apply_intent.valid()) {
    Fail("apply_intent", core::ProblemKind::invalid_value);
  }
  if (!manyforge::deployment::verify_retained_bundle_identity(predecessor)) {
    Fail("predecessor_bundle", core::ProblemKind::integrity_failed);
  }
  if (!manyforge::deployment::verify_retained_bundle_identity(candidate)) {
    Fail("candidate_bundle", core::ProblemKind::integrity_failed);
  }
  const auto &predecessor_graph = predecessor.value().cell_graph;
  const auto &candidate_graph = candidate.value().cell_graph;
  if (apply_intent.cell_id != predecessor_graph.cell_id ||
      apply_intent.cell_id != candidate_graph.cell_id ||
      apply_intent.expected_active_projection_revision.retained_bundle_id !=
          predecessor.retained_bundle_id() ||
      apply_intent.expected_active_projection_revision.graph_revision !=
          predecessor_graph.graph_revision ||
      apply_intent.candidate_retained_bundle_id !=
          candidate.retained_bundle_id() ||
      apply_intent.candidate_graph_revision != candidate_graph.graph_revision) {
    Fail("retained_bundle", core::ProblemKind::mismatch);
  }
}

[[nodiscard]] ActiveBundlePublicationReceiptDTO VerifyCurrentPredecessor(
    const manyforge::core::IActiveBundlePublicationReader &reader,
    const ManagerApplyIntentDTO &apply_intent,
    const ActiveBundlePublicationGeneration publication_generation) {
  manyforge::core::Result<ActiveBundlePublicationReceiptDTO> read =
      manyforge::core::Result<ActiveBundlePublicationReceiptDTO>::Err(
          manyforge::core::ErrorCode::kInternalError);
  try {
    read = reader.ReadActiveBundlePublication(publication_generation);
  } catch (const std::exception &error) {
    Fail("active_publication", core::ProblemKind::integrity_failed,
         ManagerCauseOf(error, "planned_maintenance_initialization_failed",
                        "component_manager"));
  } catch (...) {
    Fail("active_publication", core::ProblemKind::integrity_failed);
  }
  if (!read.ok()) {
    Fail("active_publication", core::ProblemKind::missing);
  }
  const auto &receipt = read.value();
  if (!receipt.valid() ||
      receipt.publication_generation != publication_generation ||
      !SameDeploymentRevision(
          receipt.request.candidate_projection_revision,
          apply_intent.expected_active_projection_revision) ||
      receipt.request.candidate_retained_bundle_id !=
          apply_intent.expected_active_projection_revision.retained_bundle_id ||
      receipt.request.candidate_graph_revision !=
          apply_intent.expected_active_projection_revision.graph_revision) {
    Fail("active_publication", core::ProblemKind::mismatch);
  }
  return receipt;
}

[[nodiscard]] RuntimeUnitConvergencePlanRowDTO MakeVerifiedPlanRow(
    const manyforge::core::RuntimeUnitDTO &runtime_unit,
    const manyforge::deployment::VerifiedRetainedRuntimeUnitProduct &product,
    const manyforge::core::RuntimeContractRequirementDTO &requirement,
    const manyforge::core::RuntimeContractOfferDigest &offer_digest,
    const RuntimeUnitCandidateDisposition disposition) {
  RuntimeUnitConvergencePlanRowDTO row{
      runtime_unit.runtime_unit_id,
      runtime_unit.runtime_profile_id,
      runtime_unit.runtime_profile_revision,
      manyforge::core::RuntimeLifecycleControl::kManagerManaged,
      disposition,
      product.product_id(),
      product.product_contract_id(),
      product.product_contract_revision(),
      product.product_identity(),
      product.configuration_identity(),
      runtime_unit.dependency_runtime_unit_ids,
      {RuntimeRoleId(std::string(product.runtime_role_id()))},
      manyforge::core::EndpointRoleId(
          std::string(product.status_endpoint_role_id())),
      std::string(product.status_endpoint_contract_id()),
      std::string(product.status_endpoint_contract_revision()),
      std::string(product.status_transport()),
      std::string(product.process_adapter_contract_id()),
      std::string(product.process_adapter_contract_revision()),
      std::string(product.retrieval_contract_id()),
      std::string(product.retrieval_contract_revision()),
      product.launchable_artifact_ref().content_digest,
      product.launchable_artifact_ref().byte_size,
      std::string(product.operating_system()),
      std::string(product.launch_environment_contract()),
      requirement,
      offer_digest,
  };
  if (!row.valid()) {
    Fail("runtime_unit_plan", core::ProblemKind::invalid_value);
  }
  return row;
}

[[nodiscard]] std::map<std::string, RuntimeUnitConvergencePlanRowDTO>
VerifyRuntimeProducts(
    const RetainedBundle &bundle,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source,
    const std::string_view operating_system,
    const std::vector<std::string> &launch_environment_contracts) {
  std::map<std::string, RuntimeUnitConvergencePlanRowDTO> plans;
  for (const auto &runtime_unit : bundle.value().cell_graph.runtime_units) {
    const auto product = manyforge::deployment::verify_runtime_unit_product(
        bundle, runtime_unit.runtime_unit_id, artifact_source);
    if (!product.has_value()) {
      Fail("runtime_units.product", core::ProblemKind::unknown_reference);
    }
    if (product->operating_system() != operating_system) {
      Fail("runtime_units.operating_system", core::ProblemKind::mismatch);
    }
    if (!std::binary_search(launch_environment_contracts.begin(),
                            launch_environment_contracts.end(),
                            product->launch_environment_contract())) {
      Fail("runtime_units.launch_environment_contract",
           core::ProblemKind::unsupported);
    }
    const auto requirement_row = std::find_if(
        bundle.value().runtime_contract_requirements.begin(),
        bundle.value().runtime_contract_requirements.end(),
        [&](const auto &candidate) {
          return candidate.runtime_unit_id == runtime_unit.runtime_unit_id;
        });
    if (requirement_row == bundle.value().runtime_contract_requirements.end()) {
      Fail("runtime_units.runtime_contract_requirement",
           core::ProblemKind::missing);
    }
    const auto *contract =
        manyforge::deployment::runtime_contract_declaration_registry().find(
            runtime_unit.runtime_profile_id,
            runtime_unit.runtime_profile_revision,
            product->product_contract_id(),
            product->product_contract_revision());
    if (contract == nullptr) {
      Fail("runtime_units.product_contract_id",
           core::ProblemKind::unknown_reference);
    }
    const auto compatible = manyforge::core::CheckRuntimeContractCompatibility(
        contract->offer(), requirement_row->requirement);
    if (!compatible.ok()) {
      Fail("runtime_units.runtime_contract_requirement",
           core::ProblemKind::mismatch);
    }
    auto row = MakeVerifiedPlanRow(
        runtime_unit, *product, requirement_row->requirement,
        contract->offer().offer_digest,
        RuntimeUnitCandidateDisposition::kRetainedExact);
    if (!plans.emplace(runtime_unit.runtime_unit_id.value(), std::move(row))
             .second) {
      Fail("runtime_units.runtime_unit_id", core::ProblemKind::duplicate);
    }
  }
  return plans;
}

[[nodiscard]] bool
CompatibleRuntimeSuccessor(const RuntimeUnitConvergencePlanRowDTO &predecessor,
                           const RuntimeUnitConvergencePlanRowDTO &candidate) {
  // Each bundle was already verified against its own exact product, bindings,
  // endpoints, configuration, semantic requirement, and selected offer.
  // Runtime reports must still match the exact candidate facts before staged
  // readiness. Predecessor/successor continuity therefore owns only the stable
  // runtime-unit and lifecycle placement; implementation family, product and
  // executable identities are diagnostic/replacement facts, not compatibility.
  return predecessor.runtime_unit_id == candidate.runtime_unit_id &&
         predecessor.lifecycle_control == candidate.lifecycle_control;
}

[[nodiscard]] std::vector<RuntimeUnitConvergencePlanRowDTO> BuildCandidatePlan(
    const std::map<std::string, RuntimeUnitConvergencePlanRowDTO>
        &predecessor_plans,
    const RetainedBundle &candidate,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source,
    const std::string_view operating_system,
    const std::vector<std::string> &launch_environment_contracts) {
  auto candidate_plans =
      VerifyRuntimeProducts(candidate, artifact_source, operating_system,
                            launch_environment_contracts);
  std::vector<RuntimeUnitConvergencePlanRowDTO> result;
  result.reserve(candidate_plans.size());
  for (auto &[runtime_id, candidate_row] : candidate_plans) {
    const auto predecessor_row = predecessor_plans.find(runtime_id);
    if (predecessor_row == predecessor_plans.end()) {
      candidate_row.candidate_disposition =
          RuntimeUnitCandidateDisposition::kAdded;
    } else if (!CompatibleRuntimeSuccessor(predecessor_row->second,
                                           candidate_row)) {
      Fail("runtime_units.lifecycle_control",
           core::ProblemKind::not_allowed);
    }
    result.push_back(std::move(candidate_row));
  }
  return result;
}

[[nodiscard]] std::optional<RuntimeUnitSourceReport>
EnsuredReadinessSafely(IRuntimeUnitProgressPort &port,
                       const RuntimeUnitConvergenceQueryDTO &query) {
  try {
    return port.EnsuredReadiness(query);
  } catch (const std::exception &error) {
    Fail("runtime_units.process", core::ProblemKind::integrity_failed,
         ManagerCauseOf(error, "planned_maintenance_initialization_failed",
                        "component_manager"));
  } catch (...) {
    Fail("runtime_units.process", core::ProblemKind::integrity_failed);
  }
}

[[nodiscard]] RuntimeUnitStagedReadyEvidenceDTO
MakeStagedEvidence(const RuntimeUnitConvergencePlanRowDTO &plan,
                   const RuntimeUnitObservation &observation) {
  if (!observation.converged() ||
      !observation.process_observation_sequence().has_value() ||
      !observation.source_report_sequence().has_value() ||
      !observation.critical_progress_sequence().has_value() ||
      !observation.source_phase().has_value() ||
      !observation.source_health().has_value() ||
      !observation.command_surface_state().has_value() ||
      !observation.presence_age_ns().has_value() ||
      !observation.report_age_ns().has_value() ||
      !observation.progress_age_ns().has_value() ||
      observation.observed_runtime_contract_offer_digest() !=
          plan.runtime_contract_offer_digest.value()) {
    Fail("runtime_units.source_report", core::ProblemKind::incomplete);
  }
  std::vector<RuntimeRoleId> roles;
  roles.reserve(observation.ready_runtime_role_ids().size());
  for (const auto &role : observation.ready_runtime_role_ids()) {
    roles.emplace_back(role);
  }
  std::vector<RuntimeUnitDependencyEpochDTO> dependency_epochs;
  dependency_epochs.reserve(observation.dependency_runtime_epochs().size());
  for (const auto &[runtime_id, runtime_epoch] :
       observation.dependency_runtime_epochs()) {
    dependency_epochs.push_back(
        {RuntimeUnitId(runtime_id), RuntimeEpoch(runtime_epoch)});
  }
  RuntimeUnitStagedReadyEvidenceDTO evidence{
      plan.runtime_unit_id,
      plan.lifecycle_control,
      plan.candidate_disposition,
      RuntimeEpoch(observation.runtime_epoch()),
      observation.process_observer_instance_id(),
      *observation.process_observation_sequence(),
      *observation.source_report_sequence(),
      *observation.critical_progress_sequence(),
      ContentDigest(observation.observed_product_identity()),
      ContentDigest(observation.observed_configuration_identity()),
      *observation.source_phase(),
      *observation.source_health(),
      std::move(roles),
      *observation.command_surface_state(),
      std::move(dependency_epochs),
      *observation.presence_age_ns(),
      *observation.report_age_ns(),
      *observation.progress_age_ns(),
      manyforge::core::RuntimeContractOfferDigest(
          observation.observed_runtime_contract_offer_digest()),
  };
  if (!evidence.valid()) {
    Fail("runtime_units.staged_ready", core::ProblemKind::invalid_value);
  }
  return evidence;
}

} // namespace

std::vector<RuntimeUnitConvergencePlanRowDTO>
BuildVerifiedRuntimeConvergencePlan(
    const manyforge::deployment::RetainedBundle &bundle,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source,
    const std::string_view operating_system,
    std::vector<std::string> launch_environment_contracts) {
  std::sort(launch_environment_contracts.begin(),
            launch_environment_contracts.end());
  if (operating_system.empty()) {
    throw core::ProblemError("operating_system", core::ProblemKind::empty);
  }
  if (launch_environment_contracts.empty()) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::empty);
  }
  if (std::any_of(launch_environment_contracts.begin(),
                  launch_environment_contracts.end(),
                  [](const auto &value) { return value.empty(); })) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::invalid_value);
  }
  if (std::adjacent_find(launch_environment_contracts.begin(),
                         launch_environment_contracts.end()) !=
      launch_environment_contracts.end()) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::duplicate);
  }
  auto plans = VerifyRuntimeProducts(bundle, artifact_source, operating_system,
                                     launch_environment_contracts);
  std::vector<RuntimeUnitConvergencePlanRowDTO> result;
  result.reserve(plans.size());
  for (auto &[unused, row] : plans) {
    static_cast<void>(unused);
    result.push_back(std::move(row));
  }
  return result;
}

manyforge::core::Result<void> VerifyExecutionHostContinuity(
    const RetainedBundle &predecessor, const RetainedBundle &candidate,
    const manyforge::deployment::IVerifiedRetainedProductArtifactSource
        &artifact_source) {
  using manyforge::core::ErrorDTO;
  using manyforge::core::RuntimeUnitDTO;

  const auto reject = [](const std::string &expected_runtime_unit_id,
                         const std::string &candidate_runtime_unit_id,
                         const manyforge::core::ErrorReason reason,
                         std::optional<ErrorDTO> cause = std::nullopt) {
    link::ErrorDetailsLinkVersionT details;
    details.expected_runtime_unit_id = expected_runtime_unit_id;
    details.candidate_runtime_unit_id = candidate_runtime_unit_id;
    auto error = manyforge::core::MakeError("execution_host_incompatible",
                                            reason, std::move(details));
    // The peer-caused verification failure keeps its typed error (C18).
    if (cause) manyforge::core::SetCause(error, std::move(*cause));
    return manyforge::core::Result<void>::Err(std::move(error));
  };
  const auto is_execution_host = [](const RuntimeUnitDTO &unit) {
    return unit.runtime_profile_id.value() ==
           manyforge::deployment::ros2_control_execution_runtime_contract::
               kRuntimeProfileId;
  };
  const auto &predecessor_units = predecessor.value().cell_graph.runtime_units;
  const auto &candidate_units = candidate.value().cell_graph.runtime_units;
  std::vector<const RuntimeUnitDTO *> predecessor_hosts;
  std::vector<const RuntimeUnitDTO *> candidate_hosts;
  for (const auto &unit : predecessor_units) {
    if (is_execution_host(unit)) {
      predecessor_hosts.push_back(&unit);
    }
  }
  // Generic-runtime Apply paths retain their existing semantics. The stable
  // host contract begins only after the current predecessor has one qualified
  // command-fenced execution host. Both retained host profiles own that fence.
  if (predecessor_hosts.empty()) {
    return manyforge::core::Result<void>::Ok();
  }
  for (const auto &unit : candidate_units) {
    // Keep native-to-native diagnostics and refuse cross-profile replacement:
    // a first Apply must retain the host that owns its predecessor's fence.
    if (unit.runtime_profile_id ==
        predecessor_hosts.front()->runtime_profile_id) {
      candidate_hosts.push_back(&unit);
    }
  }

  const auto expected_id = predecessor_hosts.front()->runtime_unit_id.value();
  const RuntimeUnitDTO *candidate_for_error = nullptr;
  const auto same_id = std::find_if(
      candidate_units.begin(), candidate_units.end(), [&](const auto &unit) {
        return unit.runtime_unit_id == predecessor_hosts.front()->runtime_unit_id;
      });
  if (same_id != candidate_units.end()) {
    candidate_for_error = &*same_id;
  } else if (!candidate_hosts.empty()) {
    candidate_for_error = candidate_hosts.front();
  }
  const auto candidate_id = [&]() {
    return candidate_for_error == nullptr
               ? std::string("<missing>")
               : candidate_for_error->runtime_unit_id.value();
  };
  if (predecessor.value().cell_graph.cell_id !=
      candidate.value().cell_graph.cell_id) {
    return reject(expected_id, candidate_id(), manyforge::core::ErrorReason::cell_id_changed);
  }
  if (predecessor_hosts.size() != 1U) {
    return reject(expected_id, candidate_id(),
                  manyforge::core::ErrorReason::predecessor_native_host_ambiguous);
  }
  if (candidate_hosts.size() != 1U) {
    return reject(expected_id, candidate_id(),
                  candidate_hosts.empty() ? manyforge::core::ErrorReason::candidate_native_host_missing
                                           : manyforge::core::ErrorReason::candidate_native_host_ambiguous);
  }
  const auto &expected = *predecessor_hosts.front();
  const auto &actual = *candidate_hosts.front();
  const auto actual_id = actual.runtime_unit_id.value();
  if (expected.runtime_unit_id != actual.runtime_unit_id) {
    return reject(expected_id, actual_id, manyforge::core::ErrorReason::runtime_unit_id_changed);
  }
  if (expected.runtime_profile_id != actual.runtime_profile_id ||
      expected.runtime_profile_revision != actual.runtime_profile_revision) {
    return reject(expected_id, actual_id, manyforge::core::ErrorReason::runtime_profile_changed);
  }
  if (expected.dependency_runtime_unit_ids !=
      actual.dependency_runtime_unit_ids) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::runtime_dependencies_changed);
  }

  std::optional<manyforge::deployment::VerifiedRetainedRuntimeUnitProduct>
      expected_product;
  std::optional<manyforge::deployment::VerifiedRetainedRuntimeUnitProduct>
      candidate_product;
  try {
    expected_product = manyforge::deployment::verify_runtime_unit_product(
        predecessor, expected.runtime_unit_id, artifact_source);
    candidate_product = manyforge::deployment::verify_runtime_unit_product(
        candidate, actual.runtime_unit_id, artifact_source);
  } catch (const std::exception &error) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::
                      execution_host_product_verification_failed,
                  manyforge::core::CauseOf(error, "execution_host_incompatible",
                                           "component_manager"));
  } catch (...) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::
                      execution_host_product_verification_failed);
  }
  if (!expected_product.has_value() || !candidate_product.has_value()) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::execution_host_product_missing);
  }

  const auto *expected_contract =
      manyforge::deployment::runtime_contract_declaration_registry().find(
          expected.runtime_profile_id, expected.runtime_profile_revision,
          expected_product->product_contract_id(),
          expected_product->product_contract_revision());
  const auto *candidate_contract =
      manyforge::deployment::runtime_contract_declaration_registry().find(
          actual.runtime_profile_id, actual.runtime_profile_revision,
          candidate_product->product_contract_id(),
          candidate_product->product_contract_revision());
  if (expected_contract == nullptr || candidate_contract == nullptr) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::execution_host_contract_offer_missing);
  }

  if (expected_product->product_id() != candidate_product->product_id() ||
      expected_product->product_contract_id() !=
          candidate_product->product_contract_id() ||
      expected_product->product_contract_revision() !=
          candidate_product->product_contract_revision()) {
    return reject(expected_id, actual_id, manyforge::core::ErrorReason::native_product_contract_changed);
  }
  // These are the exact identities SameChildProduct uses for adapter reuse.
  // In the v2 native manifest they encode infrastructure-only product and
  // configuration facts; controller configuration remains in the sealed
  // graph and is deliberately not compared here.
  if (expected_product->product_identity() !=
      candidate_product->product_identity()) {
    return reject(expected_id, actual_id, manyforge::core::ErrorReason::native_product_identity_changed);
  }
  if (expected_product->configuration_identity() !=
      candidate_product->configuration_identity()) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::native_infrastructure_configuration_changed);
  }
  if (expected_product->process_adapter_contract_id() !=
          candidate_product->process_adapter_contract_id() ||
      expected_product->process_adapter_contract_revision() !=
          candidate_product->process_adapter_contract_revision()) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::native_process_adapter_contract_changed);
  }
  if (expected_contract->offer().offer_digest !=
      candidate_contract->offer().offer_digest) {
    return reject(expected_id, actual_id,
                  manyforge::core::ErrorReason::execution_host_contract_offer_changed);
  }
  return manyforge::core::Result<void>::Ok();
}

ManagerRuntimeProcessEffectUncertainError::
    ManagerRuntimeProcessEffectUncertainError(
        std::string path, const core::ProblemKind kind,
        RuntimeUnitConvergenceQueryDTO recovery_query,
        std::optional<core::ErrorDTO> cause)
    : ManagerRuntimeConvergenceCoordinatorError(std::move(path), kind, std::nullopt, {},
                                                std::move(cause)),
      recovery_query_(std::move(recovery_query)) {}

const RuntimeUnitConvergenceQueryDTO &
ManagerRuntimeProcessEffectUncertainError::recovery_query() const noexcept {
  return recovery_query_;
}

ManagerApplyRuntimeConvergenceCoordinator::
    ManagerApplyRuntimeConvergenceCoordinator(
        SqliteManagerApplyJournal &apply_journal,
        const manyforge::core::IActiveBundlePublicationReader
            &publication_reader,
        const manyforge::deployment::IVerifiedRetainedProductArtifactSource
            &artifact_source,
        IRuntimeUnitProcessPort &process_port,
        IRuntimeUnitProgressPort &progress_port, std::string operating_system,
        std::string shell_contract, RuntimeObservationReducer::Clock clock_ns,
        RuntimePreStartGuard pre_start_guard)
    : ManagerApplyRuntimeConvergenceCoordinator(
          apply_journal, publication_reader, artifact_source,
          process_port, progress_port, std::move(operating_system),
          std::vector<std::string>{std::move(shell_contract)},
          std::move(clock_ns), std::move(pre_start_guard)) {}

ManagerApplyRuntimeConvergenceCoordinator::
    ManagerApplyRuntimeConvergenceCoordinator(
        SqliteManagerApplyJournal &apply_journal,
        const manyforge::core::IActiveBundlePublicationReader
            &publication_reader,
        const manyforge::deployment::IVerifiedRetainedProductArtifactSource
            &artifact_source,
        IRuntimeUnitProcessPort &process_port,
        IRuntimeUnitProgressPort &progress_port, std::string operating_system,
        std::vector<std::string> launch_environment_contracts,
        RuntimeObservationReducer::Clock clock_ns,
        RuntimePreStartGuard pre_start_guard)
    : apply_journal_(apply_journal),
      publication_reader_(publication_reader),
      artifact_source_(artifact_source), process_port_(process_port),
      progress_port_(progress_port),
      operating_system_(std::move(operating_system)),
      launch_environment_contracts_(std::move(launch_environment_contracts)),
      clock_ns_(std::move(clock_ns)),
      pre_start_guard_(std::move(pre_start_guard)) {
  std::sort(launch_environment_contracts_.begin(),
            launch_environment_contracts_.end());
  if (operating_system_.empty()) {
    throw core::ProblemError("operating_system", core::ProblemKind::empty);
  }
  if (launch_environment_contracts_.empty()) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::empty);
  }
  if (std::any_of(launch_environment_contracts_.begin(),
                  launch_environment_contracts_.end(),
                  [](const auto &value) { return value.empty(); })) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::invalid_value);
  }
  if (std::adjacent_find(launch_environment_contracts_.begin(),
                         launch_environment_contracts_.end()) !=
      launch_environment_contracts_.end()) {
    throw core::ProblemError("launch_environment_contracts",
                             core::ProblemKind::duplicate);
  }
  if (!clock_ns_) {
    throw core::ProblemError("clock_ns", core::ProblemKind::missing);
  }
  if (!pre_start_guard_) {
    pre_start_guard_ = [] {};
  }
}

ManagerApplyRuntimeConvergenceResult
ManagerApplyRuntimeConvergenceCoordinator::ConvergeOrRecover(
    const ManagerApplyIntentDTO &apply_intent,
    const RetainedBundle &predecessor, const RetainedBundle &candidate,
    const ActiveBundlePublicationGeneration
        predecessor_publication_generation) {
  std::lock_guard operation_lock(operation_mutex_);

  VerifyApplyInputs(apply_intent, predecessor, candidate);
  const auto host_continuity = VerifyExecutionHostContinuity(
      predecessor, candidate, artifact_source_);
  if (!host_continuity.ok()) {
    Fail("runtime_host_continuity", core::ProblemKind::mismatch,
         host_continuity.error());
  }
  const auto initial_publication = VerifyCurrentPredecessor(
      publication_reader_, apply_intent, predecessor_publication_generation);
  const auto predecessor_plans =
      VerifyRuntimeProducts(predecessor, artifact_source_, operating_system_,
                            launch_environment_contracts_);
  auto runtime_plans =
      BuildCandidatePlan(predecessor_plans, candidate, artifact_source_,
                         operating_system_, launch_environment_contracts_);
  const auto dependency_order = runtime_unit_steps::DependencyOrder<Error>(runtime_plans);

  // The named Apply owner acquired and durably recorded the fence before
  // candidate convergence. Planned maintenance closes command admission but
  // keeps the shared host and retained component owners alive, allowing this
  // stage to refresh candidate projections without restarting them.
  const auto status = apply_journal_.ReadStatus(
      apply_intent.apply_id, apply_intent.apply_generation);
  if (!status.has_value() || status->intent.intent != apply_intent ||
      !status->fence_acceptance.has_value()) {
    Fail("journal.status", core::ProblemKind::missing);
  }
  const auto after_fence_publication = VerifyCurrentPredecessor(
      publication_reader_, apply_intent, predecessor_publication_generation);
  if (after_fence_publication != initial_publication) {
    Fail("active_publication", core::ProblemKind::stale);
  }

  ManagerApplyRuntimeConvergenceIntentDTO convergence_intent{
      apply_intent.apply_id,
      apply_intent.apply_generation,
      candidate.retained_bundle_id(),
      candidate.value().cell_graph.graph_revision,
      status->fence_acceptance->acceptance_digest,
      initial_publication.publication_generation,
      initial_publication.durable_public_pointer_content_digest,
      std::move(runtime_plans),
  };
  const auto durable_intent = apply_journal_.EnsureRuntimeConvergenceIntent(
      status->intent.intent_digest, convergence_intent);
  const auto prior_staged_ready = apply_journal_.ReadLatestRuntimeStagedReady(
      apply_intent.apply_id, apply_intent.apply_generation);
  const auto prior_proves_candidate_preparation =
      [&](const RuntimeUnitConvergencePlanRowDTO &plan,
          const ProcessPresenceObservation &process) {
        if (!prior_staged_ready.has_value() ||
            prior_staged_ready->staged_ready
                    .runtime_convergence_intent_digest !=
                durable_intent.record.runtime_convergence_intent_digest ||
            process.state() != ProcessPresenceState::kPresent) {
          return false;
        }
        const auto &rows = prior_staged_ready->staged_ready.runtime_units;
        const auto found =
            std::lower_bound(rows.begin(), rows.end(), plan.runtime_unit_id,
                             [](const auto &row, const auto &runtime_unit_id) {
                               return row.runtime_unit_id < runtime_unit_id;
                             });
        return found != rows.end() &&
               found->runtime_unit_id == plan.runtime_unit_id &&
               found->observed_product_identity == plan.product_identity &&
               found->observed_configuration_identity ==
                   plan.configuration_identity &&
               found->observed_runtime_contract_offer_digest ==
                   plan.runtime_contract_offer_digest;
      };

  std::vector<std::string> declared_runtime_ids;
  std::vector<RuntimeUnitExpectation> expectations;
  declared_runtime_ids.reserve(convergence_intent.runtime_units.size());
  expectations.reserve(convergence_intent.runtime_units.size());
  for (const auto &plan : convergence_intent.runtime_units) {
    declared_runtime_ids.push_back(plan.runtime_unit_id.value());
    expectations.push_back(runtime_unit_steps::MakeExpectation<Error>(plan));
  }
  RuntimeObservationReducer reducer(clock_ns_, std::move(declared_runtime_ids));
  for (const auto index : dependency_order) {
    const auto &plan = convergence_intent.runtime_units[index];
    RuntimeUnitConvergenceQueryDTO query{
        apply_intent.apply_id,
        apply_intent.apply_generation,
        candidate.retained_bundle_id(),
        candidate.value().cell_graph.graph_revision,
        durable_intent.record.runtime_convergence_intent_digest,
        plan,
    };
    if (!query.valid()) {
      Fail("runtime_unit_query", core::ProblemKind::invalid_value);
    }
    ProcessPresenceObservation process =
        runtime_unit_steps::ObserveProcess<Error>(
            process_port_, query, "planned_maintenance_initialization_failed");
    runtime_unit_steps::IngestPresence<Error>(reducer, query, process);
    if (prior_staged_ready.has_value()) {
      const auto &retained_rows =
          prior_staged_ready->staged_ready.runtime_units;
      const auto retained = std::lower_bound(
          retained_rows.begin(), retained_rows.end(), plan.runtime_unit_id,
          [](const auto &row, const auto &runtime_unit_id) {
            return row.runtime_unit_id < runtime_unit_id;
          });
      if (retained == retained_rows.end() ||
          retained->runtime_unit_id != plan.runtime_unit_id) {
        Fail("runtime_staged_ready.runtime_unit_id",
             core::ProblemKind::missing);
      }
      if (process.state() != ProcessPresenceState::kPresent) {
        Fail("runtime_staged_ready.runtime_epoch", core::ProblemKind::stale);
      }
      if (!prior_proves_candidate_preparation(plan, process)) {
        Fail("runtime_staged_ready.product_identity",
             core::ProblemKind::mismatch);
      }
    }
    if (plan.lifecycle_control ==
            manyforge::core::RuntimeLifecycleControl::kManagerManaged &&
        !prior_staged_ready.has_value()) {
      // Re-read the durable row's sealed requirement immediately before the
      // only managed lifecycle effect.  A journal replay cannot bypass this
      // admission by reusing an old process query.
      runtime_unit_steps::RequireRuntimeContractAdmission<Error>(
          query.plan, "planned_maintenance_initialization_failed");
      // This Manager-owned generation check is deliberately outside the
      // effect-uncertain catch: a typed restart requirement is certain.
      pre_start_guard_();
      try {
        // A surviving exact process still has candidate-scoped staged-ready
        // work to reconcile (for example, preparing newly retained native
        // projection bindings). EnsureRunning is idempotent for the exact
        // query and is the effectful convergence boundary; presence alone
        // proves only process identity, not candidate readiness.
        const auto ensured = process_port_.EnsureRunning(query);
        runtime_unit_steps::IngestEnsuredPresence<Error>(reducer, query, process,
                                                  ensured);
        process = ensured;
      } catch (const manyforge::core::TypedError &) {
        // A typed answer keeps its code and details (`effect` included) up
        // to the Apply record; the Apply still records the effect unknown.
        throw;
      } catch (const std::exception &error) {
        // The failure's own account is the cause, as its text was before.
        throw ManagerRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            query,
            ManagerCauseOf(error, "planned_maintenance_initialization_failed",
                           "component_manager"));
      } catch (...) {
        throw ManagerRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            query);
      }
    }
    // OD-470 (bh) 115: the evidence is what the process proved at this
    // Apply's EnsureRunning above (its launch ready handshake or its Prepare
    // replies); a pass after the staged-ready record re-reads it for the
    // still-present process. No status is sent or read.
    if (process.state() == ProcessPresenceState::kPresent) {
      const auto report = EnsuredReadinessSafely(progress_port_, query);
      if (report.has_value()) {
        if (report->offered_runtime_contract_offer_digest() !=
            query.plan.runtime_contract_offer_digest.value()) {
          Fail("runtime_units.source_report", core::ProblemKind::mismatch);
        }
        if (!reducer.IngestSourceReport(*report)) {
          Fail("runtime_units.source_report", core::ProblemKind::invalid_value);
        }
      }
    }
  }

  auto snapshot = reducer.Evaluate(expectations);
  const bool all_converged = std::all_of(
      snapshot.observations().begin(), snapshot.observations().end(),
      [](const auto &observation) { return observation.converged(); });
  if (!all_converged) {
    if (prior_staged_ready.has_value()) {
      Fail("runtime_staged_ready", core::ProblemKind::stale);
    }
    return {
        durable_intent,
        std::move(snapshot),
        std::nullopt,
        ManagerRuntimeConvergenceResultState::kPending,
    };
  }

  const auto final_publication = VerifyCurrentPredecessor(
      publication_reader_, apply_intent, predecessor_publication_generation);
  if (final_publication != initial_publication) {
    Fail("active_publication", core::ProblemKind::stale);
  }

  // The first durable staged-ready set is the runtime authority bound to this
  // named Apply. Re-observation proves that its exact component epochs remain
  // present and ready; it must never mint a fresher generation or rebind the
  // original intent to newly observed children.
  if (prior_staged_ready.has_value()) {
    return {
        durable_intent,
        std::move(snapshot),
        ManagerApplyRuntimeStagedReadyWriteResult{*prior_staged_ready, false},
        ManagerRuntimeConvergenceResultState::kStagedReady,
    };
  }

  std::vector<RuntimeUnitStagedReadyEvidenceDTO> staged_rows;
  staged_rows.reserve(snapshot.observations().size());
  for (const auto &observation : snapshot.observations()) {
    const auto found = std::lower_bound(
        convergence_intent.runtime_units.begin(),
        convergence_intent.runtime_units.end(), observation.runtime_unit_id(),
        [](const auto &plan, const auto &runtime_id) {
          return plan.runtime_unit_id.value() < runtime_id;
        });
    if (found == convergence_intent.runtime_units.end() ||
        found->runtime_unit_id.value() != observation.runtime_unit_id()) {
      Fail("runtime_units.runtime_unit_id",
           core::ProblemKind::unknown_reference);
    }
    staged_rows.push_back(MakeStagedEvidence(*found, observation));
  }
  std::sort(staged_rows.begin(), staged_rows.end(),
            [](const auto &left, const auto &right) {
              return left.runtime_unit_id < right.runtime_unit_id;
            });

  ManagerApplyRuntimeStagedReadyDTO staged_ready{
      apply_intent.apply_id,
      apply_intent.apply_generation,
      1U,
      durable_intent.record.runtime_convergence_intent_digest,
      initial_publication.publication_generation,
      initial_publication.durable_public_pointer_content_digest,
      snapshot.evaluated_at_ns(),
      std::move(staged_rows),
  };
  const auto durable_staged_ready =
      apply_journal_.EnsureRuntimeStagedReady(staged_ready);

  return {
      durable_intent,
      std::move(snapshot),
      std::move(durable_staged_ready),
      ManagerRuntimeConvergenceResultState::kStagedReady,
  };
}

} // namespace manyforge::component_manager
