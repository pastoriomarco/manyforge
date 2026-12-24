#include <manyforge_core/io_rule_stop_response.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include "manyforge_deployment/cell_applicability.hpp"
#include <manyforge_deployment/io_provider_domain.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/perception_component.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <manyforge_core/types/motion_interrupt.hpp>
#include <manyforge_core/types/gripper.hpp>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "cell_applicability_budget_internal.hpp"
#include "manyforge_deployment/content_identity.hpp"
#include "manyforge_deployment/verified_retained_bundle.hpp"
#include "manyforge_deployment/site_overlay_resolution.hpp"
#include "mf1_name_internal.hpp"
#include "execution_host_unit_internal.hpp"
#include "ros2_control_execution_runtime_unit_internal.hpp"

namespace manyforge::deployment {
namespace {

using PairKey = std::pair<std::string, std::string>;

[[noreturn]] void fail(std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

// `collection[id]`: the input row a problem is about, keyed by its identifier.
[[nodiscard]] std::string keyed(std::string_view collection,
                                std::string_view id) {
  std::string result(collection);
  result.push_back('[');
  result.append(id);
  result.push_back(']');
  return result;
}

template <typename Id>
  requires requires(const Id &id) { id.value(); }
[[nodiscard]] std::string keyed(std::string_view collection, const Id &id) {
  return keyed(collection, std::string_view(id.value()));
}

[[nodiscard]] std::string binding_path(const core::ControlBindingDTO &binding) {
  return keyed("control_bindings", binding.control_binding_id);
}

[[nodiscard]] std::string
binding_path(const core::CapabilityProviderBindingDTO &binding) {
  return keyed("capability_provider_bindings",
               binding.capability_provider_binding_id);
}

template <typename Id, typename Revision>
[[nodiscard]] PairKey pair_key(const Id &id, const Revision &revision) {
  return {id.value(), revision.value()};
}

void checked_add(std::size_t &total, std::size_t added, std::size_t maximum,
                 std::string_view family) {
  if (added > maximum || total > maximum - added) {
    fail(family, core::ProblemKind::too_large);
  }
  total += added;
}

[[nodiscard]] std::size_t checked_product(std::size_t left, std::size_t right,
                                          std::size_t maximum,
                                          std::string_view family) {
  if (left != 0U && right > maximum / left) {
    fail(family, core::ProblemKind::too_large);
  }
  return left * right;
}

template <typename Qualified, typename KeyFunction>
[[nodiscard]] auto index_exact_span(std::span<const Qualified> values,
                                    KeyFunction key_function,
                                    std::string_view family) {
  using Key = std::invoke_result_t<KeyFunction, const Qualified &>;
  std::map<Key, const Qualified *> result;
  for (const auto &value : values) {
    const Key key = key_function(value);
    if (!result.emplace(key, &value).second) {
      fail(keyed(family, key.first), core::ProblemKind::duplicate);
    }
  }
  return result;
}

template <typename Map, typename Set>
void require_exact_closure(const Map &supplied, const Set &required,
                           std::string_view family) {
  for (const auto &key : required) {
    if (!supplied.contains(key)) {
      // The item is the id (path key); the exact revision is the value.
      throw core::ProblemError(keyed(family, key.first), core::ProblemKind::missing)
          .WithActual(key.second);
    }
  }
  for (const auto &[key, unused] : supplied) {
    (void)unused;
    if (!required.contains(key)) {
      throw core::ProblemError(keyed(family, key.first), core::ProblemKind::invalid_value)
          .WithActual(key.second);
    }
  }
}

template <typename Qualified, typename Map, typename Set>
[[nodiscard]] std::vector<Qualified>
copy_closure_in_key_order(const Map &supplied, const Set &required) {
  std::vector<Qualified> result;
  result.reserve(required.size());
  for (const auto &key : required) {
    result.push_back(*supplied.at(key));
  }
  return result;
}

template <typename Qualified, typename Map>
[[nodiscard]] std::vector<Qualified>
copy_index_in_key_order(const Map &supplied) {
  std::vector<Qualified> result;
  result.reserve(supplied.size());
  for (const auto &[unused, value] : supplied) {
    (void)unused;
    result.push_back(*value);
  }
  return result;
}

[[nodiscard]] CanonicalValue
json_value_to_canonical(const core::JsonValueDTO &value) {
  return std::visit(
      [](const auto &selected) -> CanonicalValue {
        using Selected = std::decay_t<decltype(selected)>;
        if constexpr (std::is_same_v<Selected, std::nullptr_t> ||
                      std::is_same_v<Selected, bool> ||
                      std::is_same_v<Selected, double> ||
                      std::is_same_v<Selected, std::string>) {
          return CanonicalValue(selected);
        } else if constexpr (std::is_same_v<Selected,
                                            core::JsonValueDTO::Array>) {
          CanonicalValue::Array array;
          array.reserve(selected.size());
          for (const auto &item : selected) {
            array.push_back(json_value_to_canonical(item));
          }
          return CanonicalValue(std::move(array));
        } else {
          CanonicalValue::Object object;
          object.reserve(selected.size());
          for (const auto &[name, member] : selected) {
            object.emplace_back(name, json_value_to_canonical(member));
          }
          return CanonicalValue(std::move(object));
        }
      },
      value.value);
}

[[nodiscard]] CanonicalValue
json_object_to_canonical(const core::JsonObjectDTO &object) {
  return json_value_to_canonical(core::JsonValueDTO{object});
}

using StopStageParameterKey =
    std::tuple<std::string, std::string, std::string, std::string, std::string,
               std::string, std::string, std::string, std::string, std::string,
               std::string, std::string, std::string>;

[[nodiscard]] StopStageParameterKey
stop_stage_parameter_key(const core::StopStageParametersDTO &row) {
  return {
      row.control_domain_id.value(),
      row.control_domain_revision.value(),
      row.control_binding_id.value(),
      row.control_binding_revision.value(),
      row.controller_topology_id.value(),
      row.topology_revision.value(),
      row.control_route_id.value(),
      row.stop_evidence_policy_id.value(),
      row.stop_evidence_policy_revision.value(),
      row.stop_escalation_stage_id.value(),
      row.provider_contract_ref.provider_contract_role_id.value(),
      row.provider_contract_ref.contract_schema_id.value(),
      row.provider_contract_ref.contract_schema_revision.value(),
  };
}

[[nodiscard]] StopStageParameterKey
stop_stage_parameter_key(const core::ControlDomainDTO &domain,
                         const core::ControlBindingDTO &binding,
                         const core::ControllerTopologyDTO &topology,
                         const core::ControlRouteId &route_id,
                         const core::StopEvidencePolicyDTO &policy,
                         const core::StopEscalationStageDTO &stage,
                         const core::ProviderContractRefDTO &contract) {
  return {
      domain.control_domain_id.value(),
      domain.control_domain_revision.value(),
      binding.control_binding_id.value(),
      binding.control_binding_revision.value(),
      topology.controller_topology_id.value(),
      topology.topology_revision.value(),
      route_id.value(),
      policy.stop_evidence_policy_id.value(),
      policy.stop_evidence_policy_revision.value(),
      stage.stop_escalation_stage_id.value(),
      contract.provider_contract_role_id.value(),
      contract.contract_schema_id.value(),
      contract.contract_schema_revision.value(),
  };
}

template <typename Range, typename Predicate>
[[nodiscard]] const typename Range::value_type *find_one(const Range &values,
                                                         Predicate predicate) {
  const auto iterator =
      std::find_if(values.begin(), values.end(), std::move(predicate));
  return iterator == values.end() ? nullptr : &*iterator;
}

[[nodiscard]] bool
contains_role(const std::vector<core::EndpointRoleId> &values,
              const core::EndpointRoleId &role) {
  return std::binary_search(values.begin(), values.end(), role);
}

[[nodiscard]] bool
contains_activation_set(const std::vector<core::ActivationSetId> &values,
                        const core::ActivationSetId &activation_set_id) {
  return std::binary_search(values.begin(), values.end(), activation_set_id);
}

[[nodiscard]] bool
contains_controller_role(const std::vector<core::ControllerRoleId> &values,
                         const core::ControllerRoleId &role) {
  return std::binary_search(values.begin(), values.end(), role);
}

[[nodiscard]] bool
contains_authority_class(const std::vector<core::StateAuthorityClass> &values,
                         core::StateAuthorityClass authority_class) {
  return std::find(values.begin(), values.end(), authority_class) !=
         values.end();
}

[[nodiscard]] std::uint8_t
granularity_rank(core::ContainmentGranularity granularity) {
  switch (granularity) {
  case core::ContainmentGranularity::kResource:
    return 0U;
  case core::ContainmentGranularity::kControllerSet:
    return 1U;
  case core::ContainmentGranularity::kControlDomain:
    return 2U;
  }
  fail("containment_granularity", core::ProblemKind::unsupported);
}

class LogicalNameRegistry final {
public:
  explicit LogicalNameRegistry(const CompositionQualifiedCellIr &composition) {
    seed(composition.cell_frame().compiled_frame_name);
    seed(composition.flattened_urdf().robot_name);
    for (const auto &occurrence : composition.model_occurrences()) {
      seed(occurrence.compiled_model_name);
      seed(occurrence.compiled_robot_name);
      seed(occurrence.compiled_root_link_name);
    }
    for (const auto &rewrite : composition.symbol_rewrites()) {
      seed(rewrite.compiled_name);
    }
    for (const auto &frame : composition.frames()) {
      std::visit([this](const auto &value) { seed(value.compiled_frame_name); },
                 frame.frame);
    }
    for (const auto &connection : composition.fixed_connections()) {
      seed(connection.compiled_joint_name);
      seed(connection.compiled_parent_link_name);
      seed(connection.compiled_child_link_name);
    }
    for (const auto &coordinate : composition.coordinates()) {
      seed(coordinate.compiled_joint_name);
      if (coordinate.mimic_source_compiled_joint_name.has_value()) {
        seed(*coordinate.mimic_source_compiled_joint_name);
      }
    }
    for (const auto &target : composition.targets()) {
      for (const auto &group : target.model_groups) {
        seed(group.compiled_group_name);
        for (const auto &link : group.expanded_compiled_link_names) {
          seed(link);
        }
        for (const auto &joint : group.expanded_compiled_joint_names) {
          seed(joint);
        }
      }
      for (const auto &frame : target.frames) {
        std::visit(
            [this](const auto &value) { seed(value.compiled_frame_name); },
            frame.frame);
      }
      for (const auto &collision : target.collision_bodies) {
        for (const auto &link : collision.compiled_link_names) {
          seed(link);
        }
      }
    }
  }

  [[nodiscard]] std::string
  make(std::string_view tag,
       const std::vector<std::pair<std::string_view, std::string_view>>
           &fields) {
    const std::string name = detail::make_mf1_generated_name(tag, fields);
    std::string semantic_key(tag);
    for (const auto &[field, value] : fields) {
      semantic_key.push_back('\0');
      semantic_key.append(field);
      semantic_key.push_back('=');
      semantic_key.append(std::to_string(value.size()));
      semantic_key.push_back(':');
      semantic_key.append(value);
    }
    const auto [existing, inserted] =
        generated_names_.try_emplace(name, semantic_key);
    if (!inserted && existing->second != semantic_key) {
      fail(keyed("logical_names", name), core::ProblemKind::duplicate);
    }
    if (names_.contains(name) && inserted) {
      fail(keyed("logical_names", name), core::ProblemKind::duplicate);
    }
    names_.insert(name);
    return name;
  }

private:
  void seed(const std::string &name) {
    if (!name.empty()) {
      names_.insert(name);
    }
  }

  std::set<std::string> names_;
  std::map<std::string, std::string> generated_names_;
};

struct QualifiedIndexes final {
  std::map<PairKey, const QualifiedRuntimeProfile *> runtime_profiles;
  std::map<PairKey, const QualifiedCommandSchema *> command_schemas;
  std::map<PairKey, const QualifiedCapabilityDefinition *>
      capability_definitions;
  std::map<PairKey, const QualifiedControlInterfaceContract *> contracts;
  std::map<PairKey, const QualifiedControllerTopology *> topologies;
  std::map<PairKey, const QualifiedProviderManifest *> manifests;
  std::map<PairKey, const QualifiedStopEvidencePolicy *> stop_policies;
  std::set<PairKey> required_runtime_profiles;
  std::set<PairKey> required_capability_definitions;
  std::set<PairKey> required_contracts;
  std::set<PairKey> required_topologies;
  std::set<PairKey> required_manifests;
  std::set<PairKey> required_stop_policies;
};

[[nodiscard]] QualifiedIndexes build_qualified_indexes(
    const CompositionQualifiedCellIr &composition,
    const RevisionVerifiedDeploymentApplicabilityInputs &deployment_inputs,
    std::span<const QualifiedRuntimeProfile> runtime_profiles,
    std::span<const QualifiedCommandSchema> command_schemas,
    std::span<const QualifiedCapabilityDefinition> capability_definitions,
    std::span<const QualifiedControlInterfaceContract> contracts,
    std::span<const QualifiedControllerTopology> topologies,
    std::span<const QualifiedProviderManifest> manifests,
    std::span<const QualifiedStopEvidencePolicy> stop_policies) {
  QualifiedIndexes result{
      index_exact_span(
          runtime_profiles,
          [](const auto &value) {
            return pair_key(value.value().runtime_profile_id,
                            value.value().runtime_profile_revision);
          },
          "runtime_profiles"),
      index_exact_span(
          command_schemas,
          [](const auto &value) {
            return pair_key(value.value().command_schema_id,
                            value.value().command_schema_revision);
          },
          "command_schemas"),
      index_exact_span(
          capability_definitions,
          [](const auto &value) {
            return pair_key(value.value().capability_id,
                            value.value().capability_definition_revision);
          },
          "capability_definitions"),
      index_exact_span(
          contracts,
          [](const auto &value) {
            return pair_key(value.value().control_interface_contract_id,
                            value.value().control_interface_revision);
          },
          "control_interface_contracts"),
      index_exact_span(
          topologies,
          [](const auto &value) {
            return pair_key(value.value().controller_topology_id,
                            value.value().topology_revision);
          },
          "controller_topologies"),
      index_exact_span(
          manifests,
          [](const auto &value) {
            return pair_key(value.value().provider_manifest_id,
                            value.value().provider_manifest_revision);
          },
          "provider_manifests"),
      index_exact_span(
          stop_policies,
          [](const auto &value) {
            return pair_key(value.value().stop_evidence_policy_id,
                            value.value().stop_evidence_policy_revision);
          },
          "stop_evidence_policies"),
      {},
      {},
      {},
      {},
      {},
      {},
  };

  const auto &graph = composition.graph();
  for (const auto &runtime : graph.runtime_units) {
    result.required_runtime_profiles.insert(
        pair_key(runtime.runtime_profile_id, runtime.runtime_profile_revision));
  }
  for (const auto &retained_policy :
       deployment_inputs.value().retained_policy_records) {
    std::visit(
        [&](const auto &typed_reference) {
          using Reference = std::remove_cvref_t<decltype(typed_reference)>;
          const PairKey key = pair_key(typed_reference.record_id,
                                       typed_reference.record_revision);
          if constexpr (
              std::is_same_v<Reference,
                             core::StopEvidencePolicyCatalogRecordRefDTO>) {
            const auto selected = result.stop_policies.find(key);
            if (selected == result.stop_policies.end() ||
                selected->second->reference() != typed_reference) {
              fail(keyed("retained_policy_records", key.first), core::ProblemKind::stale);
            }
            result.required_stop_policies.insert(key);
          }
        },
        retained_policy);
  }
  for (const auto &domain : graph.control_domains) {
    if (const auto *provider = domain.provider()) {
      result.required_manifests.insert(
          pair_key(provider->provider_manifest_id,
                   provider->provider_manifest_revision));
    } else {
      result.required_topologies.insert(
          pair_key(domain.controller().controller_topology_id,
                   domain.controller().topology_revision));
    }
  }
  for (const auto &binding : graph.control_bindings) {
    result.required_capability_definitions.insert(pair_key(
        binding.capability_id, binding.capability_definition_revision));
    result.required_contracts.insert(
        pair_key(binding.control_interface_contract_id,
                 binding.control_interface_revision));
    result.required_topologies.insert(
        pair_key(binding.controller_topology_id, binding.topology_revision));
    result.required_manifests.insert(pair_key(
        binding.provider_manifest_id, binding.provider_manifest_revision));
    result.required_stop_policies.insert(
        pair_key(binding.stop_evidence_policy_id,
                 binding.stop_evidence_policy_revision));
  }
  for (const auto &component_type : composition.component_types()) {
    for (const auto &target : component_type.value().command_targets) {
      for (const auto &capability : target.capabilities) {
        result.required_capability_definitions.insert(
            pair_key(capability.capability_id,
                     capability.capability_definition_revision));
      }
    }
  }
  for (const auto &binding :
       deployment_inputs.value().capability_provider_bindings) {
    result.required_capability_definitions.insert(pair_key(
        binding.capability_id, binding.capability_definition_revision));
    result.required_manifests.insert(pair_key(
        binding.provider_manifest_id, binding.provider_manifest_revision));
  }
  for (const auto &resource : deployment_inputs.value().external_resources) {
    result.required_manifests.insert(pair_key(
        resource.provider_manifest_id, resource.provider_manifest_revision));
  }
  for (const auto &[unused, command_schema] : result.command_schemas) {
    (void)unused;
    for (const auto &capability :
         command_schema->value().compatible_capabilities) {
      result.required_capability_definitions.insert(pair_key(
          capability.capability_id, capability.capability_definition_revision));
    }
  }

  require_exact_closure(result.runtime_profiles,
                        result.required_runtime_profiles,
                        "runtime_profiles");
  require_exact_closure(result.topologies, result.required_topologies,
                        "controller_topologies");
  require_exact_closure(result.manifests, result.required_manifests,
                        "provider_manifests");

  // Complete selected topology declarations are retained. Their exact
  // contract selectors therefore belong to the required closure even when a
  // deployment binding chooses only a subset of the topology's legal routes.
  for (const auto &topology_key : result.required_topologies) {
    const auto &topology = result.topologies.at(topology_key)->value();
    for (const auto &controller : topology.controllers) {
      for (const auto &claim : controller.control_interface_claims) {
        result.required_contracts.insert(
            pair_key(claim.control_interface_contract_id,
                     claim.control_interface_revision));
      }
    }
    for (const auto &route : topology.legal_routes) {
      result.required_contracts.insert(
          pair_key(route.control_interface_contract_id,
                   route.control_interface_revision));
    }
  }
  for (const auto &manifest_key : result.required_manifests) {
    const auto &manifest = result.manifests.at(manifest_key)->value();
    for (const auto &offer : manifest.offered_capabilities) {
      result.required_capability_definitions.insert(
          pair_key(offer.capability_id, offer.capability_definition_revision));
    }
  }

  require_exact_closure(result.capability_definitions,
                        result.required_capability_definitions,
                        "capability_definitions");
  require_exact_closure(result.contracts, result.required_contracts,
                        "control_interface_contracts");
  require_exact_closure(result.stop_policies, result.required_stop_policies,
                        "stop_evidence_policies");
  return result;
}

[[nodiscard]] const core::RuntimeUnitDTO &
require_runtime_unit(const core::CellGraphDTO &graph,
                     const core::RuntimeUnitId &id) {
  const auto *result = find_one(graph.runtime_units, [&id](const auto &value) {
    return value.runtime_unit_id == id;
  });
  if (result == nullptr) {
    fail(keyed("runtime_units", id), core::ProblemKind::unknown_reference);
  }
  return *result;
}

[[nodiscard]] const core::ControlDomainDTO &
require_domain(const core::CellGraphDTO &graph,
               const core::ControlDomainId &id) {
  const auto *result =
      find_one(graph.control_domains, [&id](const auto &value) {
        return value.control_domain_id == id;
      });
  if (result == nullptr) {
    fail(keyed("control_domains", id), core::ProblemKind::unknown_reference);
  }
  return *result;
}

[[nodiscard]] const core::ControlBindingDTO &
require_binding(const core::CellGraphDTO &graph,
                const core::ControlBindingId &id) {
  const auto *result =
      find_one(graph.control_bindings, [&id](const auto &value) {
        return value.control_binding_id == id;
      });
  if (result == nullptr) {
    fail(keyed("control_bindings", id), core::ProblemKind::unknown_reference);
  }
  return *result;
}

[[nodiscard]] const core::ControllableComponentDTO &
require_component(const core::CellGraphDTO &graph,
                  const core::ControllableComponentId &id) {
  const auto *result =
      find_one(graph.controllable_components, [&id](const auto &value) {
        return value.controllable_component_id == id;
      });
  if (result == nullptr) {
    fail(keyed("controllable_components", id), core::ProblemKind::unknown_reference);
  }
  return *result;
}

[[nodiscard]] const core::ComponentTypeCommandTargetDTO &
require_type_target(const CompositionQualifiedCellIr &composition,
                    const core::ControllableComponentDTO &component,
                    const core::CommandTargetId &id) {
  const auto *type =
      find_one(composition.component_types(), [&component](const auto &value) {
        return value.value().component_type_id == component.component_type_id &&
               value.value().component_type_revision ==
                   component.component_type_revision;
      });
  if (type == nullptr) {
    fail(keyed("controllable_components", component.controllable_component_id) + ".component_type_id", core::ProblemKind::missing);
  }
  const auto *target =
      find_one(type->value().command_targets, [&id](const auto &value) {
        return value.command_target_id == id;
      });
  if (target == nullptr) {
    fail(keyed("controllable_components", component.controllable_component_id) + keyed(".command_targets", id), core::ProblemKind::missing);
  }
  return *target;
}

[[nodiscard]] const CompositionControlBindingCoordinateMap &
require_coordinate_map(const CompositionQualifiedCellIr &composition,
                       const core::ControlBindingDTO &binding) {
  const auto *result = find_one(
      composition.control_binding_coordinate_maps(),
      [&binding](const auto &value) {
        return value.control_binding_id == binding.control_binding_id &&
               value.controllable_component_id ==
                   binding.controllable_component_id &&
               value.command_target_id == binding.command_target_id;
      });
  if (result == nullptr) {
    fail(binding_path(binding) + ".coordinate_map", core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const core::ProviderCapabilityOfferDTO &
require_manifest_offer(const core::ProviderManifestDTO &manifest,
                       const core::CapabilityId &capability_id,
                       const core::CapabilityDefinitionRevision &revision) {
  const auto *offer = find_one(manifest.offered_capabilities,
                               [&capability_id](const auto &value) {
                                 return value.capability_id == capability_id;
                               });
  if (offer == nullptr || offer->capability_definition_revision != revision) {
    fail(keyed("provider_manifests", manifest.provider_manifest_id) + keyed(".offered_capabilities", capability_id), core::ProblemKind::missing);
  }
  return *offer;
}

[[nodiscard]] const core::ProviderContractDeclarationDTO &
require_provider_contract(const core::ProviderManifestDTO &manifest,
                          const core::ProviderContractRefDTO &reference) {
  const auto *declaration =
      find_one(manifest.provider_contracts, [&reference](const auto &value) {
        return value.provider_contract_ref.provider_contract_role_id ==
               reference.provider_contract_role_id;
      });
  if (declaration == nullptr ||
      declaration->provider_contract_ref != reference) {
    fail(keyed("provider_manifests", manifest.provider_manifest_id) + keyed(".provider_contracts", reference.provider_contract_role_id), core::ProblemKind::stale);
  }
  return *declaration;
}

[[nodiscard]] const core::ControllerTopologyControllerDTO &
require_controller(const core::ControllerTopologyDTO &topology,
                   const core::ControllerRoleId &role) {
  const auto *controller =
      find_one(topology.controllers, [&role](const auto &value) {
        return value.controller_role_id == role;
      });
  if (controller == nullptr) {
    fail(keyed("controller_topologies", topology.controller_topology_id) + keyed(".controllers", role), core::ProblemKind::unknown_reference);
  }
  return *controller;
}

[[nodiscard]] const core::ControllerActivationSetDTO &
require_activation_set(const core::ControllerTopologyDTO &topology,
                       const core::ActivationSetId &id) {
  const auto *activation =
      find_one(topology.activation_sets, [&id](const auto &value) {
        return value.activation_set_id == id;
      });
  if (activation == nullptr) {
    fail(keyed("controller_topologies", topology.controller_topology_id) + keyed(".activation_sets", id), core::ProblemKind::unknown_reference);
  }
  return *activation;
}

[[nodiscard]] const core::ControlRouteDTO &
require_route(const core::ControllerTopologyDTO &topology,
              const core::ControlRouteId &id) {
  const auto *route = find_one(topology.legal_routes, [&id](const auto &value) {
    return value.control_route_id == id;
  });
  if (route == nullptr) {
    fail(keyed("controller_topologies", topology.controller_topology_id) + keyed(".legal_routes", id), core::ProblemKind::unknown_reference);
  }
  return *route;
}

[[nodiscard]] const core::ControllerChainEdgeDTO &
require_edge(const core::ControllerTopologyDTO &topology,
             const core::ControllerRoleId &upstream,
             const core::ControllerRoleId &downstream) {
  const auto *edge = find_one(
      topology.chain_edges, [&upstream, &downstream](const auto &value) {
        return value.upstream_controller_role_id == upstream &&
               value.downstream_controller_role_id == downstream;
      });
  if (edge == nullptr) {
    fail(keyed("controller_topologies", topology.controller_topology_id) + ".chain_edges[" + upstream.value() + "," + downstream.value() + "]", core::ProblemKind::missing);
  }
  return *edge;
}

[[nodiscard]] const core::RouteEndpointProjectionDTO &
require_route_projection(const core::ControlBindingDTO &binding,
                         const core::ControlRouteId &route_id) {
  const auto *projection = find_one(binding.route_endpoint_projections,
                                    [&route_id](const auto &value) {
                                      return value.control_route_id == route_id;
                                    });
  if (projection == nullptr) {
    fail(binding_path(binding) + keyed(".route_endpoint_projections", route_id), core::ProblemKind::missing);
  }
  return *projection;
}

void validate_runtime_scale_qualifications(
    const core::ControlBindingDTO &binding) {
  std::optional<core::ControlRouteId> previous_route;
  for (const auto &qualification : binding.runtime_scale_route_qualifications) {
    const auto qualification_path =
        binding_path(binding) + keyed(".runtime_scale_route_qualifications",
                                      qualification.control_route_id);
    if (qualification.control_route_id.empty() ||
        qualification.scaling_domain_id.empty() ||
        qualification.command_endpoint_role_id.empty() ||
        qualification.applied_state_endpoint_role_id.empty() ||
        !std::isfinite(qualification.maximum_slew_per_second) ||
        qualification.maximum_slew_per_second <= 0.0 ||
        qualification.freshness_budget_ns <= 0 ||
        qualification.freshness_budget_ns > 9007199254740991LL) {
      fail(qualification_path, core::ProblemKind::invalid_value);
    }
    if (previous_route.has_value() &&
        qualification.control_route_id <= *previous_route) {
      fail(qualification_path, core::ProblemKind::not_canonical);
    }
    previous_route = qualification.control_route_id;
    if (!std::binary_search(binding.legal_control_route_ids.begin(),
                            binding.legal_control_route_ids.end(),
                            qualification.control_route_id)) {
      fail(qualification_path + ".control_route_id", core::ProblemKind::out_of_range);
    }
    const auto &projection =
        require_route_projection(binding, qualification.control_route_id);
    if (std::count(projection.command_endpoint_role_ids.begin(),
                   projection.command_endpoint_role_ids.end(),
                   qualification.command_endpoint_role_id) != 1) {
      fail(qualification_path + ".command_endpoint_role_id", core::ProblemKind::invalid_value);
    }
    if (std::count(projection.state_endpoint_role_ids.begin(),
                   projection.state_endpoint_role_ids.end(),
                   qualification.applied_state_endpoint_role_id) != 1) {
      fail(qualification_path + ".applied_state_endpoint_role_id", core::ProblemKind::invalid_value);
    }
    switch (qualification.acknowledgement_kind) {
    case core::RuntimeScaleAcknowledgementKind::kAppliedState:
      break;
    default:
      fail(qualification_path + ".acknowledgement_kind", core::ProblemKind::unsupported);
    }
  }
}

[[nodiscard]] std::vector<core::ResourceRoleId>
target_resource_role_order(const core::ComponentTypeCommandTargetDTO &target) {
  std::vector<core::ResourceRoleId> result;
  result.reserve(target.resource_roles.size());
  for (const auto &resource : target.resource_roles) {
    result.push_back(std::visit(
        [](const auto &value) { return value.resource_role_id; }, resource));
  }
  return result;
}

using BoundResourceMap =
    std::map<core::ResourceRoleId, std::vector<core::ResourceId>>;

[[nodiscard]] BoundResourceMap validate_and_index_bound_resources(
    const core::ControlBindingDTO &binding,
    const core::ComponentTypeCommandTargetDTO &target,
    const CompositionControlBindingCoordinateMap &coordinate_map,
    const core::ControlInterfaceContractDTO &contract) {
  const auto target_roles = target_resource_role_order(target);
  if (contract.ordering != target_roles) {
    fail(keyed("control_interface_contracts", binding.control_interface_contract_id) + ".ordering", core::ProblemKind::mismatch);
  }

  BoundResourceMap result;
  std::vector<core::ResourceRoleId> observed_groups;
  std::set<core::ResourceId> resource_ids;
  std::set<core::ResourceRoleId> closed_groups;
  std::optional<core::ResourceRoleId> previous_role;
  for (const auto &resource : binding.resource_bindings) {
    if (!resource_ids.insert(resource.resource_id).second) {
      fail(binding_path(binding) + keyed(".resource_bindings", resource.resource_id), core::ProblemKind::duplicate);
    }
    if (previous_role.has_value() &&
        *previous_role != resource.resource_role_id) {
      closed_groups.insert(*previous_role);
      if (closed_groups.contains(resource.resource_role_id)) {
        fail(binding_path(binding) + keyed(".resource_bindings", resource.resource_id), core::ProblemKind::not_canonical);
      }
    }
    auto [iterator, inserted] = result.try_emplace(resource.resource_role_id);
    if (inserted) {
      observed_groups.push_back(resource.resource_role_id);
    }
    iterator->second.push_back(resource.resource_id);
    previous_role = resource.resource_role_id;
  }
  if (observed_groups != target_roles || result.size() != target_roles.size()) {
    fail(binding_path(binding) + ".resource_bindings", core::ProblemKind::mismatch);
  }
  for (const auto &role : target_roles) {
    if (result.at(role).empty()) {
      fail(binding_path(binding) + keyed(".resource_bindings", role), core::ProblemKind::empty);
    }
  }

  if (coordinate_map.resources.size() != binding.resource_bindings.size()) {
    fail(binding_path(binding) + ".resource_bindings", core::ProblemKind::mismatch);
  }
  for (std::size_t index = 0; index < binding.resource_bindings.size();
       ++index) {
    const auto &authored = binding.resource_bindings[index];
    const auto &composed = coordinate_map.resources[index];
    if (authored.resource_role_id != composed.resource_role_id ||
        authored.resource_id != composed.resource_id) {
      fail(binding_path(binding) + ".resource_bindings[" + std::to_string(index) + "]", core::ProblemKind::not_canonical);
    }
  }
  return result;
}

[[nodiscard]] std::vector<const core::ResourceInterfaceClaimDTO *>
claims_for_role(const std::vector<core::ResourceInterfaceClaimDTO> &claims,
                const core::ResourceRoleId &role) {
  std::vector<const core::ResourceInterfaceClaimDTO *> result;
  for (const auto &claim : claims) {
    if (claim.resource_role_id == role) {
      result.push_back(&claim);
    }
  }
  return result;
}

[[nodiscard]] std::size_t
preflight_expansion(const std::vector<core::ResourceInterfaceClaimDTO> &claims,
                    const std::vector<core::ResourceRoleId> &ordering,
                    const BoundResourceMap &resources, std::size_t maximum,
                    const std::string &path) {
  std::size_t total = 0U;
  for (const auto &role : ordering) {
    const auto interfaces = claims_for_role(claims, role);
    if (interfaces.empty()) {
      continue;
    }
    const auto found = resources.find(role);
    if (found == resources.end()) {
      fail(path + keyed("", role), core::ProblemKind::unknown_reference);
    }
    const std::size_t rows =
        checked_product(found->second.size(), interfaces.size(), maximum, path);
    checked_add(total, rows, maximum, path);
  }
  return total;
}

[[nodiscard]] std::vector<ExpandedControlInterfaceClaim>
expand_claims(const core::CellId &cell_id,
              const core::ControlBindingDTO &binding,
              const std::vector<core::ResourceInterfaceClaimDTO> &claims,
              const std::vector<core::ResourceRoleId> &ordering,
              const BoundResourceMap &resources, std::string_view direction,
              std::size_t maximum, LogicalNameRegistry &names) {
  const std::size_t total =
      preflight_expansion(claims, ordering, resources, maximum,
                          keyed("control_interface_contracts",
                                binding.control_interface_contract_id) +
                              "." + std::string(direction) + "_interfaces");
  std::vector<ExpandedControlInterfaceClaim> result;
  result.reserve(total);
  for (const auto &role : ordering) {
    const auto interfaces = claims_for_role(claims, role);
    if (interfaces.empty()) {
      continue;
    }
    const auto &bound_resources = resources.at(role);
    for (const auto &resource_id : bound_resources) {
      for (const auto *interface : interfaces) {
        result.push_back({
            role,
            resource_id,
            interface->interface_name,
            names.make(
                "interface",
                {{"cell_id", cell_id.value()},
                 {"kind", "interface"},
                 {"control_binding_id", binding.control_binding_id.value()},
                 {"control_binding_revision",
                  binding.control_binding_revision.value()},
                 {"direction", direction},
                 {"resource_role_id", role.value()},
                 {"resource_id", resource_id.value()},
                 {"interface_name", interface->interface_name}}),
        });
      }
    }
  }
  return result;
}

[[nodiscard]] std::vector<ExpandedControlInterfaceClaim>
project_topology_interfaces(
    const core::CellId &cell_id, const core::ControlBindingDTO &binding,
    const std::vector<core::ResourceInterfaceClaimDTO> &claims,
    const std::vector<core::ResourceRoleId> &ordering,
    const BoundResourceMap &resources, std::string_view direction,
    const std::string &path, LogicalNameRegistry &names) {
  const auto total = preflight_expansion(
      claims, ordering, resources, kMaxCellLogicalApplicabilityRows, path);
  std::vector<ExpandedControlInterfaceClaim> result;
  result.reserve(total);
  for (const auto &role : ordering) {
    const auto interfaces = claims_for_role(claims, role);
    if (interfaces.empty()) {
      continue;
    }
    for (const auto &resource_id : resources.at(role)) {
      for (const auto *interface : interfaces) {
        result.push_back({
            role,
            resource_id,
            interface->interface_name,
            names.make(
                "interface",
                {{"cell_id", cell_id.value()},
                 {"kind", "interface"},
                 {"control_binding_id", binding.control_binding_id.value()},
                 {"control_binding_revision",
                  binding.control_binding_revision.value()},
                 {"direction", direction},
                 {"resource_role_id", role.value()},
                 {"resource_id", resource_id.value()},
                 {"interface_name", interface->interface_name}}),
        });
      }
    }
  }
  return result;
}

[[nodiscard]] std::set<core::EndpointRoleId>
provider_manifest_endpoint_inventory(
    const core::ProviderManifestDTO &manifest) {
  std::set<core::EndpointRoleId> result;
  for (const auto &offer : manifest.offered_capabilities) {
    result.insert(offer.required_endpoint_role_ids.begin(),
                  offer.required_endpoint_role_ids.end());
  }
  for (const auto &contract : manifest.provider_contracts) {
    if (contract.stop_command_support.has_value()) {
      const auto &roles =
          contract.stop_command_support->command_endpoint_role_ids;
      result.insert(roles.begin(), roles.end());
    }
    if (contract.stop_evidence_support.has_value()) {
      const auto &roles =
          contract.stop_evidence_support->evidence_endpoint_role_ids;
      result.insert(roles.begin(), roles.end());
    }
  }
  return result;
}

void qualify_provider_instances(
    const core::CellGraphDTO &graph,
    const core::DeploymentApplicabilityInputsDTO &inputs) {
  using Selection =
      std::pair<core::ProviderManifestId, core::ProviderManifestRevision>;
  std::map<core::ProviderInstanceId, Selection> selections;
  const auto register_selection =
      [&selections](const core::ProviderInstanceId &instance,
                    const core::ProviderManifestId &manifest,
                    const core::ProviderManifestRevision &revision) {
        const Selection selection{manifest, revision};
        const auto [iterator, inserted] =
            selections.emplace(instance, selection);
        if (!inserted && iterator->second != selection) {
          fail(keyed("provider_instances", instance), core::ProblemKind::ambiguous_reference);
        }
      };

  for (const auto &binding : graph.control_bindings) {
    register_selection(binding.provider_instance_id,
                       binding.provider_manifest_id,
                       binding.provider_manifest_revision);
  }
  for (const auto &binding : inputs.capability_provider_bindings) {
    register_selection(binding.provider_instance_id,
                       binding.provider_manifest_id,
                       binding.provider_manifest_revision);
  }
  for (const auto &resource : inputs.external_resources) {
    register_selection(resource.provider_instance_id,
                       resource.provider_manifest_id,
                       resource.provider_manifest_revision);
  }
}

[[nodiscard]] std::optional<core::SiteOverlayRefDTO> qualify_selected_overlay(
    const core::DeploymentApplicabilityInputsDTO &inputs,
    const QualifiedSelectedSiteOverlay &selected_site_overlay) {
  if (!inputs.site_overlay_ref.has_value()) {
    if (selected_site_overlay.has_selection()) {
      fail("selected_site_overlay", core::ProblemKind::not_allowed);
    }
    if (!inputs.external_resources.empty()) {
      fail("site_overlay_ref", core::ProblemKind::missing);
    }
    return std::nullopt;
  }
  if (!selected_site_overlay.has_selection() ||
      selected_site_overlay.reference() == nullptr) {
    fail("selected_site_overlay", core::ProblemKind::missing);
  }
  if (*selected_site_overlay.reference() != *inputs.site_overlay_ref) {
    fail("selected_site_overlay", core::ProblemKind::mismatch);
  }

  const auto keys = selected_site_overlay.external_resource_keys();
  for (const auto &resource : inputs.external_resources) {
    const auto iterator =
        std::find_if(keys.begin(), keys.end(), [&resource](const auto &key) {
          return key.site_overlay_value_ref ==
                     resource.site_overlay_value_ref &&
                 key.resource_kind == resource.resource_kind;
        });
    if (iterator == keys.end()) {
      fail(keyed("external_resources", resource.external_resource_alias) + ".site_overlay_value_ref", core::ProblemKind::unknown_reference);
    }
  }
  return inputs.site_overlay_ref;
}

struct BindingContext final {
  const core::ControlBindingDTO *binding;
  const core::ControlDomainDTO *domain;
  const CompositionControlBindingCoordinateMap *coordinate_map;
  const QualifiedCapabilityDefinition *capability;
  const QualifiedControlInterfaceContract *contract;
  const QualifiedControllerTopology *topology;
  const QualifiedProviderManifest *manifest;
  const core::ProviderCapabilityOfferDTO *offer;
  const QualifiedStopEvidencePolicy *stop_policy;
  BoundResourceMap resources;
  std::optional<core::GripperActuationKind> gripper_actuation_kind;
  std::optional<LogicalBindingInterfaceTemplate> interface_template;
};

struct QualifiedStopDependencies final {
  std::map<PairKey, const BuildQualifiedValueSchemaEntry *> value_schemas;
  std::map<PairKey, const QualifiedCommissioningEvidenceRef *>
      commissioning_evidence_refs;
  std::map<StopStageParameterKey, const core::StopStageParametersDTO *>
      stage_parameters;
  std::set<StopStageParameterKey> used_stage_parameters;
  std::set<PairKey> used_commissioning_rows;
  // The authored rows, to name a refused row by its position.
  std::span<const core::StopStageParametersDTO> stage_parameter_rows;
};

[[nodiscard]] std::string
stage_parameter_path(const QualifiedStopDependencies &dependencies,
                     const core::StopStageParametersDTO &row) {
  return "stop_stage_parameters[" +
         std::to_string(&row - dependencies.stage_parameter_rows.data()) + "]";
}

[[nodiscard]] std::string
first_unused_stage_parameter_path(const QualifiedStopDependencies &dependencies) {
  for (const auto &row : dependencies.stage_parameter_rows) {
    if (!dependencies.used_stage_parameters.contains(
            stop_stage_parameter_key(row))) {
      return stage_parameter_path(dependencies, row);
    }
  }
  return "stop_stage_parameters";
}

[[nodiscard]] std::string first_unused_commissioned_path(
    const QualifiedStopDependencies &dependencies,
    const core::DeploymentApplicabilityInputsDTO &inputs) {
  for (const auto &row : inputs.commissioned_stop_interfaces) {
    if (!dependencies.used_commissioning_rows.contains(
            pair_key(row.commissioned_stop_interface_id,
                     row.commissioned_stop_interface_revision))) {
      return keyed("commissioned_stop_interfaces",
                   row.commissioned_stop_interface_id);
    }
  }
  return "commissioned_stop_interfaces";
}

[[nodiscard]] std::string
stage_path(const BindingContext &context,
           const core::StopEscalationStageId &stage_id) {
  return keyed("stop_evidence_policies",
               context.stop_policy->value().stop_evidence_policy_id) +
         keyed(".escalation_stages", stage_id);
}

[[nodiscard]] QualifiedStopDependencies qualify_stop_dependencies(
    const std::vector<BindingContext> &bindings,
    const core::DeploymentApplicabilityInputsDTO &inputs,
    std::span<const BuildQualifiedValueSchemaEntry> value_schemas,
    std::span<const QualifiedCommissioningEvidenceRef>
        commissioning_evidence_refs) {
  QualifiedStopDependencies result;
  result.stage_parameter_rows = inputs.stop_stage_parameters;
  result.value_schemas = index_exact_span(
      value_schemas,
      [](const BuildQualifiedValueSchemaEntry &value) {
        return pair_key(value.schema_id(), value.schema_revision());
      },
      "value_schemas");

  std::set<PairKey> required_value_schemas;
  const auto select_contract_schema =
      [&required_value_schemas](const core::ProviderContractRefDTO &contract) {
        required_value_schemas.insert(pair_key(
            contract.contract_schema_id, contract.contract_schema_revision));
      };
  for (const auto &context : bindings) {
    const auto &policy = context.stop_policy->value();
    for (const auto &stage : policy.escalation_stages) {
      if (stage.containment_command.provider_contract_ref.has_value()) {
        select_contract_schema(
            *stage.containment_command.provider_contract_ref);
      }
      for (const auto &requirement : stage.evidence_requirements) {
        if (requirement.provider_contract_ref.has_value()) {
          select_contract_schema(*requirement.provider_contract_ref);
        }
      }
    }
  }
  for (const auto &row : inputs.stop_stage_parameters) {
    select_contract_schema(row.provider_contract_ref);
    if (!result.stage_parameters.emplace(stop_stage_parameter_key(row), &row)
             .second) {
      fail(stage_parameter_path(result, row), core::ProblemKind::duplicate);
    }
  }
  require_exact_closure(result.value_schemas, required_value_schemas,
                        "value_schemas");

  result.commissioning_evidence_refs = index_exact_span(
      commissioning_evidence_refs,
      [](const QualifiedCommissioningEvidenceRef &value) {
        return pair_key(value.commissioned_stop_interface_id(),
                        value.commissioned_stop_interface_revision());
      },
      "commissioning_evidence_refs");
  std::set<PairKey> required_commissioning_refs;
  std::set<core::CommissionedStopInterfaceId> commissioned_ids;
  std::map<core::ControlDomainId, core::RetainedArtifactRefDTO>
      commissioning_package_by_domain;
  for (const auto &row : inputs.commissioned_stop_interfaces) {
    if (!commissioned_ids.insert(row.commissioned_stop_interface_id).second) {
      fail(keyed("commissioned_stop_interfaces", row.commissioned_stop_interface_id), core::ProblemKind::duplicate);
    }
    const PairKey key = pair_key(row.commissioned_stop_interface_id,
                                 row.commissioned_stop_interface_revision);
    required_commissioning_refs.insert(key);
    const auto [package, inserted] = commissioning_package_by_domain.emplace(
        row.control_domain_id, row.commissioning_evidence_artifact_ref);
    if (!inserted &&
        package->second != row.commissioning_evidence_artifact_ref) {
      fail(keyed("commissioned_stop_interfaces", row.commissioned_stop_interface_id) + ".commissioning_evidence_artifact_ref", core::ProblemKind::mismatch);
    }
    const auto found = result.commissioning_evidence_refs.find(key);
    if (found != result.commissioning_evidence_refs.end() &&
        found->second->artifact_ref() !=
            row.commissioning_evidence_artifact_ref) {
      fail(keyed("commissioned_stop_interfaces", row.commissioned_stop_interface_id) + ".commissioning_evidence_artifact_ref", core::ProblemKind::mismatch);
    }
  }
  require_exact_closure(result.commissioning_evidence_refs,
                        required_commissioning_refs,
                        "commissioning_evidence_refs");
  return result;
}

void require_target_capability(
    const core::ComponentTypeCommandTargetDTO &target,
    const core::CapabilityId &capability_id,
    const core::CapabilityDefinitionRevision &revision) {
  const auto *selected =
      find_one(target.capabilities, [&capability_id](const auto &value) {
        return value.capability_id == capability_id;
      });
  if (selected == nullptr ||
      selected->capability_definition_revision != revision) {
    fail(keyed("command_targets", target.command_target_id) + keyed(".capabilities", capability_id), core::ProblemKind::missing);
  }
}

[[nodiscard]] std::optional<core::GripperActuationKind>
qualify_gripper_actuation_kind(
    const core::CellGraphDTO &graph, const core::ControlBindingDTO &binding,
    const CompositionControlBindingCoordinateMap &coordinate_map) {
  const bool model_backed = std::any_of(
      coordinate_map.resources.begin(), coordinate_map.resources.end(),
      [](const auto &resource) { return !resource.coordinates.empty(); });
  if (!model_backed) {
    // Generic component-local and archival subjects retain their old floor.
    return std::nullopt;
  }
  return detail::classify_ros_gripper_actuation_kind(
      graph, binding, std::span(&coordinate_map, 1U));
}

[[nodiscard]] std::vector<BindingContext>
qualify_binding_contexts(const CompositionQualifiedCellIr &composition,
                         const QualifiedIndexes &indexes) {
  const auto &graph = composition.graph();
  std::vector<BindingContext> result;
  result.reserve(graph.control_bindings.size());

  for (const auto &binding : graph.control_bindings) {
    const auto &domain = require_domain(graph, binding.control_domain_id);
    if (domain.provider() ||
        binding.controller_topology_id !=
            domain.controller().controller_topology_id ||
        binding.topology_revision != domain.controller().topology_revision) {
      fail(binding_path(binding) + ".controller_topology_id", core::ProblemKind::stale);
    }

    const auto &component =
        require_component(graph, binding.controllable_component_id);
    const auto &type_target =
        require_type_target(composition, component, binding.command_target_id);
    require_target_capability(type_target, binding.capability_id,
                              binding.capability_definition_revision);
    const auto &coordinate_map = require_coordinate_map(composition, binding);

    const auto &capability = *indexes.capability_definitions.at(pair_key(
        binding.capability_id, binding.capability_definition_revision));
    if (capability.value().scope != core::CapabilityScope::kTargetBinding ||
        capability.value().provider_binding_kind !=
            core::CapabilityProviderBindingKind::kControlBinding) {
      fail(binding_path(binding) + ".capability_id", core::ProblemKind::invalid_value);
    }

    const auto &contract =
        *indexes.contracts.at(pair_key(binding.control_interface_contract_id,
                                       binding.control_interface_revision));
    if (contract.value().command_interfaces.empty()) {
      fail(keyed("control_interface_contracts", binding.control_interface_contract_id) + ".command_interfaces", core::ProblemKind::empty);
    }
    const auto &topology = *indexes.topologies.at(
        pair_key(binding.controller_topology_id, binding.topology_revision));
    validate_runtime_scale_qualifications(binding);
    const auto &manifest = *indexes.manifests.at(pair_key(
        binding.provider_manifest_id, binding.provider_manifest_revision));
    const auto &offer =
        require_manifest_offer(manifest.value(), binding.capability_id,
                               binding.capability_definition_revision);
    const auto &stop_policy = *indexes.stop_policies.at(
        pair_key(binding.stop_evidence_policy_id,
                 binding.stop_evidence_policy_revision));

    if (binding.containment_granularity !=
        stop_policy.value().containment_granularity) {
      fail(binding_path(binding) + ".containment_granularity", core::ProblemKind::mismatch);
    }
    if (granularity_rank(binding.containment_granularity) <
        granularity_rank(domain.containment_granularity)) {
      fail(binding_path(binding) + ".containment_granularity", core::ProblemKind::invalid_value);
    }

    BoundResourceMap resources = validate_and_index_bound_resources(
        binding, type_target, coordinate_map, contract.value());
    result.push_back({&binding, &domain, &coordinate_map, &capability,
                      &contract, &topology, &manifest, &offer, &stop_policy,
                      std::move(resources),
                      qualify_gripper_actuation_kind(graph, binding, coordinate_map),
                      std::nullopt});
  }
  return result;
}

void materialize_binding_interfaces(const core::CellId &cell_id,
                                    std::vector<BindingContext> &bindings,
                                    LogicalNameRegistry &names,
                                    std::size_t &logical_rows) {
  for (auto &context : bindings) {
    const auto &binding = *context.binding;
    const auto &contract = context.contract->value();
    auto command_claims =
        expand_claims(cell_id, binding, contract.command_interfaces,
                      contract.ordering, context.resources, "command",
                      kMaxExpandedControlInterfaceClaimsPerDirection, names);
    auto state_claims =
        expand_claims(cell_id, binding, contract.state_interfaces,
                      contract.ordering, context.resources, "state",
                      kMaxExpandedControlInterfaceClaimsPerDirection, names);
    context.interface_template.emplace(LogicalBindingInterfaceTemplate{
        binding.control_binding_id, binding.control_binding_revision,
        binding.control_interface_contract_id,
        binding.control_interface_revision, std::move(command_claims),
        std::move(state_claims)});
    checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                "$");
  }
}

[[nodiscard]] std::size_t matching_claimed_direction_count(
    const core::ControllerTopologyControllerDTO &controller,
    const core::ControlBindingDTO &binding) {
  std::size_t result = 0U;
  for (const auto &claim : controller.control_interface_claims) {
    if (claim.control_interface_contract_id ==
            binding.control_interface_contract_id &&
        claim.control_interface_revision ==
            binding.control_interface_revision) {
      checked_add(result, claim.claimed_directions.size(),
                  kMaxCellLogicalApplicabilityRows,
                  keyed("controllers", controller.controller_role_id) +
                      ".control_interface_claims");
    }
  }
  return result;
}

void preflight_stop_rows(const BindingContext &context,
                         const core::ControlRouteDTO &route,
                         detail::ApplicabilityOutputBudget &budget) {
  const auto &policy = context.stop_policy->value();
  budget.charge_logical_rows(1U);
  if (policy.disposition == core::StopEvidenceDisposition::kNotStoppable) {
    return;
  }
  if (policy.escalation_stages.empty()) {
    fail(keyed("stop_evidence_policies", policy.stop_evidence_policy_id) + ".escalation_stages", core::ProblemKind::empty);
  }

  budget.charge_logical_rows(policy.escalation_stages.size());
  for (const auto &stage : policy.escalation_stages) {
    budget.charge_logical_rows(stage.evidence_requirements.size());
    if (stage.containment_command.provider_contract_ref.has_value()) {
      budget.charge_logical_rows(1U);
      const auto &contract = require_provider_contract(
          context.manifest->value(),
          *stage.containment_command.provider_contract_ref);
      if (!contract.stop_command_support.has_value()) {
        fail(keyed("provider_manifests", context.manifest->value().provider_manifest_id) + keyed(".provider_contracts", stage.containment_command.provider_contract_ref->provider_contract_role_id) + ".stop_command_support", core::ProblemKind::unsupported);
      }
      if (!contract.stop_command_support->command_endpoint_role_ids.empty()) {
        budget.charge_logical_rows(1U);
      }
    }
    if (stage.stage_kind ==
        core::StopEscalationStageKind::kSafetySystemRequest) {
      budget.charge_logical_rows(1U);
    }

    for (const auto &requirement : stage.evidence_requirements) {
      budget.charge_logical_rows(
          requirement.source_requirement.allowed_authority_classes.size());
      if (requirement.source_requirement.source_kind ==
              core::StopEvidenceSourceKind::kProviderEvidence &&
          requirement.source_requirement.endpoint_role_id.has_value()) {
        budget.charge_logical_rows(1U);
      }
      if (requirement.source_requirement.source_kind ==
          core::StopEvidenceSourceKind::kBindingStateAuthority) {
        budget.charge_logical_rows(1U);
      }
    }

    budget.charge_logical_rows(route.compatible_activation_set_ids.size());
    for (const auto &activation_set_id : route.compatible_activation_set_ids) {
      switch (stage.containment_granularity) {
      case core::ContainmentGranularity::kResource:
        budget.charge_logical_rows(context.binding->resource_bindings.size());
        break;
      case core::ContainmentGranularity::kControllerSet: {
        const auto &activation = require_activation_set(
            context.topology->value(), activation_set_id);
        budget.charge_logical_rows(
            activation.active_controller_role_ids.size());
        budget.charge_logical_rows(
            activation.active_controller_role_ids.size());
        break;
      }
      case core::ContainmentGranularity::kControlDomain:
        break;
      }
    }
  }
}

[[nodiscard]] detail::ApplicabilityOutputCardinality
preflight_applicability_output(
    const std::vector<BindingContext> &bindings,
    const core::DeploymentApplicabilityInputsDTO &inputs) {
  detail::ApplicabilityOutputBudget budget;
  using ControllerKey =
      std::pair<core::ControlDomainId, core::ControllerRoleId>;
  std::set<ControllerKey> controllers;

  for (const auto &context : bindings) {
    const auto &binding = *context.binding;
    const auto &contract = context.contract->value();
    const auto contract_path = keyed("control_interface_contracts",
                                     binding.control_interface_contract_id);
    const auto command_rows = preflight_expansion(
        contract.command_interfaces, contract.ordering, context.resources,
        kMaxExpandedControlInterfaceClaimsPerDirection,
        contract_path + ".command_interfaces");
    const auto state_rows = preflight_expansion(
        contract.state_interfaces, contract.ordering, context.resources,
        kMaxExpandedControlInterfaceClaimsPerDirection,
        contract_path + ".state_interfaces");
    budget.charge_binding_directions(command_rows, state_rows);
    budget.charge_logical_rows(1U);

    const auto &topology = context.topology->value();
    for (const auto &route_id : binding.legal_control_route_ids) {
      const auto &route = require_route(topology, route_id);
      const auto &endpoint_projection =
          require_route_projection(binding, route_id);
      std::set<core::EndpointRoleId> endpoint_roles;
      endpoint_roles.insert(
          endpoint_projection.command_endpoint_role_ids.begin(),
          endpoint_projection.command_endpoint_role_ids.end());
      endpoint_roles.insert(endpoint_projection.state_endpoint_role_ids.begin(),
                            endpoint_projection.state_endpoint_role_ids.end());

      budget.charge_logical_rows(1U);
      budget.charge_logical_rows(route.ordered_controller_role_ids.size());
      budget.charge_logical_rows(route.ordered_controller_role_ids.size());
      budget.charge_logical_rows(route.compatible_activation_set_ids.size());
      if (route.ordered_controller_role_ids.size() > 1U) {
        budget.charge_logical_rows(route.ordered_controller_role_ids.size() -
                                   1U);
      }
      budget.charge_logical_rows(endpoint_roles.size());

      for (const auto &activation_set_id :
           route.compatible_activation_set_ids) {
        const auto &activation =
            require_activation_set(topology, activation_set_id);
        for (const auto &role : activation.active_controller_role_ids) {
          const auto &controller = require_controller(topology, role);
          if (controllers.insert({context.domain->control_domain_id, role})
                  .second) {
            budget.charge_logical_rows(1U);
          }
          budget.charge_logical_rows(1U);
          budget.charge_logical_rows(
              matching_claimed_direction_count(controller, binding));
          budget.charge_logical_rows(preflight_expansion(
              controller.exported_reference_interfaces, contract.ordering,
              context.resources, kMaxCellLogicalApplicabilityRows,
              keyed("controllers", role) + ".exported_reference_interfaces"));
          budget.charge_logical_rows(preflight_expansion(
              controller.exported_state_interfaces, contract.ordering,
              context.resources, kMaxCellLogicalApplicabilityRows,
              keyed("controllers", role) + ".exported_state_interfaces"));
        }
      }
      preflight_stop_rows(context, route, budget);
    }
  }

  budget.charge_logical_rows(bindings.size());
  budget.charge_logical_rows(inputs.capability_provider_bindings.size());
  budget.charge_logical_rows(inputs.external_resources.size());
  budget.charge_logical_rows(inputs.stop_stage_parameters.size());
  budget.charge_logical_rows(inputs.commissioned_stop_interfaces.size());
  for (const auto &binding : inputs.capability_provider_bindings) {
    budget.charge_logical_rows(binding.endpoint_bindings.size());
  }
  return budget.cardinality();
}

void qualify_desired_configurations(
    const core::CellGraphDTO &graph,
    const core::DeploymentApplicabilityInputsDTO &inputs,
    const QualifiedIndexes &indexes) {
  std::map<core::ControlDomainId, const core::DesiredControlConfigurationDTO *>
      desired_by_domain;
  for (const auto &desired : inputs.desired_control_configurations) {
    if (!desired_by_domain.emplace(desired.control_domain_id, &desired)
             .second) {
      fail(keyed("desired_control_configurations", desired.control_domain_id), core::ProblemKind::duplicate);
    }
  }
  const auto controller_domains = static_cast<std::size_t>(std::count_if(
      graph.control_domains.begin(), graph.control_domains.end(),
      [](const auto &domain) { return domain.provider() == nullptr; }));
  if (desired_by_domain.size() != controller_domains) {
    fail("desired_control_configurations", core::ProblemKind::cardinality);
  }

  for (const auto &domain : graph.control_domains) {
    if (domain.provider()) {
      if (desired_by_domain.contains(domain.control_domain_id))
        fail(keyed("desired_control_configurations", domain.control_domain_id), core::ProblemKind::not_allowed);
      continue;
    }
    const auto found = desired_by_domain.find(domain.control_domain_id);
    if (found == desired_by_domain.end()) {
      fail(keyed("desired_control_configurations", domain.control_domain_id), core::ProblemKind::missing);
    }
    const auto &desired = *found->second;
    if (desired.control_domain_revision != domain.control_domain_revision ||
        desired.controller_topology_id != domain.controller().controller_topology_id ||
        desired.topology_revision != domain.controller().topology_revision) {
      fail(keyed("desired_control_configurations", domain.control_domain_id), core::ProblemKind::stale);
    }
    const auto &topology = indexes.topologies
                               .at(pair_key(domain.controller().controller_topology_id,
                                            domain.controller().topology_revision))
                               ->value();
    (void)require_activation_set(topology, desired.activation_set_id);

    std::map<core::ControlBindingId,
             const core::DesiredControlBindingRouteDTO *>
        desired_routes;
    for (const auto &route : desired.binding_routes) {
      if (!desired_routes.emplace(route.control_binding_id, &route).second) {
        fail(keyed("desired_control_configurations", desired.control_domain_id) + keyed(".binding_routes", route.control_binding_id), core::ProblemKind::duplicate);
      }
    }
    std::size_t domain_binding_count = 0U;
    for (const auto &binding : graph.control_bindings) {
      if (binding.control_domain_id != domain.control_domain_id) {
        continue;
      }
      ++domain_binding_count;
      const auto route_found = desired_routes.find(binding.control_binding_id);
      if (route_found == desired_routes.end()) {
        fail(keyed("desired_control_configurations", desired.control_domain_id) + keyed(".binding_routes", binding.control_binding_id), core::ProblemKind::missing);
      }
      const auto &desired_route = *route_found->second;
      if (desired_route.control_binding_revision !=
          binding.control_binding_revision) {
        fail(keyed("desired_control_configurations", desired.control_domain_id) + keyed(".binding_routes", binding.control_binding_id) + ".control_binding_revision", core::ProblemKind::stale);
      }
      if (!std::binary_search(binding.legal_control_route_ids.begin(),
                              binding.legal_control_route_ids.end(),
                              desired_route.control_route_id)) {
        fail(keyed("desired_control_configurations", desired.control_domain_id) + keyed(".binding_routes", binding.control_binding_id) + ".control_route_id", core::ProblemKind::out_of_range);
      }
      const auto &route =
          require_route(topology, desired_route.control_route_id);
      if (!contains_activation_set(route.compatible_activation_set_ids,
                                   desired.activation_set_id)) {
        fail(keyed("desired_control_configurations", desired.control_domain_id) + ".activation_set_id", core::ProblemKind::mismatch);
      }
    }
    if (desired_routes.size() != domain_binding_count) {
      fail(keyed("desired_control_configurations", desired.control_domain_id) + ".binding_routes", core::ProblemKind::unknown_reference);
    }
  }
}

struct ControllerAndRouteResult final {
  std::vector<LogicalControllerTemplate> controllers;
  std::vector<LogicalControlRouteTemplate> routes;
};

[[nodiscard]] std::vector<core::ControllerChainEdgeRefDTO>
route_path_edges(const core::ControllerTopologyDTO &topology,
                 const core::ControlRouteDTO &route,
                 const BoundResourceMap &resources) {
  std::vector<core::ControllerChainEdgeRefDTO> result;
  if (route.ordered_controller_role_ids.size() < 2U) {
    return result;
  }
  result.reserve(route.ordered_controller_role_ids.size() - 1U);
  for (std::size_t index = 1U; index < route.ordered_controller_role_ids.size();
       ++index) {
    const auto &upstream = route.ordered_controller_role_ids[index - 1U];
    const auto &downstream = route.ordered_controller_role_ids[index];
    const auto &edge = require_edge(topology, upstream, downstream);
    bool has_binding_reference = false;
    for (const auto &claim : edge.reference_interfaces) {
      has_binding_reference |= resources.contains(claim.resource_role_id);
    }
    if (!has_binding_reference) {
      fail(keyed("controller_topologies", topology.controller_topology_id) + ".chain_edges[" + upstream.value() + "," + downstream.value() + "].reference_interfaces", core::ProblemKind::missing);
    }
    result.push_back({upstream, downstream});
  }
  return result;
}

[[nodiscard]] LogicalControllerBindingProjection make_controller_projection(
    const core::CellId &cell_id, const BindingContext &context,
    const core::ControlRouteId &route_id,
    const core::ActivationSetId &activation_set_id,
    const core::ControllerTopologyControllerDTO &controller,
    LogicalNameRegistry &names, std::size_t &logical_rows) {
  LogicalControllerBindingProjection result{
      context.binding->control_binding_id,
      context.binding->control_binding_revision,
      route_id,
      activation_set_id,
      {},
      {},
      {},
  };
  for (const auto &claim : controller.control_interface_claims) {
    if (claim.control_interface_contract_id !=
            context.binding->control_interface_contract_id ||
        claim.control_interface_revision !=
            context.binding->control_interface_revision) {
      continue;
    }
    for (const auto direction : claim.claimed_directions) {
      result.claimed_directions.push_back(direction);
    }
  }
  result.exported_reference_interfaces = project_topology_interfaces(
      cell_id, *context.binding, controller.exported_reference_interfaces,
      context.contract->value().ordering, context.resources, "command",
      keyed("controllers", controller.controller_role_id) +
          ".exported_reference_interfaces",
      names);
  result.exported_state_interfaces = project_topology_interfaces(
      cell_id, *context.binding, controller.exported_state_interfaces,
      context.contract->value().ordering, context.resources, "state",
      keyed("controllers", controller.controller_role_id) +
          ".exported_state_interfaces",
      names);

  checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
              "$");
  checked_add(logical_rows, result.claimed_directions.size(),
              kMaxCellLogicalApplicabilityRows,
              "$");
  checked_add(logical_rows, result.exported_reference_interfaces.size(),
              kMaxCellLogicalApplicabilityRows,
              "$");
  checked_add(logical_rows, result.exported_state_interfaces.size(),
              kMaxCellLogicalApplicabilityRows,
              "$");
  return result;
}

[[nodiscard]] ControllerAndRouteResult qualify_controllers_and_routes(
    const core::CellId &cell_id, const std::vector<BindingContext> &bindings,
    LogicalNameRegistry &names, std::size_t &logical_rows) {
  using ControllerKey =
      std::pair<core::ControlDomainId, core::ControllerRoleId>;
  std::map<ControllerKey, LogicalControllerTemplate> controller_map;
  std::vector<LogicalControlRouteTemplate> routes;

  for (const auto &context : bindings) {
    const auto &binding = *context.binding;
    const auto &topology = context.topology->value();
    if (binding.legal_control_route_ids.size() !=
        binding.route_endpoint_projections.size()) {
      fail(binding_path(binding) + ".route_endpoint_projections", core::ProblemKind::cardinality);
    }

    std::set<core::ControlRouteId> projected_route_ids;
    for (const auto &projection : binding.route_endpoint_projections) {
      if (!projected_route_ids.insert(projection.control_route_id).second) {
        fail(binding_path(binding) + keyed(".route_endpoint_projections", projection.control_route_id), core::ProblemKind::duplicate);
      }
    }
    if (!std::equal(binding.legal_control_route_ids.begin(),
                    binding.legal_control_route_ids.end(),
                    projected_route_ids.begin(), projected_route_ids.end())) {
      fail(binding_path(binding) + ".route_endpoint_projections", core::ProblemKind::mismatch);
    }

    for (const auto &route_id : binding.legal_control_route_ids) {
      const auto &route = require_route(topology, route_id);
      if (route.control_interface_contract_id !=
              binding.control_interface_contract_id ||
          route.control_interface_revision !=
              binding.control_interface_revision) {
        fail(keyed("controller_topologies", topology.controller_topology_id) + keyed(".legal_routes", route_id) + ".control_interface_contract_id", core::ProblemKind::mismatch);
      }
      const auto &projection = require_route_projection(binding, route_id);
      if (projection.command_endpoint_role_ids.empty()) {
        fail(binding_path(binding) + keyed(".route_endpoint_projections", route_id) + ".command_endpoint_role_ids", core::ProblemKind::empty);
      }
      std::set<core::EndpointRoleId> endpoint_union;
      endpoint_union.insert(projection.command_endpoint_role_ids.begin(),
                            projection.command_endpoint_role_ids.end());
      endpoint_union.insert(projection.state_endpoint_role_ids.begin(),
                            projection.state_endpoint_role_ids.end());
      const std::vector<core::EndpointRoleId> endpoint_union_vector(
          endpoint_union.begin(), endpoint_union.end());
      if (endpoint_union_vector != context.offer->required_endpoint_role_ids) {
        fail(binding_path(binding) + keyed(".route_endpoint_projections", route_id), core::ProblemKind::mismatch);
      }

      for (const auto &activation_set_id :
           route.compatible_activation_set_ids) {
        const auto &activation =
            require_activation_set(topology, activation_set_id);
        for (const auto &role : route.ordered_controller_role_ids) {
          if (!contains_controller_role(activation.active_controller_role_ids,
                                        role)) {
            fail(keyed("controller_topologies", topology.controller_topology_id) + keyed(".activation_sets", activation_set_id) + ".active_controller_role_ids", core::ProblemKind::missing);
          }
        }
        for (const auto &role : activation.active_controller_role_ids) {
          const auto &controller = require_controller(topology, role);
          const ControllerKey key{context.domain->control_domain_id, role};
          auto [iterator, inserted] = controller_map.try_emplace(
              key, LogicalControllerTemplate{
                       context.domain->control_domain_id,
                       context.domain->control_domain_revision,
                       topology.controller_topology_id,
                       topology.topology_revision,
                       role,
                       {},
                       {},
                   });
          auto &logical_controller = iterator->second;
          if (inserted) {
            logical_controller.logical_controller_symbol = names.make(
                "controller",
                {{"cell_id", cell_id.value()},
                 {"kind", "controller"},
                 {"control_domain_id",
                  context.domain->control_domain_id.value()},
                 {"control_domain_revision",
                  context.domain->control_domain_revision.value()},
                 {"controller_topology_id",
                  topology.controller_topology_id.value()},
                 {"topology_revision", topology.topology_revision.value()},
                 {"controller_role_id", role.value()}});
            checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                        "$");
          } else if (logical_controller.control_domain_revision !=
                         context.domain->control_domain_revision ||
                     logical_controller.controller_topology_id !=
                         topology.controller_topology_id ||
                     logical_controller.topology_revision !=
                         topology.topology_revision) {
            fail(keyed("control_domains", context.domain->control_domain_id) + keyed(".controllers", role), core::ProblemKind::stale);
          }
          logical_controller.binding_projections.push_back(
              make_controller_projection(cell_id, context, route_id,
                                         activation_set_id, controller, names,
                                         logical_rows));
        }
      }

      LogicalControlRouteTemplate logical_route{
          binding.control_binding_id,
          binding.control_binding_revision,
          context.domain->control_domain_id,
          context.domain->control_domain_revision,
          topology.controller_topology_id,
          topology.topology_revision,
          route_id,
          names.make("route", {{"cell_id", cell_id.value()},
                               {"kind", "route"},
                               {"control_binding_id",
                                binding.control_binding_id.value()},
                               {"control_binding_revision",
                                binding.control_binding_revision.value()},
                               {"control_route_id", route_id.value()}}),
          route.ordered_controller_role_ids,
          {},
          route_path_edges(topology, route, context.resources),
          route.compatible_activation_set_ids,
          {},
      };
      logical_route.logical_controller_symbols.reserve(
          route.ordered_controller_role_ids.size());
      for (const auto &role : route.ordered_controller_role_ids) {
        logical_route.logical_controller_symbols.push_back(
            controller_map.at({context.domain->control_domain_id, role})
                .logical_controller_symbol);
      }

      for (const auto &endpoint_role : endpoint_union) {
        logical_route.endpoint_templates.push_back(
            {endpoint_role,
             names.make(
                 "route_endpoint",
                 {{"cell_id", cell_id.value()},
                  {"kind", "route_endpoint"},
                  {"control_binding_id", binding.control_binding_id.value()},
                  {"control_binding_revision",
                   binding.control_binding_revision.value()},
                  {"control_route_id", route_id.value()},
                  {"endpoint_role_id", endpoint_role.value()}}),
             contains_role(projection.command_endpoint_role_ids, endpoint_role),
             contains_role(projection.state_endpoint_role_ids, endpoint_role)});
      }
      checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(logical_rows, logical_route.endpoint_templates.size(),
                  kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(logical_rows, logical_route.path_edges.size(),
                  kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(logical_rows, logical_route.controller_role_ids.size(),
                  kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(logical_rows, logical_route.logical_controller_symbols.size(),
                  kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(
          logical_rows, logical_route.compatible_activation_set_ids.size(),
          kMaxCellLogicalApplicabilityRows, "$");
      routes.push_back(std::move(logical_route));
    }
  }

  ControllerAndRouteResult result;
  result.controllers.reserve(controller_map.size());
  for (auto &[key, controller] : controller_map) {
    (void)key;
    std::sort(controller.binding_projections.begin(),
              controller.binding_projections.end(),
              [](const auto &left, const auto &right) {
                return std::tie(left.control_binding_id,
                                left.control_binding_revision,
                                left.control_route_id, left.activation_set_id) <
                       std::tie(right.control_binding_id,
                                right.control_binding_revision,
                                right.control_route_id,
                                right.activation_set_id);
              });
    result.controllers.push_back(std::move(controller));
  }
  result.routes = std::move(routes);
  return result;
}

struct CapabilityAndEndpointResult final {
  std::vector<LogicalCapabilityTemplate> capabilities;
  std::vector<LogicalProviderEndpointTemplate> endpoints;
  std::vector<LogicalExternalResourceTemplate> external_resources;
};

[[nodiscard]] const core::ExternalResourceDTO &
require_external_resource(const core::DeploymentApplicabilityInputsDTO &inputs,
                          const core::ExternalResourceAlias &alias) {
  const auto *result =
      find_one(inputs.external_resources, [&alias](const auto &value) {
        return value.external_resource_alias == alias;
      });
  if (result == nullptr) {
    fail(keyed("external_resources", alias), core::ProblemKind::unknown_reference);
  }
  return *result;
}

void qualify_capability_provider_target(
    const CompositionQualifiedCellIr &composition,
    const core::CapabilityProviderBindingDTO &binding,
    const core::CapabilityDefinitionDTO &capability) {
  const auto &graph = composition.graph();
  if (binding.scope != capability.scope ||
      capability.provider_binding_kind !=
          core::CapabilityProviderBindingKind::kCapabilityProviderBinding) {
    fail(binding_path(binding) + ".scope", core::ProblemKind::invalid_value);
  }

  switch (binding.scope) {
  case core::CapabilityScope::kCellGlobal: {
    const auto *target =
        std::get_if<core::CellGlobalCapabilityProviderTargetDTO>(
            &binding.target);
    if (target == nullptr || target->cell_id != graph.cell_id) {
      fail(binding_path(binding) + ".target", core::ProblemKind::mismatch);
    }
    break;
  }
  case core::CapabilityScope::kControlDomain: {
    const auto *target =
        std::get_if<core::ControlDomainCapabilityProviderTargetDTO>(
            &binding.target);
    if (target == nullptr) {
      fail(binding_path(binding) + ".target", core::ProblemKind::wrong_type);
    }
    const auto &domain = require_domain(graph, target->control_domain_id);
    if (domain.control_domain_revision != target->control_domain_revision ||
        target->provider() != (domain.provider() != nullptr))
      fail(binding_path(binding) + ".target", core::ProblemKind::stale);
    if (const auto *provider = domain.provider()) {
      if (binding.provider_instance_id != provider->provider_instance_id ||
          binding.provider_manifest_id != provider->provider_manifest_id ||
          binding.provider_manifest_revision !=
              provider->provider_manifest_revision)
        fail(binding_path(binding) + ".provider_instance_id", core::ProblemKind::mismatch);
    } else if (domain.controller().controller_topology_id !=
                   target->controller().controller_topology_id ||
               domain.controller().topology_revision !=
                   target->controller().topology_revision) {
      fail(binding_path(binding) + ".target.controller_topology_id", core::ProblemKind::mismatch);
    }
    break;
  }
  case core::CapabilityScope::kTargetBinding: {
    if (const auto* direct = std::get_if<core::ComponentTargetCapabilityProviderTargetDTO>(&binding.target)) {
      const auto& component = require_component(graph, direct->controllable_component_id);
      if (component.component_type_revision != direct->component_type_revision)
        fail(binding_path(binding) + ".target.component_type_revision", core::ProblemKind::stale);
      const auto& target_type = require_type_target(composition, component, direct->command_target_id);
      require_target_capability(target_type, binding.capability_id, binding.capability_definition_revision);
      if (binding.capability_id.value() == "scene.pose.observe" ||
          binding.capability_id.value() == kAiModelCapabilityId ||
          binding.capability_id.value() == kPerceptionCapabilityId) {
        // Model-free targets have no resource roles.
        if (!target_type.resource_roles.empty())
          fail(binding_path(binding) + ".target.command_target_id", core::ProblemKind::not_allowed);
        const auto bound = ValidateNonCoordinateProviderTarget(graph, binding);
        if (!bound.ok()) throw core::TypedError(bound.error());
        break;
      }
      const auto catalog = ResolveRetainedIoSignalCatalog(graph);
      if (!catalog.ok()) throw core::TypedError(catalog.error());
      if (target_type.resource_roles.empty()) fail(binding_path(binding) + ".target.command_target_id", core::ProblemKind::empty);
      for (const auto& role : target_type.resource_roles) {
        const auto* local = std::get_if<core::ComponentTypeLocalResourceRoleDTO>(&role);
        if (!local || local->coordinate_kind || std::none_of(catalog.value().begin(), catalog.value().end(), [&](const auto& signal) {
              return signal.descriptor.signal_id.controllable_component_id == direct->controllable_component_id &&
                     signal.command_target_id == direct->command_target_id && signal.resource_role_id == local->resource_role_id;
            }))
          fail(binding_path(binding) + ".target.command_target_id" + keyed(".resource_roles", std::visit([](const auto &value) { return value.resource_role_id; }, role)), core::ProblemKind::invalid_value);
      }
      const auto bound = ValidateNonCoordinateProviderTarget(graph, binding);
      if (!bound.ok()) throw core::TypedError(bound.error());
      break;
    }
    const auto *target =
        std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
            &binding.target);
    if (target == nullptr) {
      fail(binding_path(binding) + ".target", core::ProblemKind::wrong_type);
    }
    const auto &component =
        require_component(graph, target->controllable_component_id);
    if (component.component_type_revision != target->component_type_revision) {
      fail(binding_path(binding) + ".target.component_type_revision", core::ProblemKind::stale);
    }
    const auto &type_target =
        require_type_target(composition, component, target->command_target_id);
    require_target_capability(type_target, binding.capability_id,
                              binding.capability_definition_revision);
    const auto &anchor = require_binding(graph, target->control_binding_id);
    if (anchor.control_binding_revision != target->control_binding_revision ||
        anchor.controllable_component_id != target->controllable_component_id ||
        anchor.command_target_id != target->command_target_id) {
      fail(binding_path(binding) + ".target.control_binding_id", core::ProblemKind::stale);
    }
    break;
  }
  }
}

using SemanticCapabilityCoverageKey = std::vector<std::string>;

[[nodiscard]] SemanticCapabilityCoverageKey
capability_coverage_key(const core::CapabilityProviderBindingDTO &binding) {
  SemanticCapabilityCoverageKey result{
      binding.capability_id.value(),
      binding.capability_definition_revision.value(),
      std::string(core::to_string(binding.scope)),
  };
  std::visit(
      [&result](const auto &target) {
        using Target = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<
                          Target,
                          core::CellGlobalCapabilityProviderTargetDTO>) {
          result.emplace_back("cell_global");
          result.push_back(target.cell_id.value());
        } else if constexpr (std::is_same_v<Target, core::ComponentTargetCapabilityProviderTargetDTO>) {
          result.emplace_back("component_target");
          result.push_back(target.controllable_component_id.value());
          result.push_back(target.component_type_revision.value());
          result.push_back(target.command_target_id.value());
        } else if constexpr (
            std::is_same_v<Target,
                           core::TargetBindingCapabilityProviderTargetDTO>) {
          result.emplace_back("target_binding");
          result.push_back(target.controllable_component_id.value());
          result.push_back(target.component_type_revision.value());
          result.push_back(target.command_target_id.value());
          result.push_back(target.control_binding_id.value());
          result.push_back(target.control_binding_revision.value());
        } else {
          result.emplace_back("control_domain");
          result.push_back(target.control_domain_id.value());
          result.push_back(target.control_domain_revision.value());
          if (target.provider()) {
            result.emplace_back("provider");
          } else {
            result.push_back(
                target.controller().controller_topology_id.value());
            result.push_back(target.controller().topology_revision.value());
          }
        }
      },
      binding.target);
  return result;
}

void qualify_complete_capability_coverage(
    const CompositionQualifiedCellIr &composition,
    const core::DeploymentApplicabilityInputsDTO &inputs,
    const QualifiedIndexes &indexes) {
  const auto &graph = composition.graph();

  std::set<SemanticCapabilityCoverageKey> semantic_coverage;
  for (const auto &binding : inputs.capability_provider_bindings) {
    if (!semantic_coverage.insert(capability_coverage_key(binding)).second) {
      fail(binding_path(binding), core::ProblemKind::duplicate);
    }
  }

  for (const auto &component : graph.controllable_components) {
    const auto *type = find_one(
        composition.component_types(), [&component](const auto &value) {
          return value.value().component_type_id ==
                     component.component_type_id &&
                 value.value().component_type_revision ==
                     component.component_type_revision;
        });
    if (type == nullptr) {
      fail(keyed("controllable_components", component.controllable_component_id) + ".component_type_id", core::ProblemKind::missing);
    }
    for (const auto &target : type->value().command_targets) {
      for (const auto &declared : target.capabilities) {
        const auto &definition =
            indexes.capability_definitions
                .at(pair_key(declared.capability_id,
                             declared.capability_definition_revision))
                ->value();
        if (definition.scope != core::CapabilityScope::kTargetBinding) {
          fail(keyed("controllable_components", component.controllable_component_id) + keyed(".command_targets", target.command_target_id) + keyed(".capabilities", declared.capability_id), core::ProblemKind::invalid_value);
        }

        std::vector<const core::ControlBindingDTO *> target_bindings;
        for (const auto &binding : graph.control_bindings) {
          if (binding.controllable_component_id ==
                  component.controllable_component_id &&
              binding.command_target_id == target.command_target_id) {
            target_bindings.push_back(&binding);
          }
        }

        if (definition.provider_binding_kind ==
            core::CapabilityProviderBindingKind::kControlBinding) {
          const auto count = std::count_if(
              target_bindings.begin(), target_bindings.end(),
              [&declared](const auto *binding) {
                return binding->capability_id == declared.capability_id &&
                       binding->capability_definition_revision ==
                           declared.capability_definition_revision;
              });
          if (count == 0) {
            fail(keyed("controllable_components", component.controllable_component_id) + keyed(".command_targets", target.command_target_id) + keyed(".capabilities", declared.capability_id), core::ProblemKind::missing);
          }
          continue;
        }

        const auto count = std::count_if(
            inputs.capability_provider_bindings.begin(),
            inputs.capability_provider_bindings.end(),
            [&](const auto &candidate) {
              if (candidate.capability_id != declared.capability_id ||
                  candidate.capability_definition_revision !=
                      declared.capability_definition_revision ||
                  candidate.scope != core::CapabilityScope::kTargetBinding) {
                return false;
              }
              if (const auto* direct = std::get_if<core::ComponentTargetCapabilityProviderTargetDTO>(&candidate.target)) {
                return direct->controllable_component_id == component.controllable_component_id &&
                       direct->component_type_revision == component.component_type_revision &&
                       direct->command_target_id == target.command_target_id;
              }
              const auto *target_binding =
                  std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
                      &candidate.target);
              if (target_binding == nullptr ||
                  target_binding->controllable_component_id !=
                      component.controllable_component_id ||
                  target_binding->component_type_revision !=
                      component.component_type_revision ||
                  target_binding->command_target_id !=
                      target.command_target_id) {
                return false;
              }
              return std::any_of(
                  target_bindings.begin(), target_bindings.end(),
                  [&](const auto *anchor) {
                    return target_binding->control_binding_id ==
                               anchor->control_binding_id &&
                           target_binding->control_binding_revision ==
                               anchor->control_binding_revision;
                  });
            });
        if (count != 1) {
          fail(keyed("controllable_components", component.controllable_component_id) + keyed(".command_targets", target.command_target_id) + keyed(".capabilities", declared.capability_id), core::ProblemKind::cardinality);
        }
      }
    }
  }
}

[[nodiscard]] CapabilityAndEndpointResult qualify_capabilities_and_endpoints(
    const CompositionQualifiedCellIr &composition,
    const RevisionVerifiedDeploymentApplicabilityInputs &deployment_inputs,
    const QualifiedIndexes &indexes,
    const std::optional<core::SiteOverlayRefDTO> &selected_overlay,
    LogicalNameRegistry &names, std::size_t &logical_rows) {
  const auto &graph = composition.graph();
  const auto &inputs = deployment_inputs.value();
  CapabilityAndEndpointResult result;
  result.capabilities.reserve(graph.control_bindings.size() +
                              inputs.capability_provider_bindings.size());
  result.external_resources.reserve(inputs.external_resources.size());

  for (const auto &binding : graph.control_bindings) {
    const auto &capability =
        indexes.capability_definitions
            .at(pair_key(binding.capability_id,
                         binding.capability_definition_revision))
            ->value();
    result.capabilities.push_back(LogicalCapabilityTemplate{
        QualifiedCapabilityOwner{ControlBindingCapabilityOwner{
            binding.control_binding_id, binding.control_binding_revision}},
        binding.capability_id, binding.capability_definition_revision,
        capability.scope, capability.provider_binding_kind,
        binding.provider_instance_id, binding.provider_manifest_id,
        binding.provider_manifest_revision,
        names.make(
            "capability",
            {{"cell_id", graph.cell_id.value()},
             {"kind", "capability"},
             {"owner_kind", "control_binding"},
             {"owner_id", binding.control_binding_id.value()},
             {"owner_revision", binding.control_binding_revision.value()},
             {"capability_id", binding.capability_id.value()},
             {"capability_definition_revision",
              binding.capability_definition_revision.value()}})});
    checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                "$");
  }

  if (!inputs.external_resources.empty() && !selected_overlay.has_value()) {
    fail("site_overlay_ref", core::ProblemKind::missing);
  }
  for (const auto &resource : inputs.external_resources) {
    const auto &manifest =
        indexes.manifests
            .at(pair_key(resource.provider_manifest_id,
                         resource.provider_manifest_revision))
            ->value();
    const auto inventory = provider_manifest_endpoint_inventory(manifest);
    if (!inventory.contains(resource.endpoint_role_id)) {
      fail(keyed("external_resources", resource.external_resource_alias) + ".endpoint_role_id", core::ProblemKind::out_of_range);
    }
    result.external_resources.push_back(
        {resource.external_resource_alias, resource.resource_kind,
         resource.provider_instance_id, resource.provider_manifest_id,
         resource.provider_manifest_revision, resource.endpoint_role_id,
         resource.site_overlay_value_ref, selected_overlay->site_overlay_id,
         selected_overlay->site_overlay_revision,
         selected_overlay->non_secret_digest,
         names.make(
             "external_resource",
             {{"cell_id", graph.cell_id.value()},
              {"kind", "external_resource"},
              {"external_resource_alias",
               resource.external_resource_alias.value()},
              {"resource_kind", core::to_string(resource.resource_kind)},
              {"provider_instance_id", resource.provider_instance_id.value()},
              {"provider_manifest_id", resource.provider_manifest_id.value()},
              {"provider_manifest_revision",
               resource.provider_manifest_revision.value()},
              {"endpoint_role_id", resource.endpoint_role_id.value()},
              {"site_overlay_value_ref",
               resource.site_overlay_value_ref.value()}})});
    checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                "$");
  }

  std::set<core::CapabilityProviderBindingId> stable_binding_ids;
  for (const auto &binding : inputs.capability_provider_bindings) {
    if (!stable_binding_ids.insert(binding.capability_provider_binding_id)
             .second) {
      fail(binding_path(binding), core::ProblemKind::duplicate);
    }
    const auto &capability = *indexes.capability_definitions.at(pair_key(
        binding.capability_id, binding.capability_definition_revision));
    qualify_capability_provider_target(composition, binding,
                                       capability.value());
    const auto &manifest = *indexes.manifests.at(pair_key(
        binding.provider_manifest_id, binding.provider_manifest_revision));
    const auto &offer =
        require_manifest_offer(manifest.value(), binding.capability_id,
                               binding.capability_definition_revision);
    std::vector<core::EndpointRoleId> bound_roles;
    bound_roles.reserve(binding.endpoint_bindings.size());
    for (const auto &endpoint : binding.endpoint_bindings) {
      bound_roles.push_back(endpoint.endpoint_role_id);
    }
    if (bound_roles != offer.required_endpoint_role_ids) {
      fail(binding_path(binding) + ".endpoint_bindings", core::ProblemKind::mismatch);
    }

    result.capabilities.push_back(LogicalCapabilityTemplate{
        QualifiedCapabilityOwner{CapabilityProviderCapabilityOwner{
            binding.capability_provider_binding_id,
            binding.capability_provider_binding_revision}},
        binding.capability_id, binding.capability_definition_revision,
        capability.value().scope, capability.value().provider_binding_kind,
        binding.provider_instance_id, binding.provider_manifest_id,
        binding.provider_manifest_revision,
        names.make(
            "capability",
            {{"cell_id", graph.cell_id.value()},
             {"kind", "capability"},
             {"owner_kind", "capability_provider_binding"},
             {"owner_id", binding.capability_provider_binding_id.value()},
             {"owner_revision",
              binding.capability_provider_binding_revision.value()},
             {"capability_id", binding.capability_id.value()},
             {"capability_definition_revision",
              binding.capability_definition_revision.value()}})});
    checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                "$");

    for (const auto &endpoint : binding.endpoint_bindings) {
      LogicalEndpointSourceTemplate source =
          [&]() -> LogicalEndpointSourceTemplate {
        if (endpoint.source_kind ==
            core::CapabilityEndpointSourceKind::kRuntimeUnit) {
          const auto *runtime_id =
              std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
          if (runtime_id == nullptr) {
            fail(binding_path(binding) + keyed(".endpoint_bindings", endpoint.endpoint_role_id) + ".source_id", core::ProblemKind::wrong_type);
          }
          const auto &runtime = require_runtime_unit(graph, *runtime_id);
          const auto &profile =
              indexes.runtime_profiles
                  .at(pair_key(runtime.runtime_profile_id,
                               runtime.runtime_profile_revision))
                  ->value();
          if (!std::binary_search(profile.source_endpoint_role_ids.begin(),
                                  profile.source_endpoint_role_ids.end(),
                                  endpoint.source_endpoint_role_id)) {
            fail(binding_path(binding) + keyed(".endpoint_bindings", endpoint.endpoint_role_id) + ".source_endpoint_role_id", core::ProblemKind::out_of_range);
          }
          return RuntimeEndpointSourceTemplate{
              runtime.runtime_unit_id,
              runtime.runtime_profile_id,
              runtime.runtime_profile_revision,
              endpoint.source_endpoint_role_id,
          };
        }

        const auto *alias =
            std::get_if<core::ExternalResourceAlias>(&endpoint.source_id);
        if (alias == nullptr) {
          fail(binding_path(binding) + keyed(".endpoint_bindings", endpoint.endpoint_role_id) + ".source_id", core::ProblemKind::wrong_type);
        }
        const auto &resource = require_external_resource(inputs, *alias);
        if (resource.endpoint_role_id != endpoint.source_endpoint_role_id) {
          fail(binding_path(binding) + keyed(".endpoint_bindings", endpoint.endpoint_role_id) + ".source_endpoint_role_id", core::ProblemKind::mismatch);
        }
        return ExternalEndpointSourceTemplate{
            resource.external_resource_alias,
            resource.resource_kind,
            resource.provider_instance_id,
            resource.provider_manifest_id,
            resource.provider_manifest_revision,
            endpoint.source_endpoint_role_id,
            resource.site_overlay_value_ref,
            selected_overlay->site_overlay_id,
            selected_overlay->site_overlay_revision,
            selected_overlay->non_secret_digest,
        };
      }();

      result.endpoints.push_back(
          {binding.capability_provider_binding_id,
           binding.capability_provider_binding_revision,
           endpoint.endpoint_role_id, binding.provider_instance_id,
           binding.provider_manifest_id, binding.provider_manifest_revision,
           std::move(source),
           names.make(
               "provider_endpoint",
               {{"cell_id", graph.cell_id.value()},
                {"kind", "provider_endpoint"},
                {"capability_provider_binding_id",
                 binding.capability_provider_binding_id.value()},
                {"capability_provider_binding_revision",
                 binding.capability_provider_binding_revision.value()},
                {"endpoint_role_id", endpoint.endpoint_role_id.value()}})});
      checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
    }
  }
  std::sort(
      result.capabilities.begin(), result.capabilities.end(),
      [](const auto &left, const auto &right) {
        const auto key = [](const auto &value) {
          return std::visit(
              [&](const auto &owner) {
                using Owner = std::decay_t<decltype(owner)>;
                if constexpr (std::is_same_v<
                                  Owner, CapabilityProviderCapabilityOwner>) {
                  return std::tuple<std::string_view, std::string_view,
                                    std::string_view, std::string_view>{
                      "capability_provider_binding",
                      owner.capability_provider_binding_id.value(),
                      owner.capability_provider_binding_revision.value(),
                      value.capability_id.value()};
                } else {
                  return std::tuple<std::string_view, std::string_view,
                                    std::string_view, std::string_view>{
                      "control_binding", owner.control_binding_id.value(),
                      owner.control_binding_revision.value(),
                      value.capability_id.value()};
                }
              },
              value.owner);
        };
        return key(left) < key(right);
      });
  return result;
}

[[nodiscard]] const LogicalControlRouteTemplate &
require_logical_route(const std::vector<LogicalControlRouteTemplate> &routes,
                      const core::ControlBindingId &binding_id,
                      const core::ControlRouteId &route_id) {
  const auto *result =
      find_one(routes, [&binding_id, &route_id](const auto &value) {
        return value.control_binding_id == binding_id &&
               value.control_route_id == route_id;
      });
  if (result == nullptr) {
    fail(keyed("control_bindings", binding_id) + keyed(".legal_control_route_ids", route_id), core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const LogicalRouteEndpointTemplate *
find_route_endpoint(const LogicalControlRouteTemplate &route,
                    const core::EndpointRoleId &role) {
  return find_one(route.endpoint_templates, [&role](const auto &value) {
    return value.endpoint_role_id == role;
  });
}

[[nodiscard]] bool registered_command_matches(
    const std::optional<core::RegisteredStopCommandKindId> &left,
    const std::optional<core::RegisteredStopCommandKindId> &right) {
  return left == right;
}

[[nodiscard]] bool registered_evidence_matches(
    const std::optional<core::RegisteredStopEvidenceKindId> &left,
    const std::optional<core::RegisteredStopEvidenceKindId> &right) {
  return left == right;
}

[[nodiscard]] std::optional<LogicalStopProviderCommandEndpoint>
qualify_stop_command_endpoint(const core::StopEscalationStageId &stage_id,
                              const core::StopContainmentCommandDTO &command,
                              const core::ProviderManifestDTO &manifest,
                              const LogicalControlRouteTemplate &route,
                              const std::string &path) {
  if (!command.provider_contract_ref.has_value()) {
    return std::nullopt;
  }

  const auto &declaration =
      require_provider_contract(manifest, *command.provider_contract_ref);
  if (!declaration.stop_command_support.has_value()) {
    fail(keyed("provider_manifests", manifest.provider_manifest_id) + keyed(".provider_contracts", command.provider_contract_ref->provider_contract_role_id) + ".stop_command_support", core::ProblemKind::unsupported);
  }
  const auto &support = *declaration.stop_command_support;
  if (support.command_kind != command.command_kind ||
      !registered_command_matches(support.registered_command_kind_id,
                                  command.registered_command_kind_id)) {
    fail(path + ".containment_command.command_kind", core::ProblemKind::mismatch);
  }

  std::vector<const LogicalRouteEndpointTemplate *> candidates;
  for (const auto &role : support.command_endpoint_role_ids) {
    const auto *endpoint = find_route_endpoint(route, role);
    if (endpoint != nullptr && endpoint->is_command_endpoint) {
      candidates.push_back(endpoint);
    }
  }
  if (support.command_endpoint_role_ids.empty()) {
    return std::nullopt;
  }
  if (candidates.size() != 1U) {
    fail(path + ".containment_command.provider_contract_ref", core::ProblemKind::ambiguous_reference);
  }
  return LogicalStopProviderCommandEndpoint{
      stage_id,
      *command.provider_contract_ref,
      candidates.front()->endpoint_role_id,
      candidates.front()->logical_endpoint_symbol,
  };
}

void qualify_stop_evidence_sources(
    const core::StopEscalationStageId &stage_id,
    const core::StopEvidenceRequirementDTO &requirement,
    const BindingContext &context, const LogicalControlRouteTemplate &route,
    std::vector<LogicalStopProviderEvidenceEndpoint> &provider_endpoints,
    std::vector<LogicalStopBindingStateAuthoritySource>
        &binding_state_sources) {
  const auto requirement_path =
      stage_path(context, stage_id) +
      keyed(".evidence_requirements", requirement.evidence_item_id);
  const auto source_kind = requirement.source_requirement.source_kind;
  if (source_kind == core::StopEvidenceSourceKind::kBindingStateAuthority) {
    if (!context.interface_template.has_value() ||
        context.interface_template->state_claims.empty()) {
      fail(keyed("control_interface_contracts", context.binding->control_interface_contract_id) + ".state_interfaces", core::ProblemKind::empty);
    }
    if (!contains_authority_class(
            requirement.source_requirement.allowed_authority_classes,
            context.binding->state_authority_class)) {
      fail(requirement_path + ".source_requirement.allowed_authority_classes", core::ProblemKind::out_of_range);
    }
    const auto &source = requirement.source_requirement;
    if (!source.endpoint_role_id.has_value()) {
      fail(requirement_path + ".source_requirement.endpoint_role_id", core::ProblemKind::missing);
    }
    const auto *endpoint = find_route_endpoint(route, *source.endpoint_role_id);
    if (endpoint == nullptr || !endpoint->is_state_endpoint) {
      fail(requirement_path + ".source_requirement.endpoint_role_id", core::ProblemKind::missing);
    }
    binding_state_sources.push_back({stage_id, requirement.evidence_item_id,
                                     context.binding->state_authority_id,
                                     context.binding->state_authority_class,
                                     *source.endpoint_role_id,
                                     endpoint->logical_endpoint_symbol});
  }

  const core::ProviderStopEvidenceSupportDTO *support = nullptr;
  if (requirement.provider_contract_ref.has_value()) {
    const auto &declaration = require_provider_contract(
        context.manifest->value(), *requirement.provider_contract_ref);
    if (!declaration.stop_evidence_support.has_value()) {
      fail(keyed("provider_manifests", context.manifest->value().provider_manifest_id) + keyed(".provider_contracts", requirement.provider_contract_ref->provider_contract_role_id) + ".stop_evidence_support", core::ProblemKind::unsupported);
    }
    support = &*declaration.stop_evidence_support;
    if (support->evidence_kind != requirement.evidence_kind ||
        !registered_evidence_matches(support->registered_evidence_kind_id,
                                     requirement.registered_evidence_kind_id)) {
      fail(requirement_path + ".evidence_kind", core::ProblemKind::mismatch);
    }
  }

  const auto &source = requirement.source_requirement;
  if (source.endpoint_role_id.has_value()) {
    const auto *endpoint = find_route_endpoint(route, *source.endpoint_role_id);
    if (endpoint == nullptr || !endpoint->is_state_endpoint) {
      fail(requirement_path + ".source_requirement.endpoint_role_id", core::ProblemKind::missing);
    }
    if (support != nullptr &&
        !contains_role(support->evidence_endpoint_role_ids,
                       *source.endpoint_role_id)) {
      fail(requirement_path + ".source_requirement.endpoint_role_id", core::ProblemKind::out_of_range);
    }
    if (source_kind == core::StopEvidenceSourceKind::kProviderEvidence) {
      if (support == nullptr) {
        fail(requirement_path + ".provider_contract_ref", core::ProblemKind::missing);
      }
      provider_endpoints.push_back({stage_id, requirement.evidence_item_id,
                                    *requirement.provider_contract_ref,
                                    *source.endpoint_role_id,
                                    endpoint->logical_endpoint_symbol});
    }
  } else if (support != nullptr &&
             !support->evidence_endpoint_role_ids.empty()) {
    fail(requirement_path + ".source_requirement.endpoint_role_id", core::ProblemKind::missing);
  }

  if (source_kind == core::StopEvidenceSourceKind::kProviderEvidence &&
      !source.endpoint_role_id.has_value() && support == nullptr) {
    fail(requirement_path + ".provider_contract_ref", core::ProblemKind::missing);
  }
}

[[nodiscard]] const LogicalControllerTemplate &require_logical_controller(
    const std::vector<LogicalControllerTemplate> &controllers,
    const core::ControlDomainId &domain_id,
    const core::ControllerRoleId &role_id) {
  const auto *result =
      find_one(controllers, [&domain_id, &role_id](const auto &value) {
        return value.control_domain_id == domain_id &&
               value.controller_role_id == role_id;
      });
  if (result == nullptr) {
    fail(keyed("control_domains", domain_id) + keyed(".controllers", role_id), core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] std::vector<LogicalStopScopeTemplate>
qualify_stop_scopes(const core::StopEscalationStageId &stage_id,
                    core::ContainmentGranularity granularity,
                    const BindingContext &context,
                    const core::ControlRouteDTO &route,
                    const std::vector<LogicalControllerTemplate> &controllers) {
  std::vector<LogicalStopScopeTemplate> result;
  result.reserve(route.compatible_activation_set_ids.size());
  for (const auto &activation_set_id : route.compatible_activation_set_ids) {
    switch (granularity) {
    case core::ContainmentGranularity::kResource: {
      std::vector<core::ResourceId> resources;
      resources.reserve(context.binding->resource_bindings.size());
      for (const auto &binding : context.binding->resource_bindings) {
        resources.push_back(binding.resource_id);
      }
      if (resources.empty()) {
        fail(binding_path(*context.binding) + ".resource_bindings", core::ProblemKind::empty);
      }
      result.emplace_back(LogicalResourceStopScopeTemplate{
          stage_id, activation_set_id, std::move(resources)});
      break;
    }
    case core::ContainmentGranularity::kControllerSet: {
      const auto &activation =
          require_activation_set(context.topology->value(), activation_set_id);
      if (activation.active_controller_role_ids.empty()) {
        fail(keyed("controller_topologies", context.topology->value().controller_topology_id) + keyed(".activation_sets", activation_set_id) + ".active_controller_role_ids", core::ProblemKind::empty);
      }
      std::vector<std::string> symbols;
      symbols.reserve(activation.active_controller_role_ids.size());
      for (const auto &role : activation.active_controller_role_ids) {
        symbols.push_back(
            require_logical_controller(controllers,
                                       context.domain->control_domain_id, role)
                .logical_controller_symbol);
      }
      result.emplace_back(LogicalControllerSetStopScopeTemplate{
          stage_id, activation_set_id, activation.active_controller_role_ids,
          std::move(symbols)});
      break;
    }
    case core::ContainmentGranularity::kControlDomain:
      result.emplace_back(LogicalControlDomainStopScopeTemplate{
          stage_id, activation_set_id, context.domain->control_domain_id,
          context.domain->control_domain_revision});
      break;
    }
  }
  return result;
}

[[nodiscard]] const core::JsonValueDTO &
require_json_member(const core::JsonObjectDTO &object, std::string_view name,
                    std::string_view context) {
  const auto found = object.find(name);
  if (found == object.end()) {
    fail(std::string(context) + "." + std::string(name),
         core::ProblemKind::missing);
  }
  return found->second;
}

[[nodiscard]] const core::JsonObjectDTO &
require_json_object(const core::JsonValueDTO &value, std::string_view context) {
  const auto *object = std::get_if<core::JsonObjectDTO>(&value.value);
  if (object == nullptr) {
    fail(context, core::ProblemKind::wrong_type);
  }
  return *object;
}

[[nodiscard]] const core::JsonValueDTO::Array &
require_json_array(const core::JsonValueDTO &value, std::string_view context) {
  const auto *array = std::get_if<core::JsonValueDTO::Array>(&value.value);
  if (array == nullptr) {
    fail(context, core::ProblemKind::wrong_type);
  }
  return *array;
}

[[nodiscard]] std::string_view
require_json_string(const core::JsonValueDTO &value, std::string_view context) {
  const auto *text = std::get_if<std::string>(&value.value);
  if (text == nullptr) {
    fail(context, core::ProblemKind::wrong_type);
  }
  return *text;
}

[[nodiscard]] core::CoordinateKind
resource_coordinate_kind(const BindingContext &context,
                         const core::ResourceId &resource_id,
                         const std::string &path) {
  const auto *row = find_one(context.coordinate_map->resources,
                             [&resource_id](const auto &value) {
                               return value.resource_id == resource_id;
                             });
  if (row == nullptr) {
    fail(path, core::ProblemKind::unknown_reference);
  }
  if (row->component_local_coordinate_kind.has_value()) {
    return *row->component_local_coordinate_kind;
  }
  if (row->coordinates.empty()) {
    fail(binding_path(*context.binding) + keyed(".resource_bindings", resource_id), core::ProblemKind::empty);
  }
  switch (row->coordinates.front().coordinate_kind) {
  case UrdfCoordinateKind::kAngular:
    return core::CoordinateKind::kAngular;
  case UrdfCoordinateKind::kLinear:
    return core::CoordinateKind::kLinear;
  case UrdfCoordinateKind::kNone:
  case UrdfCoordinateKind::kPlanar:
  case UrdfCoordinateKind::kFloating:
    fail(binding_path(*context.binding) + keyed(".resource_bindings", resource_id), core::ProblemKind::invalid_value);
  }
  fail(binding_path(*context.binding) + keyed(".resource_bindings", resource_id), core::ProblemKind::unsupported);
}

[[nodiscard]] bool
binding_affects_motion_resources(const BindingContext &context) noexcept {
  if (context.gripper_actuation_kind.has_value()) {
    return *context.gripper_actuation_kind ==
           core::GripperActuationKind::kPositionCommanded;
  }
  return std::any_of(
      context.coordinate_map->resources.begin(),
      context.coordinate_map->resources.end(), [](const auto &resource) {
        if (resource.component_local_coordinate_kind.has_value()) {
          return true;
        }
        return std::any_of(
            resource.coordinates.begin(), resource.coordinates.end(),
            [](const auto &coordinate) {
              return coordinate.coordinate_kind ==
                         UrdfCoordinateKind::kAngular ||
                     coordinate.coordinate_kind == UrdfCoordinateKind::kLinear;
            });
      });
}

void qualify_motion_controlled_stop_parameters(
    const BindingContext &context, const core::JsonObjectDTO &parameters,
    const std::string &path) {
  const auto limits_path = path + ".per_resource_limits";
  const auto &limits = require_json_array(
      require_json_member(parameters, "per_resource_limits", path),
      limits_path);
  std::set<core::ResourceId> expected_resources;
  for (const auto &resource : context.binding->resource_bindings) {
    expected_resources.insert(resource.resource_id);
  }
  std::set<core::ResourceId> actual_resources;
  for (std::size_t index = 0U; index < limits.size(); ++index) {
    const auto limit_path = limits_path + "[" + std::to_string(index) + "]";
    const auto &row = require_json_object(limits[index], limit_path);
    const core::ResourceId resource_id(std::string(require_json_string(
        require_json_member(row, "resource_id", limit_path),
        limit_path + ".resource_id")));
    if (!actual_resources.insert(resource_id).second) {
      fail(limit_path + ".resource_id", core::ProblemKind::duplicate);
    }
    const auto expected_kind =
        resource_coordinate_kind(context, resource_id, limit_path + ".resource_id");
    const auto velocity_path = limit_path + ".settle_velocity_threshold";
    const auto &velocity = require_json_object(
        require_json_member(row, "settle_velocity_threshold", limit_path),
        velocity_path);
    const auto velocity_tag = require_json_string(
        require_json_member(velocity, "coordinate_kind", velocity_path),
        velocity_path + ".coordinate_kind");
    const std::string_view expected_velocity_tag =
        expected_kind == core::CoordinateKind::kAngular ? "angular_rad_s"
                                                        : "linear_m_s";
    if (velocity_tag != expected_velocity_tag) {
      fail(limit_path + ".settle_velocity_threshold.coordinate_kind", core::ProblemKind::mismatch);
    }
    const auto acceleration_found = row.find("max_deceleration");
    if (acceleration_found != row.end()) {
      const auto acceleration_path = limit_path + ".max_deceleration";
      const auto &acceleration =
          require_json_object(acceleration_found->second, acceleration_path);
      const auto acceleration_tag = require_json_string(
          require_json_member(acceleration, "coordinate_kind", acceleration_path),
          acceleration_path + ".coordinate_kind");
      const std::string_view expected_acceleration_tag =
          expected_kind == core::CoordinateKind::kAngular ? "angular_rad_s2"
                                                          : "linear_m_s2";
      if (acceleration_tag != expected_acceleration_tag) {
        fail(limit_path + ".max_deceleration.coordinate_kind", core::ProblemKind::mismatch);
      }
    }
  }
  if (actual_resources != expected_resources) {
    fail(limits_path, core::ProblemKind::mismatch);
  }
}

[[nodiscard]] std::optional<core::JsonObjectDTO>
qualify_stop_stage_parameters(const BindingContext &context,
                              const core::ControlRouteId &route_id,
                              const core::StopEvidencePolicyDTO &policy,
                              const core::StopEscalationStageDTO &stage,
                              QualifiedStopDependencies &dependencies) {
  if (!stage.containment_command.provider_contract_ref.has_value()) {
    return std::nullopt;
  }
  const auto &contract = *stage.containment_command.provider_contract_ref;
  const auto key = stop_stage_parameter_key(*context.domain, *context.binding,
                                            context.topology->value(), route_id,
                                            policy, stage, contract);
  const auto found = dependencies.stage_parameters.find(key);
  if (found == dependencies.stage_parameters.end()) {
    fail(stage_path(context, stage.stop_escalation_stage_id) + ".containment_command.provider_contract_ref", core::ProblemKind::missing);
  }
  if (!dependencies.used_stage_parameters.insert(key).second) {
    fail(stage_parameter_path(dependencies, *found->second), core::ProblemKind::ambiguous_reference);
  }
  const auto schema_key =
      pair_key(contract.contract_schema_id, contract.contract_schema_revision);
  const auto schema = dependencies.value_schemas.find(schema_key);
  if (schema == dependencies.value_schemas.end()) {
    fail(keyed("value_schemas", contract.contract_schema_id), core::ProblemKind::missing);
  }
  const CanonicalValue authored =
      json_object_to_canonical(found->second->default_contract_parameters);
  const auto normalized =
      validate_and_normalize_build_qualified_value(*schema->second, authored);
  if (canonical_json(normalized.normalized_value()) !=
      canonical_json(authored)) {
    fail(stage_parameter_path(dependencies, *found->second) + ".default_contract_parameters", core::ProblemKind::not_canonical);
  }
  if (stage.containment_command.command_kind ==
      core::StopContainmentCommandKind::kMotionControlledStop) {
    if (contract.contract_schema_id.value() !=
            core::kMotionControlledStopContractSchemaId ||
        contract.contract_schema_revision.value() !=
            core::kMotionControlledStopContractSchemaRevision) {
      fail(stage_path(context, stage.stop_escalation_stage_id) + ".containment_command.provider_contract_ref.contract_schema_id", core::ProblemKind::mismatch);
    }
    qualify_motion_controlled_stop_parameters(
        context, found->second->default_contract_parameters,
        stage_parameter_path(dependencies, *found->second) +
            ".default_contract_parameters");
  }
  return found->second->default_contract_parameters;
}

[[nodiscard]] core::StopActionClass
qualify_stop_action_class(const core::StopEscalationStageDTO &stage,
                          const std::string &path) {
  core::StopActionClass action_class = core::StopActionClass::kControlled;
  if (stage.containment_command.command_kind ==
      core::StopContainmentCommandKind::kRegistered) {
    if (!stage.containment_command.registered_command_kind_id.has_value()) {
      fail(path + ".containment_command.registered_command_kind_id", core::ProblemKind::missing);
    }
    const auto *definition = core::find_registered_stop_command_definition(
        *stage.containment_command.registered_command_kind_id);
    if (definition == nullptr) {
      fail(path + ".containment_command.registered_command_kind_id", core::ProblemKind::unknown_reference);
    }
    action_class = definition->stop_action_class;
  }
  const core::StopActionClass required_class = [&]() {
    switch (stage.stage_kind) {
    case core::StopEscalationStageKind::kNominal:
    case core::StopEscalationStageKind::kControlledFallback:
      return core::StopActionClass::kControlled;
    case core::StopEscalationStageKind::kSoftwareHard:
      return core::StopActionClass::kSoftwareHard;
    case core::StopEscalationStageKind::kSafetySystemRequest:
      return core::StopActionClass::kSafetySystemRequest;
    }
    fail(path + ".stage_kind", core::ProblemKind::unsupported);
  }();
  if (action_class != required_class) {
    fail(path + ".stage_kind", core::ProblemKind::mismatch);
  }
  if ((required_class == core::StopActionClass::kSoftwareHard ||
       required_class == core::StopActionClass::kSafetySystemRequest) &&
      stage.containment_command.command_kind !=
          core::StopContainmentCommandKind::kRegistered) {
    fail(path + ".containment_command.command_kind", core::ProblemKind::invalid_value);
  }
  return action_class;
}

[[nodiscard]] std::optional<core::CommissionedStopInterfaceDTO>
qualify_commissioned_stop_interface(
    const BindingContext &context, const core::ControlRouteId &route_id,
    const core::StopEscalationStageDTO &stage,
    const std::optional<LogicalStopProviderCommandEndpoint> &endpoint,
    const core::DeploymentApplicabilityInputsDTO &inputs,
    QualifiedStopDependencies &dependencies) {
  if (stage.stage_kind != core::StopEscalationStageKind::kSafetySystemRequest) {
    return std::nullopt;
  }
  if (!stage.containment_command.registered_command_kind_id.has_value() ||
      !stage.containment_command.provider_contract_ref.has_value() ||
      !endpoint.has_value()) {
    fail(stage_path(context, stage.stop_escalation_stage_id) + ".containment_command", core::ProblemKind::incomplete);
  }
  const auto *registered = core::find_registered_stop_command_definition(
      *stage.containment_command.registered_command_kind_id);
  if (registered == nullptr ||
      registered->stop_action_class !=
          core::StopActionClass::kSafetySystemRequest ||
      !registered->safety_system_request_action_class.has_value()) {
    fail(stage_path(context, stage.stop_escalation_stage_id) + ".containment_command.registered_command_kind_id", core::ProblemKind::invalid_value);
  }

  const core::CommissionedStopInterfaceDTO *match = nullptr;
  for (const auto &row : inputs.commissioned_stop_interfaces) {
    if (row.control_domain_id != context.domain->control_domain_id ||
        row.control_domain_revision !=
            context.domain->control_domain_revision ||
        row.control_binding_id != context.binding->control_binding_id ||
        row.control_binding_revision !=
            context.binding->control_binding_revision ||
        row.control_route_id != route_id ||
        row.provider_instance_id != context.binding->provider_instance_id ||
        row.provider_manifest_id != context.binding->provider_manifest_id ||
        row.provider_manifest_revision !=
            context.binding->provider_manifest_revision ||
        row.registered_command_kind_id !=
            *stage.containment_command.registered_command_kind_id ||
        row.provider_contract_ref !=
            *stage.containment_command.provider_contract_ref ||
        row.endpoint_role_id != endpoint->endpoint_role_id) {
      continue;
    }
    if (match != nullptr) {
      fail(keyed("commissioned_stop_interfaces", row.commissioned_stop_interface_id), core::ProblemKind::ambiguous_reference);
    }
    match = &row;
  }
  if (match == nullptr) {
    fail("commissioned_stop_interfaces", core::ProblemKind::missing);
  }
  if (match->stop_action_class != core::StopActionClass::kSafetySystemRequest ||
      match->safety_system_request_action_class !=
          *registered->safety_system_request_action_class) {
    fail(keyed("commissioned_stop_interfaces", match->commissioned_stop_interface_id) + ".stop_action_class", core::ProblemKind::mismatch);
  }

  const bool has_external_alias = match->external_resource_alias.has_value();
  if (has_external_alias != match->external_resource_kind.has_value() ||
      has_external_alias != match->site_overlay_value_ref.has_value()) {
    fail(keyed("commissioned_stop_interfaces", match->commissioned_stop_interface_id) + ".external_resource_alias", core::ProblemKind::incomplete);
  }
  if (has_external_alias) {
    const auto &resource =
        require_external_resource(inputs, *match->external_resource_alias);
    if (resource.resource_kind != *match->external_resource_kind ||
        resource.provider_instance_id != match->provider_instance_id ||
        resource.provider_manifest_id != match->provider_manifest_id ||
        resource.provider_manifest_revision !=
            match->provider_manifest_revision ||
        resource.endpoint_role_id != match->endpoint_role_id ||
        resource.site_overlay_value_ref != *match->site_overlay_value_ref) {
      fail(keyed("commissioned_stop_interfaces", match->commissioned_stop_interface_id) + ".external_resource_alias", core::ProblemKind::mismatch);
    }
  }

  const PairKey key = pair_key(match->commissioned_stop_interface_id,
                               match->commissioned_stop_interface_revision);
  const auto proof = dependencies.commissioning_evidence_refs.find(key);
  if (proof == dependencies.commissioning_evidence_refs.end() ||
      proof->second->artifact_ref() !=
          match->commissioning_evidence_artifact_ref) {
    fail(keyed("commissioning_evidence_refs", match->commissioned_stop_interface_id), core::ProblemKind::missing);
  }
  if (!dependencies.used_commissioning_rows.insert(key).second) {
    fail(keyed("commissioned_stop_interfaces", match->commissioned_stop_interface_id), core::ProblemKind::ambiguous_reference);
  }
  return *match;
}

[[nodiscard]] std::size_t stop_nested_logical_rows(
    const LogicalStoppableApplicabilityTemplate &stoppable) {
  std::size_t rows = 0U;
  checked_add(rows, stoppable.escalation_stages.size(),
              kMaxCellLogicalApplicabilityRows,
              "$");
  for (const auto &stage : stoppable.escalation_stages) {
    checked_add(rows, stage.all_of_evidence_requirements.size(),
                kMaxCellLogicalApplicabilityRows,
                "$");
    checked_add(rows, stage.provider_evidence_endpoints.size(),
                kMaxCellLogicalApplicabilityRows,
                "$");
    checked_add(rows, stage.binding_state_authority_sources.size(),
                kMaxCellLogicalApplicabilityRows,
                "$");
    checked_add(rows, stage.containment_scopes.size(),
                kMaxCellLogicalApplicabilityRows,
                "$");
    if (stage.default_contract_parameters.has_value()) {
      checked_add(rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
    }
    if (stage.commissioned_stop_interface.has_value()) {
      checked_add(rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
    }
    if (stage.provider_command_endpoint.has_value()) {
      checked_add(rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
    }
    for (const auto &requirement : stage.all_of_evidence_requirements) {
      checked_add(
          rows, requirement.source_requirement.allowed_authority_classes.size(),
          kMaxCellLogicalApplicabilityRows, "$");
    }
    for (const auto &scope : stage.containment_scopes) {
      std::visit(
          [&rows](const auto &value) {
            using Scope = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Scope,
                                         LogicalResourceStopScopeTemplate>) {
              checked_add(rows, value.resource_ids.size(),
                          kMaxCellLogicalApplicabilityRows,
                          "$");
            } else if constexpr (std::is_same_v<
                                     Scope,
                                     LogicalControllerSetStopScopeTemplate>) {
              checked_add(rows, value.active_controller_role_ids.size(),
                          kMaxCellLogicalApplicabilityRows,
                          "$");
              checked_add(rows, value.logical_controller_symbols.size(),
                          kMaxCellLogicalApplicabilityRows,
                          "$");
            }
          },
          scope);
    }
  }
  return rows;
}

[[nodiscard]] std::vector<LogicalStopApplicabilityTemplate>
qualify_stop_applicability(
    const core::CellId &cell_id, const std::vector<BindingContext> &bindings,
    const std::vector<LogicalControlRouteTemplate> &logical_routes,
    const std::vector<LogicalControllerTemplate> &logical_controllers,
    const core::DeploymentApplicabilityInputsDTO &inputs,
    QualifiedStopDependencies &dependencies, LogicalNameRegistry &names,
    std::size_t &logical_rows) {
  std::vector<LogicalStopApplicabilityTemplate> result;
  for (const auto &context : bindings) {
    const auto &binding = *context.binding;
    const auto &policy = context.stop_policy->value();
    for (const auto &route_id : binding.legal_control_route_ids) {
      const auto &logical_route = require_logical_route(
          logical_routes, binding.control_binding_id, route_id);
      if (policy.disposition == core::StopEvidenceDisposition::kNotStoppable) {
        result.emplace_back(LogicalNotStoppableApplicabilityTemplate{
            binding.control_binding_id, binding.control_binding_revision,
            route_id, policy.stop_evidence_policy_id,
            policy.stop_evidence_policy_revision,
            context.domain->control_domain_id,
            context.domain->control_domain_revision,
            context.topology->value().controller_topology_id,
            context.topology->value().topology_revision,
            binding.containment_granularity, policy.disposition});
        checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                    "$");
        continue;
      }

      if (policy.escalation_stages.empty()) {
        fail(keyed("stop_evidence_policies", policy.stop_evidence_policy_id) + ".escalation_stages", core::ProblemKind::empty);
      }
      if (context.gripper_actuation_kind.has_value()) {
        for (const auto &stage : policy.escalation_stages) {
          for (const auto &requirement : stage.evidence_requirements) {
            if (requirement.evidence_kind == core::StopEvidenceRequirementKind::kMotionRest ||
                requirement.evidence_kind ==
                    core::StopEvidenceRequirementKind::kControllerGoalTerminal) {
              fail(keyed("stop_evidence_policies", policy.stop_evidence_policy_id) + keyed(".escalation_stages", stage.stop_escalation_stage_id) + keyed(".evidence_requirements", requirement.evidence_item_id) + ".evidence_kind", core::ProblemKind::not_allowed);
            }
          }
        }
      }
      const auto hard_count =
          std::count_if(policy.escalation_stages.begin(),
                        policy.escalation_stages.end(), [](const auto &stage) {
                          return stage.stage_kind ==
                                 core::StopEscalationStageKind::kSoftwareHard;
                        });
      const bool pneumatic = context.gripper_actuation_kind ==
                             core::GripperActuationKind::kPneumatic;
      if (pneumatic && hard_count != 0)
        fail(keyed("stop_evidence_policies", policy.stop_evidence_policy_id) + ".escalation_stages", core::ProblemKind::not_allowed);
      if (binding_affects_motion_resources(context) && hard_count != 1) {
        fail(keyed("stop_evidence_policies", policy.stop_evidence_policy_id) + ".escalation_stages", core::ProblemKind::cardinality);
      }
      const auto &route = require_route(context.topology->value(), route_id);
      std::vector<LogicalStopEscalationStageTemplate> stages;
      stages.reserve(policy.escalation_stages.size());
      for (std::size_t stage_index = 0U;
           stage_index < policy.escalation_stages.size(); ++stage_index) {
        const auto &stage = policy.escalation_stages[stage_index];
        (void)qualify_stop_action_class(
            stage, stage_path(context, stage.stop_escalation_stage_id));
        if (stage.stage_kind ==
                core::StopEscalationStageKind::kSafetySystemRequest &&
            stage_index + 1U != policy.escalation_stages.size()) {
          fail(stage_path(context, stage.stop_escalation_stage_id) + ".stage_kind", core::ProblemKind::invalid_value);
        }
        auto provider_command_endpoint = qualify_stop_command_endpoint(
            stage.stop_escalation_stage_id, stage.containment_command,
            context.manifest->value(), logical_route,
            stage_path(context, stage.stop_escalation_stage_id));
        auto default_parameters = qualify_stop_stage_parameters(
            context, route_id, policy, stage, dependencies);
        std::vector<LogicalStopProviderEvidenceEndpoint> provider_evidence;
        std::vector<LogicalStopBindingStateAuthoritySource>
            binding_state_sources;
        for (const auto &requirement : stage.evidence_requirements) {
          qualify_stop_evidence_sources(
              stage.stop_escalation_stage_id, requirement, context,
              logical_route, provider_evidence, binding_state_sources);
        }
        std::sort(provider_evidence.begin(), provider_evidence.end(),
                  [](const auto &left, const auto &right) {
                    return std::tie(left.stop_escalation_stage_id,
                                    left.evidence_item_id) <
                           std::tie(right.stop_escalation_stage_id,
                                    right.evidence_item_id);
                  });
        std::sort(binding_state_sources.begin(), binding_state_sources.end(),
                  [](const auto &left, const auto &right) {
                    return std::tie(left.stop_escalation_stage_id,
                                    left.evidence_item_id) <
                           std::tie(right.stop_escalation_stage_id,
                                    right.evidence_item_id);
                  });
        auto scopes = qualify_stop_scopes(stage.stop_escalation_stage_id,
                                          stage.containment_granularity,
                                          context, route, logical_controllers);
        auto commissioned_interface = qualify_commissioned_stop_interface(
            context, route_id, stage, provider_command_endpoint, inputs,
            dependencies);
        stages.push_back(LogicalStopEscalationStageTemplate{
            stage.stop_escalation_stage_id,
            stage.stage_kind,
            stage.containment_granularity,
            stage.containment_command,
            stage.evidence_conjunction,
            stage.evidence_requirements,
            std::move(default_parameters),
            std::move(commissioned_interface),
            std::move(provider_command_endpoint),
            std::move(provider_evidence),
            std::move(binding_state_sources),
            std::move(scopes),
        });
      }
      LogicalStoppableApplicabilityTemplate stoppable{
          binding.control_binding_id,
          binding.control_binding_revision,
          route_id,
          policy.stop_evidence_policy_id,
          policy.stop_evidence_policy_revision,
          context.domain->control_domain_id,
          context.domain->control_domain_revision,
          context.topology->value().controller_topology_id,
          context.topology->value().topology_revision,
          binding.containment_granularity,
          policy.disposition,
          names.make("stop", {{"cell_id", cell_id.value()},
                              {"kind", "stop"},
                              {"control_binding_id",
                               binding.control_binding_id.value()},
                              {"control_binding_revision",
                               binding.control_binding_revision.value()},
                              {"control_route_id", route_id.value()},
                              {"stop_evidence_policy_id",
                               policy.stop_evidence_policy_id.value()},
                              {"stop_evidence_policy_revision",
                               policy.stop_evidence_policy_revision.value()}}),
          std::move(stages),
      };
      checked_add(logical_rows, 1U, kMaxCellLogicalApplicabilityRows,
                  "$");
      checked_add(logical_rows, stop_nested_logical_rows(stoppable),
                  kMaxCellLogicalApplicabilityRows,
                  "$");
      result.emplace_back(std::move(stoppable));
    }
  }
  if (dependencies.used_stage_parameters.size() !=
      dependencies.stage_parameters.size()) {
    fail(first_unused_stage_parameter_path(dependencies), core::ProblemKind::stale);
  }
  if (dependencies.used_commissioning_rows.size() !=
      inputs.commissioned_stop_interfaces.size()) {
    fail(first_unused_commissioned_path(dependencies, inputs), core::ProblemKind::stale);
  }
  return result;
}

// Program group membership is qualified later against the actual sealed
// Applied Program. Unrestricted motion scopes can qualify entries here.
void qualify_interrupt_stop_entries(
    const std::optional<CanonicalValue> &normalized_policies,
    const std::vector<BindingContext> &bindings) {
  if (!normalized_policies)
    return;
  const auto *rules =
      normalized_policies->find_object_member("interrupt_rules");
  if (!rules)
    return;
  for (const auto &rule : rules->as_array()) {
    const auto *entry = rule.find_object_member("stop_entry_stage_id");
    if (!entry || !rule.find_object_member("scope")->is_string())
      continue;
    bool matched = false;
    for (const auto &context : bindings) {
      if (context.binding->capability_id.value() !=
          "execution.trajectory.execute")
        continue;
      matched = true;
      std::vector<core::IoRuleStopEntryRowDTO> rows;
      for (const auto &stage : context.stop_policy->value().escalation_stages)
        rows.push_back({stage.stop_escalation_stage_id, stage.stage_kind,
                        stage.containment_command.command_kind,
                        qualify_stop_action_class(
                            stage, stage_path(context,
                                              stage.stop_escalation_stage_id))});
      const auto selected = core::ResolveIoRuleStopEntryIndex(
          rows, core::StopEscalationStageId(entry->as_string()));
      if (!selected.ok())
        throw core::TypedError(selected.error());
    }
    if (!matched)
      throw core::TypedError(core::MakeError(
          "invalid_request",
          core::ErrorReason::io_rule_stop_entry_target_unqualified));
  }
}

} // namespace

ApplicabilityQualifiedCellIr qualify_cell_applicability(
    const CompositionQualifiedCellIr &composition,
    const RevisionVerifiedDeploymentApplicabilityInputs &deployment_inputs,
    std::span<const QualifiedRuntimeProfile> runtime_profiles,
    std::span<const QualifiedCommandSchema> command_schemas,
    std::span<const QualifiedCapabilityDefinition> capability_definitions,
    std::span<const QualifiedControlInterfaceContract>
        control_interface_contracts,
    std::span<const QualifiedControllerTopology> controller_topologies,
    std::span<const QualifiedProviderManifest> provider_manifests,
    std::span<const QualifiedStopEvidencePolicy> stop_evidence_policies,
    std::span<const BuildQualifiedValueSchemaEntry> value_schemas,
    std::span<const QualifiedCommissioningEvidenceRef>
        commissioning_evidence_refs,
    const QualifiedSelectedSiteOverlay &selected_site_overlay) {
  const QualifiedAssistantSettings assistant_settings =
      qualify_assistant_settings(deployment_inputs.assistant_settings());
  const auto indexes = build_qualified_indexes(
      composition, deployment_inputs, runtime_profiles,
      command_schemas, capability_definitions,
      control_interface_contracts, controller_topologies, provider_manifests,
      stop_evidence_policies);
  const auto selected_overlay = qualify_selected_overlay(
      deployment_inputs.value(), selected_site_overlay);
  qualify_provider_instances(composition.graph(), deployment_inputs.value());
  const auto provider_domains = ValidateIoProviderDomains(
      composition.graph(),
      deployment_inputs.value().capability_provider_bindings, runtime_profiles,
      provider_manifests);
  if (!provider_domains.ok())
    throw core::TypedError(provider_domains.error());

  auto bindings = qualify_binding_contexts(composition, indexes);
  auto stop_dependencies =
      qualify_stop_dependencies(bindings, deployment_inputs.value(),
                                value_schemas, commissioning_evidence_refs);
  qualify_desired_configurations(composition.graph(), deployment_inputs.value(),
                                 indexes);
  qualify_complete_capability_coverage(composition, deployment_inputs.value(),
                                       indexes);
  const auto expected_cardinality =
      preflight_applicability_output(bindings, deployment_inputs.value());

  LogicalNameRegistry names(composition);
  std::size_t logical_rows = 0U;
  checked_add(
      logical_rows, deployment_inputs.value().stop_stage_parameters.size(),
      kMaxCellLogicalApplicabilityRows, "$");
  checked_add(logical_rows,
              deployment_inputs.value().commissioned_stop_interfaces.size(),
              kMaxCellLogicalApplicabilityRows,
              "$");
  materialize_binding_interfaces(composition.graph().cell_id, bindings, names,
                                 logical_rows);
  auto controllers_and_routes = qualify_controllers_and_routes(
      composition.graph().cell_id, bindings, names, logical_rows);
  auto capabilities_and_endpoints = qualify_capabilities_and_endpoints(
      composition, deployment_inputs, indexes, selected_overlay, names,
      logical_rows);
  auto stop_applicability = qualify_stop_applicability(
      composition.graph().cell_id, bindings, controllers_and_routes.routes,
      controllers_and_routes.controllers, deployment_inputs.value(),
      stop_dependencies, names, logical_rows);
  qualify_interrupt_stop_entries(deployment_inputs.normalized_policies(), bindings);

  std::vector<LogicalBindingInterfaceTemplate> binding_interfaces;
  binding_interfaces.reserve(bindings.size());
  std::size_t materialized_command_claims = 0U;
  std::size_t materialized_state_claims = 0U;
  for (auto &binding : bindings) {
    if (!binding.interface_template.has_value()) {
      fail(binding_path(*binding.binding), core::ProblemKind::invalid_value);
    }
    checked_add(materialized_command_claims,
                binding.interface_template->command_claims.size(),
                kMaxCellExpandedControlInterfaceClaimsPerDirection,
                "control_bindings");
    checked_add(materialized_state_claims,
                binding.interface_template->state_claims.size(),
                kMaxCellExpandedControlInterfaceClaimsPerDirection,
                "control_bindings");
    binding_interfaces.push_back(std::move(*binding.interface_template));
  }
  if (materialized_command_claims != expected_cardinality.command_claims ||
      materialized_state_claims != expected_cardinality.state_claims ||
      logical_rows != expected_cardinality.logical_rows) {
    fail("$", core::ProblemKind::mismatch);
  }

  return ApplicabilityQualifiedCellIr(
      composition, deployment_inputs, selected_overlay, assistant_settings,
      copy_closure_in_key_order<QualifiedRuntimeProfile>(
          indexes.runtime_profiles, indexes.required_runtime_profiles),
      copy_index_in_key_order<QualifiedCommandSchema>(indexes.command_schemas),
      copy_closure_in_key_order<QualifiedCapabilityDefinition>(
          indexes.capability_definitions,
          indexes.required_capability_definitions),
      copy_closure_in_key_order<QualifiedControlInterfaceContract>(
          indexes.contracts, indexes.required_contracts),
      copy_closure_in_key_order<QualifiedControllerTopology>(
          indexes.topologies, indexes.required_topologies),
      copy_closure_in_key_order<QualifiedProviderManifest>(
          indexes.manifests, indexes.required_manifests),
      copy_closure_in_key_order<QualifiedStopEvidencePolicy>(
          indexes.stop_policies, indexes.required_stop_policies),
      copy_index_in_key_order<BuildQualifiedValueSchemaEntry>(
          stop_dependencies.value_schemas),
      copy_index_in_key_order<QualifiedCommissioningEvidenceRef>(
          stop_dependencies.commissioning_evidence_refs),
      std::move(binding_interfaces),
      std::move(controllers_and_routes.controllers),
      std::move(controllers_and_routes.routes),
      std::move(capabilities_and_endpoints.capabilities),
      std::move(capabilities_and_endpoints.endpoints),
      std::move(capabilities_and_endpoints.external_resources),
      std::move(stop_applicability));
}

} // namespace manyforge::deployment
