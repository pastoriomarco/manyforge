#include <manyforge_core/logical_scene_identity.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>

namespace manyforge::core::logical_scene_identity {
namespace {

using manyforge::content_identity::CanonicalValue;
using manyforge::content_identity::CanonicalValueError;

constexpr std::uint64_t kMaxSafeIntegral = 9007199254740991ULL;
constexpr std::string_view kSceneObjectCollisionIdentityDomain =
    "scene-object-collision-content";

[[noreturn]] void Fail(std::string path, const ProblemKind kind) {
  throw LogicalSceneIdentityError(std::move(path), kind);
}

void Require(bool condition, std::string path, const ProblemKind kind) {
  if (!condition) {
    Fail(std::move(path), kind);
  }
}

CanonicalValue String(std::string_view value, std::string_view field) {
  Require(!value.empty(), std::string(field), ProblemKind::empty);
  try {
    return CanonicalValue(std::string(value));
  } catch (const CanonicalValueError&) {
    Fail(std::string(field), ProblemKind::not_canonical);
  }
}

CanonicalValue Unsigned(std::uint64_t value, std::string_view field,
                        bool nonzero = false) {
  Require(value <= kMaxSafeIntegral, std::string(field), ProblemKind::out_of_range);
  Require(!nonzero || value != 0U, std::string(field), ProblemKind::out_of_range);
  return CanonicalValue(static_cast<double>(value));
}

CanonicalValue Number(double value, std::string_view field,
                      bool positive = false, bool nonnegative = false) {
  Require(std::isfinite(value), std::string(field), ProblemKind::not_finite);
  Require(!std::signbit(value) || value != 0.0, std::string(field), ProblemKind::not_canonical);
  Require(!positive || value > 0.0, std::string(field), ProblemKind::out_of_range);
  Require(!nonnegative || value >= 0.0, std::string(field), ProblemKind::out_of_range);
  return CanonicalValue(value);
}

CanonicalValue Bool(bool value) { return CanonicalValue(value); }

CanonicalValue Vector3(const Vector3DTO& value, std::string_view field,
                       bool positive = false) {
  return CanonicalValue(CanonicalValue::Object{
      {"x_m", Number(value.x_m, std::string(field) + ".x_m", positive)},
      {"y_m", Number(value.y_m, std::string(field) + ".y_m", positive)},
      {"z_m", Number(value.z_m, std::string(field) + ".z_m", positive)},
  });
}

CanonicalValue Quaternion(const QuaternionDTO& value, std::string_view field) {
  const double norm_squared = value.x * value.x + value.y * value.y +
                              value.z * value.z + value.w * value.w;
  Require(std::isfinite(norm_squared) && norm_squared > 0.0, std::string(field),
          ProblemKind::invalid_value);
  return CanonicalValue(CanonicalValue::Object{
      {"x", Number(value.x, std::string(field) + ".x")},
      {"y", Number(value.y, std::string(field) + ".y")},
      {"z", Number(value.z, std::string(field) + ".z")},
      {"w", Number(value.w, std::string(field) + ".w")},
  });
}

CanonicalValue Pose(const Pose3DTO& value, std::string_view field) {
  return CanonicalValue(CanonicalValue::Object{
      {"position_m",
       Vector3(value.position_m, std::string(field) + ".position_m")},
      {"orientation",
       Quaternion(value.orientation, std::string(field) + ".orientation")},
  });
}

void RequireCanonicalPair(const CollisionPairId& pair, std::string_view field) {
  (void)String(pair.body_a, std::string(field) + ".body_a");
  (void)String(pair.body_b, std::string(field) + ".body_b");
  Require(pair.body_a <= pair.body_b, std::string(field), ProblemKind::not_canonical);
}

CanonicalValue Pair(const CollisionPairId& pair, std::string_view field) {
  RequireCanonicalPair(pair, field);
  return CanonicalValue(CanonicalValue::Object{
      {"body_a", String(pair.body_a, std::string(field) + ".body_a")},
      {"body_b", String(pair.body_b, std::string(field) + ".body_b")},
  });
}

template <typename T, typename Less>
void RequireStrictlyIncreasing(const std::vector<T>& values, Less less,
                               std::string_view field) {
  for (std::size_t index = 1U; index < values.size(); ++index) {
    Require(less(values[index - 1U], values[index]), std::string(field),
            ProblemKind::not_canonical);
  }
}

CanonicalValue PairSet(const std::vector<CollisionPairId>& values,
                       std::string_view field) {
  RequireStrictlyIncreasing(
      values, [](const auto& left, const auto& right) { return left < right; },
      field);
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (std::size_t index = 0U; index < values.size(); ++index) {
    result.push_back(Pair(
        values[index], std::string(field) + "[" + std::to_string(index) + "]"));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue BodySet(const std::vector<CollisionBodyId>& values,
                       std::string_view field) {
  RequireStrictlyIncreasing(
      values, [](const auto& left, const auto& right) { return left < right; },
      field);
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto& value : values) {
    result.push_back(String(value, field));
  }
  return CanonicalValue(std::move(result));
}

std::string_view ReleaseEvidence(ContactReleaseEvidenceMode mode) {
  switch (mode) {
    case ContactReleaseEvidenceMode::kSignedPenetration:
      return "signed_penetration";
    case ContactReleaseEvidenceMode::kBinaryContact:
      return "binary_contact";
  }
  Fail("release_evidence_mode", ProblemKind::invalid_value);
}

CanonicalValue ContactRuleValue(const CollisionContactRule& rule,
                                std::string_view field) {
  CanonicalValue::Object result;
  if (rule.max_penetration_m.has_value()) {
    result.emplace_back(
        "max_penetration_m",
        Number(*rule.max_penetration_m,
               std::string(field) + ".max_penetration_m", false, true));
  }
  Require(rule.end_from_fraction >= 0.0 && rule.end_from_fraction <= 1.0,
          std::string(field) + ".end_from_fraction", ProblemKind::out_of_range);
  result.emplace_back("end_from_fraction",
                      Number(rule.end_from_fraction,
                             std::string(field) + ".end_from_fraction"));
  if (rule.max_compression_step_m.has_value()) {
    result.emplace_back(
        "max_compression_step_m",
        Number(*rule.max_compression_step_m,
               std::string(field) + ".max_compression_step_m", false, true));
  }
  if (rule.spring_group.has_value()) {
    const auto& group = *rule.spring_group;
    const auto group_field = std::string(field) + ".spring_group";
    CanonicalValue::Array axis;
    for (std::size_t index = 0U; index < group.axis.size(); ++index) {
      const double value = group.axis[index];
      axis.push_back(Number(value == 0.0 ? 0.0 : value,
                            group_field + ".axis[" + std::to_string(index) + "]"));
    }
    result.emplace_back(
        "spring_group",
        CanonicalValue(CanonicalValue::Object{
            {"component_id", String(group.component_id.value(), group_field + ".component_id")},
            {"element_id", String(group.element_id, group_field + ".element_id")},
            {"axis", CanonicalValue(std::move(axis))},
        }));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue ReleaseRuleValue(const CollisionReleaseRule& rule,
                                std::string_view field) {
  if (rule.release_evidence_mode ==
      ContactReleaseEvidenceMode::kBinaryContact) {
    Require(!rule.enforce_max_start_penetration && rule.max_start_penetration_m == 0.0 &&
                rule.release_tolerance_m == 0.0 && rule.min_release_progress_m == 0.0 &&
                !rule.require_strictly_decreasing_penetration,
            std::string(field), ProblemKind::not_allowed);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"release_evidence_mode", CanonicalValue(std::string(ReleaseEvidence(
                                    rule.release_evidence_mode)))},
      {"enforce_max_start_penetration",
       Bool(rule.enforce_max_start_penetration)},
      {"max_start_penetration_m",
       Number(rule.max_start_penetration_m,
              std::string(field) + ".max_start_penetration_m", false, true)},
      {"release_tolerance_m",
       Number(rule.release_tolerance_m,
              std::string(field) + ".release_tolerance_m", false, true)},
      {"min_release_progress_m",
       Number(rule.min_release_progress_m,
              std::string(field) + ".min_release_progress_m", false, true)},
      {"require_separation_by_end", Bool(rule.require_separation_by_end)},
      {"require_strictly_decreasing_penetration",
       Bool(rule.require_strictly_decreasing_penetration)},
      {"allow_recontact", Bool(rule.allow_recontact)},
  });
}

CanonicalValue ContactRule(const CollisionPairContactRule& entry,
                           std::string_view field) {
  CanonicalValue::Object result{
      {"pair", Pair(entry.pair, std::string(field) + ".pair")},
      {"rule_id", String(entry.rule_id, std::string(field) + ".rule_id")},
  };
  if (const auto* contact = entry.contact(); contact != nullptr) {
    result.emplace_back(
        "contact", ContactRuleValue(*contact, std::string(field) + ".contact"));
  } else {
    result.emplace_back(
        "release", ReleaseRuleValue(std::get<CollisionReleaseRule>(entry.value),
                                    std::string(field) + ".release"));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue ContactRules(
    const std::vector<CollisionPairContactRule>& entries) {
  RequireStrictlyIncreasing(
      entries,
      [](const auto& left, const auto& right) {
        return left.pair < right.pair;
      },
      "contact_rules");
  CanonicalValue::Array result;
  result.reserve(entries.size());
  for (std::size_t index = 0U; index < entries.size(); ++index) {
    result.push_back(ContactRule(
        entries[index], "contact_rules[" + std::to_string(index) + "]"));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue PolicySemantics(const CollisionPolicySnapshot& policy) {
  return CanonicalValue(CanonicalValue::Object{
      {"policy_id", String(policy.policy_id, "policy_id")},
      {"static_body_ids", BodySet(policy.static_body_ids, "static_body_ids")},
      {"allowed_touch_link_pairs",
       PairSet(policy.allowed_touch_link_pairs, "allowed_touch_link_pairs")},
      {"contact_rules", ContactRules(policy.contact_rules)},
      {"require_full_diagnostics", Bool(policy.require_full_diagnostics)},
  });
}

ContentDigest PolicyDigest(const CollisionPolicySnapshot& policy) {
  return ContentDigest(manyforge::content_identity::framed_sha256(
      kCollisionPolicyContentIdentityDomain, kCollisionPolicyApiVersion,
      PolicySemantics(policy)));
}

CanonicalValue CompletePolicy(const CollisionPolicySnapshot& policy) {
  const CanonicalValue semantics = PolicySemantics(policy);
  const ContentDigest computed(manyforge::content_identity::framed_sha256(
      kCollisionPolicyContentIdentityDomain, kCollisionPolicyApiVersion,
      semantics));
  Require(policy.revision.revision_id != 0U, "revision.revision_id", ProblemKind::out_of_range);
  (void)Unsigned(policy.revision.revision_id, "collision policy revision_id",
                 true);
  Require(manyforge::content_identity::is_sha256_digest(policy.revision.content_hash),
          "revision.content_hash", ProblemKind::not_canonical);
  Require(manyforge::content_identity::digest_equal(policy.revision.content_hash, computed.value()),
          "revision.content_hash", ProblemKind::integrity_failed);

  const auto& semantic_members = semantics.as_object();
  CanonicalValue::Object object(semantic_members.begin(),
                                semantic_members.end());
  object.emplace_back(
      "revision",
      CanonicalValue(CanonicalValue::Object{
          {"revision_id", Unsigned(policy.revision.revision_id,
                                   "collision policy revision_id", true)},
          {"content_hash", String(policy.revision.content_hash,
                                  "collision policy content_hash")},
      }));
  return CanonicalValue(std::move(object));
}

CanonicalValue Shape(const CollisionShapeDTO& shape, std::string_view field) {
  return std::visit(
      [&](const auto& value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, BoxShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"type", CanonicalValue("box")},
              {"box_dimensions_m",
               Vector3(value.dimensions_m,
                       std::string(field) + ".box_dimensions_m", true)},
          });
        } else if constexpr (std::is_same_v<T, SphereShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"type", CanonicalValue("sphere")},
              {"sphere_radius_m",
               Number(value.radius_m, std::string(field) + ".sphere_radius_m",
                      true)},
          });
        } else if constexpr (std::is_same_v<T, CylinderShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"type", CanonicalValue("cylinder")},
              {"cylinder_radius_m",
               Number(value.radius_m, std::string(field) + ".cylinder_radius_m",
                      true)},
              {"cylinder_height_m",
               Number(value.height_m, std::string(field) + ".cylinder_height_m",
                      true)},
          });
        } else {
          Require(manyforge::content_identity::is_sha256_digest(value.content_digest),
                  std::string(field) + ".mesh_content_digest", ProblemKind::not_canonical);
          return CanonicalValue(CanonicalValue::Object{
              {"type", CanonicalValue("mesh")},
              {"mesh_content_digest",
               String(value.content_digest,
                      std::string(field) + ".mesh_content_digest")},
              {"mesh_resource_uri",
               String(value.resource_uri,
                      std::string(field) + ".mesh_resource_uri")},
              {"mesh_scale",
               Vector3(value.scale, std::string(field) + ".mesh_scale", true)},
          });
        }
      },
      shape);
}

