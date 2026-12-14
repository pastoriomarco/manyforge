#include "manyforge_deployment/model_asset_codec.hpp"
#include <manyforge_core/types/typed_error.hpp>

#include <utf8proc.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "catalog_record_referent_internal.hpp"
#include "compiler_semantic_limits_internal.hpp"
#include "content_identity_internal.hpp"

namespace manyforge::deployment {
namespace {

[[noreturn]] void fail(std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

/// A TCP declaration whose pose or root binding breaks its rules: the
/// `tcp_definition_invalid` code with the typed problem.
[[noreturn]] void fail_tcp(const std::string_view path,
                           const core::ProblemKind kind) {
  throw core::TypedError(
      core::ProblemError(std::string(path), kind)
          .AsError<link::ErrorDetailsToolDefinitionT>("tcp_definition_invalid"));
}

/// A payload whose mass or centre breaks its rules: the typed problem on the
/// `model_asset_payload_invalid` code.
[[noreturn]] void fail_payload(const std::string_view path,
                               const core::ProblemKind kind) {
  throw core::TypedError(
      core::ProblemError(std::string(path), kind)
          .AsError("model_asset_payload_invalid"));
}

/// The normalized document's root path; every problem path below starts here.
constexpr std::string_view kRootPath = "manyforge.model_asset.v1";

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

[[nodiscard]] const CanonicalValue::Array& require_array(
    const CanonicalValue& value, std::string_view path) {
  const auto* array = std::get_if<CanonicalValue::Array>(&value.storage());
  if (array == nullptr) {
    fail(path, core::ProblemKind::wrong_type);
  }
  return *array;
}

[[nodiscard]] std::uint64_t require_byte_size(const CanonicalValue& value,
                                              std::string_view path) {
  const auto* number = std::get_if<double>(&value.storage());
  if (number == nullptr || !std::isfinite(*number) ||
      std::floor(*number) != *number || *number < 1.0 ||
      *number > static_cast<double>(core::kMaxModelAssetByteSize)) {
    fail(path, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint64_t>(*number);
}

[[nodiscard]] bool ascii_alphanumeric(unsigned char byte) noexcept {
  return (byte >= 'A' && byte <= 'Z') ||
         (byte >= 'a' && byte <= 'z') ||
         (byte >= '0' && byte <= '9');
}

[[nodiscard]] bool safe_path_segment(std::string_view segment) noexcept {
  if (segment.empty() || segment.size() > 128U ||
      !ascii_alphanumeric(static_cast<unsigned char>(segment.front()))) {
    return false;
  }
  return std::all_of(
      segment.begin() + 1, segment.end(), [](unsigned char byte) {
        return ascii_alphanumeric(byte) || byte == '.' || byte == '_' ||
               byte == '-';
      });
}

void validate_logical_uri(std::string_view uri,
                          const core::ModelAssetId& model_asset_id,
                          std::string_view path) {
  if (uri.empty() || uri.size() > core::kMaxModelAssetLogicalUriBytes ||
      !std::all_of(uri.begin(), uri.end(),
                   [](unsigned char byte) { return byte <= 0x7fU; })) {
    fail(path, core::ProblemKind::invalid_identifier);
  }

  const std::string expected_prefix =
      "asset://" + model_asset_id.value() + "/";
  if (!uri.starts_with(expected_prefix)) {
    fail(path, core::ProblemKind::invalid_identifier);
  }
  const auto relative = uri.substr(expected_prefix.size());
  if (relative.empty()) {
    fail(path, core::ProblemKind::invalid_identifier);
  }

  std::size_t segment_start = 0U;
  while (segment_start <= relative.size()) {
    const auto slash = relative.find('/', segment_start);
    const auto segment =
        relative.substr(segment_start,
                    slash == std::string_view::npos
                        ? relative.size() - segment_start
                        : slash - segment_start);
    if (!safe_path_segment(segment)) {
      fail(path, core::ProblemKind::invalid_identifier);
    }
    if (slash == std::string_view::npos) {
      break;
    }
    segment_start = slash + 1U;
  }
}

[[nodiscard]] bool media_type_token_byte(unsigned char byte) noexcept {
  return (byte >= 'a' && byte <= 'z') ||
         (byte >= '0' && byte <= '9') || byte == '!' || byte == '#' ||
         byte == '$' || byte == '&' || byte == '^' || byte == '_' ||
         byte == '.' || byte == '+' || byte == '-';
}

void validate_media_type(std::string_view media_type, std::string_view path) {
  if (media_type.size() < 3U ||
      media_type.size() > core::kMaxModelAssetMediaTypeBytes ||
      !std::all_of(media_type.begin(), media_type.end(),
                   [](unsigned char byte) { return byte <= 0x7fU; })) {
    fail(path, core::ProblemKind::invalid_identifier);
  }
  const auto separator = media_type.find('/');
  if (separator == std::string_view::npos || separator == 0U ||
      separator + 1U >= media_type.size() ||
      media_type.find('/', separator + 1U) != std::string_view::npos) {
    fail(path, core::ProblemKind::invalid_identifier);
  }
  const auto type = media_type.substr(0U, separator);
  const auto subtype = media_type.substr(separator + 1U);
  if (!ascii_alphanumeric(static_cast<unsigned char>(type.front())) ||
      !ascii_alphanumeric(static_cast<unsigned char>(subtype.front())) ||
      !std::all_of(type.begin(), type.end(), media_type_token_byte) ||
      !std::all_of(subtype.begin(), subtype.end(),
                   media_type_token_byte)) {
    fail(path, core::ProblemKind::invalid_identifier);
  }
}

void validate_source_symbol(std::string_view symbol,
                            std::string_view path) {
  if (symbol.empty()) {
    fail(path, core::ProblemKind::empty);
  }
  utf8proc_ssize_t offset = 0;
  std::size_t code_points = 0U;
  while (offset < static_cast<utf8proc_ssize_t>(symbol.size())) {
    utf8proc_int32_t code_point = 0;
    const auto consumed = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(symbol.data()) + offset,
        static_cast<utf8proc_ssize_t>(symbol.size()) - offset,
        &code_point);
    if (consumed <= 0) {
      fail(path, core::ProblemKind::invalid_identifier);
    }
    const auto category = utf8proc_category(code_point);
    if (code_point == 0 || category == UTF8PROC_CATEGORY_CC ||
        category == UTF8PROC_CATEGORY_CF ||
        category == UTF8PROC_CATEGORY_ZS ||
        category == UTF8PROC_CATEGORY_ZL ||
        category == UTF8PROC_CATEGORY_ZP) {
      fail(path, core::ProblemKind::invalid_value);
    }
    offset += consumed;
    ++code_points;
  }
  if (code_points > core::kMaxModelAssetSourceSymbolCodePoints) {
    fail(path, core::ProblemKind::too_large);
  }
}

[[nodiscard]] core::ModelAssetInstanceCardinality decode_cardinality(
    const CanonicalValue& value, std::string_view path) {
  const auto& token = require_string(value, path);
  if (token == "one_per_cell") {
    return core::ModelAssetInstanceCardinality::kOnePerCell;
  }
  if (token == "multiple_per_cell") {
    return core::ModelAssetInstanceCardinality::kMultiplePerCell;
  }
  fail(path, core::ProblemKind::invalid_value);
}

[[nodiscard]] std::vector<core::ModelSourceArtifactDTO> decode_artifacts(
    const CanonicalValue& value, const core::ModelAssetId& model_asset_id,
    std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ModelSourceArtifactDTO> artifacts;
  artifacts.reserve(source.size());
  std::uint64_t aggregate_size = 0U;
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    const auto& logical_uri = require_string(
        require_member(item, row, "logical_uri"),
        member_path(row, "logical_uri"));
    const auto& media_type = require_string(
        require_member(item, row, "media_type"),
        member_path(row, "media_type"));
    validate_logical_uri(logical_uri, model_asset_id,
                         member_path(row, "logical_uri"));
    validate_media_type(media_type, member_path(row, "media_type"));
    const auto byte_size_path = member_path(row, "byte_size");
    const auto byte_size = require_byte_size(
        require_member(item, row, "byte_size"), byte_size_path);
    if (byte_size > core::kMaxModelAssetByteSize - aggregate_size) {
      fail(byte_size_path, core::ProblemKind::too_large);
    }
    aggregate_size += byte_size;
    artifacts.push_back(core::ModelSourceArtifactDTO{
        logical_uri, media_type, byte_size,
        core::ContentDigest(require_string(
            require_member(item, row, "content_digest"),
            member_path(row, "content_digest")))});
  }
  return artifacts;
}

[[nodiscard]] core::ExpandedModelSourceDTO decode_expanded_source(
    const CanonicalValue& value, const core::ModelAssetId& model_asset_id,
    std::string_view path) {
  const auto urdf_path = member_path(path, "urdf_logical_uri");
  const auto& urdf_logical_uri = require_string(
      require_member(value, path, "urdf_logical_uri"), urdf_path);
  validate_logical_uri(urdf_logical_uri, model_asset_id, urdf_path);

  std::optional<std::string> srdf_logical_uri;
  if (const auto* srdf = value.find_object_member("srdf_logical_uri");
      srdf != nullptr) {
    const auto srdf_path = member_path(path, "srdf_logical_uri");
    srdf_logical_uri = require_string(*srdf, srdf_path);
    validate_logical_uri(*srdf_logical_uri, model_asset_id, srdf_path);
  }

  return core::ExpandedModelSourceDTO{
      urdf_logical_uri, std::move(srdf_logical_uri),
      decode_artifacts(require_member(value, path, "artifacts"),
                       model_asset_id, member_path(path, "artifacts"))};
}

// An offset frame's pose: finite, with a unit quaternion (the
// tolerance shared with every other placement pose).
[[nodiscard]] core::PlacementPoseDTO decode_offset_pose(
    const CanonicalValue& value, std::string_view path) {
  const auto position_path = member_path(path, "position_m");
  const auto orientation_path = member_path(path, "orientation_xyzw");
  const auto& position = require_array(
      require_member(value, path, "position_m"), position_path);
  const auto& orientation = require_array(
      require_member(value, path, "orientation_xyzw"), orientation_path);
  if (position.size() != 3U) {
    fail_tcp(position_path, core::ProblemKind::cardinality);
  }
  if (orientation.size() != 4U) {
    fail_tcp(orientation_path, core::ProblemKind::cardinality);
  }
  const auto number = [](const CanonicalValue& item,
                         const std::string& item_path) {
    const auto* found = std::get_if<double>(&item.storage());
    if (found == nullptr || !std::isfinite(*found)) {
      fail_tcp(item_path, core::ProblemKind::not_finite);
    }
    return *found;
  };
  core::PlacementPoseDTO pose;
  for (std::size_t index = 0U; index < 3U; ++index) {
    pose.position_m[index] =
        number(position[index], index_path(position_path, index));
  }
  double norm_squared = 0.0;
  for (std::size_t index = 0U; index < 4U; ++index) {
    pose.orientation_xyzw[index] =
        number(orientation[index], index_path(orientation_path, index));
    norm_squared += pose.orientation_xyzw[index] * pose.orientation_xyzw[index];
  }
  if (std::abs(norm_squared - 1.0) > detail::kQuaternionNormSquaredTolerance) {
    fail_tcp(orientation_path, core::ProblemKind::out_of_range);
  }
  return pose;
}

[[nodiscard]] std::vector<core::ModelFrameRoleBindingDTO>
decode_frame_bindings(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ModelFrameRoleBindingDTO> bindings;
  bindings.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    const auto link_path = member_path(row, "source_link_name");
    const auto& source_link_name = require_string(
        require_member(item, row, "source_link_name"), link_path);
    validate_source_symbol(source_link_name, link_path);
    std::optional<core::PlacementPoseDTO> pose;
    if (const auto* offset = item.find_object_member("pose_in_source_link");
        offset != nullptr) {
      pose = decode_offset_pose(*offset,
                                member_path(row, "pose_in_source_link"));
    }
    bindings.push_back(core::ModelFrameRoleBindingDTO{
        core::FrameRoleId(require_string(
            require_member(item, row, "frame_role_id"),
            member_path(row, "frame_role_id"))),
        source_link_name, std::move(pose)});
  }
  return bindings;
}

[[nodiscard]] std::vector<core::ModelGroupRoleBindingDTO>
decode_group_bindings(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ModelGroupRoleBindingDTO> bindings;
  bindings.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    const auto group_path = member_path(row, "source_group_name");
    const auto& source_group_name = require_string(
        require_member(item, row, "source_group_name"), group_path);
    validate_source_symbol(source_group_name, group_path);
    bindings.push_back(core::ModelGroupRoleBindingDTO{
        core::ModelGroupRoleId(require_string(
            require_member(item, row, "model_group_role_id"),
            member_path(row, "model_group_role_id"))),
        source_group_name});
  }
  return bindings;
}

[[nodiscard]] std::vector<std::string> decode_source_symbols(
    const CanonicalValue& value, std::string_view path, bool require_unique) {
  const auto& source = require_array(value, path);
  std::vector<std::string> symbols;
  symbols.reserve(source.size());
  std::set<std::string, std::less<>> unique;
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto symbol_path = index_path(path, index);
    const auto& symbol = require_string(source[index], symbol_path);
    validate_source_symbol(symbol, symbol_path);
    if (require_unique && !unique.insert(symbol).second) {
      fail(symbol_path, core::ProblemKind::duplicate);
    }
    symbols.push_back(symbol);
  }
  return symbols;
}

