#include "manyforge_deployment/component_type_codec.hpp"
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "catalog_record_referent_internal.hpp"
#include "content_identity_internal.hpp"
#include "compiler_semantic_limits_internal.hpp"

namespace manyforge::deployment {
namespace {

using CapabilityKey = std::pair<std::string, std::string>;
using ModelSourceKey = std::pair<std::string, std::string>;
using CapabilityIndex =
    std::map<CapabilityKey, const QualifiedCapabilityDefinition*>;

[[noreturn]] void fail(std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

/// The normalized document's root path; every problem path below starts here.
constexpr std::string_view kRootPath = "manyforge.component_type.v1";

[[nodiscard]] std::string member_path(std::string_view parent,
                                      std::string_view name) {
  return std::string(parent) + "." + std::string(name);
}

[[nodiscard]] std::string index_path(std::string_view parent,
                                     std::size_t index) {
  return std::string(parent) + "[" + std::to_string(index) + "]";
}

[[nodiscard]] const CanonicalValue& require_member(
    const CanonicalValue& object, std::string_view parent,
    std::string_view name) {
  const auto* member = object.find_object_member(name);
  if (member == nullptr) {
    fail(member_path(parent, name), core::ProblemKind::missing);
  }
  return *member;
}

[[nodiscard]] const std::string& require_string(
    const CanonicalValue& value, std::string_view path) {
  const auto* text = std::get_if<std::string>(&value.storage());
  if (text == nullptr) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return *text;
}

/// The string member `name` of `object` at `parent`.
[[nodiscard]] const std::string& require_string_member(
    const CanonicalValue& object, std::string_view parent,
    std::string_view name) {
  return require_string(require_member(object, parent, name),
                        member_path(parent, name));
}

[[nodiscard]] const CanonicalValue::Array& require_array(
    const CanonicalValue& value, std::string_view path) {
  const auto* array = std::get_if<CanonicalValue::Array>(&value.storage());
  if (array == nullptr) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return *array;
}

[[nodiscard]] bool require_bool(const CanonicalValue& value,
                                std::string_view path) {
  const auto* flag = std::get_if<bool>(&value.storage());
  if (flag == nullptr) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return *flag;
}

[[nodiscard]] double require_number(const CanonicalValue& value,
                                    std::string_view path) {
  const auto* number = std::get_if<double>(&value.storage());
  if (number == nullptr) {
    fail(path, core::ProblemKind::wrong_type);
  }
  if (!std::isfinite(*number)) {
    fail(path, core::ProblemKind::not_finite);
  }
  return *number;
}

[[nodiscard]] std::uint64_t require_positive_integer(
    const CanonicalValue& value, std::string_view path,
    const std::uint64_t maximum =
        core::kMaxComponentTypeAttachmentsPerInterface) {
  const auto number = require_number(value, path);
  if (std::floor(number) != number || number < 1.0 ||
      number > static_cast<double>(maximum)) {
    fail(path, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] std::vector<std::string> decode_strings(
    const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<std::string> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    result.push_back(require_string(source[index], index_path(path, index)));
  }
  return result;
}

[[nodiscard]] core::ComponentTypeModelFrameRefDTO decode_frame_ref(
    const CanonicalValue& value, std::string_view path) {
  return {
      core::ModelRoleId(require_string_member(value, path, "model_role_id")),
      core::FrameRoleId(require_string_member(value, path, "frame_role_id")),
  };
}

[[nodiscard]] core::PlacementPoseDTO decode_placement_pose(
    const CanonicalValue& value, std::string_view path) {
  const auto position_path = member_path(path, "position_m");
  const auto orientation_path = member_path(path, "orientation_xyzw");
  const auto& position = require_array(
      require_member(value, path, "position_m"), position_path);
  const auto& orientation = require_array(
      require_member(value, path, "orientation_xyzw"), orientation_path);
  if (position.size() != 3U) {
    fail(position_path, core::ProblemKind::cardinality);
  }
  if (orientation.size() != 4U) {
    fail(orientation_path, core::ProblemKind::cardinality);
  }

  core::PlacementPoseDTO result;
  for (std::size_t index = 0U; index < result.position_m.size(); ++index) {
    result.position_m[index] =
        require_number(position[index], index_path(position_path, index));
  }
  double norm_squared = 0.0;
  for (std::size_t index = 0U; index < result.orientation_xyzw.size();
       ++index) {
    result.orientation_xyzw[index] = require_number(
        orientation[index], index_path(orientation_path, index));
    norm_squared +=
        result.orientation_xyzw[index] * result.orientation_xyzw[index];
  }
  if (!std::isfinite(norm_squared) ||
      std::abs(norm_squared - 1.0) >
          detail::kQuaternionNormSquaredTolerance) {
    fail(orientation_path, core::ProblemKind::out_of_range);
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeModelRoleDTO>
decode_model_roles(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeModelRoleDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    if (require_string_member(item, row, "cardinality") != "exactly_one") {
      fail(member_path(row, "cardinality"), core::ProblemKind::unsupported);
    }
    result.push_back({
        core::ModelRoleId(require_string_member(item, row, "model_role_id")),
        core::ComponentTypeModelRoleCardinality::kExactlyOne,
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeModelMountDTO>
decode_model_mounts(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeModelMountDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    result.push_back({
        decode_frame_ref(require_member(item, row, "parent"),
                         member_path(row, "parent")),
        decode_frame_ref(require_member(item, row, "child"),
                         member_path(row, "child")),
        decode_placement_pose(
            require_member(item, row, "child_frame_pose_in_parent_frame"),
            member_path(row, "child_frame_pose_in_parent_frame")),
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeModelGroupRoleDTO>
decode_group_roles(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeModelGroupRoleDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    result.push_back({
        core::ModelGroupRoleId(
            require_string_member(item, row, "model_group_role_id")),
        core::ModelRoleId(require_string_member(item, row, "model_role_id")),
        core::ModelGroupRoleId(
            require_string_member(item, row, "asset_model_group_role_id")),
    });
  }
  return result;
}

[[nodiscard]] core::ComponentTypeResourceSourceKind decode_source_kind(
    const CanonicalValue& value, std::string_view path) {
  const auto& source_kind = require_string(value, path);
  if (source_kind == "model_role") {
    return core::ComponentTypeResourceSourceKind::kModelRole;
  }
  if (source_kind == "component_local") {
    return core::ComponentTypeResourceSourceKind::kComponentLocal;
  }
  fail(path, core::ProblemKind::unsupported);
}

[[nodiscard]] std::optional<core::CoordinateKind>
decode_optional_coordinate_kind(const CanonicalValue& value,
                                std::string_view parent) {
  const auto* member = value.find_object_member("coordinate_kind");
  if (member == nullptr) {
    return std::nullopt;
  }
  const auto path = member_path(parent, "coordinate_kind");
  const auto& kind = require_string(*member, path);
  if (kind == "angular") {
    return core::CoordinateKind::kAngular;
  }
  if (kind == "linear") {
    return core::CoordinateKind::kLinear;
  }
  fail(path, core::ProblemKind::unsupported);
}

[[nodiscard]] std::vector<core::ComponentTypeResourceRoleDTO>
decode_resource_roles(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeResourceRoleDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    const auto kind = decode_source_kind(
        require_member(item, row, "source_kind"),
        member_path(row, "source_kind"));
    if (kind == core::ComponentTypeResourceSourceKind::kModelRole) {
      result.emplace_back(core::ComponentTypeModelResourceRoleDTO{
          core::ResourceRoleId(
              require_string_member(item, row, "resource_role_id")),
          core::ModelRoleId(require_string_member(item, row, "model_role_id")),
          core::ResourceRoleId(
              require_string_member(item, row, "asset_resource_role_id")),
      });
    } else {
      result.emplace_back(core::ComponentTypeLocalResourceRoleDTO{
          core::ResourceRoleId(
              require_string_member(item, row, "resource_role_id")),
          decode_optional_coordinate_kind(item, row),
      });
    }
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeFrameRoleDTO>
decode_frame_roles(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeFrameRoleDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    std::vector<core::CollisionBodyRoleId> contact_body_role_ids;
    if (const auto* contact_bodies =
            item.find_object_member("contact_body_role_ids")) {
      const auto bodies_path = member_path(row, "contact_body_role_ids");
      const auto& values = require_array(*contact_bodies, bodies_path);
      if (values.size() > core::kMaxComponentTypeTargetRoleAliases) {
        fail(bodies_path, core::ProblemKind::too_large);
      }
      contact_body_role_ids.reserve(values.size());
      for (std::size_t body = 0U; body < values.size(); ++body) {
        contact_body_role_ids.emplace_back(
            require_string(values[body], index_path(bodies_path, body)));
      }
    }
    bool tcp = false;
    if (const auto* tagged = item.find_object_member("tcp")) {
      tcp = require_bool(*tagged, member_path(row, "tcp"));
    }
    result.push_back({
        core::FrameRoleId(require_string_member(item, row, "frame_role_id")),
        core::ModelRoleId(require_string_member(item, row, "model_role_id")),
        core::FrameRoleId(
            require_string_member(item, row, "asset_frame_role_id")),
        std::move(contact_body_role_ids),
        tcp,
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeCollisionBodyRoleDTO>
decode_collision_body_roles(const CanonicalValue& value,
                            std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeCollisionBodyRoleDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    bool optional = false;
    if (const auto* tagged = item.find_object_member("optional")) {
      optional = require_bool(*tagged, member_path(row, "optional"));
    }
    std::optional<core::ComponentTypeSpringSliderDTO> spring_slider;
    if (const auto* slider = item.find_object_member("spring_slider")) {
      const auto slider_path = member_path(row, "spring_slider");
      const auto axis_path = member_path(slider_path, "axis");
      const auto& axis =
          require_array(require_member(*slider, slider_path, "axis"), axis_path);
      if (axis.size() != 3U) fail(axis_path, core::ProblemKind::cardinality);
      core::ComponentTypeSpringSliderDTO decoded;
      for (std::size_t axis_index = 0; axis_index != axis.size(); ++axis_index)
        decoded.axis[axis_index] =
            require_number(axis[axis_index], index_path(axis_path, axis_index));
      const auto number = [&](std::string_view name) {
        return require_number(require_member(*slider, slider_path, name),
                              member_path(slider_path, name));
      };
      decoded.stroke_m = number("stroke_m");
      decoded.trip_depth_m = number("trip_depth_m");
      if (const auto* release = slider->find_object_member("release_depth_m"))
        decoded.release_depth_m =
            require_number(*release, member_path(slider_path, "release_depth_m"));
      decoded.max_compression_step_m = number("max_compression_step_m");
      spring_slider = decoded;
    }
    result.push_back({
        core::CollisionBodyRoleId(
            require_string_member(item, row, "collision_body_role_id")),
        core::ModelRoleId(require_string_member(item, row, "model_role_id")),
        core::CollisionBodyRoleId(
            require_string_member(item, row, "asset_collision_body_role_id")),
        optional,
        std::move(spring_slider),
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeCapabilityDTO>
decode_capabilities(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeCapabilityDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    result.push_back({
        core::CapabilityId(require_string_member(item, row, "capability_id")),
        core::CapabilityDefinitionRevision(require_string_member(
            item, row, "capability_definition_revision")),
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeCommandTargetDTO>
decode_command_targets(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeCommandTargetDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    std::optional<core::FrameRoleId> default_tcp;
    if (const auto* selected =
            item.find_object_member("default_tcp_frame_role_id")) {
      default_tcp = core::FrameRoleId(require_string(
          *selected, member_path(row, "default_tcp_frame_role_id")));
    }
    std::optional<core::CollisionBodyRoleId> grip_body;
    if (const auto* selected = item.find_object_member("grip_body_role_id")) {
      grip_body = core::CollisionBodyRoleId(
          require_string(*selected, member_path(row, "grip_body_role_id")));
    }
    const auto list = [&](std::string_view name) -> const CanonicalValue& {
      return require_member(item, row, name);
    };
    result.push_back({
        core::CommandTargetId(
            require_string_member(item, row, "command_target_id")),
        decode_group_roles(list("model_group_roles"),
                           member_path(row, "model_group_roles")),
        decode_resource_roles(list("resource_roles"),
                              member_path(row, "resource_roles")),
        decode_frame_roles(list("frame_roles"),
                           member_path(row, "frame_roles")),
        decode_collision_body_roles(list("collision_body_roles"),
                                    member_path(row, "collision_body_roles")),
        decode_capabilities(list("capabilities"),
                            member_path(row, "capabilities")),
        std::move(default_tcp),
        std::move(grip_body),
        require_positive_integer(
            require_member(item, row, "max_attached_objects"),
            member_path(row, "max_attached_objects"),
            core::kMaxComponentTypeAttachedObjectsPerTarget),
    });
  }
  return result;
}

[[nodiscard]] std::vector<core::ComponentTypeAttachmentInterfaceDTO>
decode_attachment_interfaces(const CanonicalValue& value,
                             std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ComponentTypeAttachmentInterfaceDTO> result;
  result.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    result.push_back({
        core::AttachmentInterfaceId(
            require_string_member(item, row, "attachment_interface_id")),
        core::ModelRoleId(require_string_member(item, row, "model_role_id")),
        core::FrameRoleId(require_string_member(item, row, "frame_role_id")),
        decode_strings(require_member(item, row, "accepts_tags"),
                       member_path(row, "accepts_tags")),
        require_positive_integer(require_member(item, row, "max_attachments"),
                                 member_path(row, "max_attachments")),
    });
  }
  return result;
}

[[nodiscard]] core::ComponentTypeDTO decode_normalized(
    const CanonicalValue& normalized) {
  const auto path = [](std::string_view name) {
    return member_path(kRootPath, name);
  };
  const auto member = [&normalized](std::string_view name)
      -> const CanonicalValue& {
    return require_member(normalized, kRootPath, name);
  };
  std::optional<core::ComponentTypeModelFrameRefDTO> root;
  if (const auto* component_root =
          normalized.find_object_member("component_root");
      component_root != nullptr) {
    root = decode_frame_ref(*component_root, path("component_root"));
  }
  return {
      core::ComponentTypeId(
          require_string_member(normalized, kRootPath, "component_type_id")),
      core::ComponentTypeRevision(require_string_member(
          normalized, kRootPath, "component_type_revision")),
      decode_strings(member("tags"), path("tags")),
      decode_model_roles(member("model_roles"), path("model_roles")),
      std::move(root),
      decode_model_mounts(member("model_mounts"), path("model_mounts")),
      decode_command_targets(member("command_targets"),
                             path("command_targets")),
      decode_attachment_interfaces(member("attachment_interfaces"),
                                   path("attachment_interfaces")),
  };
}

[[nodiscard]] CapabilityKey capability_key(
    const core::CapabilityId& id,
    const core::CapabilityDefinitionRevision& revision) {
  return {id.value(), revision.value()};
}

/// The caller's qualified capability dependency view (the function input
/// beside the document).
constexpr std::string_view kCapabilitiesPath = "qualified_capabilities";

[[nodiscard]] CapabilityIndex build_capability_index(
    std::span<const QualifiedCapabilityDefinition> capabilities) {
  if (capabilities.size() >
      core::kMaxComponentTypeCapabilityDependencies) {
    fail(kCapabilitiesPath, core::ProblemKind::too_large);
  }
  CapabilityIndex result;
  std::map<std::string, std::string, std::less<>> revisions_by_id;
  for (std::size_t index = 0U; index < capabilities.size(); ++index) {
    const auto& capability = capabilities[index];
    const auto& value = capability.value();
    const auto [revision, inserted_revision] = revisions_by_id.emplace(
        value.capability_id.value(),
        value.capability_definition_revision.value());
    if (!inserted_revision &&
        revision->second != value.capability_definition_revision.value()) {
      fail(index_path(kCapabilitiesPath, index),
           core::ProblemKind::ambiguous_reference);
    }
    if (!result
             .emplace(capability_key(
                          value.capability_id,
                          value.capability_definition_revision),
                      &capability)
             .second) {
      fail(index_path(kCapabilitiesPath, index),
           core::ProblemKind::duplicate);
    }
  }
  return result;
}

/// The qualified definition a target's capability row selects; the row's
/// path names the selecting row. A row whose capability ID is present at
/// another revision selects a stale revision; otherwise the definition is
/// missing from the dependency view.
[[nodiscard]] const QualifiedCapabilityDefinition&
require_qualified_capability(const CapabilityIndex& capabilities,
                             const CapabilityKey& key,
                             std::string_view row) {
  const auto exact = capabilities.find(key);
  if (exact != capabilities.end()) {
    return *exact->second;
  }
  const bool stale = std::any_of(
      capabilities.begin(), capabilities.end(),
      [&key](const auto& entry) { return entry.first.first == key.first; });
  if (stale) {
    fail(member_path(row, "capability_definition_revision"),
         core::ProblemKind::stale);
  }
  fail(member_path(row, "capability_id"),
       core::ProblemKind::unknown_reference);
}

/// `model_role_id` (at `path`) names one of the type's model roles.
void require_model_role(const std::set<std::string>& model_roles,
                        const core::ModelRoleId& model_role_id,
                        std::string_view path) {
  if (!model_roles.contains(model_role_id.value())) {
    fail(path, core::ProblemKind::unknown_reference);
  }
}

[[nodiscard]] std::string root_member(std::string_view name) {
  return member_path(kRootPath, name);
}

void validate_structure(const core::ComponentTypeDTO& type,
                        const std::set<std::string>& model_roles) {
  if (model_roles.empty()) {
    if (type.component_root.has_value()) {
      fail(root_member("component_root"), core::ProblemKind::not_allowed);
    }
    if (!type.model_mounts.empty()) {
      fail(root_member("model_mounts"), core::ProblemKind::not_allowed);
    }
    if (!type.attachment_interfaces.empty()) {
      fail(root_member("attachment_interfaces"),
           core::ProblemKind::not_allowed);
    }
    return;
  }
  if (!type.component_root.has_value()) {
    fail(root_member("component_root"), core::ProblemKind::missing);
  }
  require_model_role(model_roles, type.component_root->model_role_id,
                     member_path(root_member("component_root"),
                                 "model_role_id"));
  if (type.model_mounts.size() + 1U != model_roles.size()) {
    fail(root_member("model_mounts"), core::ProblemKind::cardinality);
  }

  const auto& root = type.component_root->model_role_id.value();
  std::map<std::string, std::vector<std::string>, std::less<>> children;
  for (const auto& role : model_roles) {
    children.emplace(role, std::vector<std::string>{});
  }
  std::set<std::string> child_roles;
  for (std::size_t index = 0U; index < type.model_mounts.size(); ++index) {
    const auto& mount = type.model_mounts[index];
    const auto row = index_path(root_member("model_mounts"), index);
    const auto child_path = member_path(member_path(row, "child"),
                                        "model_role_id");
    require_model_role(model_roles, mount.parent.model_role_id,
                       member_path(member_path(row, "parent"),
                                   "model_role_id"));
    require_model_role(model_roles, mount.child.model_role_id, child_path);
    const auto& parent = mount.parent.model_role_id.value();
    const auto& child = mount.child.model_role_id.value();
    if (parent == child) {
      fail(child_path, core::ProblemKind::graph_shape);
    }
    if (child == root) {
      fail(child_path, core::ProblemKind::graph_shape);
    }
    if (!child_roles.insert(child).second) {
      fail(child_path, core::ProblemKind::duplicate);
    }
    children.at(parent).push_back(child);
  }
  if (child_roles.size() + 1U != model_roles.size()) {
    fail(root_member("model_mounts"), core::ProblemKind::graph_shape);
  }

  std::set<std::string> visited;
  std::vector<std::string> pending{root};
  while (!pending.empty()) {
    auto role = std::move(pending.back());
    pending.pop_back();
    if (!visited.insert(role).second) {
      fail(root_member("model_mounts"), core::ProblemKind::graph_shape);
    }
    for (const auto& child : children.at(role)) {
      pending.push_back(child);
    }
  }
  if (visited.size() != model_roles.size()) {
    fail(root_member("model_mounts"), core::ProblemKind::graph_shape);
  }
}

/// The member names of one alias row: its target-local alias and the exact
/// asset role it maps.
struct AliasFields final {
  std::string_view alias;
  std::string_view asset;
};

template <typename AliasId, typename AssetId, typename Row,
          typename AliasAccessor, typename ModelAccessor,
          typename AssetAccessor>
void validate_model_aliases(const std::vector<Row>& rows,
                            const std::set<std::string>& model_roles,
                            std::string_view path, AliasFields fields,
                            AliasAccessor alias_accessor,
                            ModelAccessor model_accessor,
                            AssetAccessor asset_accessor) {
  std::set<std::string> aliases;
  std::set<ModelSourceKey> sources;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const auto& row = rows[index];
    const auto row_path = index_path(path, index);
    const AliasId& alias = alias_accessor(row);
    const auto& model_role = model_accessor(row);
    const AssetId& asset_role = asset_accessor(row);
    if (!aliases.insert(alias.value()).second) {
      fail(member_path(row_path, fields.alias), core::ProblemKind::duplicate);
    }
    require_model_role(model_roles, model_role,
                       member_path(row_path, "model_role_id"));
    if (!sources
             .emplace(model_role.value(), asset_role.value())
             .second) {
      fail(member_path(row_path, fields.asset), core::ProblemKind::duplicate);
    }
  }
}

void validate_target(
    const core::ComponentTypeCommandTargetDTO& target,
    std::string_view target_path,
    const std::set<std::string>& model_roles,
    const CapabilityIndex& qualified_capabilities,
    std::set<CapabilityKey>& selected_capabilities,
    std::map<std::string, std::string, std::less<>>&
        selected_revisions_by_id) {
  const auto list = [target_path](std::string_view name) {
    return member_path(target_path, name);
  };
  validate_model_aliases<core::ModelGroupRoleId, core::ModelGroupRoleId>(
      target.model_group_roles, model_roles, list("model_group_roles"),
      {"model_group_role_id", "asset_model_group_role_id"},
      [](const auto& row) -> const auto& { return row.model_group_role_id; },
      [](const auto& row) -> const auto& { return row.model_role_id; },
      [](const auto& row) -> const auto& {
        return row.asset_model_group_role_id;
      });
  validate_model_aliases<core::FrameRoleId, core::FrameRoleId>(
      target.frame_roles, model_roles, list("frame_roles"),
      {"frame_role_id", "asset_frame_role_id"},
      [](const auto& row) -> const auto& { return row.frame_role_id; },
      [](const auto& row) -> const auto& { return row.model_role_id; },
      [](const auto& row) -> const auto& { return row.asset_frame_role_id; });
  validate_model_aliases<core::CollisionBodyRoleId,
                         core::CollisionBodyRoleId>(
      target.collision_body_roles, model_roles, list("collision_body_roles"),
      {"collision_body_role_id", "asset_collision_body_role_id"},
      [](const auto& row) -> const auto& {
        return row.collision_body_role_id;
      },
      [](const auto& row) -> const auto& { return row.model_role_id; },
      [](const auto& row) -> const auto& {
        return row.asset_collision_body_role_id;
      });

  for (std::size_t frame_index = 0U; frame_index < target.frame_roles.size();
       ++frame_index) {
    const auto& frame = target.frame_roles[frame_index];
    const auto bodies_path =
        member_path(index_path(list("frame_roles"), frame_index),
                    "contact_body_role_ids");
    if (frame.contact_body_role_ids.size() >
        core::kMaxComponentTypeTargetRoleAliases) {
      fail(bodies_path, core::ProblemKind::too_large);
    }
    std::set<std::string> associated_roles;
    for (std::size_t body_index = 0U;
         body_index < frame.contact_body_role_ids.size(); ++body_index) {
      const auto& body_role_id = frame.contact_body_role_ids[body_index];
      const auto body_path = index_path(bodies_path, body_index);
      if (body_role_id.empty()) {
        fail(body_path, core::ProblemKind::empty);
      }
      if (!associated_roles.insert(body_role_id.value()).second) {
        fail(body_path, core::ProblemKind::duplicate);
      }
      const auto body = std::find_if(
          target.collision_body_roles.begin(), target.collision_body_roles.end(),
          [&](const auto& candidate) {
            return candidate.collision_body_role_id == body_role_id;
          });
      if (body == target.collision_body_roles.end()) {
        fail(body_path, core::ProblemKind::unknown_reference);
      }
      if (body->model_role_id != frame.model_role_id) {
        fail(body_path, core::ProblemKind::mismatch);
      }
    }
  }

  std::set<std::string> resource_aliases;
  std::set<ModelSourceKey> resource_sources;
  for (std::size_t index = 0U; index < target.resource_roles.size(); ++index) {
    const auto& resource = target.resource_roles[index];
    const auto row = index_path(list("resource_roles"), index);
    if (!resource_aliases
             .insert(core::resource_role_id(resource).value())
             .second) {
      fail(member_path(row, "resource_role_id"), core::ProblemKind::duplicate);
    }
    std::visit(
        [&](const auto& source) {
          using Source = std::decay_t<decltype(source)>;
          if constexpr (std::is_same_v<
                            Source,
                            core::ComponentTypeModelResourceRoleDTO>) {
            require_model_role(model_roles, source.model_role_id,
                               member_path(row, "model_role_id"));
            if (!resource_sources
                     .emplace(source.model_role_id.value(),
                              source.asset_resource_role_id.value())
                     .second) {
              fail(member_path(row, "asset_resource_role_id"),
                   core::ProblemKind::duplicate);
            }
          }
        },
        resource);
  }

  // TCPs: a target that tags any frame role as a TCP names one of them as
  // its default; a motion target (it executes trajectories) also exposes
  // its robot `flange` as a TCP, the point the vendor speed rating refers to.
  const auto tagged = [&target](const core::FrameRoleId& id) {
    return std::any_of(
        target.frame_roles.begin(), target.frame_roles.end(),
        [&id](const auto& frame) { return frame.tcp && frame.frame_role_id == id; });
  };
  const bool has_tcp = std::any_of(
      target.frame_roles.begin(), target.frame_roles.end(),
      [](const auto& frame) { return frame.tcp; });
  if (has_tcp != target.default_tcp_frame_role_id.has_value() ||
      (has_tcp && !tagged(*target.default_tcp_frame_role_id))) {
    link::ErrorDetailsComponentReferenceT details;
    details.command_target_id = target.command_target_id.value();
    throw core::TypedError(
        core::MakeError("default_tcp_unknown", std::move(details)));
  }
  const bool motion_target = std::any_of(
      target.capabilities.begin(), target.capabilities.end(),
      [](const auto& capability) {
        return capability.capability_id.value() ==
               "execution.trajectory.execute";
      });
  if (has_tcp && motion_target && !tagged(core::FrameRoleId("flange"))) {
    link::ErrorDetailsComponentReferenceT details;
    details.command_target_id = target.command_target_id.value();
    throw core::TypedError(
        core::MakeError("robot_flange_tcp_missing", std::move(details)));
  }
  // The grip body is one of the target's own collision-body roles.
  if (target.grip_body_role_id.has_value() &&
      std::none_of(target.collision_body_roles.begin(),
                   target.collision_body_roles.end(),
                   [&target](const auto& body) {
                     return body.collision_body_role_id ==
                            *target.grip_body_role_id;
                   })) {
    link::ErrorDetailsComponentReferenceT details;
    details.command_target_id = target.command_target_id.value();
    details.collision_body_role_id = target.grip_body_role_id->value();
    throw core::TypedError(
        core::MakeError("grip_body_unknown", std::move(details)));
  }
  // O5: a passive tool's frame-only target (frame and collision roles only)
  // selects no capability.
  if (target.capabilities.empty() &&
      (!target.model_group_roles.empty() || !target.resource_roles.empty())) {
    fail(list(target.model_group_roles.empty() ? "resource_roles"
                                               : "model_group_roles"),
         core::ProblemKind::not_allowed);
  }

  bool requires_control_binding = false;
  for (std::size_t index = 0U; index < target.capabilities.size(); ++index) {
    const auto& capability = target.capabilities[index];
    const auto row = index_path(list("capabilities"), index);
    const auto key = capability_key(
        capability.capability_id,
        capability.capability_definition_revision);
    const auto [selected_revision, inserted_revision] =
        selected_revisions_by_id.emplace(
            capability.capability_id.value(),
            capability.capability_definition_revision.value());
    if (!inserted_revision &&
        selected_revision->second !=
            capability.capability_definition_revision.value()) {
      fail(member_path(row, "capability_definition_revision"),
           core::ProblemKind::ambiguous_reference);
    }
    const auto& definition =
        require_qualified_capability(qualified_capabilities, key, row).value();
    if (definition.scope != core::CapabilityScope::kTargetBinding) {
      fail(member_path(row, "capability_id"), core::ProblemKind::not_allowed);
    }
    requires_control_binding =
        requires_control_binding ||
        definition.provider_binding_kind ==
            core::CapabilityProviderBindingKind::kControlBinding;
    selected_capabilities.insert(key);
    if (selected_capabilities.size() >
        core::kMaxComponentTypeCapabilityDependencies) {
      fail(list("capabilities"), core::ProblemKind::too_large);
    }
  }
  if (requires_control_binding && target.resource_roles.empty()) {
    fail(list("resource_roles"), core::ProblemKind::empty);
  }
}

void validate_semantics(
    const core::ComponentTypeDTO& type,
    std::span<const QualifiedCapabilityDefinition> capabilities) {
  // A robot controller owner (tag `robot_controller`) has neither: it holds the
  // robot controller's connection and process, its members the targets. Neither has
  // a sensor (tag `sensor`): it only observes, nor the assistant (tag
  // `assistant`): it serves the chat, a simulator (tag `simulator`,
  // OD-427): it serves the simulation nodes, or a data exchange device
  // (tag `data_exchange`, OD-567): it serves its declared exchange operations.
  const bool target_less =
      std::any_of(type.tags.begin(), type.tags.end(), [](const auto &tag) {
        return tag == "robot_controller" || tag == "sensor" || tag == "assistant" ||
               tag == "simulator" || tag == "data_exchange";
      });
  if (type.model_roles.empty() && type.command_targets.empty() &&
      !target_less) {
    fail(kRootPath, core::ProblemKind::empty);
  }

  std::set<std::string> model_roles;
  for (std::size_t index = 0U; index < type.model_roles.size(); ++index) {
    if (!model_roles.insert(type.model_roles[index].model_role_id.value())
             .second) {
      fail(member_path(index_path(root_member("model_roles"), index),
                       "model_role_id"),
           core::ProblemKind::duplicate);
    }
  }
  validate_structure(type, model_roles);

  if (!type.attachment_interfaces.empty() && type.tags.empty()) {
    fail(root_member("tags"), core::ProblemKind::empty);
  }
  for (std::size_t index = 0U; index < type.attachment_interfaces.size();
       ++index) {
    const auto& interface = type.attachment_interfaces[index];
    const auto row = index_path(root_member("attachment_interfaces"), index);
    require_model_role(model_roles, interface.model_role_id,
                       member_path(row, "model_role_id"));
    if (interface.accepts_tags.empty()) {
      fail(member_path(row, "accepts_tags"), core::ProblemKind::empty);
    }
  }

  const auto capability_index = build_capability_index(capabilities);
  std::set<std::string> target_ids;
  std::set<CapabilityKey> selected_capabilities;
  std::map<std::string, std::string, std::less<>>
      selected_revisions_by_id;
  for (std::size_t index = 0U; index < type.command_targets.size(); ++index) {
    const auto& target = type.command_targets[index];
    const auto row = index_path(root_member("command_targets"), index);
    if (!target_ids.insert(target.command_target_id.value()).second) {
      fail(member_path(row, "command_target_id"), core::ProblemKind::duplicate);
    }
    validate_target(target, row, model_roles, capability_index,
                    selected_capabilities, selected_revisions_by_id);
  }
  // Every row of the dependency view is selected by some target.
  for (std::size_t index = 0U; index < capabilities.size(); ++index) {
    const auto& value = capabilities[index].value();
    if (!selected_capabilities.contains(capability_key(
            value.capability_id, value.capability_definition_revision))) {
      fail(index_path(kCapabilitiesPath, index),
           core::ProblemKind::invalid_value);
    }
  }
}

}  // namespace

QualifiedComponentType resolve_and_qualify_component_type(
    const core::ComponentTypeCatalogRecordRefDTO& reference,
    const core::ContentAddressedStoreKey& resolved_store_key,
    std::string_view stored_bytes,
    std::span<const QualifiedCapabilityDefinition> qualified_capabilities) {
  UnqualifiedSchemaNormalizedArtifactCandidate normalized =
      [&reference, &resolved_store_key, stored_bytes]() {
        try {
          return detail::resolve_and_normalize_exact_catalog_referent(
              reference, resolved_store_key, stored_bytes,
              core::kComponentTypeApiVersion, "component type");
        } catch (const detail::ExactCatalogReferentError &error) {
          throw core::ProblemError("component_type",
                                   core::ProblemKind::invalid_value,
                                   error.what());
        }
      }();

  const detail::ContentIdentitySpec identity_spec{
      detail::catalog_record_identity_domain("component_type"),
      std::string(core::kComponentTypeApiVersion),
      "component_type_revision"};
  if (!detail::verify_content_identity(normalized.normalized_root(),
                                       identity_spec)) {
    fail(root_member("component_type_revision"), core::ProblemKind::stale);
  }

  auto decoded = decode_normalized(normalized.normalized_root());
  validate_semantics(decoded, qualified_capabilities);
  if (decoded.component_type_id != reference.record_id) {
    fail("component_type.record_id", core::ProblemKind::mismatch);
  }
  if (decoded.component_type_revision != reference.record_revision) {
    fail("component_type.record_revision", core::ProblemKind::mismatch);
  }
  return QualifiedComponentType(reference, std::move(decoded),
                                normalized.normalized_root());
}

}  // namespace manyforge::deployment
