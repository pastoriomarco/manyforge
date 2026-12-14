#include "manyforge_component_manager/manager_selected_runtime_composition_coordinator.hpp"

#include <limits>
#include <manyforge_component_manager/retained_execution_host_unit_adapter.hpp>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <string>

namespace manyforge::component_manager {
namespace {

namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

void Require(const bool condition, std::string path,
             const core::ProblemKind kind) {
  if (!condition) {
    throw ManagerSelectedRuntimeCompositionCoordinatorError(std::move(path),
                                                            kind);
  }
}

} // namespace

ManagerSelectedRuntimeCompositionCoordinator::
    ManagerSelectedRuntimeCompositionCoordinator(
        SqliteManagerApplyJournal &apply_journal,
        IManagerSelectedRuntimeCompositionPort &runtime_composition)
    : apply_journal_(apply_journal), runtime_composition_(runtime_composition) {}

HostApplyResult ManagerSelectedRuntimeCompositionCoordinator::ApplyOnHost(
    const core::ApplyId &apply_id, const core::ApplyGeneration apply_generation,
    const deployment::RetainedBundle &predecessor,
    const deployment::RetainedBundle &candidate) {
  std::lock_guard lock(operation_mutex_);
  const auto status = apply_journal_.ReadStatus(apply_id, apply_generation);
  Require(status && status->affected_scope && status->fence_acceptance &&
              status->latest_runtime_staged_ready &&
              !status->terminal_outcome && !status->private_materialization,
          "journal.status", core::ProblemKind::missing);
  const auto &intent = status->intent.intent;
  Require(status->latest_runtime_staged_ready->staged_ready.runtime_units.size() == 1U,
          "journal.latest_runtime_staged_ready", core::ProblemKind::cardinality);
  Require(deployment::verify_retained_bundle_identity(predecessor) &&
              deployment::verify_retained_bundle_identity(candidate) &&
              predecessor.retained_bundle_id() ==
                  intent.expected_active_projection_revision.retained_bundle_id &&
              candidate.retained_bundle_id() == intent.candidate_retained_bundle_id &&
              candidate.value().cell_graph.graph_revision == intent.candidate_graph_revision &&
              candidate.value().cell_graph.cell_id == apply_journal_.cell_id(),
          "retained_bundle", core::ProblemKind::mismatch);
  // The host loads the bound Program's products from these accepted facts.
  std::optional<HostApplyProgramSelection> program;
  if (const auto &binding = intent.prepared_activation.program_binding_id) {
    const auto receipt = content_identity::parse_canonical_json(
        intent.prepared_activation.canonical_receipt_json);
    const auto text = [&](const std::string_view name) {
      const auto *value = receipt.find_object_member(name);
      Require(value != nullptr && value->is_string(),
              "prepared_activation." + std::string(name),
              core::ProblemKind::missing);
      return value->as_string();
    };
    program = HostApplyProgramSelection{
        core::ProgramRevision(text("program_revision")), *binding};
  }
  const auto request = MakeHostApplyRequest(
      {apply_id, apply_generation}, predecessor, candidate,
      status->affected_scope->affected_scope.component_delta, std::move(program));
  Require(request.valid(), "host_apply_request",
          core::ProblemKind::invalid_value);
  const auto &runtime_unit =
      status->latest_runtime_staged_ready->staged_ready.runtime_units.front();
  auto result = runtime_composition_.ApplyOnHost(runtime_unit.runtime_unit_id, request);
  // An answer the host never gave (an outstanding earlier exchange, the
  // host's exit, the application's stop) is the Manager adapter's own, so
  // it names the Manager as producer, as the adapter does.
  if (!result.ok()) {
    auto error = result.error();
    const auto &code = error.code;
    error.producer = code == kExecutionHostLateCode ||
                             code == kExecutionHostExitedCode ||
                             code == kApplicationStoppingCode
                         ? std::string("component_manager")
                         : std::string(kExecutionHostProducer);
    throw core::TypedError(std::move(error));
  }
  Require(result.value().valid(), "execution_host_result",
          core::ProblemKind::invalid_value);
  if (result.value().outcome == HostApplyOutcome::kFailed) {
    auto error = *result.value().error;
    error.producer = std::string(kExecutionHostProducer);
    throw core::TypedError(std::move(error));
  }

  const auto bytes = candidate.canonical_bytes();
  Require(!bytes.empty() &&
              bytes.size() <= static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()),
          "candidate_bundle", core::ProblemKind::invalid_value);
  // The Scene revision recorded by the Apply is evidence of the request; the
  // Scene owner adopts the latest Scene.
  const auto &request_scene = intent.expected_active_projection_revision.scene_revision;
  const ManagerApplyPrivateMaterializationDTO materialization{
      request_scene.content_hash,
      apply_id,
      apply_generation,
      {intent.candidate_retained_bundle_id, intent.candidate_graph_revision, request_scene},
      core::ContentDigest(deployment::sha256_digest(bytes)),
      static_cast<std::uint64_t>(bytes.size()),
  };
  Require(materialization.valid(), "materialization",
          core::ProblemKind::invalid_value);
  static_cast<void>(apply_journal_.EnsurePrivateMaterialization(materialization));
  return result.value();
}

} // namespace manyforge::component_manager
