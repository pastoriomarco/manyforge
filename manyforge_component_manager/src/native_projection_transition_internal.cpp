#include "native_projection_transition_internal.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

#include <manyforge_core/types/native_projection_capability.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::component_manager::detail {
namespace {

using core::CapabilityEndpointSourceKind;
using core::CapabilityProviderBindingDTO;
using core::CapabilityProviderBindingId;
using core::CapabilityProviderBindingRevision;
using core::ProjectionExecutionHostBindingDTO;
using core::RetainedBundleDTO;
using core::RuntimeEpoch;
using core::RuntimeUnitId;

struct ProviderRequirement final {
  CapabilityProviderBindingId provider_binding_id;
  CapabilityProviderBindingRevision provider_binding_revision;
  RuntimeUnitId runtime_unit_id;
};

[[noreturn]] void Fail(const std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

[[nodiscard]] bool
IsNativeRequirement(const CapabilityProviderBindingDTO &binding) noexcept {
  return core::RequiresNativeSceneProjection(
      binding.capability_id, binding.capability_definition_revision);
}

[[nodiscard]] std::vector<ProviderRequirement>
Requirements(const RetainedBundleDTO &bundle) {
  std::set<RuntimeUnitId> declared_runtime_units;
  for (const auto &runtime_unit : bundle.cell_graph.runtime_units) {
    if (!declared_runtime_units.insert(runtime_unit.runtime_unit_id).second) {
      Fail("cell_graph.runtime_units", core::ProblemKind::duplicate);
    }
  }

  std::vector<ProviderRequirement> result;
  for (const auto &binding : bundle.capability_provider_bindings) {
    if (!IsNativeRequirement(binding)) {
      continue;
    }
    std::set<RuntimeUnitId> runtime_sources;
    for (const auto &endpoint : binding.endpoint_bindings) {
      if (endpoint.source_kind != CapabilityEndpointSourceKind::kRuntimeUnit) {
        continue;
      }
      const auto *runtime_unit =
          std::get_if<RuntimeUnitId>(&endpoint.source_id);
      if (runtime_unit == nullptr || runtime_unit->empty()) {
        Fail("capability_provider_bindings.endpoint_bindings.source_id",
           core::ProblemKind::mismatch);
      }
      runtime_sources.insert(*runtime_unit);
    }
    if (runtime_sources.size() != 1U) {
      Fail("capability_provider_bindings.endpoint_bindings",
           core::ProblemKind::cardinality);
    }
    const auto runtime_unit_id = *runtime_sources.begin();
    if (!declared_runtime_units.contains(runtime_unit_id)) {
      Fail("capability_provider_bindings.endpoint_bindings.source_id",
           core::ProblemKind::unknown_reference);
    }
    result.push_back({binding.capability_provider_binding_id,
                      binding.capability_provider_binding_revision,
                      runtime_unit_id});
  }
  std::sort(
      result.begin(), result.end(), [](const auto &left, const auto &right) {
        return std::tie(left.provider_binding_id,
                        left.provider_binding_revision, left.runtime_unit_id) <
               std::tie(right.provider_binding_id,
                        right.provider_binding_revision, right.runtime_unit_id);
      });
  if (std::adjacent_find(result.begin(), result.end(),
                         [](const auto &left, const auto &right) {
                           return left.provider_binding_id ==
                                      right.provider_binding_id &&
                                  left.provider_binding_revision ==
                                      right.provider_binding_revision;
                         }) != result.end()) {
    Fail("capability_provider_bindings", core::ProblemKind::duplicate);
  }
  return result;
}

[[nodiscard]] std::vector<ProjectionExecutionHostBindingDTO>
CandidateBindings(const std::vector<ProviderRequirement> &requirements,
                  const ManagerApplyRuntimeStagedReadyDTO &staged_ready) {
  if (!staged_ready.valid()) {
    Fail("staged_ready", core::ProblemKind::invalid_value);
  }
  std::vector<ProjectionExecutionHostBindingDTO> result;
  result.reserve(requirements.size());
  for (const auto &requirement : requirements) {
    const auto evidence = std::lower_bound(
        staged_ready.runtime_units.begin(), staged_ready.runtime_units.end(),
        requirement.runtime_unit_id,
        [](const auto &row, const auto &runtime_unit_id) {
          return row.runtime_unit_id < runtime_unit_id;
        });
    if (evidence == staged_ready.runtime_units.end() ||
        evidence->runtime_unit_id != requirement.runtime_unit_id ||
        !evidence->valid()) {
      Fail("staged_ready.runtime_units", core::ProblemKind::missing);
    }
    result.push_back({requirement.provider_binding_id,
                      requirement.provider_binding_revision,
                      requirement.runtime_unit_id, evidence->runtime_epoch});
  }
  std::sort(result.begin(), result.end(),
            core::CanonicalProjectionNativeBindingLess);
  return result;
}

} // namespace

bool HasNativeProjectionRequirements(const RetainedBundleDTO &bundle) noexcept {
  return std::any_of(bundle.capability_provider_bindings.begin(),
                     bundle.capability_provider_bindings.end(),
                     IsNativeRequirement);
}

std::vector<ProjectionExecutionHostBindingDTO>
DeriveCandidateNativeProjectionBindings(
    const RetainedBundleDTO &candidate,
    const ManagerApplyRuntimeStagedReadyDTO &candidate_staged_ready) {
  return CandidateBindings(Requirements(candidate), candidate_staged_ready);
}

} // namespace manyforge::component_manager::detail