[[nodiscard]] std::vector<core::ModelResourceRoleBindingDTO>
decode_resource_bindings(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ModelResourceRoleBindingDTO> bindings;
  bindings.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    bindings.push_back(core::ModelResourceRoleBindingDTO{
        core::ResourceRoleId(require_string(
            require_member(item, row, "resource_role_id"),
            member_path(row, "resource_role_id"))),
        decode_source_symbols(require_member(item, row, "source_joint_names"),
                              member_path(row, "source_joint_names"), true)});
  }
  return bindings;
}

[[nodiscard]] std::vector<core::ModelCollisionBodyRoleBindingDTO>
decode_collision_bindings(const CanonicalValue& value, std::string_view path) {
  const auto& source = require_array(value, path);
  std::vector<core::ModelCollisionBodyRoleBindingDTO> bindings;
  bindings.reserve(source.size());
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const auto& item = source[index];
    const auto row = index_path(path, index);
    bindings.push_back(core::ModelCollisionBodyRoleBindingDTO{
        core::CollisionBodyRoleId(require_string(
            require_member(item, row, "collision_body_role_id"),
            member_path(row, "collision_body_role_id"))),
        decode_source_symbols(require_member(item, row, "source_link_names"),
                              member_path(row, "source_link_names"), false)});
  }
  return bindings;
}