CanonicalValue ShapeSet(const std::vector<CollisionShapeDTO>& shapes,
                        std::string_view field) {
  Require(!shapes.empty(), std::string(field), ProblemKind::empty);
  std::vector<std::pair<std::string, CanonicalValue>> rows;
  rows.reserve(shapes.size());
  for (std::size_t index = 0U; index < shapes.size(); ++index) {
    CanonicalValue row = Shape(
        shapes[index], std::string(field) + "[" + std::to_string(index) + "]");
    rows.emplace_back(manyforge::content_identity::canonical_json(row),
                      std::move(row));
  }
  std::sort(rows.begin(), rows.end(), [](const auto& left, const auto& right) {
    return left.first < right.first;
  });
  CanonicalValue::Array result;
  result.reserve(rows.size());
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    Require(index == 0U || rows[index - 1U].first != rows[index].first, std::string(field),
            ProblemKind::duplicate);
    result.push_back(std::move(rows[index].second));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue Placement(const SceneObjectPlacementDTO& placement,
                         std::string_view field, const CellId& snapshot_cell) {
  return std::visit(
      [&](const auto& value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, CellFixedSceneObjectPlacementDTO>) {
          Require(value.cell_id == snapshot_cell, std::string(field) + ".cell_id",
                  ProblemKind::mismatch);
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("cell_fixed")},
              {"cell_id",
               String(value.cell_id.value(), std::string(field) + ".cell_id")},
              {"pose_in_cell",
               Pose(value.pose_in_cell, std::string(field) + ".pose_in_cell")},
          });
        } else {
          Require(manyforge::content_identity::is_sha256_digest(
                      value.carried_object_attachment_revision.value()),
                  std::string(field) + ".carried_object_attachment_revision",
                  ProblemKind::not_canonical);
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("carried")},
              {"carried_object_attachment_id",
               String(value.carried_object_attachment_id.value(),
                      std::string(field) + ".carried_object_attachment_id")},
              {"carried_object_attachment_revision",
               String(
                   value.carried_object_attachment_revision.value(),
                   std::string(field) + ".carried_object_attachment_revision")},
          });
        }
      },
      placement);
}

