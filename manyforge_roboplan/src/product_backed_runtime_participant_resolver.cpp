#include "product_backed_runtime_participant_resolver.hpp"
#include "sealed_program_execution_capture.hpp"
#include <manyforge_core/program_frame_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_deployment/program_io_stop_response_validation.hpp>

#include "manyforge_roboplan/retained_collision_world_projector.hpp"
#include "manyforge_roboplan/retained_execution_host.hpp"

#include <algorithm>
#include <array>
#include <manyforge_deployment/cell_collision_rule_members.hpp>
#include <manyforge_deployment/cell_kinematic_index.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/runtime_program_binding.hpp>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace manyforge::roboplan_backend {
namespace {

namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

template <typename Value>
[[nodiscard]] core::Result<Value> Reject(
    const core::ErrorReason reason,
    const core::ErrorCode code = core::ErrorCode::kExecutionRejected) {
  return core::Result<Value>::Err(
      core::MakeError(std::string(core::to_string(code)), reason));
}

[[nodiscard]] core::CapabilityId
RequiredPlannerCapability(const core::MotionParticipantIntentDTO &motion) {
  return std::visit(
      [](const auto &value) {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, core::JointGoalDTO>) {
          return core::CapabilityId("planning.motion.joint_goal");
        } else if constexpr (std::is_same_v<Value, core::PoseGoalDTO>) {
          // A linear pose goal is planned as a Cartesian path (OD-341).
          return core::CapabilityId(value.linear ? "planning.motion.cartesian_path"
                                                 : "planning.motion.pose_goal");
        } else if constexpr (std::is_same_v<Value, core::NamedTargetDTO>) {
          return core::CapabilityId("planning.motion.named_target");
        } else {
          return core::CapabilityId("planning.motion.cartesian_path");
        }
      },
      motion.motion);
}

template <typename Available, typename Selected, typename Matches>
[[nodiscard]] bool IsSubset(const std::vector<Available> &available,
                            const std::vector<Selected> &selected,
                            Matches matches) {
  return std::all_of(selected.begin(), selected.end(), [&](const auto &value) {
    return std::count_if(available.begin(), available.end(),
                         [&](const auto &candidate) {
                           return matches(candidate, value);
                         }) == 1;
  });
}

[[nodiscard]] bool SupportingPathAvailable(
    const std::vector<core::RuntimeCapabilityProviderPathDTO> &available,
    const core::RuntimeCapabilityProviderPathDTO &selected) {
  return std::count(available.begin(), available.end(), selected) == 1;
}

[[nodiscard]] bool
PhysicallyContainedBy(const core::RuntimeParticipantBinding &physical,
                      const core::RuntimeParticipantBinding &selected) {
  const auto &available = physical.value();
  const auto &value = selected.value();
  return available.retained_bundle_id == value.retained_bundle_id &&
         available.graph_revision == value.graph_revision &&
         available.controllable_component_id ==
             value.controllable_component_id &&
         available.component_type_id == value.component_type_id &&
         available.component_type_revision == value.component_type_revision &&
         available.command_target_id == value.command_target_id &&
         available.capability_id == value.capability_id &&
         available.capability_definition_revision ==
             value.capability_definition_revision &&
         available.command_schema == value.command_schema &&
         IsSubset(available.model_bindings, value.model_bindings,
                  [](const auto &left, const auto &right) {
                    return left.model_instance_id == right.model_instance_id &&
                           left.model_revision == right.model_revision;
                  }) &&
         IsSubset(available.model_groups, value.model_groups,
                  [](const auto &left, const auto &right) {
                    return left.model_instance_id == right.model_instance_id &&
                           left.compiled_group_name ==
                               right.compiled_group_name &&
                           left.expanded_compiled_joint_names ==
                               right.expanded_compiled_joint_names;
                  }) &&
         IsSubset(available.frame_bindings, value.frame_bindings,
                  [](const auto &left, const auto &right) {
                    // The role keeps rows exact where two roles share one
                    // frame (a UR5's `flange` and `tcp`).
                    return core::same_program_frame(left, right);
                  }) &&
         IsSubset(available.resources, value.resources,
                  [](const auto &left, const auto &right) {
                    return left.resource_id == right.resource_id &&
                           left.source_joint_name == right.source_joint_name &&
                           left.compiled_resource_name ==
                               right.compiled_resource_name &&
                           left.coordinate_kind == right.coordinate_kind;
                  }) &&
         IsSubset(available.collision_body_bindings,
                  value.collision_body_bindings,
                  [](const auto &left, const auto &right) {
                    return left.model_instance_id == right.model_instance_id &&
                           left.model_revision == right.model_revision &&
                           left.compiled_collision_body_names ==
                               right.compiled_collision_body_names;
                  }) &&
         available.control_path == value.control_path &&
         available.capability_provider_path == value.capability_provider_path &&
         std::all_of(value.supporting_capability_provider_paths.begin(),
                     value.supporting_capability_provider_paths.end(),
                     [&](const auto &path) {
                       return SupportingPathAvailable(
                           available.supporting_capability_provider_paths,
                           path);
                     }) &&
         available.runtime_unit_epochs == value.runtime_unit_epochs;
}

