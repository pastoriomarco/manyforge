#include "cell_structure_internal.hpp"

#include "manyforge_deployment/cell_composition.hpp"

#include <manyforge_core/types/component_type.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::deployment::detail {
namespace {

using AssetKey = std::pair<std::string, std::string>;
using ComponentTypeKey = std::pair<std::string, std::string>;

// The component-type tag of a tool (the flange interfaces accept it).
constexpr std::string_view kToolTag = "tool";

[[noreturn]] void fail(std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

[[nodiscard]] AssetKey asset_key(const core::ModelAssetId& id,
                                 const core::ModelRevision& revision) {
  return {id.value(), revision.value()};
}

[[nodiscard]] AssetKey asset_key(const core::ModelInstanceDTO& instance) {
  return asset_key(instance.model_asset_id, instance.model_revision);
}

[[nodiscard]] AssetKey asset_key(const SourceVerifiedModelAsset& asset) {
  return asset_key(asset.value().model_asset_id, asset.value().model_revision);
}

[[nodiscard]] ComponentTypeKey type_key(
    const core::ComponentTypeId& id,
    const core::ComponentTypeRevision& revision) {
  return {id.value(), revision.value()};
}

[[nodiscard]] ComponentTypeKey type_key(
    const core::ControllableComponentDTO& component) {
  return type_key(component.component_type_id,
                  component.component_type_revision);
}

[[nodiscard]] ComponentTypeKey type_key(
    const QualifiedComponentType& type) {
  return type_key(type.value().component_type_id,
                  type.value().component_type_revision);
}

/// `parent[key]`: a row of a graph table or a type list named by its ID.
[[nodiscard]] std::string keyed(std::string_view parent, std::string_view key) {
  return std::string(parent) + "[" + std::string(key) + "]";
}

[[nodiscard]] std::string member(std::string_view parent,
                                 std::string_view name) {
  return std::string(parent) + "." + std::string(name);
}

/// `parent[index]`: an element of a caller-supplied closure list.
[[nodiscard]] std::string indexed(std::string_view parent, std::size_t index) {
  return std::string(parent) + "[" + std::to_string(index) + "]";
}

[[nodiscard]] std::string component_path(
    const core::ControllableComponentId& component_id) {
  return keyed("$.controllable_components", component_id.value());
}

template <typename Key>
[[nodiscard]] bool contains_id(const std::set<Key>& selected,
                               std::string_view id) {
  return std::any_of(selected.begin(), selected.end(),
                     [id](const Key& key) { return key.first == id; });
}

[[nodiscard]] std::map<AssetKey, const SourceVerifiedModelAsset*>
build_asset_index(
    const core::CellGraphDTO& graph,
    std::span<const SourceVerifiedModelAsset> qualified_assets) {
  std::set<AssetKey> selected;
  for (const auto& instance : graph.model_instances) {
    selected.insert(asset_key(instance));
  }

  std::map<AssetKey, const SourceVerifiedModelAsset*> result;
  for (std::size_t index = 0U; index < qualified_assets.size(); ++index) {
    const auto& asset = qualified_assets[index];
    const auto key = asset_key(asset);
    if (!selected.contains(key)) {
      // Selected at another revision: stale; not selected at all: unused.
      fail(keyed("model_assets", key.first + "@" + key.second),
           contains_id(selected, key.first) ? core::ProblemKind::stale
                                            : core::ProblemKind::invalid_value);
    }
    if (!result.emplace(key, &asset).second) {
      fail(keyed("model_assets", key.first + "@" + key.second),
           core::ProblemKind::duplicate);
    }
  }
  for (const auto& instance : graph.model_instances) {
    if (!result.contains(asset_key(instance))) {
      // The instance selects an asset the closure does not carry.
      fail(member(keyed("$.model_instances",
                        instance.model_instance_id.value()),
                  "model_asset_id"),
           core::ProblemKind::unknown_reference);
    }
  }
  return result;
}

[[nodiscard]] std::map<ComponentTypeKey, const QualifiedComponentType*>
build_type_index(
    const core::CellGraphDTO& graph,
    std::span<const QualifiedComponentType> qualified_types) {
  std::set<ComponentTypeKey> selected;
  for (const auto& component : graph.controllable_components) {
    selected.insert(type_key(component));
  }

  std::map<ComponentTypeKey, const QualifiedComponentType*> result;
  for (std::size_t index = 0U; index < qualified_types.size(); ++index) {
    const auto& type = qualified_types[index];
    const auto key = type_key(type);
    if (!selected.contains(key)) {
      // Selected at another revision: stale; not selected at all: unused.
      fail(indexed("component_types", index),
           contains_id(selected, key.first) ? core::ProblemKind::stale
                                            : core::ProblemKind::invalid_value);
    }
    if (!result.emplace(key, &type).second) {
      fail(indexed("component_types", index), core::ProblemKind::duplicate);
    }
  }
  for (const auto& component : graph.controllable_components) {
    if (!result.contains(type_key(component))) {
      // The component selects a type the closure does not carry.
      fail(member(component_path(component.controllable_component_id),
                  "component_type_id"),
           core::ProblemKind::unknown_reference);
    }
  }
  return result;
}

template <typename Binding, typename Id, typename IdGetter>
[[nodiscard]] const Binding& require_binding(
    const std::vector<Binding>& bindings, const Id& id, IdGetter get_id,
    std::string_view path) {
  const auto found = std::lower_bound(
      bindings.begin(), bindings.end(), id,
      [&get_id](const Binding& binding, const Id& selected_id) {
        return get_id(binding).value() < selected_id.value();
      });
  if (found == bindings.end() || get_id(*found) != id) {
    // The selected asset role is not bound in the model asset.
    fail(path, core::ProblemKind::unknown_reference);
  }
  return *found;
}

struct RoleContext final {
  StructuralModelOccurrence occurrence;
  const SourceVerifiedModelAsset* asset;
};

[[nodiscard]] const RoleContext& require_role(
    const std::map<std::string, RoleContext, std::less<>>& roles,
    const core::ModelRoleId& role_id, std::string_view context) {
  const auto found = roles.find(role_id.value());
  if (found == roles.end()) {
    fail(member(context, "model_role_id"), core::ProblemKind::unknown_reference);
  }
  return found->second;
}

[[nodiscard]] StructuralFrameResolution resolve_frame(
    const std::map<std::string, RoleContext, std::less<>>& roles,
    const core::ModelRoleId& model_role_id,
    const core::FrameRoleId& frame_role_id, std::string_view context,
    std::string_view frame_member) {
  const auto& role = require_role(roles, model_role_id, context);
  const auto& asset = role.asset->value();
  const auto& binding = require_binding(
      asset.frame_role_bindings, frame_role_id,
      [](const core::ModelFrameRoleBindingDTO& value)
          -> const core::FrameRoleId& { return value.frame_role_id; },
      member(context, frame_member));
  return {role.occurrence, frame_role_id, core::frame_role_link_name(binding)};
}

void require_asset_root(
    const std::map<std::string, RoleContext, std::less<>>& roles,
    const core::ComponentTypeModelFrameRefDTO& frame,
    std::string_view context) {
  const auto& role = require_role(roles, frame.model_role_id, context);
  if (frame.frame_role_id != role.asset->value().root_frame_role_id) {
    fail(member(context, "frame_role_id"), core::ProblemKind::mismatch);
  }
}

[[nodiscard]] StructuralCommandTargetResolution resolve_target(
    const core::ComponentTypeCommandTargetDTO& target,
    const std::map<std::string, RoleContext, std::less<>>& roles,
    std::string_view component) {
  const auto target_path = keyed(member(component, "command_targets"),
                                 target.command_target_id.value());
  StructuralCommandTargetResolution result{
      target.command_target_id, {}, {}, {}, {},
      target.default_tcp_frame_role_id};

  result.model_groups.reserve(target.model_group_roles.size());
  for (const auto& group : target.model_group_roles) {
    const auto group_path = keyed(member(target_path, "model_group_roles"),
                                  group.model_group_role_id.value());
    const auto& role = require_role(roles, group.model_role_id, group_path);
    const auto& asset = role.asset->value();
    const auto& binding = require_binding(
        asset.model_group_role_bindings, group.asset_model_group_role_id,
        [](const core::ModelGroupRoleBindingDTO& value)
            -> const core::ModelGroupRoleId& {
          return value.model_group_role_id;
        },
        member(group_path, "asset_model_group_role_id"));
    result.model_groups.push_back(
        {group.model_group_role_id, role.occurrence,
         group.asset_model_group_role_id, binding.source_group_name});
  }

  result.resources.reserve(target.resource_roles.size());
  for (const auto& resource : target.resource_roles) {
    std::visit(
        [&result, &roles, &target_path](const auto& selected) {
          using T = std::decay_t<decltype(selected)>;
          if constexpr (
              std::is_same_v<T, core::ComponentTypeModelResourceRoleDTO>) {
            const auto resource_path =
                keyed(member(target_path, "resource_roles"),
                      selected.resource_role_id.value());
            const auto& role =
                require_role(roles, selected.model_role_id, resource_path);
            const auto& asset = role.asset->value();
            const auto& binding = require_binding(
                asset.resource_role_bindings,
                selected.asset_resource_role_id,
                [](const core::ModelResourceRoleBindingDTO& value)
                    -> const core::ResourceRoleId& {
                  return value.resource_role_id;
                },
                member(resource_path, "asset_resource_role_id"));
            result.resources.emplace_back(
                StructuralModelResourceResolution{
                    selected.resource_role_id, role.occurrence,
                    selected.asset_resource_role_id,
                    binding.source_joint_names});
          } else {
            result.resources.emplace_back(
                StructuralComponentLocalResourceResolution{
                    selected.resource_role_id, selected.coordinate_kind});
          }
        },
        resource);
  }

  result.frames.reserve(target.frame_roles.size());
  for (const auto& frame : target.frame_roles) {
    result.frames.push_back(
        {frame.frame_role_id,
         resolve_frame(roles, frame.model_role_id, frame.asset_frame_role_id,
                       keyed(member(target_path, "frame_roles"),
                             frame.frame_role_id.value()),
                       "asset_frame_role_id")});
  }

  result.collision_bodies.reserve(target.collision_body_roles.size());
  for (const auto& body : target.collision_body_roles) {
    const auto body_path = keyed(member(target_path, "collision_body_roles"),
                                 body.collision_body_role_id.value());
    const auto& role = require_role(roles, body.model_role_id, body_path);
    const auto& asset = role.asset->value();
    // OD-350: a model whose collision links are all covered binds no default.
    // OD-352 A1: a model without an optional body's links binds no such body.
    // Either contributes nothing; any other unbound body is refused below.
    if ((body.optional || body.asset_collision_body_role_id.value() ==
                              core::kDefaultCollisionBodyRoleId) &&
        std::none_of(asset.collision_body_role_bindings.begin(),
                     asset.collision_body_role_bindings.end(),
                     [&body](const auto& value) {
                       return value.collision_body_role_id ==
                              body.asset_collision_body_role_id;
                     })) {
      continue;
    }
    const auto& binding = require_binding(
        asset.collision_body_role_bindings,
        body.asset_collision_body_role_id,
        [](const core::ModelCollisionBodyRoleBindingDTO& value)
            -> const core::CollisionBodyRoleId& {
          return value.collision_body_role_id;
        },
        member(body_path, "asset_collision_body_role_id"));
    result.collision_bodies.push_back(
        {body.collision_body_role_id, role.occurrence,
         body.asset_collision_body_role_id, binding.source_link_names});
  }
  return result;
}

[[nodiscard]] StructuralComponentResolution resolve_component(
    const core::ControllableComponentDTO& component,
    const QualifiedComponentType& qualified_type,
    const std::map<std::string, const core::ModelInstanceDTO*, std::less<>>&
        instances,
    const std::map<AssetKey, const SourceVerifiedModelAsset*>& assets) {
  const auto& type = qualified_type.value();
  std::set<std::string, std::less<>> declared_roles;
  for (const auto& role : type.model_roles) {
    declared_roles.insert(role.model_role_id.value());
  }

  const auto path = component_path(component.controllable_component_id);
  const auto bindings_path = member(path, "model_role_bindings");
  std::map<std::string, const core::ModelInstanceDTO*, std::less<>>
      bound_instances;
  for (const auto& binding : component.model_role_bindings) {
    const auto binding_path =
        keyed(bindings_path, binding.model_role_id.value());
    if (!declared_roles.contains(binding.model_role_id.value())) {
      // The component's type declares no such model role.
      fail(member(binding_path, "model_role_id"),
           core::ProblemKind::unknown_reference);
    }
    const auto instance = instances.find(binding.model_instance_id.value());
    if (instance == instances.end()) {
      fail(member(binding_path, "model_instance_id"),
           core::ProblemKind::unknown_reference);
    }
    if (!bound_instances
             .emplace(binding.model_role_id.value(), instance->second)
             .second) {
      fail(binding_path, core::ProblemKind::duplicate);
    }
  }
  if (bound_instances.size() != declared_roles.size()) {
    // A declared model role has no exactly-one binding: name it.
    const auto missing = std::find_if(
        declared_roles.begin(), declared_roles.end(),
        [&bound_instances](const std::string& role) {
          return !bound_instances.contains(role);
        });
    fail(missing == declared_roles.end() ? bindings_path
                                         : keyed(bindings_path, *missing),
         core::ProblemKind::missing);
  }

  std::map<std::string, RoleContext, std::less<>> roles;
  std::vector<StructuralModelOccurrence> model_roles;
  model_roles.reserve(type.model_roles.size());
  for (const auto& declared : type.model_roles) {
    const auto* instance = bound_instances.at(declared.model_role_id.value());
    const auto asset = assets.find(asset_key(*instance));
    if (asset == assets.end()) {
      // The asset index holds every selected asset (build_asset_index).
      fail(member(keyed("$.model_instances",
                        instance->model_instance_id.value()),
                  "model_asset_id"),
           core::ProblemKind::unknown_reference);
    }
    StructuralModelOccurrence occurrence{
        declared.model_role_id, instance->model_instance_id,
        instance->model_asset_id, instance->model_revision};
    model_roles.push_back(occurrence);
    roles.emplace(declared.model_role_id.value(),
                  RoleContext{std::move(occurrence), asset->second});
  }

  std::optional<StructuralFrameResolution> component_root;
  if (type.component_root.has_value()) {
    const auto root_path = member(path, "component_root");
    require_asset_root(roles, *type.component_root, root_path);
    component_root =
        resolve_frame(roles, type.component_root->model_role_id,
                      type.component_root->frame_role_id, root_path,
                      "frame_role_id");
  }

  std::vector<StructuralModelMountResolution> mounts;
  mounts.reserve(type.model_mounts.size());
  for (std::size_t index = 0U; index < type.model_mounts.size(); ++index) {
    const auto& mount = type.model_mounts[index];
    const auto mount_path = indexed(member(path, "model_mounts"), index);
    const auto parent_path = member(mount_path, "parent");
    const auto child_path = member(mount_path, "child");
    require_asset_root(roles, mount.child, child_path);
    mounts.push_back(
        {resolve_frame(roles, mount.parent.model_role_id,
                       mount.parent.frame_role_id, parent_path,
                       "frame_role_id"),
         resolve_frame(roles, mount.child.model_role_id,
                       mount.child.frame_role_id, child_path,
                       "frame_role_id"),
         mount.child_frame_pose_in_parent_frame});
  }

  std::vector<StructuralCommandTargetResolution> targets;
  targets.reserve(type.command_targets.size());
  for (const auto& target : type.command_targets) {
    targets.push_back(resolve_target(target, roles, path));
  }

  std::vector<StructuralAttachmentInterfaceResolution> interfaces;
  interfaces.reserve(type.attachment_interfaces.size());
  for (const auto& interface : type.attachment_interfaces) {
    interfaces.push_back(
        {interface.attachment_interface_id,
         resolve_frame(roles, interface.model_role_id,
                       interface.frame_role_id,
                       keyed(member(path, "attachment_interfaces"),
                             interface.attachment_interface_id.value()),
                       "frame_role_id"),
         interface.accepts_tags, interface.max_attachments});
  }

  return {
      component.controllable_component_id,
      component.component_type_id,
      component.component_type_revision,
      type.tags,
      std::move(model_roles),
      std::move(component_root),
      std::move(mounts),
      std::move(targets),
      std::move(interfaces),
  };
}

[[nodiscard]] const StructuralAttachmentInterfaceResolution&
require_attachment_interface(
    const StructuralComponentResolution& component,
    const core::AttachmentInterfaceId& interface_id, std::string_view path) {
  const auto found = std::lower_bound(
      component.attachment_interfaces.begin(),
      component.attachment_interfaces.end(), interface_id,
      [](const StructuralAttachmentInterfaceResolution& value,
         const core::AttachmentInterfaceId& selected_id) {
        return value.attachment_interface_id.value() < selected_id.value();
      });
  if (found == component.attachment_interfaces.end() ||
      found->attachment_interface_id != interface_id) {
    fail(path, core::ProblemKind::unknown_reference);
  }
  return *found;
}

[[nodiscard]] bool tags_intersect(const std::vector<std::string>& accepted,
                                  const std::vector<std::string>& offered) {
  auto accepted_it = accepted.begin();
  auto offered_it = offered.begin();
  while (accepted_it != accepted.end() && offered_it != offered.end()) {
    if (*accepted_it == *offered_it) {
      return true;
    }
    if (*accepted_it < *offered_it) {
      ++accepted_it;
    } else {
      ++offered_it;
    }
  }
  return false;
}

}  // namespace

StructurallyQualifiedCellGraph qualify_cell_structure(
    const GraphRevisionVerifiedCellGraph& verified_graph,
    std::span<const SourceVerifiedModelAsset> qualified_assets,
    std::span<const QualifiedComponentType> qualified_types) {
  const auto& graph = verified_graph.graph();
  const auto asset_index = build_asset_index(graph, qualified_assets);
  const auto type_index = build_type_index(graph, qualified_types);

  std::map<AssetKey, std::uint64_t> asset_occurrences;
  std::map<std::string, const core::ModelInstanceDTO*, std::less<>>
      instance_index;
  for (const auto& instance : graph.model_instances) {
    instance_index.emplace(instance.model_instance_id.value(), &instance);
    const auto key = asset_key(instance);
    auto& count = asset_occurrences[key];
    ++count;
    const auto* asset = asset_index.at(key);
    if (count > 1U &&
        asset->value().instance_cardinality ==
            core::ModelAssetInstanceCardinality::kOnePerCell) {
      // A one-per-cell asset selected by a second model instance.
      fail(member(keyed("$.model_instances",
                        instance.model_instance_id.value()),
                  "model_asset_id"),
           core::ProblemKind::cardinality);
    }
  }

  std::vector<StructuralComponentResolution> components;
  components.reserve(graph.controllable_components.size());
  for (const auto& component : graph.controllable_components) {
    components.push_back(resolve_component(
        component, *type_index.at(type_key(component)), instance_index,
        asset_index));
  }

  std::map<std::string, const StructuralComponentResolution*, std::less<>>
      component_index;
  for (const auto& component : components) {
    component_index.emplace(component.controllable_component_id.value(),
                            &component);
  }

  struct ModelOwner final {
    const StructuralComponentResolution* component;
    const StructuralModelOccurrence* role;
  };
  std::map<std::string, ModelOwner, std::less<>> model_owners;
  for (const auto& component : components) {
    for (const auto& role : component.model_roles) {
      model_owners.emplace(role.model_instance_id.value(),
                           ModelOwner{&component, &role});
    }
  }
  std::set<std::string, std::less<>> attached_components;
  for (const auto& attachment : graph.component_attachments) {
    attached_components.insert(
        attachment.child.controllable_component_id.value());
  }

  std::vector<StructuralModelInstanceResolution> model_instances;
  model_instances.reserve(graph.model_instances.size());
  for (const auto& instance : graph.model_instances) {
    const auto* asset = asset_index.at(asset_key(instance));
    const auto owner = model_owners.find(instance.model_instance_id.value());
    if (owner == model_owners.end()) {
      model_instances.push_back(
          {instance.model_instance_id, instance.model_asset_id,
           instance.model_revision,
           asset->source_ir().semantic_index().root_link_name,
           std::nullopt, std::nullopt,
           StructuralPlacementSource::kDirectModelPoseInCell});
      continue;
    }

    const auto* component = owner->second.component;
    const bool is_component_root =
        component->component_root.has_value() &&
        component->component_root->model.model_instance_id ==
            instance.model_instance_id;
    const auto placement_source =
        !is_component_root
            ? StructuralPlacementSource::kDerivedFromComponentModelMount
            : (attached_components.contains(
                   component->controllable_component_id.value())
                   ? StructuralPlacementSource::
                         kDerivedFromComponentAttachment
                   : StructuralPlacementSource::kDirectComponentPoseInCell);
    model_instances.push_back(
        {instance.model_instance_id, instance.model_asset_id,
         instance.model_revision,
         asset->source_ir().semantic_index().root_link_name,
         component->controllable_component_id,
         owner->second.role->model_role_id, placement_source});
  }

  using EndpointKey = std::pair<std::string, std::string>;
  std::map<EndpointKey, std::uint64_t> endpoint_use_count;
  // Per parent interface, the tools (components tagged `tool`),
  // all primary marks, and the primary marks on tools.
  std::map<EndpointKey, std::uint64_t> tool_count;
  std::map<EndpointKey, std::uint64_t> primary_count;
  std::map<EndpointKey, std::uint64_t> tool_primary_count;
  std::vector<StructuralAttachmentResolution> attachments;
  attachments.reserve(graph.component_attachments.size());
  for (const auto& attachment : graph.component_attachments) {
    const auto attachment_path =
        keyed("$.component_attachments",
              attachment.component_attachment_id.value());
    const auto parent_path = member(attachment_path, "parent");
    const auto child_path = member(attachment_path, "child");
    const auto parent_component = component_index.find(
        attachment.parent.controllable_component_id.value());
    const auto child_component = component_index.find(
        attachment.child.controllable_component_id.value());
    if (parent_component == component_index.end()) {
      fail(member(parent_path, "controllable_component_id"),
           core::ProblemKind::unknown_reference);
    }
    if (child_component == component_index.end()) {
      fail(member(child_path, "controllable_component_id"),
           core::ProblemKind::unknown_reference);
    }
    const auto parent_interface_path =
        member(parent_path, "attachment_interface_id");
    const auto child_interface_path =
        member(child_path, "attachment_interface_id");
    const auto& parent_interface = require_attachment_interface(
        *parent_component->second,
        attachment.parent.attachment_interface_id, parent_interface_path);
    const auto& child_interface = require_attachment_interface(
        *child_component->second,
        attachment.child.attachment_interface_id, child_interface_path);
    if (!child_component->second->component_root.has_value() ||
        child_interface.frame != *child_component->second->component_root) {
      // The child interface must resolve to the child component root.
      fail(child_interface_path, core::ProblemKind::graph_shape);
    }

    if (!tags_intersect(parent_interface.accepts_tags,
                        child_component->second->component_tags)) {
      // The parent interface accepts no tag the child offers.
      fail(parent_interface_path, core::ProblemKind::mismatch);
    }
    if (!tags_intersect(child_interface.accepts_tags,
                        parent_component->second->component_tags)) {
      // The child interface accepts no tag the parent offers.
      fail(child_interface_path, core::ProblemKind::mismatch);
    }

    const EndpointKey parent_key{
        parent_component->first,
        parent_interface.attachment_interface_id.value()};
    const EndpointKey child_key{
        child_component->first,
        child_interface.attachment_interface_id.value()};
    if (++endpoint_use_count[parent_key] > parent_interface.max_attachments) {
      fail(parent_interface_path, core::ProblemKind::too_large);
    }
    if (++endpoint_use_count[child_key] > child_interface.max_attachments) {
      fail(child_interface_path, core::ProblemKind::too_large);
    }
    const auto& child_tags = child_component->second->component_tags;
    const bool tool = std::find(child_tags.begin(), child_tags.end(),
                                kToolTag) != child_tags.end();
    if (tool) ++tool_count[parent_key];
    if (attachment.primary) ++primary_count[parent_key];
    if (tool && attachment.primary) ++tool_primary_count[parent_key];

    attachments.push_back(
        {attachment.component_attachment_id,
         {attachment.parent.controllable_component_id,
          attachment.parent.attachment_interface_id,
          parent_interface.frame},
         {attachment.child.controllable_component_id,
          attachment.child.attachment_interface_id, child_interface.frame},
         attachment.child_interface_pose_in_parent_interface});
  }
  // Two or more tools on one parent interface need exactly one
  // primary mark there, on one of the tools. Other components sharing the
  // interface (a camera without the `tool` tag) need none.
  for (const auto& [parent_key, tools] : tool_count) {
    const auto primaries = primary_count[parent_key];
    if (tools > 1U &&
        (primaries != 1U || tool_primary_count[parent_key] != 1U)) {
      throw core::TypedError(core::MakeError("mount_primary_tool_required"));
    }
  }

  std::vector<const SourceVerifiedModelAsset*> ordered_assets;
  ordered_assets.reserve(qualified_assets.size());
  for (const auto& asset : qualified_assets) {
    ordered_assets.push_back(&asset);
  }
  std::sort(
      ordered_assets.begin(), ordered_assets.end(),
      [](const SourceVerifiedModelAsset* left,
         const SourceVerifiedModelAsset* right) {
        const auto& left_value = left->value();
        const auto& right_value = right->value();
        return std::tie(left_value.model_asset_id,
                        left_value.model_revision) <
               std::tie(right_value.model_asset_id,
                        right_value.model_revision);
      });
  std::vector<SourceVerifiedModelAsset> owned_assets;
  owned_assets.reserve(ordered_assets.size());
  for (const auto* asset : ordered_assets) {
    owned_assets.push_back(*asset);
  }

  std::vector<const QualifiedComponentType*> ordered_types;
  ordered_types.reserve(qualified_types.size());
  for (const auto& type : qualified_types) {
    ordered_types.push_back(&type);
  }
  std::sort(
      ordered_types.begin(), ordered_types.end(),
      [](const QualifiedComponentType* left,
         const QualifiedComponentType* right) {
        const auto& left_value = left->value();
        const auto& right_value = right->value();
        return std::tie(left_value.component_type_id,
                        left_value.component_type_revision) <
               std::tie(right_value.component_type_id,
                        right_value.component_type_revision);
      });
  std::vector<QualifiedComponentType> owned_types;
  owned_types.reserve(ordered_types.size());
  for (const auto* type : ordered_types) {
    owned_types.push_back(*type);
  }

  return StructurallyQualifiedCellGraph(
      verified_graph, std::move(owned_assets), std::move(owned_types),
      std::move(model_instances), std::move(components),
      std::move(attachments));
}

}  // namespace manyforge::deployment::detail