CanonicalValue ProviderEvidence(const SceneObjectProviderEvidenceDTO& value,
                                std::string_view field) {
  Require(manyforge::content_identity::is_sha256_digest(value.provider_manifest_revision.value()),
          std::string(field) + ".provider_manifest_revision", ProblemKind::not_canonical);
  CanonicalValue::Object object{
      {"provider_instance_id",
       String(value.provider_instance_id.value(),
              std::string(field) + ".provider_instance_id")},
      {"provider_manifest_id",
       String(value.provider_manifest_id.value(),
              std::string(field) + ".provider_manifest_id")},
      {"provider_manifest_revision",
       String(value.provider_manifest_revision.value(),
              std::string(field) + ".provider_manifest_revision")},
      {"provider_source_epoch",
       String(value.provider_source_epoch,
              std::string(field) + ".provider_source_epoch")},
  };
  return CanonicalValue(std::move(object));
}

CanonicalValue SceneObject(const SceneObjectSnapshotDTO& object,
                           std::string_view field,
                           const CellId& snapshot_cell) {
  CanonicalValue::Object result{
      {"scene_resource_id", String(object.scene_resource_id.value(),
                                   std::string(field) + ".scene_resource_id")},
      {"collision_shapes", ShapeSet(object.collision_shapes,
                                    std::string(field) + ".collision_shapes")},
      {"placement",
       Placement(object.placement, std::string(field) + ".placement",
                 snapshot_cell)},
  };
  // Absent at zero so massless rows keep their identity bytes.
  Require(std::isfinite(object.mass_kg) && object.mass_kg >= 0.0, std::string(field) + ".mass_kg",
          ProblemKind::out_of_range);
  if (object.mass_kg > 0.0) {
    result.emplace_back(
        "mass_kg", Number(object.mass_kg, std::string(field) + ".mass_kg",
                          true));
  }
  if (object.provider_evidence.has_value()) {
    result.emplace_back(
        "provider_evidence",
        ProviderEvidence(*object.provider_evidence,
                         std::string(field) + ".provider_evidence"));
  }
  // Absent unless the object is in an observed set, so existing rows keep
  // their identity bytes (spec 210 §3.9.3).
  if (object.observed_set.has_value()) {
    CanonicalValue::Object membership{
        {"perception_component_id",
         String(object.observed_set->perception_component_id.value(),
                std::string(field) + ".observed_set.perception_component_id")}};
    if (const auto mesh = object.observed_set->mesh_index; mesh != 0U) {
      membership.emplace_back(
          "mesh_index", Unsigned(mesh, std::string(field) + ".observed_set.mesh_index"));
    }
    result.emplace_back("observed_set", CanonicalValue(std::move(membership)));
  }
  return CanonicalValue(std::move(result));
}