[[nodiscard]] const core::RuntimeParticipantBinding &RequirePhysicalBinding(
    const deployment::RuntimeProgramTargetBinding &target,
    const std::vector<core::RuntimeParticipantBinding> &physical_bindings) {
  const core::RuntimeParticipantBinding *result = nullptr;
  for (const auto &binding : physical_bindings) {
    const auto &value = binding.value();
    if (value.controllable_component_id !=
            target.component().controllable_component_id ||
        value.command_target_id != target.target_binding().target.command_target_id ||
        value.capability_id != target.capability().capability_id) {
      continue;
    }
    if (result != nullptr) {
      throw core::ProblemError("runtime_participant_binding", core::ProblemKind::ambiguous_reference);
    }
    result = &binding;
  }
  if (result == nullptr) {
    throw core::ProblemError("runtime_participant_binding", core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const core::RuntimeParticipantBinding *
FindExactPrecomposedBinding(
    const core::OperationIntentDTO &operation,
    const core::OperationParticipantIntentDTO &participant,
    const std::vector<core::RuntimeParticipantBinding> &physical_bindings) {
  const core::RuntimeParticipantBinding *result = nullptr;
  for (const auto &binding : physical_bindings) {
    const auto &value = binding.value();
    if (value.program_revision != operation.program_revision ||
        value.program_binding_id != operation.program_binding_id ||
        value.controllable_component_id != participant.target.component_id ||
        value.command_target_id != participant.target.command_target_id ||
        value.capability_id != participant.required_capability_id) {
      continue;
    }
    if (result != nullptr) {
      throw core::ProblemError("runtime_participant_binding", core::ProblemKind::ambiguous_reference);
    }
    result = &binding;
  }
  return result;
}

struct ProviderOccurrence final {
  core::RuntimeUnitId runtime_unit_id;
  core::RuntimeEpoch runtime_epoch;

  friend bool operator==(const ProviderOccurrence &,
                         const ProviderOccurrence &) = default;
};

void InsertProviderOccurrence(
    std::map<core::ProviderInstanceId, ProviderOccurrence> &occurrences,
    const core::ProviderInstanceId &provider,
    const core::RuntimeUnitId &runtime_unit_id,
    const core::RuntimeEpoch &runtime_epoch) {
  const auto [found, inserted] = occurrences.emplace(
      provider, ProviderOccurrence{runtime_unit_id, runtime_epoch});
  if (!inserted &&
      found->second != ProviderOccurrence{runtime_unit_id, runtime_epoch}) {
    throw core::ProblemError("runtime_participant_binding", core::ProblemKind::mismatch);
  }
}

[[nodiscard]] deployment::ActiveRuntimeParticipantFactsDTO ActiveFacts(
    const deployment::RuntimeProgramTargetBinding &target,
    const std::span<const deployment::RuntimeProgramTargetBinding> supporting,
    const core::RuntimeParticipantBinding &physical) {
  if (!target.desired_route().has_value() ||
      !physical.value().control_path.has_value()) {
    throw core::ProblemError("runtime_participant_binding", core::ProblemKind::missing);
  }
  const auto &control = *physical.value().control_path;
  if (*target.desired_route() != control.control_route_id ||
      !target.control_domain().has_value() ||
      target.control_domain()->control_domain_id != control.control_domain_id ||
      target.control_domain()->control_domain_revision !=
          control.control_domain_revision) {
    throw core::ProblemError("runtime_participant_binding", core::ProblemKind::mismatch);
  }

  std::map<core::ProviderInstanceId, ProviderOccurrence> available_occurrences;
  InsertProviderOccurrence(available_occurrences, control.provider_instance_id,
                           control.provider_runtime_unit_id,
                           control.provider_runtime_epoch);
  if (physical.value().capability_provider_path.has_value()) {
    const auto &path = *physical.value().capability_provider_path;
    InsertProviderOccurrence(available_occurrences, path.provider_instance_id,
                             path.provider_runtime_unit_id,
                             path.provider_runtime_epoch);
  }
  for (const auto &path :
       physical.value().supporting_capability_provider_paths) {
    InsertProviderOccurrence(available_occurrences, path.provider_instance_id,
                             path.provider_runtime_unit_id,
                             path.provider_runtime_epoch);
  }

  std::set<core::ProviderInstanceId> required_providers;
  if (target.control_binding().has_value()) {
    required_providers.insert(target.control_binding()->provider_instance_id);
  }
  if (target.capability_provider_binding().has_value()) {
    required_providers.insert(
        target.capability_provider_binding()->provider_instance_id);
  }
  for (const auto &support : supporting) {
    if (support.capability_provider_binding().has_value()) {
      required_providers.insert(
          support.capability_provider_binding()->provider_instance_id);
    }
  }
  std::vector<deployment::RuntimeProviderEpochFactDTO> provider_epochs;
  provider_epochs.reserve(required_providers.size());
  for (const auto &provider : required_providers) {
    const auto found = available_occurrences.find(provider);
    if (found == available_occurrences.end()) {
      throw core::ProblemError("runtime_participant_binding", core::ProblemKind::unknown_reference);
    }
    provider_epochs.push_back(
        {provider, found->second.runtime_unit_id, found->second.runtime_epoch});
  }
  return deployment::ActiveRuntimeParticipantFactsDTO{
      control.control_route_id, control.active_control_configuration_id,
      control.active_control_configuration_generation,
      physical.value().runtime_unit_epochs, std::move(provider_epochs)};
}

struct HeldRunSources final {
  std::shared_ptr<const deployment::ProgramBinding> binding;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
};

// OD-234: the held run's Program and Binding as verified at its capture, only
// when they are exactly this Binding, its Program and this product; otherwise
// none, and the caller reads and verifies its sources.
[[nodiscard]] HeldRunSources
HeldRunSourcesFor(const core::ProgramRunResolutionContext &held_run,
                  const core::ProgramBindingId &program_binding_id,
                  const deployment::RetainedBundle &bundle) {
  const auto *sources = detail::SealedProgramRunSourcesOf(held_run);
  if (sources == nullptr || !sources->binding || !sources->program) return {};
  const auto &binding = sources->binding->value();
  const auto &program = sources->program->value();
  if (sources->binding->program_binding_id() != program_binding_id ||
      binding.retained_bundle_id != bundle.retained_bundle_id() ||
      binding.graph_revision != bundle.value().cell_graph.graph_revision ||
      program.program_revision != binding.program_revision)
    return {};
  return {sources->binding, sources->program};
}

} // namespace

core::Result<core::ProgramTargetBindingDTO>
ProductBackedRuntimeParticipantResolver::ResolveOperationTarget(
    const core::ProgramBindingId &program_binding_id,
    const core::ProgramTargetReferenceDTO &target_ref,
    const core::ProgramRunResolutionContext &held_run) const {
  try {
    // OD-234: a query of the held run reads the copy verified at its capture.
    auto held = HeldRunSourcesFor(held_run, program_binding_id, *retained_bundle_);
    const auto binding =
        held.binding ? std::move(held.binding) : LoadProgramBinding(program_binding_id);
    if (!binding)
      throw core::ProblemError("program_binding", core::ProblemKind::missing);
    const auto program =
        held.program ? std::move(held.program)
                     : LoadProgram(binding->value().program_revision);
    if (!program ||
        program->value().node_environment != binding->value().node_environment)
      throw core::ProblemError("program", core::ProblemKind::missing);
    const auto &targets = binding->value().target_bindings;
    const auto target =
        std::find_if(targets.begin(), targets.end(), [&](const auto &row) {
          return row.target == target_ref;
        });
    if (target == targets.end())
      throw core::ProblemError("program.target", core::ProblemKind::unknown_reference);
    return core::Result<core::ProgramTargetBindingDTO>::Ok(*target);
  } catch (const std::exception &error) {
    // The target query's public refusal is its own code on every catch; the
    // thrown catalog, Binding or Program failure is that refusal's cause
    // (C18).
    auto refused = core::MakeError("execution_operation_target_unavailable");
    core::SetCause(refused, core::CauseOf(error, refused.code, "kernel"));
    return core::Result<core::ProgramTargetBindingDTO>::Err(std::move(refused));
  }
}

core::RuntimeUnitId retained_provider_runtime_unit(
    const core::CapabilityProviderBindingDTO &binding) {
  std::set<core::RuntimeUnitId> selected;
  for (const auto &endpoint : binding.endpoint_bindings) {
    if (endpoint.source_kind !=
        core::CapabilityEndpointSourceKind::kRuntimeUnit)
      continue;
    const auto *runtime_unit =
        std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
    if (!runtime_unit)
      throw core::ProblemError("capability_provider.endpoint_source", core::ProblemKind::wrong_type);
    selected.insert(*runtime_unit);
  }
  if (selected.size() != 1U)
    throw core::ProblemError("capability_provider.runtime_unit", core::ProblemKind::cardinality);
  return *selected.begin();
}

bool target_observation_source_is_current(
    const core::RuntimeParticipantBinding &read_binding,
    const core::ObservedStateSnapshotDTO &sample,
    const core::ActiveControlConfigurationDTO &configuration) {
  const auto &read = read_binding.value();
  if (!read.control_path)
    return false;
  const auto &path = *read.control_path;
  if (configuration.state !=
          core::ActiveControlConfigurationStateDTO::kReconciled ||
      configuration.control_domain_id != path.control_domain_id ||
      configuration.control_domain_revision != path.control_domain_revision ||
      configuration.active_control_configuration_id !=
          path.active_control_configuration_id ||
      configuration.active_control_configuration_generation !=
          path.active_control_configuration_generation ||
      configuration.controller_topology_id != path.controller_topology_id ||
      configuration.topology_revision != path.topology_revision ||
      configuration.activation_set_id != path.activation_set_id ||
      sample.controllable_component_id != read.controllable_component_id ||
      sample.command_target_id != read.command_target_id ||
      sample.control_domain_id != path.control_domain_id ||
      sample.control_domain_revision != path.control_domain_revision ||
      sample.active_control_configuration_id !=
          path.active_control_configuration_id ||
      sample.active_control_configuration_generation !=
          path.active_control_configuration_generation ||
      sample.controller_topology_id != path.controller_topology_id ||
      sample.topology_revision != path.topology_revision ||
      sample.control_route_id != path.control_route_id ||
      sample.provider_instance_id != path.provider_instance_id ||
      sample.provider_manifest_id != path.provider_manifest_id ||
      sample.provider_manifest_revision != path.provider_manifest_revision ||
      sample.source_epoch != path.provider_runtime_epoch ||
      sample.state_authority_id != path.state_authority_id ||
      sample.state_authority_class != path.state_authority_class)
    return false;
  const auto has_route = [&](const auto &id, const auto &revision) {
    return std::count(configuration.binding_routes.begin(),
                      configuration.binding_routes.end(),
                      core::ActiveControlConfigurationBindingRouteDTO{
                          id, revision, path.control_route_id}) == 1;
  };
  if (!has_route(path.control_binding_id, path.control_binding_revision) ||
      !has_route(sample.control_binding_id, sample.control_binding_revision))
    return false;
  return std::all_of(
      read.resources.begin(), read.resources.end(), [&](const auto &resource) {
        return std::count_if(
                   configuration.kinematic_resource_source_projections.begin(),
                   configuration.kinematic_resource_source_projections.end(),
                   [&](const auto &group) {
                     const auto contains = [&](const auto &id,
                                               const auto &revision) {
                       return std::count(
                                  group.contributing_control_bindings.begin(),
                                  group.contributing_control_bindings.end(),
                                  core::KinematicControlBindingSourceDTO{
                                      id, revision}) == 1;
                     };
                     return group.resource_id == resource.resource_id &&
                            group.provider_instance_id ==
                                sample.provider_instance_id &&
                            group.provider_manifest_id ==
                                sample.provider_manifest_id &&
                            group.provider_manifest_revision ==
                                sample.provider_manifest_revision &&
                            group.state_authority_id ==
                                sample.state_authority_id &&
                            group.state_authority_class ==
                                sample.state_authority_class &&
                            group.publication_source == sample.source_kind &&
                            contains(path.control_binding_id,
                                     path.control_binding_revision) &&
                            contains(sample.control_binding_id,
                                     sample.control_binding_revision);
                   }) == 1;
      });
}

ProductBackedRuntimeParticipantResolver::
    ProductBackedRuntimeParticipantResolver(
        std::filesystem::path package_root,
        std::shared_ptr<const deployment::RetainedBundle> retained_bundle,
        deployment::VerifiedRetainedModelMap retained_model_map,
        std::vector<core::RuntimeParticipantBinding> physical_bindings,
        std::vector<core::ProgramBindingId> intrinsic_direct_bindings,
        std::filesystem::path program_artifact_root)
    : package_root_(package_root), programs_(package_root),
      bindings_(std::move(package_root)),
      catalog_(program_artifact_root.empty() ? package_root_ : program_artifact_root),
      artifact_programs_(
          program_artifact_root.empty()
              ? nullptr
              : std::make_unique<deployment::FilesystemVerifiedProgramSource>(
                    program_artifact_root)),
      artifact_bindings_(
          program_artifact_root.empty()
              ? nullptr
              : std::make_unique<
                    deployment::FilesystemVerifiedProgramBindingSource>(
                    std::move(program_artifact_root))),
      retained_bundle_(std::move(retained_bundle)),
      retained_model_map_(std::move(retained_model_map)),
      physical_bindings_(std::move(physical_bindings)),
      intrinsic_direct_bindings_(std::move(intrinsic_direct_bindings)) {
  ValidateComposition();
}

ProductBackedRuntimeParticipantResolver::
    ProductBackedRuntimeParticipantResolver(
        const ProductBackedRuntimeParticipantResolver &source,
        std::vector<core::RuntimeParticipantBinding> current,
        std::vector<core::ProgramBindingId> direct_bindings)
    : package_root_(source.package_root_), programs_(source.programs_),
      bindings_(source.bindings_), catalog_(source.catalog_),
      artifact_programs_(
          source.artifact_programs_
              ? std::make_unique<deployment::FilesystemVerifiedProgramSource>(
                    *source.artifact_programs_)
              : nullptr),
      artifact_bindings_(
          source.artifact_bindings_
              ? std::make_unique<
                    deployment::FilesystemVerifiedProgramBindingSource>(
                    *source.artifact_bindings_)
              : nullptr),
      retained_bundle_(source.retained_bundle_),
      retained_model_map_(source.retained_model_map_),
      physical_bindings_(std::move(current)),
      intrinsic_direct_bindings_(std::move(direct_bindings)) {
  ValidateComposition();
}

core::Result<deployment::CanonicalValue>
ProductBackedRuntimeParticipantResolver::ReadQualifiedStopResponse(
    const core::RuntimeParticipantBinding &binding,
    const std::span<const core::RuntimeParticipantBinding> current_physical)
    const {
  using Reply = core::Result<deployment::CanonicalValue>;
  const auto &value = binding.value();
  if (!value.control_path ||
      value.retained_bundle_id != retained_bundle_->retained_bundle_id() ||
      value.graph_revision !=
          retained_bundle_->value().cell_graph.graph_revision ||
      std::none_of(current_physical.begin(), current_physical.end(),
                   [&](const auto &actual) {
                     const auto &installed = actual.value();
                     return installed.controllable_component_id ==
                                value.controllable_component_id &&
                            installed.command_target_id ==
                                value.command_target_id &&
                            installed.capability_id == value.capability_id &&
                            installed.control_path == value.control_path &&
                            installed.resources == value.resources;
                   }))
    return Reply::Err(core::MakeError("invalid_request"));
  try {
    const deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts(
        package_root_);
    const auto &path = *value.control_path;
    return deployment::read_qualified_io_stop_response_metadata(
        *retained_bundle_, retained_model_map_, path.control_binding_id,
        path.control_binding_revision, path.control_route_id, artifacts);
  } catch (const std::exception &error) {
    return Reply::Err(
        core::CauseOf(error, "stop_metadata_unavailable", "kernel"));
  }
}

std::shared_ptr<ProductBackedRuntimeParticipantResolver>
ProductBackedRuntimeParticipantResolver::WithComposedParticipants(
    std::vector<core::RuntimeParticipantBinding> current,
    std::vector<core::ProgramBindingId> additional_intrinsic_direct_bindings)
    const {
  auto direct = intrinsic_direct_bindings_;
  direct.insert(direct.end(), additional_intrinsic_direct_bindings.begin(),
                additional_intrinsic_direct_bindings.end());
  std::sort(direct.begin(), direct.end());
  direct.erase(std::unique(direct.begin(), direct.end()), direct.end());
  return std::shared_ptr<ProductBackedRuntimeParticipantResolver>(
      new ProductBackedRuntimeParticipantResolver(*this, std::move(current),
                                                  std::move(direct)));
}

void ProductBackedRuntimeParticipantResolver::ValidateComposition() {
  // A cell without a robot controller (I/O provider domains, lane-free
  // components, or both; OD-625) has no physical participant.
  const bool controller_free =
      retained_bundle_ &&
      retained_bundle_->value().cell_graph.control_bindings.empty() &&
      std::all_of(
          retained_bundle_->value().cell_graph.control_domains.begin(),
          retained_bundle_->value().cell_graph.control_domains.end(),
          [](const auto &domain) { return domain.provider() != nullptr; });
  if (retained_bundle_ == nullptr ||
      (physical_bindings_.empty() && !controller_free) ||
      retained_model_map_.query().retained_bundle_id !=
          retained_bundle_->retained_bundle_id() ||
      std::any_of(
          physical_bindings_.begin(), physical_bindings_.end(),
          [&](const auto &binding) {
            return binding.value().retained_bundle_id !=
                       retained_bundle_->retained_bundle_id() ||
                   binding.value().graph_revision !=
                       retained_bundle_->value().cell_graph.graph_revision;
          })) {
    throw core::ProblemError("participant_resolver.product", core::ProblemKind::mismatch);
  }
  std::sort(intrinsic_direct_bindings_.begin(),
            intrinsic_direct_bindings_.end());
  if (std::adjacent_find(intrinsic_direct_bindings_.begin(),
                         intrinsic_direct_bindings_.end()) !=
          intrinsic_direct_bindings_.end() ||
      std::any_of(intrinsic_direct_bindings_.begin(),
                  intrinsic_direct_bindings_.end(), [&](const auto &id) {
                    return std::none_of(
                        physical_bindings_.begin(), physical_bindings_.end(),
                        [&](const auto &binding) {
                          return binding.value().program_binding_id == id;
                        });
                  })) {
    throw core::ProblemError("participant_resolver.direct_bindings", core::ProblemKind::unknown_reference);
  }

  std::vector<collision::RetainedComponentCollisionBodyProjectionInput>
      semantic_bodies;
  for (const auto &role : retained_model_map_.model_collision_bodies()) {
    if (!role.owner_component_id.has_value()) {
      throw core::ProblemError("model.collision_bodies", core::ProblemKind::missing);
    }
    for (std::size_t index = 0U; index < role.compiled_link_names.size();
         ++index) {
      semantic_bodies.push_back({
          *role.owner_component_id,
          role.model_instance_id,
          role.model_revision,
          role.collision_body_role_id,
          index,
          role.compiled_link_names[index],
      });
    }
  }
  if (semantic_bodies.empty() && controller_free &&
      physical_bindings_.empty()) {
    // A genuine model-free component has no collision-body aliases. Physical
    // resolution still requires the original nonempty canonical table.
    return;
  }
  const auto canonical =
      canonicalize_retained_component_bodies(semantic_bodies);
  collision_body_aliases_.reserve(canonical.aliases.size());
  for (const auto &[semantic, physical] : canonical.aliases) {
    collision_body_aliases_.push_back({semantic, physical});
  }
}

std::shared_ptr<const deployment::ProgramBinding>
ProductBackedRuntimeParticipantResolver::LoadProgramBinding(
    const core::ProgramBindingId &program_binding_id) const {
  if (auto held = verified_binding_.load();
      held != nullptr && held->program_binding_id() == program_binding_id)
    return held;
  std::shared_ptr<const deployment::ProgramBinding> binding;
  if (artifact_bindings_)
    binding = artifact_bindings_->get_verified(
        program_binding_id, *retained_bundle_, retained_model_map_, catalog_);
  if (!binding)
    binding = bindings_.get_verified(program_binding_id, *retained_bundle_,
                                     retained_model_map_, catalog_);
  if (binding)
    verified_binding_.store(binding);
  return binding;
}

core::Result<core::RuntimeParticipantBinding>
ProductBackedRuntimeParticipantResolver::BindCollisionBodyAliases(
    core::RuntimeParticipantBinding binding) const {
  return core::bind_runtime_participant_collision_body_aliases(
      std::move(binding), collision_body_aliases_);
}

core::Result<std::vector<core::CollisionRule>>
ProductBackedRuntimeParticipantResolver::ResolveCellCollisionRules(
    const std::vector<core::CollisionRuleDTO> &rules) const {
  using Reply = core::Result<std::vector<core::CollisionRule>>;
  const auto refuse = [](const core::CollisionRuleDTO &rule,
                         const core::ErrorReason reason,
                         std::string component_id = {},
                         std::string collision_body_id = {},
                         std::string model_group = {}) {
    link::ErrorDetailsCollisionT details;
    details.collision_rule_id = rule.rule_id;
    details.component_id = std::move(component_id);
    details.collision_body_id = std::move(collision_body_id);
    details.model_group = std::move(model_group);
    return Reply::Err(core::MakeError(
        std::string(core::to_string(core::ErrorCode::kInvalidCollisionRule)),
        reason, std::move(details)));
  };
  const auto &bodies = retained_model_map_.model_collision_bodies();
  // The physical bodies of one collision body (role): its semantic ids, then
  // the physical body each one is projected to (a link named by two bodies is
  // one physical body). Sorted, unique; empty when the cell has none.
  const auto role_body_ids = [&](const core::ControllableComponentId &component_id,
                                 const std::string &role) {
    std::vector<core::CollisionBodyId> ids;
    for (const auto &candidate : bodies) {
      if (candidate.owner_component_id != component_id ||
          candidate.collision_body_role_id.value() != role) {
        continue;
      }
      for (std::size_t index = 0U; index < candidate.compiled_link_names.size(); ++index) {
        const auto semantic = core::make_component_collision_body_id(
            component_id, candidate.model_instance_id, candidate.collision_body_role_id, index);
        const auto alias = std::find_if(
            collision_body_aliases_.begin(), collision_body_aliases_.end(),
            [&](const core::RuntimeCollisionBodyAliasDTO &row) {
              return row.semantic_body_id == semantic;
            });
        if (alias != collision_body_aliases_.end()) {
          ids.push_back(alias->projected_body_id);
        }
      }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
  };
  std::vector<core::CollisionRule> resolved;
  resolved.reserve(rules.size());
  for (const auto &rule : rules) {
    core::CollisionRule out{rule.rule_id, {}, {}, rule.value};
    std::optional<Reply> refusal;
    const auto resolve_side =
        [&](const std::vector<core::CollisionRuleSelectionDTO> &selections,
            std::vector<core::CollisionRuleSelection> &side) {
          side.reserve(selections.size());
          for (const auto &selection : selections) {
            if (const auto *component =
                    std::get_if<core::CollisionRuleComponentSelection>(&selection)) {
              side.emplace_back(*component);
            } else if (const auto *link =
                           std::get_if<core::CollisionRuleLinkSelection>(&selection)) {
              side.emplace_back(*link);
            } else if (const auto *attached =
                           std::get_if<core::CollisionRuleAttachedObjectSelection>(
                               &selection)) {
              if (!attached->collision_body_role_id) {
                side.emplace_back(*attached);
                continue;
              }
              // The objects carried by one collision body (OD-371).
              auto ids = role_body_ids(attached->component_id,
                                       *attached->collision_body_role_id);
              if (ids.empty()) {
                refusal = refuse(
                    rule,
                    core::ErrorReason::collision_rule_selection_unresolved,
                    attached->component_id.value(),
                    *attached->collision_body_role_id);
                return;
              }
              side.emplace_back(
                  core::CollisionRuleResolvedAttachedObjectSelection{std::move(ids)});
            } else if (std::holds_alternative<core::CollisionRuleSceneObjectsSelection>(
                           selection)) {
              side.emplace_back(core::CollisionRuleSceneObjectsSelection{});
            } else if (const auto *group =
                           std::get_if<core::CollisionRuleModelGroupSelection>(
                               &selection)) {
              // The physical bodies of the group's links that carry a
              // collision body, as a collision body selection resolves them.
              const auto links = deployment::model_group_compiled_links(
                  retained_model_map_, group->component_id, group->group);
              core::CollisionRuleResolvedBodiesSelection ids;
              for (const auto &candidate : bodies) {
                if (candidate.owner_component_id != group->component_id) continue;
                for (std::size_t index = 0U;
                     index < candidate.compiled_link_names.size(); ++index) {
                  if (!std::binary_search(links.begin(), links.end(),
                                          candidate.compiled_link_names[index]))
                    continue;
                  const auto semantic = core::make_component_collision_body_id(
                      group->component_id, candidate.model_instance_id,
                      candidate.collision_body_role_id, index);
                  const auto alias = std::find_if(
                      collision_body_aliases_.begin(), collision_body_aliases_.end(),
                      [&](const core::RuntimeCollisionBodyAliasDTO &row) {
                        return row.semantic_body_id == semantic;
                      });
                  if (alias != collision_body_aliases_.end())
                    ids.collision_body_ids.push_back(alias->projected_body_id);
                }
              }
              if (ids.collision_body_ids.empty()) {
                refusal = refuse(
                    rule,
                    core::ErrorReason::collision_rule_selection_unresolved,
                    group->component_id.value(), {}, group->group);
                return;
              }
              std::sort(ids.collision_body_ids.begin(), ids.collision_body_ids.end());
              ids.collision_body_ids.erase(
                  std::unique(ids.collision_body_ids.begin(),
                              ids.collision_body_ids.end()),
                  ids.collision_body_ids.end());
              side.emplace_back(std::move(ids));
            } else if (const auto *body =
                           std::get_if<core::CollisionRuleCollisionBodySelection>(
                               &selection)) {
              core::CollisionRuleResolvedBodiesSelection ids{role_body_ids(
                  body->body.component_id, body->body.collision_body_id.value())};
              if (ids.collision_body_ids.empty()) {
                refusal = refuse(
                    rule,
                    core::ErrorReason::collision_rule_selection_unresolved,
                    body->body.component_id.value(),
                    body->body.collision_body_id.value());
                return;
              }
              side.emplace_back(std::move(ids));
            } else {
              // One Scene object and the TCP's contact bodies exist per move.
              refusal = refuse(
                  rule, core::ErrorReason::collision_rule_selection_invalid);
              return;
            }
          }
        };
    resolve_side(rule.a, out.a);
    if (!refusal) resolve_side(rule.b, out.b);
    if (refusal) return std::move(*refusal);
    resolved.push_back(std::move(out));
  }
  return Reply::Ok(std::move(resolved));
}

std::set<core::ControllableComponentId>
ProductBackedRuntimeParticipantResolver::SelfAndMounted(
    const core::ControllableComponentId &robot) const {
  return retained_model_map_.kinematic_index().self_and_mounted(robot);
}

core::Result<std::vector<core::CollisionBodyId>>
ProductBackedRuntimeParticipantResolver::ActiveTcpContactBodies(
    const core::RuntimeParticipantBinding &robot_binding,
    const std::optional<ActiveTcp> &active) const {
  using Reply = core::Result<std::vector<core::CollisionBodyId>>;
  if (!active || !active->reference())
    return Reply::Err(core::MakeError(
        "io_source_unavailable", core::ErrorReason::active_tcp_unavailable));
  auto value = robot_binding.value();
  const auto robot = value.controllable_component_id;
  auto endpoint = ResolveRobotTcp(
      core::TcpSelectorDTO{core::CurrentTcpDTO{}}, robot, active->rows(), active->reference(),
      [](const core::ProgramTargetReferenceDTO &) { return std::optional<core::TcpEntryReferenceDTO>{}; });
  if (!endpoint.ok()) return Reply::Err(endpoint.error());
  value.motion_endpoint = std::move(endpoint.value());
  auto binding = core::verify_runtime_participant_binding(std::move(value));
  if (!binding.ok()) return Reply::Err(binding.error());
  auto projected = BindCollisionBodyAliases(std::move(binding.value()));
  if (!projected.ok()) return Reply::Err(projected.error());
  std::vector<core::CollisionBodyId> bodies;
  for (const auto &body : projected.value().value().motion_endpoint->contact_body_bindings)
    bodies.insert(bodies.end(), body.collision_body_ids.begin(), body.collision_body_ids.end());
  return Reply::Ok(std::move(bodies));
}

std::shared_ptr<const deployment::ProgramBindingContract>
ProductBackedRuntimeParticipantResolver::LoadProgram(
    const core::ProgramRevision &program_revision) const {
  if (auto held = verified_program_.load();
      held != nullptr && held->value().program_revision == program_revision)
    return held;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  if (artifact_programs_)
    program = artifact_programs_->get_verified(program_revision, *retained_bundle_);
  if (!program)
    program = programs_.get_verified(program_revision, *retained_bundle_);
  if (program)
    verified_program_.store(program);
  return program;
}

core::Result<core::ProgramFrameReferenceDTO>
ProductBackedRuntimeParticipantResolver::ResolveAttachActiveTcp(
    const core::ProgramBindingId &binding_id, const core::ProgramTargetReferenceDTO &holder_ref,
    const std::function<std::optional<ActiveTcp>(const core::ControllableComponentId &)> &read,
    const core::ProgramRunResolutionContext &held_run) const {
  using Reply = core::Result<core::ProgramFrameReferenceDTO>;
  // OD-234: the held run's Binding is the copy verified at its capture.
  auto binding = HeldRunSourcesFor(held_run, binding_id, *retained_bundle_).binding;
  try {
    if (!binding)
      binding = LoadProgramBinding(binding_id);
  } catch (const core::TypedError &) {
    // The Binding reload's refusals (program_binding.cpp
    // reload_verified_program_binding: TypedError or ProblemError) and the
    // read-only source's key/content mismatch, as the former
    // ProgramBindingError was.
    return Reply::Err(core::MakeError("attach_holder_unavailable"));
  } catch (const core::ProblemError &) {
    return Reply::Err(core::MakeError("attach_holder_unavailable"));
  }
  if (!binding)
    return Reply::Err(core::MakeError("attach_holder_unavailable"));
  const auto &targets = binding->value().target_bindings;
  const auto holder = std::find_if(targets.begin(), targets.end(), [&](const auto &row) {
    return row.target == holder_ref;
  });
  if (holder == targets.end())
    return Reply::Err(core::MakeError("attach_holder_unavailable"));
  const auto &index = retained_model_map_.kinematic_index();
  auto ancestors = index.ancestors_of(holder->target.component_id);
  ancestors.insert(ancestors.begin(), holder->target.component_id);
  for (const auto &robot : ancestors) {
    const auto motion = std::find_if(physical_bindings_.begin(), physical_bindings_.end(),
        [&](const auto &candidate) {
          return candidate.value().controllable_component_id == robot &&
                 candidate.value().capability_id.value() == "execution.trajectory.execute";
        });
    if (motion == physical_bindings_.end()) continue;
    const auto active = read(robot);
    if (!active || !active->value() || !active->reference())
      return Reply::Err(core::MakeError("attach_active_tcp_unavailable"));
    const auto &frame = active->reference()->frame;
    // OD-372: on a robot holder, the TCP of a tool mounted on the robot is a
    // frame its kinematics places, unless it is on a moving part of the tool.
    if (frame.component_id != holder->target.component_id &&
        index.places_mounted_frame(holder->target.component_id,
                                   active->value()->frame.compiled_frame_name))
      return Reply::Ok(frame);
    if (active->reference()->target != holder_ref ||
        !index.carries(robot, holder->target.component_id) ||
        frame.component_id != holder->target.component_id)
      return Reply::Err(core::MakeError("attach_active_tcp_not_holder"));
    const auto *target = retained_model_map_.find_target(
        holder->target.component_id, holder->target.command_target_id);
    if (!target || std::none_of(target->frames.begin(), target->frames.end(), [&](const auto &frame) {
          const auto *model = std::get_if<deployment::CompositionComponentModelFrame>(&frame.frame);
          return model && model->frame_role_id == active->reference()->frame.frame_id &&
                 model->controllable_component_id == holder->target.component_id &&
                 model->model_instance_id == active->value()->frame.model_instance_id &&
                 model->model_revision == active->value()->frame.model_revision &&
                 model->compiled_frame_name == active->value()->frame.compiled_frame_name;
        }))
      return Reply::Err(core::MakeError("attach_active_tcp_not_holder"));
    return Reply::Ok(frame);
  }
  return Reply::Err(core::MakeError("attach_active_tcp_unavailable"));
}

core::Result<core::ProgramFrameBindingDTO>
ProductBackedRuntimeParticipantResolver::ResolveObservationFrame(
    const core::ProgramFrameReferenceDTO &reference) const {
  std::optional<core::ProgramFrameBindingDTO> selected;
  for (const auto &path : retained_model_map_.kinematic_index().frame_paths()) {
    const auto *model = std::get_if<core::ResolvedComponentModelFrameDTO>(&path.terminal_frame);
    if (!model || model->controllable_component_id != reference.component_id ||
        model->frame_role_id != reference.frame_id) continue;
    core::ProgramFrameBindingDTO candidate{reference, model->model_instance_id,
        model->model_revision, model->compiled_frame_name};
    if (selected && *selected != candidate)
      return core::Result<core::ProgramFrameBindingDTO>::Err(core::MakeError("frame_missing"));
    selected = std::move(candidate);
  }
  if (!selected)
    return core::Result<core::ProgramFrameBindingDTO>::Err(core::MakeError("frame_missing"));
  return core::Result<core::ProgramFrameBindingDTO>::Ok(std::move(*selected));
}

bool ProductBackedRuntimeParticipantResolver::FrameObservationCovered(
    const core::ProgramFrameBindingDTO &frame,
    const core::RuntimeParticipantBinding &observed_binding) const {
  const auto &binding = observed_binding.value();
  const auto *path = retained_model_map_.kinematic_index().find_frame_path(
      core::ResolvedComponentModelFrameDTO{
          frame.reference.component_id, frame.model_instance_id,
          frame.reference.frame_id, frame.compiled_frame_name, frame.model_revision});
  if (path == nullptr || !binding.control_path.has_value())
    return false;
  for (const auto &segment : path->segments) {
    const auto *joint =
        std::get_if<core::KinematicModelJointPathSegmentDTO>(&segment);
    if (joint == nullptr ||
        joint->coordinate_kind == core::KinematicJointCoordinateKind::kFixed)
      continue;
    const auto &control = *binding.control_path;
    if (std::none_of(joint->eligible_resource_dependencies.begin(),
                     joint->eligible_resource_dependencies.end(),
                     [&](const auto &dependency) {
                       return dependency.control_domain_id ==
                                  control.control_domain_id &&
                              dependency.control_domain_revision ==
                                  control.control_domain_revision &&
                              dependency.control_binding_id ==
                                  control.control_binding_id &&
                              dependency.control_binding_revision ==
                                  control.control_binding_revision &&
                              std::any_of(
                                  binding.resources.begin(),
                                  binding.resources.end(),
                                  [&](const auto &resource) {
                                    return resource.resource_id ==
                                               dependency.resource_id &&
                                           resource.coordinate_kind ==
                                               dependency.coordinate_kind;
                                  });
                     }))
      return false;
  }
  return true;
}

core::Result<deployment::RuntimeProgramTargetBinding>
ProductBackedRuntimeParticipantResolver::ResolveBoundTarget(
    const deployment::ProgramBinding &binding,
    const core::ProgramTargetReferenceDTO &target_ref,
    const core::CapabilityId &capability_id) const {
  try {
    return core::Result<deployment::RuntimeProgramTargetBinding>::Ok(
        deployment::resolve_runtime_program_target(
            binding, target_ref, capability_id, *retained_bundle_,
            retained_model_map_));
  } catch (const std::exception &exception) {
    return core::Result<deployment::RuntimeProgramTargetBinding>::Err(
        core::CauseOf(exception, "execution_rejected", "kernel",
                      core::ErrorReason::runtime_bound_target_resolution_failed));
  }
}

core::Result<ResolvedTargetObservation>
ProductBackedRuntimeParticipantResolver::ResolveObservationTarget(
    const core::ProgramBindingId &program_binding_id,
    const core::ProgramTargetReferenceDTO &target_ref,
    const core::CapabilityId &capability_id,
    const core::RuntimeParticipantBinding &physical,
    const std::span<const core::RuntimeParticipantBinding>
        current_representatives,
    const core::ProgramRunResolutionContext &held_run) const {
  using Target = ResolvedTargetObservation;
  try {
    if (capability_id.value() != "model.kinematics.fk" &&
        capability_id.value() != "tool.gripper.feedback") {
      throw core::ProblemError("observation.capability", core::ProblemKind::unsupported);
    }
    const bool frame_query = capability_id.value() == "model.kinematics.fk";
    auto selection = observation_selection_.load();
    if (!selection ||
        selection->target.program_binding_id() != program_binding_id ||
        selection->target.target_binding().target != target_ref ||
        selection->target.capability().capability_id != capability_id) {
      auto binding = selection && selection->binding->program_binding_id() ==
                                      program_binding_id
                         ? selection->binding
                         : nullptr;
      if (!binding) {
        // OD-234: a read of the held run's Binding uses the copy verified
        // at its capture; any other reads and verifies its sources.
        auto held = HeldRunSourcesFor(held_run, program_binding_id, *retained_bundle_);
        binding = held.binding ? std::move(held.binding)
                               : LoadProgramBinding(program_binding_id);
        if (!binding) {
          throw core::ProblemError("program_binding", core::ProblemKind::missing);
        }
        const auto program =
            held.program ? std::move(held.program)
                         : LoadProgram(binding->value().program_revision);
        if (!program || program->value().node_environment !=
                            binding->value().node_environment) {
          throw core::ProblemError("program", core::ProblemKind::missing);
        }
      }
      auto target = deployment::resolve_runtime_program_target(
          *binding, target_ref, capability_id, *retained_bundle_,
          retained_model_map_);
      auto state_target =
          frame_query
              ? std::optional{deployment::resolve_runtime_program_target(
                    *binding, target_ref,
                    core::CapabilityId("state.observed.current"),
                    *retained_bundle_, retained_model_map_)}
              : std::nullopt;
      selection = std::make_shared<const ObservationSelection>(
          std::move(binding), std::move(target), std::move(state_target));
      observation_selection_.store(selection);
    }
    const auto &target = selection->target;
    const auto &read_target =
        selection->frame_state_target ? *selection->frame_state_target : target;
    if (!read_target.control_binding())
      throw core::ProblemError("observation.control_binding", core::ProblemKind::missing);
    const auto &selected = *read_target.control_binding();
    const auto representative = std::find_if(
        current_representatives.begin(), current_representatives.end(),
        [&](const auto &row) {
          const auto &path = row.value().control_path;
          return path &&
                 path->control_binding_id == selected.control_binding_id &&
                 path->control_binding_revision ==
                     selected.control_binding_revision &&
                 row.value().capability_id == selected.capability_id &&
                 row.value().capability_definition_revision ==
                     selected.capability_definition_revision;
        });
    if (representative == current_representatives.end() ||
        !retained_bindings_share_backend_owner(physical, *representative))
      throw core::ProblemError("observation.realization", core::ProblemKind::missing);
    // The sealed read capability selects this exact retained CB. Its existing
    // native representative already owns the full coordinate realization.
    // A read-only Program need not declare execution resource roles or build
    // an operation participant merely to query its declared frame/feedback.
    if (frame_query) {
      // The native FK adapter is realized by the same exact provider occurrence
      // as this runtime's retained planning adapter, not any target-wide claim.
      const auto &provider = target.capability_provider_binding();
      if (!provider)
        throw core::ProblemError("observation.fk.provider", core::ProblemKind::missing);
      const auto runtime_unit = retained_provider_runtime_unit(*provider);
      const auto *anchor =
          std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
              &provider->target);
      if (!anchor ||
          std::none_of(
              current_representatives.begin(), current_representatives.end(),
              [&](const auto &row) {
                const auto &path = row.value().control_path;
                return path &&
                       path->control_binding_id == anchor->control_binding_id &&
                       path->control_binding_revision ==
                           anchor->control_binding_revision &&
                       retained_bindings_share_backend_owner(physical, row);
              }) ||
          std::none_of(
              physical.value().supporting_capability_provider_paths.begin(),
              physical.value().supporting_capability_provider_paths.end(),
              [&](const auto &path) {
                return path.provider_instance_id ==
                           provider->provider_instance_id &&
                       path.provider_manifest_id ==
                           provider->provider_manifest_id &&
                       path.provider_manifest_revision ==
                           provider->provider_manifest_revision &&
                       path.provider_runtime_unit_id == runtime_unit &&
                       std::any_of(physical.value().runtime_unit_epochs.begin(),
                                   physical.value().runtime_unit_epochs.end(),
                                   [&](const auto &epoch) {
                                     return epoch.runtime_unit_id ==
                                                path.provider_runtime_unit_id &&
                                            epoch.runtime_epoch ==
                                                path.provider_runtime_epoch;
                                   });
              }))
        throw core::ProblemError("observation.fk.realization", core::ProblemKind::missing);
    }
    return core::Result<Target>::Ok({target, *representative});
  } catch (const core::TypedError &inner) {
    // The boundary's code stays; the inner typed refusal is its cause (C18).
    auto error = core::MakeError("execution_target_binding_unavailable");
    error.producer = "kernel";
    core::SetCause(error, inner.error());
    return core::Result<Target>::Err(std::move(error));
  } catch (const std::exception &exception) {
    return core::Result<Target>::Err(core::CauseOf(
        exception, "execution_target_binding_unavailable", "kernel"));
  }
}

core::Result<core::ProgramRunExecutionCaptureDTO>
ProductBackedRuntimeParticipantResolver::ResolveProgramCapture(
    core::ProgramRunExecutionCaptureDTO capture) const {
  try {
    const auto request =
        detail::ValidateSealedProgramCaptureRequest(capture, *retained_bundle_);
    if (!request.ok())
      return core::Result<core::ProgramRunExecutionCaptureDTO>::Err(
          request.error());
    const auto binding = LoadProgramBinding(capture.program_binding_id);
    const auto selected_binding =
        detail::ValidateSealedProgramCaptureBinding(capture, binding.get());
    if (!selected_binding.ok())
      return core::Result<core::ProgramRunExecutionCaptureDTO>::Err(
          selected_binding.error());
    const auto program = LoadProgram(capture.program_revision);
    return detail::ResolveSealedProgramCapture(std::move(capture), program,
                                               binding, *retained_bundle_);
  } catch (const core::TypedError &inner) {
    // The boundary's code stays; the inner typed refusal is its cause (C18).
    auto error = core::MakeError("execution_rejected",
                                 core::ErrorReason::program_capture_resolution_failed);
    error.producer = "kernel";
    core::SetCause(error, inner.error());
    return core::Result<core::ProgramRunExecutionCaptureDTO>::Err(std::move(error));
  } catch (const std::exception &exception) {
    return core::Result<core::ProgramRunExecutionCaptureDTO>::Err(
        core::CauseOf(exception, "execution_rejected", "kernel",
                      core::ErrorReason::program_capture_resolution_failed));
  }
}

namespace {

struct HostRobotTcpOwners final {
  std::mutex mutex;
  HostRobotTcpReaders owners;
};

[[nodiscard]] HostRobotTcpOwners &host_robot_tcp_owners() {
  static HostRobotTcpOwners owners;
  return owners;
}

}  // namespace

void SelectHostRobotTcps(HostRobotTcpReaders readers,
                         const std::function<void()> &select_composition) {
  auto &owners = host_robot_tcp_owners();
  std::lock_guard lock(owners.mutex);
  select_composition();
  owners.owners.swap(readers);
}

std::optional<ActiveTcp> ReadHostRobotTcps(const core::ControllableComponentId &robot) {
  std::function<std::optional<ActiveTcp>()> read;
  {
    auto &owners = host_robot_tcp_owners();
    std::lock_guard lock(owners.mutex);
    const auto found = owners.owners.find(robot);
    if (found == owners.owners.end()) return std::nullopt;
    read = found->second;
  }
  // The owner's own lock is taken outside the registry's.
  return read();
}

core::Result<core::RuntimeMotionEndpointBindingDTO>
ProductBackedRuntimeParticipantResolver::ResolveRobotTcp(
    const core::TcpSelectorDTO &selector,
    const core::ControllableComponentId &robot, std::span<const RobotTcp> rows,
    const std::optional<core::TcpEntryReferenceDTO> &active,
    const std::function<std::optional<core::TcpEntryReferenceDTO>(const core::ProgramTargetReferenceDTO &)>
        &default_tcp_of_target,
    const bool joint_goal) const {
  using Endpoint = core::RuntimeMotionEndpointBindingDTO;
  // Current with no Active TCP, or form 2 with no default TCP.
  const auto no_tcp = [&](const std::optional<core::ProgramTargetReferenceDTO> &target) {
    // OD-112 A: the run-time refusal is execution_rejected with the reason.
    link::ErrorDetailsKernelRefusalT details;
    details.robot = robot.value();
    if (target) {
      details.component_id = target->component_id.value();
      details.command_target_id = target->command_target_id.value();
    }
    return core::Result<Endpoint>::Err(core::MakeError(
        core::ErrorCode::kExecutionRejected,
        target ? core::ErrorReason::default_tcp_unavailable : core::ErrorReason::end_effector_tcp_unavailable,
        std::move(details)));
  };
  std::optional<core::TcpEntryReferenceDTO> selected;
  if (std::holds_alternative<core::CurrentTcpDTO>(selector)) {
    selected = active;
    if (!selected && joint_goal) {
      const auto flange = std::find_if(rows.begin(), rows.end(), [&](const RobotTcp &row) {
        return row.entry.target.component_id == robot && row.entry.frame.frame_id == core::FrameRoleId("flange");
      });
      if (flange != rows.end()) selected = TcpReference(*flange);
    }
    if (!selected) return no_tcp(std::nullopt);
  } else if (const auto *form2 = std::get_if<core::DefaultTcpOfTargetDTO>(&selector)) {
    const auto entry = default_tcp_of_target(form2->target);
    if (!entry) return no_tcp(form2->target);
    selected = *entry;
  } else {
    selected = std::get<core::TcpEntryReferenceDTO>(selector);
  }
  const auto selection =
      deployment::select_robot_tcp(retained_model_map_, robot, rows, *selected);
  if (!selection.ok()) return core::Result<Endpoint>::Err(selection.error());
  const RobotTcp *row = selection.value();
  // The robot's TCP-list row carries the frame and its owner's contact
  // bodies, whatever else the Program references.
  const auto &contact_roles = row->contact_body_role_ids;
  Endpoint endpoint{selected->target, row->frame, {}, contact_roles};
  // The contact bodies are the owner's, from the exact model map.
  const auto &bodies = retained_model_map_.model_collision_bodies();
  for (const auto &role : contact_roles) {
    const auto body = std::find_if(bodies.begin(), bodies.end(), [&](const auto &candidate) {
      return candidate.owner_component_id == row->frame.reference.component_id &&
             candidate.model_instance_id == row->frame.model_instance_id &&
             candidate.model_revision == row->frame.model_revision &&
             candidate.collision_body_role_id == role;
    });
    if (body == bodies.end())
      return Reject<Endpoint>(
          core::ErrorReason::runtime_motion_endpoint_body_unresolved,
          core::ErrorCode::kInvariantViolation);
    std::vector<std::string> ids;
    for (std::size_t index = 0; index < body->compiled_link_names.size(); ++index)
      ids.push_back(core::make_component_collision_body_id(
          row->frame.reference.component_id, row->frame.model_instance_id, role, index));
    endpoint.contact_body_bindings.push_back(
        {{row->frame.reference.component_id, role}, std::nullopt,
         row->frame.model_instance_id, row->frame.model_revision, std::move(ids)});
  }
  return core::Result<Endpoint>::Ok(std::move(endpoint));
}

core::Result<core::RuntimeParticipantBinding>
ProductBackedRuntimeParticipantResolver::Resolve(
    const core::OperationIntentDTO &operation,
    const std::size_t participant_index,
    const RobotTcpReader &supplied_robot_tcps,
    std::optional<core::PreviewTcpCapture> *preview_tcp_capture,
    const core::ProgramRunResolutionContext &held_run) const {
  if (preview_tcp_capture) preview_tcp_capture->reset();
  const RobotTcpReader robot_tcps =
      supplied_robot_tcps ? supplied_robot_tcps : RobotTcpReader(ReadHostRobotTcps);
  try {
    if (participant_index >= operation.participants.size() ||
        operation.expected_retained_bundle_id !=
            retained_bundle_->retained_bundle_id() ||
        operation.expected_graph_revision !=
            retained_bundle_->value().cell_graph.graph_revision) {
      return Reject<core::RuntimeParticipantBinding>(
          core::ErrorReason::runtime_participant_product_mismatch,
          core::ErrorCode::kMissingReference);
    }
    const auto &participant = operation.participants[participant_index];
    if (std::binary_search(intrinsic_direct_bindings_.begin(),
                           intrinsic_direct_bindings_.end(),
                           operation.program_binding_id)) {
      const auto *precomposed = FindExactPrecomposedBinding(
          operation, participant, physical_bindings_);
      if (precomposed == nullptr) {
        return Reject<core::RuntimeParticipantBinding>(
            core::ErrorReason::direct_control_product_mismatch,
            core::ErrorCode::kInvalidRequest);
      }
      const auto *motion =
          std::get_if<core::MotionParticipantIntentDTO>(&participant.payload);
      const auto *set_tcp =
          std::get_if<core::SetTcpParticipantIntentDTO>(&participant.payload);
      if (motion != nullptr || set_tcp != nullptr) {
        auto value = precomposed->value();
        // Robot control: the robot's list and Active TCP from its runtime
        // owner; there is no Program role, so form 2 has no default.
        const auto state =
            robot_tcps ? robot_tcps(value.controllable_component_id) : std::nullopt;
        if (!state)
          return Reject<core::RuntimeParticipantBinding>(
              core::ErrorReason::runtime_motion_endpoint_unresolved,
              core::ErrorCode::kMissingReference);
        auto endpoint = ResolveRobotTcp(
            motion != nullptr ? motion->tcp_endpoint : set_tcp->tcp,
            value.controllable_component_id, state->rows(),
            state->reference(),
            [](const core::ProgramTargetReferenceDTO &) { return std::optional<core::TcpEntryReferenceDTO>{}; },
            motion != nullptr && std::holds_alternative<core::JointGoalDTO>(motion->motion));
        if (!endpoint.ok())
          return core::Result<core::RuntimeParticipantBinding>::Err(endpoint.error());
        if (preview_tcp_capture && motion) {
          const auto provenance = state->read_provenance();
          const bool current = std::holds_alternative<core::CurrentTcpDTO>(motion->tcp_endpoint);
          auto entry = current ? state->reference() : std::optional<core::TcpEntryReferenceDTO>{};
          auto source = current ? core::PreviewTcpCaptureSource::kActiveTcp
                                : core::PreviewTcpCaptureSource::kExplicitEntry;
          if (const auto* explicit_entry = std::get_if<core::TcpEntryReferenceDTO>(&motion->tcp_endpoint))
            entry = *explicit_entry;
          if (current && !entry && std::holds_alternative<core::JointGoalDTO>(motion->motion)) {
            const auto flange = std::find_if(state->rows().begin(), state->rows().end(),
                [&](const auto &row) {
                  return row.entry.target.component_id == value.controllable_component_id &&
                         row.entry.frame.frame_id == core::FrameRoleId("flange");
                });
            if (flange != state->rows().end()) {
              entry = flange->entry;
              source = core::PreviewTcpCaptureSource::kJointFlangeFallback;
            }
          }
          if (entry && provenance && provenance->first != 0U)
            *preview_tcp_capture = core::PreviewTcpCapture{
                *entry, provenance->first, provenance->second, source};
        }
        value.motion_endpoint = std::move(endpoint.value());
        auto captured =
            core::verify_runtime_participant_binding(std::move(value));
        if (!captured.ok())
          return captured;
        return core::bind_runtime_participant_collision_body_aliases(
            captured.value(), collision_body_aliases_);
      }
      return core::bind_runtime_participant_collision_body_aliases(
          *precomposed, collision_body_aliases_);
    }

    // OD-234: work of the held run uses the copy verified at its capture;
    // any other operation reads and verifies its sources.
    auto held = HeldRunSourcesFor(held_run, operation.program_binding_id,
                                  *retained_bundle_);
    auto binding = std::move(held.binding);
    auto program = std::move(held.program);
    if (binding == nullptr)
      binding = LoadProgramBinding(operation.program_binding_id);
    if (binding == nullptr ||
        binding->value().program_revision != operation.program_revision) {
      return Reject<core::RuntimeParticipantBinding>(
          core::ErrorReason::runtime_program_binding_unavailable,
          core::ErrorCode::kMissingReference);
    }
    if (program == nullptr)
      program = LoadProgram(operation.program_revision);
    if (program == nullptr || program->value().node_environment !=
                                  binding->value().node_environment) {
      return Reject<core::RuntimeParticipantBinding>(
          core::ErrorReason::runtime_program_unavailable,
          core::ErrorCode::kMissingReference);
    }

    auto target = deployment::resolve_runtime_program_target(
        *binding, participant.target,
        participant.required_capability_id, *retained_bundle_,
        retained_model_map_);
    std::vector<deployment::RuntimeProgramTargetBinding> supporting;
    if (const auto *motion = std::get_if<core::MotionParticipantIntentDTO>(
            &participant.payload)) {
      supporting.push_back(deployment::resolve_runtime_program_target(
          *binding, participant.target,
          RequiredPlannerCapability(*motion), *retained_bundle_,
          retained_model_map_));
    }
    const auto &physical = RequirePhysicalBinding(target, physical_bindings_);
    auto candidate_value = deployment::build_runtime_participant_binding_dto(
        target,
        ActiveFacts(target,
                    std::span<const deployment::RuntimeProgramTargetBinding>(
                        supporting),
                    physical),
        std::span<const deployment::RuntimeProgramTargetBinding>(supporting));
    const auto *motion =
        std::get_if<core::MotionParticipantIntentDTO>(&participant.payload);
    const auto *set_tcp =
        std::get_if<core::SetTcpParticipantIntentDTO>(&participant.payload);
    if (motion != nullptr || set_tcp != nullptr) {
      const auto &targets = binding->value().target_bindings;
      const auto find_role = [&](const core::ProgramTargetReferenceDTO &target_ref) {
        return std::find_if(targets.begin(), targets.end(),
                            [&](const auto &row) { return row.target == target_ref; });
      };
      const auto moving = find_role(participant.target);
      if (moving == targets.end())
        return Reject<core::RuntimeParticipantBinding>(
            core::ErrorReason::runtime_motion_endpoint_unresolved,
            core::ErrorCode::kMissingReference);
      const auto &robot = candidate_value.controllable_component_id;
      const auto state = robot_tcps ? robot_tcps(robot) : std::nullopt;
      // The moving role's `robot_tcps` (absent: no list, so every
      // entry is refused) and each role's `default_tcp`.
      const auto &rows = moving->robot_tcps;
      auto endpoint = ResolveRobotTcp(
          motion != nullptr ? motion->tcp_endpoint : set_tcp->tcp, robot,
          rows ? std::span<const RobotTcp>(*rows) : std::span<const RobotTcp>(),
          state ? state->reference() : std::nullopt,
          [&](const core::ProgramTargetReferenceDTO &target_ref) {
            const auto row = find_role(target_ref);
            return row == targets.end() ? std::optional<core::TcpEntryReferenceDTO>{} : row->default_tcp;
          },
          motion != nullptr && std::holds_alternative<core::JointGoalDTO>(motion->motion));
      if (!endpoint.ok())
        return core::Result<core::RuntimeParticipantBinding>::Err(endpoint.error());
      candidate_value.motion_endpoint = std::move(endpoint.value());
    }
    auto candidate =
        core::verify_runtime_participant_binding(std::move(candidate_value));
    if (!candidate.ok()) {
      return candidate;
    }
    candidate = core::bind_runtime_participant_collision_body_aliases(
        std::move(candidate.value()), collision_body_aliases_);
    if (!candidate.ok()) {
      return candidate;
    }
    if (!PhysicallyContainedBy(physical, candidate.value())) {
      return Reject<core::RuntimeParticipantBinding>(
          core::ErrorReason::runtime_program_binding_crosses_physical_owner,
          core::ErrorCode::kInvariantViolation);
    }
    return candidate;
  } catch (const std::exception &exception) {
    return Reject<core::RuntimeParticipantBinding>(
        core::ErrorReason::runtime_participant_product_resolution_failed);
  } catch (...) {
    return Reject<core::RuntimeParticipantBinding>(
        core::ErrorReason::runtime_participant_product_resolution_failed);
  }
}

core::Result<void>
ProductBackedRuntimeParticipantResolver::ValidateExecutionOrigin(
    const core::OperationIntentDTO &operation) const {
  const bool direct = std::binary_search(intrinsic_direct_bindings_.begin(),
                                         intrinsic_direct_bindings_.end(),
                                         operation.program_binding_id);
  for (const auto &participant : operation.participants) {
    if (direct) {
      if (participant.execution_scope.has_value() ||
          FindExactPrecomposedBinding(operation, participant,
                                      physical_bindings_) == nullptr) {
        return Reject<void>(
            core::ErrorReason::direct_control_product_mismatch,
            core::ErrorCode::kInvalidRequest);
      }
    } else if (!participant.execution_scope.has_value()) {
      return Reject<void>(
          core::ErrorReason::program_execution_scope_missing,
          core::ErrorCode::kInvalidRequest);
    }
  }
  return core::Result<void>::Ok();
}

core::Result<RetainedResolvedParticipant>
ProductBackedRuntimeParticipantResolver::ResolveExecutionParticipant(
    const core::OperationIntentDTO &operation,
    const std::size_t participant_index,
    const core::ProgramRunResolutionContext &held_run,
    const RobotTcpReader &robot_tcps) const {
  std::optional<core::PreviewTcpCapture> preview_tcp_capture;
  auto binding = Resolve(operation, participant_index, robot_tcps,
                         &preview_tcp_capture, held_run);
  if (!binding.ok())
    return core::Result<RetainedResolvedParticipant>::Err(binding.error());
  // B7: the endpoint frame's owner (the motion component or a tool mounted on
  // it) stamps the Kernel request's TCP frame.
  std::optional<core::ControllableComponentId> endpoint_owner;
  if (const auto &endpoint = binding.value().value().motion_endpoint)
    if (const auto *owner = retained_model_map_.kinematic_index().owner_of(
            endpoint->frame.model_instance_id))
      endpoint_owner = *owner;
  return core::Result<RetainedResolvedParticipant>::Ok({
      std::move(binding.value()),
      std::binary_search(intrinsic_direct_bindings_.begin(),
                         intrinsic_direct_bindings_.end(),
                         operation.program_binding_id),
      std::move(endpoint_owner),
      std::move(preview_tcp_capture),
  });
}

} // namespace manyforge::roboplan_backend