// A model's own payload: the bounds of the old Deployment
// `tool_payload` (mass in [0, 100] kg, centre within [-2, 2] m per axis).
[[nodiscard]] core::ModelAssetPayloadDTO decode_payload(
    const CanonicalValue& value, std::string_view path) {
  const auto number = [](const CanonicalValue& item, double bound_low,
                         double bound_high, const std::string& item_path) {
    const auto* found = std::get_if<double>(&item.storage());
    if (found == nullptr || !std::isfinite(*found) || *found < bound_low ||
        *found > bound_high) {
      fail_payload(item_path, core::ProblemKind::out_of_range);
    }
    return *found;
  };
  const auto center_path = member_path(path, "center_of_mass_m");
  const auto& center = require_array(
      require_member(value, path, "center_of_mass_m"), center_path);
  if (center.size() != 3U) {
    fail_payload(center_path, core::ProblemKind::cardinality);
  }
  core::ModelAssetPayloadDTO payload;
  payload.mass_kg = number(require_member(value, path, "mass_kg"), 0.0, 100.0,
                           member_path(path, "mass_kg"));
  for (std::size_t index = 0U; index < 3U; ++index) {
    payload.center_of_mass_m[index] =
        number(center[index], -2.0, 2.0, index_path(center_path, index));
  }
  return payload;
}