CanonicalValue FrameRef(const SceneFrameRefDTO& frame, std::string_view field) {
  return std::visit(
      [&](const auto& value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, CellSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("cell_frame")},
              {"cell_id",
               String(value.cell_id.value(), std::string(field) + ".cell_id")},
          });
        } else if constexpr (std::is_same_v<T, ComponentSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("component_frame")},
              {"controllable_component_id",
               String(value.controllable_component_id.value(),
                      std::string(field) + ".controllable_component_id")},
              {"model_instance_id",
               String(value.model_instance_id.value(),
                      std::string(field) + ".model_instance_id")},
              {"frame_role_id", String(value.frame_role_id.value(),
                                       std::string(field) + ".frame_role_id")},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("passive_model_frame")},
              {"model_instance_id",
               String(value.model_instance_id.value(),
                      std::string(field) + ".model_instance_id")},
              {"frame_role_id", String(value.frame_role_id.value(),
                                       std::string(field) + ".frame_role_id")},
          });
        }
      },
      frame);
}

CanonicalValue AttachmentPayload(const CarriedObjectAttachmentDTO& attachment,
                                 std::string_view field) {
  // OD-372: the frame may belong to a component mounted on the holder.
  Require(std::holds_alternative<ComponentSceneFrameRefDTO>(attachment.carrier_frame_ref),
          std::string(field) + ".carrier_frame_ref", ProblemKind::wrong_type);
  RequireStrictlyIncreasing(
      attachment.touch_body_roles,
      [](const auto& left, const auto& right) {
        return left.value() < right.value();
      },
      std::string(field) + ".touch_body_roles");
  CanonicalValue::Array touch_roles;
  touch_roles.reserve(attachment.touch_body_roles.size());
  for (std::size_t index = 0U; index < attachment.touch_body_roles.size();
       ++index) {
    touch_roles.push_back(String(attachment.touch_body_roles[index].value(),
                                 std::string(field) + ".touch_body_roles[" +
                                     std::to_string(index) + "]"));
  }
  CanonicalValue::Object result{
      {"carried_object_attachment_id",
       String(attachment.carried_object_attachment_id.value(),
              std::string(field) + ".carried_object_attachment_id")},
      {"scene_resource_id", String(attachment.scene_resource_id.value(),
                                   std::string(field) + ".scene_resource_id")},
      {"controllable_component_id",
       String(attachment.controllable_component_id.value(),
              std::string(field) + ".controllable_component_id")},
      {"command_target_id", String(attachment.command_target_id.value(),
                                   std::string(field) + ".command_target_id")},
      {"carrier_frame_ref",
       FrameRef(attachment.carrier_frame_ref,
                std::string(field) + ".carrier_frame_ref")},
      {"pose_in_carrier_frame",
       Pose(attachment.pose_in_carrier_frame,
            std::string(field) + ".pose_in_carrier_frame")},
      {"touch_body_roles", CanonicalValue(std::move(touch_roles))},
  };
  // Present only with a bound, so attachments without one keep their identity.
  if (attachment.grasp_lost_check) {
    const auto& check = *attachment.grasp_lost_check;
    const std::string label = std::string(field) + ".grasp_lost_check";
    CanonicalValue::Object check_value{
        {"bound",
         CanonicalValue(CanonicalValue::Object{
             {"rotation_rad", Number(check.bound.rotation_rad,
                                     label + ".rotation_rad", true)},
             {"translation_m", Number(check.bound.translation_m,
                                      label + ".translation_m", true)},
         })},
    };
    // Present only when not the defaults, so default attachments keep their
    // identity.
    if (check.on_grasp_lost && !check.on_grasp_lost->is_default()) {
      const auto& response = *check.on_grasp_lost;
      Require(response.valid(), label + ".on_grasp_lost", ProblemKind::invalid_value);
      check_value.emplace_back(
          "on_grasp_lost",
          CanonicalValue(CanonicalValue::Object{
              {"detach", CanonicalValue(response.detach)},
              {"raise_alarm", CanonicalValue(response.raise_alarm)},
              {"set_key", response.set_key
                              ? CanonicalValue(*response.set_key)
                              : CanonicalValue(nullptr)},
              {"stop_motion", CanonicalValue(response.stop_motion)},
          }));
    }
    result.emplace_back("grasp_lost_check",
                        CanonicalValue(std::move(check_value)));
  }
  return CanonicalValue(std::move(result));
}

