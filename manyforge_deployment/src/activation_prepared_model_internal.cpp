#include "activation_prepared_model_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include <manyforge_core/types/component_type.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/closed_schema.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/model_asset_codec.hpp>

#include "content_identity_internal.hpp"

namespace manyforge::deployment::detail {
namespace {

constexpr std::string_view kZeroDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";

/// A build invariant of this file: the compiler's own schema or catalog.
[[noreturn]] void invariant() {
  throw core::TypedError(core::MakeError(
      "invariant_violation", core::ErrorReason::deployment_internal_invariant));
}

[[noreturn]] void fail(std::string path, const core::ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

[[nodiscard]] const CanonicalValue::Object &object(const CanonicalValue &value,
                                                   std::string_view label) {
  const auto *result = std::get_if<CanonicalValue::Object>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue::Array &array(const CanonicalValue &value,
                                                 std::string_view label) {
  const auto *result = std::get_if<CanonicalValue::Array>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue &member(const CanonicalValue &value,
                                           std::string_view name,
                                           std::string_view label) {
  static_cast<void>(object(value, label));
  const auto *result = value.find_object_member(name);
  if (result == nullptr)
    fail(std::string(label) + "." + std::string(name), core::ProblemKind::missing);
  return *result;
}

[[nodiscard]] const std::string &text(const CanonicalValue &value,
                                      std::string_view label) {
  const auto *result = std::get_if<std::string>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  if (result->empty())
    fail(std::string(label), core::ProblemKind::empty);
  return *result;
}

[[nodiscard]] std::string pretty_json(std::string_view canonical) {
  std::string result;
  result.reserve(canonical.size() + canonical.size() / 4U);
  std::size_t indentation = 0U;
  bool in_string = false;
  bool escaped = false;
  const auto newline = [&result, &indentation] {
    result.push_back('\n');
    result.append(indentation * 2U, ' ');
  };

  for (std::size_t index = 0U; index < canonical.size(); ++index) {
    const char byte = canonical[index];
    if (in_string) {
      result.push_back(byte);
      if (escaped) {
        escaped = false;
      } else if (byte == '\\') {
        escaped = true;
      } else if (byte == '"') {
        in_string = false;
      }
      continue;
    }
    if (byte == '"') {
      in_string = true;
      result.push_back(byte);
      continue;
    }
    switch (byte) {
    case '{':
    case '[': {
      result.push_back(byte);
      const char close = byte == '{' ? '}' : ']';
      if (index + 1U < canonical.size() && canonical[index + 1U] != close) {
        ++indentation;
        newline();
      }
      break;
    }
    case '}':
    case ']': {
      const char open = byte == '}' ? '{' : '[';
      if (index > 0U && canonical[index - 1U] != open) {
        --indentation;
        newline();
      }
      result.push_back(byte);
      break;
    }
    case ',':
      result.push_back(byte);
      newline();
      break;
    case ':':
      result.append(": ");
      break;
    default:
      result.push_back(byte);
      break;
    }
  }
  if (in_string || escaped || indentation != 0U) invariant();
  result.push_back('\n');
  return result;
}

[[nodiscard]] CanonicalValue
artifact_rows(const std::vector<PreparedModelSourceArtifact> &artifacts) {
  CanonicalValue::Array rows;
  rows.reserve(artifacts.size());
  for (const auto &artifact : artifacts) {
    rows.emplace_back(CanonicalValue::Object{
        {"logical_uri", CanonicalValue(artifact.logical_uri)},
        {"media_type", CanonicalValue(artifact.media_type)},
        {"byte_size",
         CanonicalValue(static_cast<double>(artifact.bytes.size()))},
        {"content_digest", CanonicalValue(artifact.content_digest.value())},
    });
  }
  return CanonicalValue(std::move(rows));
}

// A model without SRDF (a passive tool's own URDF, OD-336) leaves
// `srdf_logical_uri` out: the model-asset format's optional, absent field.
[[nodiscard]] CanonicalValue expanded_source(
    const std::string &urdf_uri, const std::optional<std::string> &srdf_uri,
    const std::vector<PreparedModelSourceArtifact> &artifacts) {
  CanonicalValue::Object source{{"urdf_logical_uri", CanonicalValue(urdf_uri)}};
  if (srdf_uri.has_value())
    source.emplace_back("srdf_logical_uri", CanonicalValue(*srdf_uri));
  source.emplace_back("artifacts", artifact_rows(artifacts));
  return CanonicalValue(std::move(source));
}

[[nodiscard]] CanonicalValue normalized_model_asset_candidate(
    std::string_view model_asset_id, const CanonicalValue &semantics,
    const std::vector<PreparedModelSourceArtifact> &artifacts, bool has_srdf) {
  const std::string urdf_uri =
      "asset://" + std::string(model_asset_id) + "/model.urdf";
  const std::string srdf_uri =
      "asset://" + std::string(model_asset_id) + "/model.srdf";
  CanonicalValue::Object candidate{
      {"api_version", CanonicalValue(std::string(core::kModelAssetApiVersion))},
      {"model_asset_id", CanonicalValue(std::string(model_asset_id))},
      {"model_revision", CanonicalValue(std::string(kZeroDigest))},
      {"instance_cardinality",
       member(semantics, "instance_cardinality", "semantics")},
      {"expanded_source",
       expanded_source(urdf_uri, has_srdf ? std::optional<std::string>(srdf_uri)
                                          : std::nullopt,
                       artifacts)},
      {"root_frame_role_id",
       member(semantics, "root_frame_role_id", "semantics")},
      {"frame_role_bindings",
       member(semantics, "frame_role_bindings", "semantics")},
      {"model_group_role_bindings",
       member(semantics, "model_group_role_bindings", "semantics")},
      {"resource_role_bindings",
       member(semantics, "resource_role_bindings", "semantics")},
      {"collision_body_role_bindings",
       member(semantics, "collision_body_role_bindings", "semantics")},
  };
  // A family's own payload (a tool's mass and centre of mass) is optional.
  if (const auto *payload = semantics.find_object_member("payload");
      payload != nullptr) {
    candidate.emplace_back("payload", *payload);
  }

  const auto *schema =
      build_qualified_closed_schema_registry().find_catalog_schema_family(
          core::CatalogRecordKind::kModelAsset);
  if (schema == nullptr ||
      schema->qualification() != CatalogSchemaQualification::kQualified ||
      schema->compiled_schema() == nullptr) {
    invariant();
  }
  return validate_and_normalize_unqualified_artifact_candidate(
             *schema->compiled_schema(),
             parse_strict_json_model_yaml(
                 canonical_json(CanonicalValue(std::move(candidate)))))
      .normalized_root();
}

// OD-336: a passive tool (a tool model without a `gripper` section) is the
// project's own model, so its mass and centre of mass come from its URDF:
// the `<inertial>` of every link, summed, the centre of mass in the root
// link (the mount) through the joint origins. No inertial is no payload
// (0 kg), as for every other tool. A camera carries its mass the same way
// (OD-477 N5): with the gripper hanging through the D435 bracket (a passive
// tool) and the camera on it, the tool payload sent to the controller
// includes both.
[[nodiscard]] bool payload_from_urdf(const ActivationComponentProfile &profile) {
  const auto *kind = profile.model_descriptor.find_object_member("kind");
  if (kind == nullptr || !kind->is_string()) return false;
  return kind->as_string() == "camera" ||
         (kind->as_string() == "tool" &&
          profile.model_descriptor.find_object_member("gripper") == nullptr);
}

[[nodiscard]] std::array<double, 3> origin_point(const UrdfOriginIr &origin,
                                                 const std::array<double, 3> &point) {
  // R = Rz(yaw) Ry(pitch) Rx(roll), as URDF.
  const auto &[roll, pitch, yaw] = origin.rpy_rad;
  const double cr = std::cos(roll), sr = std::sin(roll);
  const double cp = std::cos(pitch), sp = std::sin(pitch);
  const double cy = std::cos(yaw), sy = std::sin(yaw);
  const double x = point[0], y = point[1], z = point[2];
  return {cy * cp * x + (cy * sp * sr - sy * cr) * y + (cy * sp * cr + sy * sr) * z +
              origin.xyz_m[0],
          sy * cp * x + (sy * sp * sr + cy * cr) * y + (sy * sp * cr - cy * sr) * z +
              origin.xyz_m[1],
          -sp * x + cp * sr * y + cp * cr * z + origin.xyz_m[2]};
}

[[nodiscard]] std::optional<CanonicalValue> urdf_payload(const UrdfDocumentIr &urdf,
                                                         std::string_view root_link) {
  std::map<std::string, const UrdfJointIr *, std::less<>> parent_joint;
  for (const auto &joint : urdf.joints) parent_joint.emplace(joint.child_link_name, &joint);
  double mass = 0.0;
  std::array<double, 3> moment{0.0, 0.0, 0.0};
  for (const auto &link : urdf.links) {
    if (!link.inertial.has_value() || link.inertial->mass_kg <= 0.0) continue;
    auto point = link.inertial->origin.xyz_m;
    std::string_view current = link.name;
    for (std::size_t steps = 0U; current != root_link; ++steps) {
      const auto joint = parent_joint.find(current);
      if (joint == parent_joint.end() || steps > urdf.joints.size())
        throw core::ProblemError("urdf.links[" + link.name + "]", core::ProblemKind::graph_shape)
            .WithActual(root_link);
      point = origin_point(joint->second->origin, point);
      current = joint->second->parent_link_name;
    }
    mass += link.inertial->mass_kg;
    for (std::size_t axis = 0U; axis < 3U; ++axis)
      moment[axis] += link.inertial->mass_kg * point[axis];
  }
  if (mass <= 0.0) return std::nullopt;
  return CanonicalValue(CanonicalValue::Object{
      {"center_of_mass_m",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(moment[0] / mass),
                                            CanonicalValue(moment[1] / mass),
                                            CanonicalValue(moment[2] / mass)})},
      {"mass_kg", CanonicalValue(mass)},
  });
}

[[nodiscard]] std::string root_link_name(const CanonicalValue &semantics) {
  const auto &root_role =
      text(member(semantics, "root_frame_role_id", "semantics"), "root frame role");
  for (const auto &row : array(member(semantics, "frame_role_bindings", "semantics"),
                               "frame role bindings"))
    if (text(member(row, "frame_role_id", "frame role binding"), "frame role") == root_role)
      return text(member(row, "source_link_name", "frame role binding"), "root link");
  fail("semantics.frame_role_bindings", core::ProblemKind::missing);
}

[[nodiscard]] std::string source_store_key(std::string_view digest) {
  if (!is_sha256_digest(digest))
    fail("content_digest", core::ProblemKind::invalid_identifier);
  return "sha256/" + std::string(digest.substr(7U));
}

[[nodiscard]] ActivationPreparedModel qualify_model_once(
    std::string_view model_asset_id, const CanonicalValue &semantics,
    std::string_view expected_package_uri_prefix,
    std::string_view canonical_preparation_receipt,
    std::string_view original_urdf_bytes,
    std::optional<std::string_view> original_srdf_bytes,
    std::vector<PreparedModelSourceArtifact> artifacts) {
  const auto receipt =
      parse_strict_json_model_yaml(canonical_preparation_receipt);
  const auto &receipt_root = receipt.root();
  if (canonical_json(receipt_root) != canonical_preparation_receipt)
    fail("preparation_receipt", core::ProblemKind::not_canonical);
  if (text(member(receipt_root, "accepted_package_uri_prefix",
                  "preparation receipt"),
           "preparation receipt.accepted_package_uri_prefix") !=
      expected_package_uri_prefix) {
    fail("preparation_receipt.accepted_package_uri_prefix",
         core::ProblemKind::mismatch);
  }

  if (artifacts.empty() ||
      artifacts.size() > core::kMaxModelAssetCollectionItems) {
    fail("source_artifacts", core::ProblemKind::too_large);
  }
  std::sort(artifacts.begin(), artifacts.end(),
            [](const auto &left, const auto &right) {
              return left.logical_uri < right.logical_uri;
            });
  std::set<std::string, std::less<>> logical_uris;
  std::uint64_t aggregate_bytes = 0U;
  for (const auto &artifact : artifacts) {
    if (artifact.logical_uri.empty() || artifact.media_type.empty() ||
        artifact.bytes.empty() ||
        !logical_uris.insert(artifact.logical_uri).second) {
      fail("source_artifacts", core::ProblemKind::invalid_value);
    }
    if (!is_sha256_digest(artifact.content_digest.value()) ||
        sha256_digest(artifact.bytes) != artifact.content_digest.value()) {
      fail("source_artifacts[" + artifact.logical_uri + "].content_digest",
           core::ProblemKind::integrity_failed);
    }
    if (artifact.bytes.size() > kMaxModelSourceClosureBytes - aggregate_bytes)
      fail("source_artifacts", core::ProblemKind::too_large);
    aggregate_bytes += static_cast<std::uint64_t>(artifact.bytes.size());
  }

  auto normalized = normalized_model_asset_candidate(
      model_asset_id, semantics, artifacts, original_srdf_bytes.has_value());
  const ContentIdentitySpec identity_spec{
      catalog_record_identity_domain("model_asset"),
      std::string(core::kModelAssetApiVersion), "model_revision"};
  const std::string revision =
      compute_content_identity(normalized, identity_spec);
  auto root = normalized.as_object();
  auto own_field = std::find_if(root.begin(), root.end(), [](const auto &item) {
    return item.first == "model_revision";
  });
  if (own_field == root.end()) invariant();
  own_field->second = CanonicalValue(revision);
  const std::string catalog_bytes =
      pretty_json(canonical_json(CanonicalValue(std::move(root))));

  const auto *schema =
      build_qualified_closed_schema_registry().find_catalog_schema_family(
          core::CatalogRecordKind::kModelAsset);
  if (schema == nullptr || schema->compiled_schema() == nullptr) invariant();
  const core::ContentDigest catalog_digest(sha256_digest(catalog_bytes));
  const core::ContentAddressedStoreKey catalog_key("catalog/model-assets/" +
                                                   std::string(model_asset_id) +
                                                   "/" + revision.substr(7U));
  const core::ModelAssetCatalogRecordRefDTO reference{
      core::ModelAssetId(std::string(model_asset_id)),
      core::ModelRevision(revision),
      core::SchemaId(std::string(core::kModelAssetApiVersion)),
      schema->compiled_schema()->schema_revision(),
      catalog_digest,
      catalog_key};
  const auto qualified =
      resolve_and_qualify_model_asset(reference, catalog_key, catalog_bytes);

  std::vector<PreparedModelSourceArtifact> retained_artifacts = artifacts;
  std::vector<ResolvedModelSourceArtifactCandidate> candidates;
  candidates.reserve(artifacts.size());
  for (auto &artifact : artifacts) {
    candidates.push_back({std::move(artifact.logical_uri),
                          core::ContentAddressedStoreKey(source_store_key(
                              artifact.content_digest.value())),
                          std::move(artifact.bytes)});
  }
  auto verified = verify_model_source_closure(qualified, std::move(candidates));
  auto preparation = verify_build_qualified_structural_model_preparation(
      canonical_preparation_receipt, original_urdf_bytes, original_srdf_bytes,
      verified);
  return {catalog_bytes, reference, std::move(retained_artifacts),
          std::move(verified),
          std::move(preparation)};
}

} // namespace

std::optional<CanonicalValue> model_urdf_payload(const UrdfDocumentIr &urdf,
                                                        std::string_view root_link) {
  return urdf_payload(urdf, root_link);
}

std::optional<CanonicalValue>
default_collision_semantics(const CanonicalValue &semantics,
                            const UrdfDocumentIr &urdf) {
  const auto &bindings =
      array(member(semantics, "collision_body_role_bindings", "semantics"),
            "collision body role bindings");
  const auto links_of = [](const CanonicalValue &row) -> const auto & {
    return array(member(row, "source_link_names", "collision body role binding"),
                 "collision body role binding links");
  };
  std::set<std::string, std::less<>> covered;
  for (const auto &row : bindings)
    for (const auto &link : links_of(row))
      covered.insert(text(link, "collision body link"));
  std::set<std::string, std::less<>> links;
  for (const auto &link : urdf.links)
    if (!link.collisions.empty() && !covered.contains(link.name))
      links.insert(link.name);
  if (links.empty()) return std::nullopt;

  CanonicalValue::Array rows;
  for (const auto &row : bindings) {
    if (text(member(row, "collision_body_role_id", "collision body role binding"),
             "collision body role") != core::kDefaultCollisionBodyRoleId) {
      rows.push_back(row);
      continue;
    }
    for (const auto &link : links_of(row))
      links.insert(text(link, "collision body link"));
  }
  CanonicalValue::Array names;
  for (const auto &name : links) names.emplace_back(name);
  rows.emplace_back(CanonicalValue::Object{
      {"collision_body_role_id",
       CanonicalValue(std::string(core::kDefaultCollisionBodyRoleId))},
      {"source_link_names", CanonicalValue(std::move(names))},
  });
  std::sort(rows.begin(), rows.end(), [](const auto &left, const auto &right) {
    return left.find_object_member("collision_body_role_id")->as_string() <
           right.find_object_member("collision_body_role_id")->as_string();
  });
  auto result = object(semantics, "semantics");
  for (auto &[name, value] : result)
    if (name == "collision_body_role_bindings") value = CanonicalValue(std::move(rows));
  return CanonicalValue(std::move(result));
}

CanonicalValue without_absent_optional_bodies(
    const CanonicalValue &semantics,
    const std::vector<std::string> &optional_collision_body_role_ids,
    const UrdfDocumentIr *urdf, std::string_view grip_body) {
  if (optional_collision_body_role_ids.empty()) return semantics;
  const auto role_of = [](const CanonicalValue &row) -> const std::string & {
    return text(member(row, "collision_body_role_id", "collision body role binding"),
                "collision body role");
  };
  const auto links_of = [](const CanonicalValue &row) -> const CanonicalValue::Array & {
    return array(member(row, "source_link_names", "collision body role binding"),
                 "collision body role binding links");
  };
  const auto with_links = [](const CanonicalValue &row, CanonicalValue::Array links) {
    auto binding = object(row, "collision body role binding");
    for (auto &[key, value] : binding)
      if (key == "source_link_names") value = CanonicalValue(std::move(links));
    return CanonicalValue(std::move(binding));
  };
  std::set<std::string> pads;
  CanonicalValue::Array rows;
  for (const auto &row :
       array(member(semantics, "collision_body_role_bindings", "semantics"),
             "collision body role bindings")) {
    const auto &role = role_of(row);
    if (std::find(optional_collision_body_role_ids.begin(),
                  optional_collision_body_role_ids.end(),
                  role) == optional_collision_body_role_ids.end()) {
      rows.push_back(row);
      continue;
    }
    if (urdf == nullptr) continue;
    CanonicalValue::Array present;
    for (const auto &link : links_of(row)) {
      const auto &name = text(link, "collision body link");
      if (std::none_of(urdf->links.begin(), urdf->links.end(),
                       [&](const auto &value) { return value.name == name; }))
        continue;
      present.push_back(link);
      if (role == "gripper_pads") pads.insert(name);
    }
    if (!present.empty()) rows.push_back(with_links(row, std::move(present)));
  }
  // The grip body may precede the pads. Keep the aggregate sorted and
  // unique, leaving the separate finger and pad selections unchanged.
  if (!pads.empty() && !grip_body.empty() && grip_body != "gripper_pads") {
    for (auto &row : rows) {
      if (role_of(row) != grip_body) continue;
      for (const auto &link : links_of(row))
        pads.insert(text(link, "collision body link"));
      row = with_links(row, CanonicalValue::Array(pads.begin(), pads.end()));
      break;
    }
  }
  auto result = object(semantics, "semantics");
  for (auto &[name, value] : result)
    if (name == "collision_body_role_bindings") value = CanonicalValue(std::move(rows));
  return CanonicalValue(std::move(result));
}

std::vector<std::string>
optional_collision_body_role_ids(const CanonicalValue &model_descriptor) {
  std::vector<std::string> result;
  if (!model_descriptor.is_object()) return result;
  const auto *roles = model_descriptor.find_object_member("roles");
  const auto *optional =
      roles == nullptr ? nullptr : roles->find_object_member("optional_collision_bodies");
  if (optional == nullptr) return result;
  for (const auto &role : array(*optional, "roles.optional_collision_bodies"))
    result.push_back(text(role, "roles.optional_collision_bodies[]"));
  return result;
}

static std::string_view grip_body_role(const CanonicalValue &descriptor) {
  const auto *gripper = descriptor.find_object_member("gripper");
  const auto *body = gripper == nullptr ? nullptr : gripper->find_object_member("grip_body");
  return body == nullptr ? std::string_view{} : text(*body, "gripper.grip_body");
}

ActivationPreparedModel qualify_activation_prepared_model(
    std::string_view model_asset_id, const CanonicalValue &semantics,
    std::string_view expected_package_uri_prefix,
    std::string_view canonical_preparation_receipt,
    std::string_view original_urdf_bytes,
    std::optional<std::string_view> original_srdf_bytes,
    std::vector<PreparedModelSourceArtifact> artifacts,
    const CanonicalValue &model_descriptor) {
  const auto optional = optional_collision_body_role_ids(model_descriptor);
  // First without the optional bodies, to read the model's links.
  const auto first = without_absent_optional_bodies(semantics, optional, nullptr);
  auto model = qualify_model_once(
      model_asset_id, first, expected_package_uri_prefix,
      canonical_preparation_receipt, original_urdf_bytes, original_srdf_bytes,
      std::move(artifacts));
  const auto &urdf = model.verified_asset.source_ir().urdf();
  // OD-352 A1: an optional body binds only when the model has its links.
  auto prepared = without_absent_optional_bodies(
      semantics, optional, &urdf, grip_body_role(model_descriptor));
  // OD-350: collision links no binding covers join `default_collision`.
  if (auto with_default = default_collision_semantics(prepared, urdf))
    prepared = std::move(*with_default);
  if (canonical_json(prepared) == canonical_json(first)) return model;
  return qualify_model_once(
      model_asset_id, prepared, expected_package_uri_prefix,
      canonical_preparation_receipt, original_urdf_bytes, original_srdf_bytes,
      std::move(model.source_artifacts));
}

std::vector<ActivationPreparedModel> qualify_activation_prepared_models(
    const ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles,
    std::vector<PreparedComponentModelSource> prepared_sources) {
  const auto physical_count = static_cast<std::size_t>(
      std::count_if(profiles.begin(), profiles.end(), [](const auto &profile) {
        return !is_model_free_runtime_kind(profile.runtime_kind);
      }));
  if (intent.components.size() != profiles.size() ||
      physical_count != prepared_sources.size()) invariant();

  std::map<std::string, PreparedComponentModelSource, std::less<>> prepared;
  for (auto &source : prepared_sources) {
    if (!prepared.emplace(source.component_id, std::move(source)).second) {
      fail("prepared_components[" + source.component_id + "]",
           core::ProblemKind::duplicate);
    }
  }

  std::vector<ActivationPreparedModel> result;
  result.reserve(intent.components.size());
  for (std::size_t index = 0U; index < intent.components.size(); ++index) {
    const auto &component = intent.components[index];
    const auto &profile = profiles[index];
    if (profile.component_id != component.component_id) invariant();
    if (is_model_free_runtime_kind(profile.runtime_kind)) {
      if (component.model_source || component.root_pose_in_cell ||
          prepared.contains(component.component_id))
        fail("components[" + component.component_id + "]",
             core::ProblemKind::not_allowed);
      continue;
    }
    if (!component.model_source)
      fail("components[" + component.component_id + "].model_source",
           core::ProblemKind::missing);
    auto found = prepared.find(component.component_id);
    if (found == prepared.end()) {
      fail("components[" + component.component_id + "]", core::ProblemKind::missing);
    }
    auto source = std::move(found->second);
    prepared.erase(found);
    if (source.model_asset_id != profile.model_asset_id ||
        source.accepted_package_uri_prefix !=
            profile.accepted_package_uri_prefix) {
      fail("components[" + component.component_id + "].model_asset_id",
           core::ProblemKind::mismatch);
    }

    std::map<std::string, const CapturedModelSourceArtifact *, std::less<>>
        captured_resources;
    for (const auto &resource : component.model_source->resources) {
      if (!captured_resources.emplace(resource.logical_uri, &resource).second) {
        fail("components[" + component.component_id + "].model_source.resources",
             core::ProblemKind::duplicate);
      }
    }

    std::vector<PreparedModelSourceArtifact> artifacts;
    artifacts.push_back({source.urdf.logical_uri, source.urdf.media_type,
                         source.urdf.content_digest,
                         std::move(source.urdf.bytes)});
    if (source.srdf.has_value()) {
      artifacts.push_back({source.srdf->logical_uri, source.srdf->media_type,
                           source.srdf->content_digest,
                           std::move(source.srdf->bytes)});
    }
    const auto &rewrites = array(
        member(source.preparation_receipt, "resource_rewrites",
               "preparation receipt"),
        "preparation receipt.resource_rewrites");
    std::set<std::string, std::less<>> asset_uris;
    for (const auto &rewrite : rewrites) {
      const auto &asset_uri =
          text(member(rewrite, "asset_uri", "resource rewrite"),
               "resource rewrite.asset_uri");
      const auto &original_uri =
          text(member(rewrite, "original_package_uri", "resource rewrite"),
               "resource rewrite.original_package_uri");
      const auto &media_type =
          text(member(rewrite, "media_type", "resource rewrite"),
               "resource rewrite.media_type");
      if (!asset_uris.insert(asset_uri).second) {
        fail("preparation_receipt.resource_rewrites", core::ProblemKind::duplicate);
      }
      const auto captured = captured_resources.find(original_uri);
      if (captured == captured_resources.end()) {
        fail("preparation_receipt.resource_rewrites", core::ProblemKind::missing);
      }
      artifacts.push_back(
          {asset_uri, media_type, captured->second->content_digest,
           captured->second->bytes});
      captured_resources.erase(captured);
    }
    if (!captured_resources.empty()) {
      fail("preparation_receipt.resource_rewrites", core::ProblemKind::incomplete);
    }

    const auto &semantics =
        member(profile.model_family, "semantics", "model family");
    const auto receipt = canonical_json(source.preparation_receipt);
    const auto srdf_bytes = component.model_source->srdf.has_value()
                                ? std::optional<std::string_view>(
                                      component.model_source->srdf->bytes)
                                : std::nullopt;
    auto model = qualify_activation_prepared_model(
        profile.model_asset_id, semantics, profile.accepted_package_uri_prefix,
        receipt, component.model_source->urdf.bytes, srdf_bytes,
        std::move(artifacts), profile.model_descriptor);
    // A passive tool's or a camera's payload is read
    // from its verified URDF, then sealed into its model asset like a family
    // payload.
    std::optional<CanonicalValue> payload;
    if (payload_from_urdf(profile) && semantics.find_object_member("payload") == nullptr)
      payload = urdf_payload(model.verified_asset.source_ir().urdf(),
                             root_link_name(semantics));
    if (!payload.has_value()) {
      result.push_back(std::move(model));
      continue;
    }
    // Merged with the optional and default collision bindings: requalified
    // in one pass.
    const auto &urdf = model.verified_asset.source_ir().urdf();
    const auto bodies = without_absent_optional_bodies(
        semantics, optional_collision_body_role_ids(profile.model_descriptor),
        &urdf, grip_body_role(profile.model_descriptor));
    auto with_payload = object(
        default_collision_semantics(bodies, urdf).value_or(bodies), "semantics");
    with_payload.emplace_back("payload", std::move(*payload));
    result.push_back(qualify_activation_prepared_model(
        profile.model_asset_id, CanonicalValue(std::move(with_payload)),
        profile.accepted_package_uri_prefix, receipt,
        component.model_source->urdf.bytes, srdf_bytes,
        std::move(model.source_artifacts)));
  }
  if (!prepared.empty()) {
    fail("prepared_components", core::ProblemKind::incomplete);
  }
  return result;
}

} // namespace manyforge::deployment::detail