[[nodiscard]] const core::ModelSourceArtifactDTO* find_artifact(
    const core::ExpandedModelSourceDTO& source, std::string_view logical_uri) {
  const auto found = std::lower_bound(
      source.artifacts.begin(), source.artifacts.end(), logical_uri,
      [](const core::ModelSourceArtifactDTO& artifact,
         std::string_view candidate) {
        return artifact.logical_uri < candidate;
      });
  if (found == source.artifacts.end() ||
      found->logical_uri != logical_uri) {
    return nullptr;
  }
  return &*found;
}

/// An XML entrypoint selects one artifact row of the expanded source, and that
/// row is an application/xml artifact.
void validate_entrypoint(const core::ExpandedModelSourceDTO& source,
                         std::string_view logical_uri, std::string_view name) {
  const auto* artifact = find_artifact(source, logical_uri);
  const auto path =
      member_path(member_path(kRootPath, "expanded_source"), name);
  if (artifact == nullptr) {
    fail(path, core::ProblemKind::unknown_reference);
  }
  if (artifact->media_type != "application/xml") {
    fail(path, core::ProblemKind::mismatch);
  }
}

void validate_semantics(const core::ModelAssetDTO& asset) {
  validate_entrypoint(asset.expanded_source,
                      asset.expanded_source.urdf_logical_uri,
                      "urdf_logical_uri");

  if (asset.expanded_source.srdf_logical_uri.has_value()) {
    if (*asset.expanded_source.srdf_logical_uri ==
        asset.expanded_source.urdf_logical_uri) {
      fail(member_path(member_path(kRootPath, "expanded_source"),
                       "srdf_logical_uri"),
           core::ProblemKind::duplicate);
    }
    validate_entrypoint(asset.expanded_source,
                        *asset.expanded_source.srdf_logical_uri,
                        "srdf_logical_uri");
  } else if (!asset.model_group_role_bindings.empty()) {
    fail(member_path(kRootPath, "model_group_role_bindings"),
         core::ProblemKind::invalid_value);
  }

  const auto root_matches = std::count_if(
      asset.frame_role_bindings.begin(), asset.frame_role_bindings.end(),
      [&asset](const core::ModelFrameRoleBindingDTO& binding) {
        return binding.frame_role_id == asset.root_frame_role_id;
      });
  if (root_matches == 0) {
    fail(member_path(kRootPath, "root_frame_role_id"),
         core::ProblemKind::unknown_reference);
  }
  if (root_matches != 1) {
    fail(member_path(kRootPath, "root_frame_role_id"),
         core::ProblemKind::duplicate);
  }
  for (std::size_t index = 0U; index < asset.frame_role_bindings.size();
       ++index) {
    const auto& binding = asset.frame_role_bindings[index];
    if (binding.pose_in_source_link.has_value() &&
        binding.frame_role_id == asset.root_frame_role_id) {
      fail_tcp(member_path(index_path(member_path(kRootPath,
                                                  "frame_role_bindings"),
                                      index),
                           "pose_in_source_link"),
               core::ProblemKind::not_allowed);
    }
  }
}