CarriedObjectAttachmentRevision AttachmentRevision(
    const CarriedObjectAttachmentDTO& attachment, std::string_view field) {
  return CarriedObjectAttachmentRevision(
      manyforge::content_identity::framed_sha256(
          kCarriedObjectAttachmentRevisionIdentityDomain,
          kLogicalSceneApiVersion, AttachmentPayload(attachment, field)));
}

CanonicalValue CompleteAttachment(const CarriedObjectAttachmentDTO& attachment,
                                  std::string_view field) {
  Require(manyforge::content_identity::is_sha256_digest(
              attachment.carried_object_attachment_revision.value()),
          std::string(field) + ".carried_object_attachment_revision", ProblemKind::not_canonical);
  const CanonicalValue payload = AttachmentPayload(attachment, field);
  const CarriedObjectAttachmentRevision computed(
      manyforge::content_identity::framed_sha256(
          kCarriedObjectAttachmentRevisionIdentityDomain,
          kLogicalSceneApiVersion, payload));
  Require(manyforge::content_identity::digest_equal(
              attachment.carried_object_attachment_revision.value(), computed.value()),
          std::string(field) + ".carried_object_attachment_revision",
          ProblemKind::integrity_failed);
  const auto& payload_members = payload.as_object();
  CanonicalValue::Object result(payload_members.begin(), payload_members.end());
  result.emplace_back(
      "carried_object_attachment_revision",
      String(attachment.carried_object_attachment_revision.value(),
             std::string(field) + ".carried_object_attachment_revision"));
  return CanonicalValue(std::move(result));
}

CanonicalValue SceneContent(const LogicalSceneSnapshotDTO& snapshot) {
  Require(logical_scene_detail::LocallyValidSceneContent(snapshot), "", ProblemKind::invalid_value);
  (void)String(snapshot.cell_id.value(), "cell_id");
  RequireStrictlyIncreasing(
      snapshot.objects,
      [](const auto& left, const auto& right) {
        return left.scene_resource_id < right.scene_resource_id;
      },
      "objects");
  RequireStrictlyIncreasing(
      snapshot.carried_object_attachments,
      [](const auto& left, const auto& right) {
        return left.carried_object_attachment_id <
               right.carried_object_attachment_id;
      },
      "carried_object_attachments");

  CanonicalValue::Array objects;
  objects.reserve(snapshot.objects.size());
  for (std::size_t index = 0U; index < snapshot.objects.size(); ++index) {
    objects.push_back(SceneObject(snapshot.objects[index],
                                  "objects[" + std::to_string(index) + "]",
                                  snapshot.cell_id));
  }
  CanonicalValue::Array attachments;
  attachments.reserve(snapshot.carried_object_attachments.size());
  for (std::size_t index = 0U;
       index < snapshot.carried_object_attachments.size(); ++index) {
    attachments.push_back(CompleteAttachment(
        snapshot.carried_object_attachments[index],
        "carried_object_attachments[" + std::to_string(index) + "]"));
  }

  std::size_t carried_count = 0U;
  for (const auto& object : snapshot.objects) {
    const auto* carried =
        std::get_if<CarriedSceneObjectPlacementDTO>(&object.placement);
    if (carried == nullptr) {
      continue;
    }
    ++carried_count;
    const auto found =
        std::lower_bound(snapshot.carried_object_attachments.begin(),
                         snapshot.carried_object_attachments.end(),
                         carried->carried_object_attachment_id,
                         [](const auto& attachment, const auto& id) {
                           return attachment.carried_object_attachment_id < id;
                         });
    Require(found != snapshot.carried_object_attachments.end() &&
                found->carried_object_attachment_id == carried->carried_object_attachment_id &&
                found->carried_object_attachment_revision ==
                    carried->carried_object_attachment_revision &&
                found->scene_resource_id == object.scene_resource_id,
            "carried_object_attachments", ProblemKind::mismatch);
  }
  Require(carried_count == snapshot.carried_object_attachments.size(), "carried_object_attachments",
          ProblemKind::cardinality);

  return CanonicalValue(CanonicalValue::Object{
      {"carried_object_attachments", CanonicalValue(std::move(attachments))},
      {"cell_id", String(snapshot.cell_id.value(), "cell_id")},
      {"configured_collision_policy",
       CompletePolicy(snapshot.configured_collision_policy)},
      {"objects", CanonicalValue(std::move(objects))},
  });
}