[[nodiscard]] core::ModelAssetDTO decode_normalized(
    const CanonicalValue& normalized) {
  const auto path = [](std::string_view name) {
    return member_path(kRootPath, name);
  };
  const auto member = [&normalized](std::string_view name)
      -> const CanonicalValue& {
    return require_member(normalized, kRootPath, name);
  };
  const core::ModelAssetId model_asset_id(
      require_string(member("model_asset_id"), path("model_asset_id")));
  core::ModelAssetDTO decoded{
      model_asset_id,
      core::ModelRevision(
          require_string(member("model_revision"), path("model_revision"))),
      decode_cardinality(member("instance_cardinality"),
                         path("instance_cardinality")),
      decode_expanded_source(member("expanded_source"), model_asset_id,
                             path("expanded_source")),
      core::FrameRoleId(require_string(member("root_frame_role_id"),
                                       path("root_frame_role_id"))),
      decode_frame_bindings(member("frame_role_bindings"),
                            path("frame_role_bindings")),
      decode_group_bindings(member("model_group_role_bindings"),
                            path("model_group_role_bindings")),
      decode_resource_bindings(member("resource_role_bindings"),
                               path("resource_role_bindings")),
      decode_collision_bindings(member("collision_body_role_bindings"),
                                path("collision_body_role_bindings")),
  };
  if (const auto* payload = normalized.find_object_member("payload");
      payload != nullptr) {
    decoded.payload = decode_payload(*payload, path("payload"));
  }
  validate_semantics(decoded);
  return decoded;
}

}  // namespace

QualifiedModelAsset resolve_and_qualify_model_asset(
    const core::ModelAssetCatalogRecordRefDTO& reference,
    const core::ContentAddressedStoreKey& resolved_store_key,
    std::string_view stored_bytes) {
  UnqualifiedSchemaNormalizedArtifactCandidate normalized =
      [&reference, &resolved_store_key, stored_bytes]() {
        try {
          return detail::resolve_and_normalize_exact_catalog_referent(
              reference, resolved_store_key, stored_bytes,
              core::kModelAssetApiVersion, "model asset");
        } catch (const detail::ExactCatalogReferentError &error) {
          throw core::ProblemError("model_asset",
                                   core::ProblemKind::invalid_value,
                                   error.what());
        }
      }();

  const detail::ContentIdentitySpec identity_spec{
      detail::catalog_record_identity_domain("model_asset"),
      std::string(core::kModelAssetApiVersion), "model_revision"};
  if (!detail::verify_content_identity(normalized.normalized_root(),
                                       identity_spec)) {
    fail(member_path(kRootPath, "model_revision"), core::ProblemKind::stale);
  }

  auto decoded = decode_normalized(normalized.normalized_root());
  if (decoded.model_asset_id != reference.record_id) {
    fail("model_asset.record_id", core::ProblemKind::mismatch);
  }
  if (decoded.model_revision != reference.record_revision) {
    fail("model_asset.record_revision", core::ProblemKind::mismatch);
  }
  return QualifiedModelAsset(reference, std::move(decoded),
                             normalized.normalized_root());
}

}  // namespace manyforge::deployment