template <typename Result, typename Function>
Result TranslateCodecErrors(Function function) {
  try {
    return function();
  } catch (const LogicalSceneIdentityError&) {
    throw;
  } catch (const CanonicalValueError&) {
    throw LogicalSceneIdentityError("", ProblemKind::not_canonical);
  }
}

}  // namespace

SceneId MintSceneId(const LogicalSceneBootstrapIdentityInputDTO& input) {
  return TranslateCodecErrors<SceneId>([&] {
    Require(input.valid(), "", ProblemKind::invalid_value);
    const CanonicalValue payload(CanonicalValue::Object{
        {"cell_id", String(input.cell_id.value(), "cell_id")},
        {"bootstrap_id", String(input.bootstrap_id.value(), "bootstrap_id")},
        {"bootstrap_generation", Unsigned(input.bootstrap_generation.value(),
                                          "bootstrap_generation", true)},
    });
    return SceneId(manyforge::content_identity::framed_sha256(
        kLogicalSceneIdIdentityDomain, kLogicalSceneApiVersion, payload));
  });
}

ContentDigest ComputeCollisionPolicyContentDigest(
    const CollisionPolicySnapshot& normalized_policy) {
  return TranslateCodecErrors<ContentDigest>(
      [&] { return PolicyDigest(normalized_policy); });
}

CarriedObjectAttachmentRevision ComputeCarriedObjectAttachmentRevision(
    const CarriedObjectAttachmentDTO& normalized_attachment) {
  return TranslateCodecErrors<CarriedObjectAttachmentRevision>([&] {
    return AttachmentRevision(normalized_attachment,
                              "carried_object_attachment");
  });
}

ContentDigest ComputeSceneObjectCollisionIdentity(
    const SceneObjectSnapshotDTO& normalized_object,
    const CellId& snapshot_cell) {
  return TranslateCodecErrors<ContentDigest>([&] {
    // Validate the complete supplied row before projecting its deliberately
    // stable non-pose identity. This keeps unsafe poses from being silently
    // normalized into an otherwise valid token.
    (void)SceneObject(normalized_object, "scene_object", snapshot_cell);

    auto identity_object = normalized_object;
    if (auto* fixed = std::get_if<CellFixedSceneObjectPlacementDTO>(
            &identity_object.placement)) {
      fixed->pose_in_cell = {
          {0.0, 0.0, 0.0},
          {0.0, 0.0, 0.0, 1.0},
      };
    }
    // Mass is payload, not collision geometry; nor is set membership.
    identity_object.mass_kg = 0.0;
    identity_object.observed_set = std::nullopt;
    return ContentDigest(manyforge::content_identity::framed_sha256(
        kSceneObjectCollisionIdentityDomain, kLogicalSceneApiVersion,
        SceneObject(identity_object, "scene_object", snapshot_cell)));
  });
}

ContentDigest ComputeLogicalSceneContentHash(
    const LogicalSceneSnapshotDTO& normalized_snapshot) {
  return TranslateCodecErrors<ContentDigest>([&] {
    return ContentDigest(manyforge::content_identity::framed_sha256(
        kLogicalSceneContentIdentityDomain, kLogicalSceneApiVersion,
        SceneContent(normalized_snapshot)));
  });
}

}  // namespace manyforge::core::logical_scene_identity
