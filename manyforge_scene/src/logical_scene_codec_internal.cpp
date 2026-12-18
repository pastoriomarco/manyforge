#include "logical_scene_codec_internal.hpp"

#include <cmath>
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <limits>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_scene/logical_scene_value_codec.hpp>
#include <manyforge_scene/scene_transaction_codec.hpp>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace manyforge::scene::logical_scene_codec_internal {
namespace {

namespace ci = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

using ci::CanonicalValue;

constexpr std::uint64_t kMaximumSafeIntegral = 9007199254740991ULL;

[[noreturn]] void Fail(const std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

CanonicalValue Unsigned(const std::uint64_t value,
                        const std::string_view label) {
  if (value > kMaximumSafeIntegral) {
    Fail(label, core::ProblemKind::too_large);
  }
  return CanonicalValue(static_cast<double>(value));
}

const CanonicalValue &Member(const CanonicalValue &object,
                             const std::string_view name) {
  const auto *value = object.find_object_member(name);
  if (value == nullptr) {
    Fail(name, core::ProblemKind::missing);
  }
  return *value;
}

void ExactObject(const CanonicalValue &value, const std::size_t count,
                 const std::string_view label) {
  if (!value.is_object() || value.as_object().size() != count) {
    Fail(label, core::ProblemKind::unknown_member);
  }
}

const std::string &String(const CanonicalValue &value,
                          const std::string_view label) {
  const auto *text = std::get_if<std::string>(&value.storage());
  if (text == nullptr) {
    Fail(label, core::ProblemKind::wrong_type);
  }
  return *text;
}

bool Boolean(const CanonicalValue &value, const std::string_view label) {
  const auto *flag = std::get_if<bool>(&value.storage());
  if (flag == nullptr) {
    Fail(label, core::ProblemKind::wrong_type);
  }
  return *flag;
}

double Number(const CanonicalValue &value, const std::string_view label) {
  const auto *number = std::get_if<double>(&value.storage());
  if (number == nullptr || !std::isfinite(*number)) {
    Fail(label, core::ProblemKind::wrong_type);
  }
  return *number;
}

std::uint64_t DecodeUnsigned(const CanonicalValue &value,
                             const std::string_view label) {
  const auto number = Number(value, label);
  if (number < 0.0 || number > static_cast<double>(kMaximumSafeIntegral) ||
      std::floor(number) != number) {
    Fail(label, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint64_t>(number);
}

// A workpiece mesh index (OD-469 P2-5): the scene owner checks it against
// the component's meshes; the codec only keeps it a uint32.
std::uint32_t DecodeMeshIndex(const CanonicalValue *value,
                              const std::string_view label) {
  if (value == nullptr) return 0U;
  const auto index = DecodeUnsigned(*value, label);
  if (index > std::numeric_limits<std::uint32_t>::max()) {
    Fail(label, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint32_t>(index);
}

const CanonicalValue::Array &Array(const CanonicalValue &value,
                                   const std::string_view label) {
  const auto *array = std::get_if<CanonicalValue::Array>(&value.storage());
  if (array == nullptr) {
    Fail(label, core::ProblemKind::wrong_type);
  }
  return *array;
}

template <typename Strong>
CanonicalValue StrongArray(const std::vector<Strong> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(value.value());
  }
  return CanonicalValue(std::move(result));
}

template <typename Strong>
std::vector<Strong> DecodeStrongArray(const CanonicalValue &value,
                                      const std::string_view label) {
  const auto &values = Array(value, label);
  std::vector<Strong> result;
  result.reserve(values.size());
  for (const auto &entry : values) {
    result.emplace_back(String(entry, label));
  }
  return result;
}

CanonicalValue Vector(const core::Vector3DTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"x_m", CanonicalValue(value.x_m)},
      {"y_m", CanonicalValue(value.y_m)},
      {"z_m", CanonicalValue(value.z_m)},
  });
}

core::Vector3DTO DecodeVector(const CanonicalValue &value) {
  ExactObject(value, 3U, "vector");
  return {
      Number(Member(value, "x_m"), "x_m"),
      Number(Member(value, "y_m"), "y_m"),
      Number(Member(value, "z_m"), "z_m"),
  };
}

CanonicalValue Pose(const core::Pose3DTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"orientation", CanonicalValue(CanonicalValue::Object{
                          {"w", CanonicalValue(value.orientation.w)},
                          {"x", CanonicalValue(value.orientation.x)},
                          {"y", CanonicalValue(value.orientation.y)},
                          {"z", CanonicalValue(value.orientation.z)},
                      })},
      {"position_m", Vector(value.position_m)},
  });
}

core::Pose3DTO DecodePose(const CanonicalValue &value) {
  ExactObject(value, 2U, "pose");
  const auto &orientation = Member(value, "orientation");
  ExactObject(orientation, 4U, "orientation");
  core::Pose3DTO result;
  result.position_m = DecodeVector(Member(value, "position_m"));
  result.orientation = {
      Number(Member(orientation, "x"), "orientation.x"),
      Number(Member(orientation, "y"), "orientation.y"),
      Number(Member(orientation, "z"), "orientation.z"),
      Number(Member(orientation, "w"), "orientation.w"),
  };
  return result;
}

/// How a mesh shape carries `mesh_content_digest`: required in persisted and
/// resolved scene content, optional in a transaction request (the Manager
/// fills it before the owner sees the request), and absent from the request
/// digest input (resolved content, not request intent).
enum class MeshDigestField { kRequired, kOptional, kOmitted };

CanonicalValue Shape(const core::CollisionShapeDTO &value,
                     const MeshDigestField digest = MeshDigestField::kRequired) {
  return std::visit(
      [digest](const auto &shape) -> CanonicalValue {
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, core::BoxShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"box_dimensions_m", Vector(shape.dimensions_m)},
              {"type", CanonicalValue("box")},
          });
        } else if constexpr (std::is_same_v<T, core::SphereShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"sphere_radius_m", CanonicalValue(shape.radius_m)},
              {"type", CanonicalValue("sphere")},
          });
        } else if constexpr (std::is_same_v<T, core::CylinderShapeDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cylinder_height_m", CanonicalValue(shape.height_m)},
              {"cylinder_radius_m", CanonicalValue(shape.radius_m)},
              {"type", CanonicalValue("cylinder")},
          });
        } else {
          CanonicalValue::Object object;
          if (digest == MeshDigestField::kRequired ||
              (digest == MeshDigestField::kOptional &&
               !shape.content_digest.empty())) {
            object.emplace_back("mesh_content_digest",
                                CanonicalValue(shape.content_digest));
          }
          object.emplace_back("mesh_resource_uri",
                              CanonicalValue(shape.resource_uri));
          object.emplace_back("mesh_scale", Vector(shape.scale));
          object.emplace_back("type", CanonicalValue("mesh"));
          return CanonicalValue(std::move(object));
        }
      },
      value);
}

core::CollisionShapeDTO
DecodeShape(const CanonicalValue &value,
            const MeshDigestField digest = MeshDigestField::kRequired) {
  const auto type = String(Member(value, "type"), "shape.type");
  if (type == "box") {
    ExactObject(value, 2U, "box shape");
    return core::BoxShapeDTO{DecodeVector(Member(value, "box_dimensions_m"))};
  }
  if (type == "sphere") {
    ExactObject(value, 2U, "sphere shape");
    return core::SphereShapeDTO{
        Number(Member(value, "sphere_radius_m"), "sphere_radius_m")};
  }
  if (type == "cylinder") {
    ExactObject(value, 3U, "cylinder shape");
    return core::CylinderShapeDTO{
        Number(Member(value, "cylinder_radius_m"), "cylinder_radius_m"),
        Number(Member(value, "cylinder_height_m"), "cylinder_height_m"),
    };
  }
  if (type == "mesh") {
    const bool has_digest =
        value.is_object() &&
        value.find_object_member("mesh_content_digest") != nullptr;
    if (!has_digest && digest == MeshDigestField::kRequired) {
      Fail("mesh_content_digest", core::ProblemKind::missing);
    }
    ExactObject(value, has_digest ? 4U : 3U, "mesh shape");
    std::string content_digest;
    if (has_digest) {
      content_digest =
          String(Member(value, "mesh_content_digest"), "mesh_content_digest");
      CheckMeshContentDigest(content_digest);
    }
    return core::MeshShapeDTO{
        String(Member(value, "mesh_resource_uri"), "mesh_resource_uri"),
        DecodeVector(Member(value, "mesh_scale")),
        std::move(content_digest),
    };
  }
  Fail("shape.type", core::ProblemKind::unsupported);
}

CanonicalValue Pair(const core::CollisionPairId &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"body_a", CanonicalValue(value.body_a)},
      {"body_b", CanonicalValue(value.body_b)},
  });
}

core::CollisionPairId DecodePair(const CanonicalValue &value) {
  ExactObject(value, 2U, "collision pair");
  return {
      String(Member(value, "body_a"), "body_a"),
      String(Member(value, "body_b"), "body_b"),
  };
}

CanonicalValue Pairs(const std::vector<core::CollisionPairId> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(Pair(value));
  }
  return CanonicalValue(std::move(result));
}

std::vector<core::CollisionPairId> DecodePairs(const CanonicalValue &value) {
  std::vector<core::CollisionPairId> result;
  const auto &values = Array(value, "collision pairs");
  result.reserve(values.size());
  for (const auto &entry : values) {
    result.emplace_back(DecodePair(entry));
  }
  return result;
}

CanonicalValue Bodies(const std::vector<core::CollisionBodyId> &values) {
  CanonicalValue::Array result;
  result.reserve(values.size());
  for (const auto &value : values) {
    result.emplace_back(value);
  }
  return CanonicalValue(std::move(result));
}

std::vector<core::CollisionBodyId> DecodeBodies(const CanonicalValue &value) {
  std::vector<core::CollisionBodyId> result;
  const auto &values = Array(value, "collision bodies");
  result.reserve(values.size());
  for (const auto &entry : values) {
    result.emplace_back(String(entry, "collision body"));
  }
  return result;
}

// A policy held by the logical scene has no collision rules: rules belong to
// one move and the kernel installs them at admission.
CanonicalValue Policy(const core::CollisionPolicySnapshot &policy) {
  if (!policy.contact_rules.empty()) {
    Fail("collision_rules", core::ProblemKind::not_allowed);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"allowed_touch_link_pairs", Pairs(policy.allowed_touch_link_pairs)},
      {"policy_id", CanonicalValue(policy.policy_id)},
      {"require_full_diagnostics",
       CanonicalValue(policy.require_full_diagnostics)},
      {"revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash", CanonicalValue(policy.revision.content_hash)},
           {"revision_id",
            Unsigned(policy.revision.revision_id, "policy revision")},
       })},
      {"static_body_ids", Bodies(policy.static_body_ids)},
  });
}

core::CollisionPolicySnapshot DecodePolicy(const CanonicalValue &value) {
  ExactObject(value, 5U, "collision policy");
  core::CollisionPolicySnapshot policy;
  policy.policy_id = String(Member(value, "policy_id"), "policy_id");
  const auto &revision = Member(value, "revision");
  ExactObject(revision, 2U, "policy revision");
  policy.revision = {
      DecodeUnsigned(Member(revision, "revision_id"), "policy revision_id"),
      String(Member(revision, "content_hash"), "policy content_hash"),
  };
  policy.static_body_ids = DecodeBodies(Member(value, "static_body_ids"));
  policy.allowed_touch_link_pairs =
      DecodePairs(Member(value, "allowed_touch_link_pairs"));
  policy.require_full_diagnostics = Boolean(
      Member(value, "require_full_diagnostics"), "require_full_diagnostics");
  return policy;
}

CanonicalValue Frame(const core::SceneFrameRefDTO &frame) {
  return std::visit(
      [](const auto &value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, core::CellSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cell_id", CanonicalValue(value.cell_id.value())},
              {"kind", CanonicalValue("cell_frame")},
          });
        } else if constexpr (std::is_same_v<T,
                                            core::ComponentSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"controllable_component_id",
               CanonicalValue(value.controllable_component_id.value())},
              {"frame_role_id", CanonicalValue(value.frame_role_id.value())},
              {"kind", CanonicalValue("component_frame")},
              {"model_instance_id",
               CanonicalValue(value.model_instance_id.value())},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"frame_role_id", CanonicalValue(value.frame_role_id.value())},
              {"kind", CanonicalValue("passive_model_frame")},
              {"model_instance_id",
               CanonicalValue(value.model_instance_id.value())},
          });
        }
      },
      frame);
}

core::SceneFrameRefDTO DecodeFrame(const CanonicalValue &value) {
  const auto kind = String(Member(value, "kind"), "frame kind");
  if (kind == "cell_frame") {
    ExactObject(value, 2U, "cell frame");
    return core::CellSceneFrameRefDTO{
        core::CellId(String(Member(value, "cell_id"), "cell_id"))};
  }
  if (kind == "component_frame") {
    ExactObject(value, 4U, "component frame");
    return core::ComponentSceneFrameRefDTO{
        core::ControllableComponentId(
            String(Member(value, "controllable_component_id"),
                   "controllable_component_id")),
        core::ModelInstanceId(
            String(Member(value, "model_instance_id"), "model_instance_id")),
        core::FrameRoleId(
            String(Member(value, "frame_role_id"), "frame_role_id")),
    };
  }
  if (kind == "passive_model_frame") {
    ExactObject(value, 3U, "passive model frame");
    return core::PassiveModelSceneFrameRefDTO{
        core::ModelInstanceId(
            String(Member(value, "model_instance_id"), "model_instance_id")),
        core::FrameRoleId(
            String(Member(value, "frame_role_id"), "frame_role_id")),
    };
  }
  Fail("scene_frame.kind", core::ProblemKind::unsupported);
}

CanonicalValue RequestFrame(const core::SceneTransactionFrameRefDTO &frame) {
  return std::visit(
      [](const auto &value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<
                          T, core::SceneResourceSceneFrameRefDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("scene_resource")},
              {"scene_resource_id",
               CanonicalValue(value.scene_resource_id.value())},
          });
        } else {
          return Frame(core::SceneFrameRefDTO{value});
        }
      },
      frame);
}

core::SceneTransactionFrameRefDTO
DecodeRequestFrame(const CanonicalValue &value) {
  if (String(Member(value, "kind"), "frame kind") == "scene_resource") {
    ExactObject(value, 2U, "scene-resource frame");
    return core::SceneResourceSceneFrameRefDTO{
        core::SceneResourceId(String(Member(value, "scene_resource_id"),
                                     "scene_resource_id"))};
  }
  return core::ToSceneTransactionFrameRef(DecodeFrame(value));
}

CanonicalValue
ProviderEvidence(const core::SceneObjectProviderEvidenceDTO &value) {
  CanonicalValue::Object object{
      {"provider_instance_id",
       CanonicalValue(value.provider_instance_id.value())},
      {"provider_manifest_id",
       CanonicalValue(value.provider_manifest_id.value())},
      {"provider_manifest_revision",
       CanonicalValue(value.provider_manifest_revision.value())},
      {"provider_source_epoch", CanonicalValue(value.provider_source_epoch)},
  };
  return CanonicalValue(std::move(object));
}

core::SceneObjectProviderEvidenceDTO
DecodeProviderEvidence(const CanonicalValue &value) {
  ExactObject(value, 4U, "provider evidence");
  return core::SceneObjectProviderEvidenceDTO{
      core::ProviderInstanceId(String(Member(value, "provider_instance_id"),
                                      "provider_instance_id")),
      core::ProviderManifestId(String(Member(value, "provider_manifest_id"),
                                      "provider_manifest_id")),
      core::ProviderManifestRevision(
          String(Member(value, "provider_manifest_revision"),
                 "provider_manifest_revision")),
      String(Member(value, "provider_source_epoch"), "provider_source_epoch"),
  };
}

CanonicalValue Placement(const core::SceneObjectPlacementDTO &placement) {
  return std::visit(
      [](const auto &value) -> CanonicalValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T,
                                     core::CellFixedSceneObjectPlacementDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cell_id", CanonicalValue(value.cell_id.value())},
              {"kind", CanonicalValue("cell_fixed")},
              {"pose_in_cell", Pose(value.pose_in_cell)},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"carried_object_attachment_id",
               CanonicalValue(value.carried_object_attachment_id.value())},
              {"carried_object_attachment_revision",
               CanonicalValue(
                   value.carried_object_attachment_revision.value())},
              {"kind", CanonicalValue("carried")},
          });
        }
      },
      placement);
}

core::SceneObjectPlacementDTO DecodePlacement(const CanonicalValue &value) {
  const auto kind = String(Member(value, "kind"), "placement kind");
  if (kind == "cell_fixed") {
    ExactObject(value, 3U, "cell-fixed placement");
    return core::CellFixedSceneObjectPlacementDTO{
        core::CellId(String(Member(value, "cell_id"), "cell_id")),
        DecodePose(Member(value, "pose_in_cell")),
    };
  }
  if (kind == "carried") {
    ExactObject(value, 3U, "carried placement");
    return core::CarriedSceneObjectPlacementDTO{
        core::CarriedObjectAttachmentId(
            String(Member(value, "carried_object_attachment_id"),
                   "carried_object_attachment_id")),
        core::CarriedObjectAttachmentRevision(
            String(Member(value, "carried_object_attachment_revision"),
                   "carried_object_attachment_revision")),
    };
  }
  Fail("scene_placement.kind", core::ProblemKind::unsupported);
}

// Mass is encoded only when positive so massless rows keep their bytes; a
// present mass must be positive.
void AppendMass(CanonicalValue::Object &value, const double mass_kg) {
  if (mass_kg > 0.0) {
    value.emplace_back("mass_kg", CanonicalValue(mass_kg));
  }
}

double DecodeMass(const CanonicalValue &value) {
  const auto *mass = value.find_object_member("mass_kg");
  if (mass == nullptr) {
    return 0.0;
  }
  return CheckedMass(Number(*mass, "mass_kg"));
}

std::size_t MassFieldCount(const CanonicalValue &value) {
  return value.is_object() && value.find_object_member("mass_kg") != nullptr
             ? 1U
             : 0U;
}

CanonicalValue Object(const core::SceneObjectSnapshotDTO &object) {
  CanonicalValue::Array shapes;
  shapes.reserve(object.collision_shapes.size());
  for (const auto &shape : object.collision_shapes) {
    shapes.emplace_back(Shape(shape));
  }
  CanonicalValue::Object value{
      {"collision_shapes", CanonicalValue(std::move(shapes))},
      {"placement", Placement(object.placement)},
      {"scene_resource_id", CanonicalValue(object.scene_resource_id.value())},
  };
  if (object.provider_evidence.has_value()) {
    value.emplace_back("provider_evidence",
                       ProviderEvidence(*object.provider_evidence));
  }
  AppendMass(value, object.mass_kg);
  // Spec 210 §3.9.3: present only for a member of an observed set.
  if (object.observed_set.has_value()) {
    CanonicalValue::Object membership{
        {"perception_component_id",
         CanonicalValue(object.observed_set->perception_component_id.value())}};
    if (const auto mesh = object.observed_set->mesh_index; mesh != 0U) {
      membership.emplace_back("mesh_index", Unsigned(mesh, "observed_set.mesh_index"));
    }
    value.emplace_back("observed_set", CanonicalValue(std::move(membership)));
  }
  return CanonicalValue(std::move(value));
}

core::SceneObjectSnapshotDTO DecodeObject(const CanonicalValue &value) {
  if (!value.is_object() ||
      value.as_object().size() !=
          3U + MassFieldCount(value) +
              (value.find_object_member("provider_evidence") != nullptr
                   ? 1U
                   : 0U) +
              (value.find_object_member("observed_set") != nullptr ? 1U : 0U)) {
    Fail("scene_object", core::ProblemKind::unknown_member);
  }
  core::SceneObjectSnapshotDTO result{
      core::SceneResourceId(
          String(Member(value, "scene_resource_id"), "scene_resource_id")),
      {},
      DecodePlacement(Member(value, "placement")),
      std::nullopt,
      DecodeMass(value),
  };
  for (const auto &shape :
       Array(Member(value, "collision_shapes"), "collision_shapes")) {
    result.collision_shapes.emplace_back(DecodeShape(shape));
  }
  if (const auto *evidence = value.find_object_member("provider_evidence")) {
    result.provider_evidence = DecodeProviderEvidence(*evidence);
  }
  if (const auto *membership = value.find_object_member("observed_set")) {
    const auto *mesh = membership->find_object_member("mesh_index");
    ExactObject(*membership, mesh == nullptr ? 1U : 2U, "observed_set");
    result.observed_set = core::ObservedSetMembershipDTO{
        core::ControllableComponentId(
            String(Member(*membership, "perception_component_id"),
                   "observed_set.perception_component_id")),
        DecodeMeshIndex(mesh, "observed_set.mesh_index")};
  }
  return result;
}

CanonicalValue
GraspLostBound(const core::CarriedObjectGraspLostBoundDTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"rotation_rad", CanonicalValue(value.rotation_rad)},
      {"translation_m", CanonicalValue(value.translation_m)},
  });
}

core::CarriedObjectGraspLostBoundDTO
DecodeGraspLostBound(const CanonicalValue &value) {
  // Positivity is the scene owner's attach rule; a durably recorded
  // rejected request must still decode.
  ExactObject(value, 2U, "grasp-lost bound");
  return {Number(Member(value, "translation_m"), "grasp-lost translation_m"),
          Number(Member(value, "rotation_rad"), "grasp-lost rotation_rad")};
}

/// `on_grasp_lost` is encoded only when it differs from the defaults, so
/// every older request and attachment keeps its bytes and identity.
void EmplaceGraspLostResponse(
    CanonicalValue::Object &object,
    const std::optional<core::GraspLostResponseDTO> &value) {
  if (!value || value->is_default()) {
    return;
  }
  object.emplace_back(
      "on_grasp_lost",
      CanonicalValue(CanonicalValue::Object{
          {"detach", CanonicalValue(value->detach)},
          {"raise_alarm", CanonicalValue(value->raise_alarm)},
          {"set_key", value->set_key ? CanonicalValue(*value->set_key)
                                     : CanonicalValue(nullptr)},
          {"stop_motion", CanonicalValue(value->stop_motion)},
      }));
}

/// One canonical form: all four keys, never equal to the defaults, and never
/// an alarm without the Stop.
core::GraspLostResponseDTO DecodeGraspLostResponse(const CanonicalValue &value) {
  ExactObject(value, 4U, "on_grasp_lost");
  const auto &key = Member(value, "set_key");
  core::GraspLostResponseDTO result{
      Boolean(Member(value, "raise_alarm"), "on_grasp_lost.raise_alarm"),
      Boolean(Member(value, "stop_motion"), "on_grasp_lost.stop_motion"),
      key.is_null() ? std::nullopt
                    : std::optional(String(key, "on_grasp_lost.set_key")),
      Boolean(Member(value, "detach"), "on_grasp_lost.detach"),
  };
  CheckGraspLostResponse(result);
  return result;
}

CanonicalValue Attachment(const core::CarriedObjectAttachmentDTO &value) {
  CanonicalValue::Object result{
      {"carried_object_attachment_id",
       CanonicalValue(value.carried_object_attachment_id.value())},
      {"carried_object_attachment_revision",
       CanonicalValue(value.carried_object_attachment_revision.value())},
      {"carrier_frame_ref", Frame(value.carrier_frame_ref)},
      {"command_target_id", CanonicalValue(value.command_target_id.value())},
      {"controllable_component_id",
       CanonicalValue(value.controllable_component_id.value())},
      {"pose_in_carrier_frame", Pose(value.pose_in_carrier_frame)},
      {"scene_resource_id", CanonicalValue(value.scene_resource_id.value())},
      {"touch_body_roles", StrongArray(value.touch_body_roles)},
  };
  // Absent for attachments without a bound, so older rows encode unchanged;
  // `on_grasp_lost` only when not the defaults, for the same reason.
  if (value.grasp_lost_check) {
    CanonicalValue::Object check{
        {"bound", GraspLostBound(value.grasp_lost_check->bound)},
    };
    EmplaceGraspLostResponse(check, value.grasp_lost_check->on_grasp_lost);
    result.emplace_back("grasp_lost_check", CanonicalValue(std::move(check)));
  }
  return CanonicalValue(std::move(result));
}

core::CarriedObjectAttachmentDTO DecodeAttachment(const CanonicalValue &value) {
  const auto *check = value.find_object_member("grasp_lost_check");
  ExactObject(value, check ? 9U : 8U, "carried attachment");
  std::optional<core::CarriedObjectGraspLostCheckDTO> grasp_lost_check;
  if (check) {
    const auto *response = check->find_object_member("on_grasp_lost");
    ExactObject(*check, response ? 2U : 1U, "grasp-lost check");
    grasp_lost_check = core::CarriedObjectGraspLostCheckDTO{
        DecodeGraspLostBound(Member(*check, "bound")),
        response ? std::optional(DecodeGraspLostResponse(*response))
                 : std::nullopt};
  }
  return {
      core::CarriedObjectAttachmentId(
          String(Member(value, "carried_object_attachment_id"),
                 "carried_object_attachment_id")),
      core::CarriedObjectAttachmentRevision(
          String(Member(value, "carried_object_attachment_revision"),
                 "carried_object_attachment_revision")),
      core::SceneResourceId(
          String(Member(value, "scene_resource_id"), "scene_resource_id")),
      core::ControllableComponentId(
          String(Member(value, "controllable_component_id"),
                 "controllable_component_id")),
      core::CommandTargetId(
          String(Member(value, "command_target_id"), "command_target_id")),
      DecodeFrame(Member(value, "carrier_frame_ref")),
      DecodePose(Member(value, "pose_in_carrier_frame")),
      DecodeStrongArray<core::CollisionBodyRoleId>(
          Member(value, "touch_body_roles"), "touch_body_roles"),
      std::move(grasp_lost_check),
  };
}

CanonicalValue Projection(const core::ProjectionRevisionDTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"graph_revision", CanonicalValue(value.graph_revision.value())},
      {"retained_bundle_id", CanonicalValue(value.retained_bundle_id.value())},
      {"scene_revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            CanonicalValue(value.scene_revision.content_hash.value())},
           {"revision_id",
            Unsigned(value.scene_revision.revision_id, "scene revision")},
           {"scene_id", CanonicalValue(value.scene_revision.scene_id.value())},
       })},
  });
}

core::ProjectionRevisionDTO DecodeProjection(const CanonicalValue &value) {
  ExactObject(value, 3U, "projection revision");
  const auto &scene = Member(value, "scene_revision");
  ExactObject(scene, 3U, "scene revision");
  core::ProjectionRevisionDTO projection{
      core::RetainedBundleId(
          String(Member(value, "retained_bundle_id"), "retained_bundle_id")),
      core::GraphRevision(
          String(Member(value, "graph_revision"), "graph_revision")),
      core::SceneRevision{
          core::SceneId(String(Member(scene, "scene_id"), "scene_id")),
          DecodeUnsigned(Member(scene, "revision_id"), "revision_id"),
          core::ContentDigest(
              String(Member(scene, "content_hash"), "content_hash")),
      },
  };
  if (!projection.valid()) {
    Fail("projection_revision", core::ProblemKind::invalid_value);
  }
  return projection;
}

CanonicalValue RequestKeyValue(const core::RequestKey &key) {
  return CanonicalValue(core::RequestKeyText(key));
}

// A request key (contract 1.4): exactly 32 lowercase hexadecimal characters.
core::RequestKey DecodeRequestKey(const CanonicalValue &value,
                                  const std::string_view label) {
  return CheckedRequestKey(String(value, label), label);
}

CanonicalValue RequestContext(const core::PublicRequestContextDTO &value) {
  return CanonicalValue(CanonicalValue::Object{
      {"request_key", RequestKeyValue(value.request_key)},
      {"source_label", CanonicalValue(value.source_label)},
  });
}

/// A scene request's context with its optional HTTP caller (OD-400):
/// `request_id` (1 to 64 of A-Z a-z 0-9 . _ -) and `transport` (http, ws or
/// mcp).
core::PublicRequestContextDTO
DecodeSceneRequestContext(const CanonicalValue &value,
                          core::SceneTransactionRequestDTO &request) {
  if (!value.is_object()) {
    Fail("request_context", core::ProblemKind::wrong_type);
  }
  const auto *request_id = value.find_object_member("request_id");
  const auto *transport = value.find_object_member("transport");
  ExactObject(value,
              2U + (request_id != nullptr ? 1U : 0U) +
                  (transport != nullptr ? 1U : 0U),
              "request context");
  if (request_id != nullptr) {
    const auto &text = String(*request_id, "request_id");
    CheckRequestId(text);
    request.request_id = text;
  }
  if (transport != nullptr) {
    const auto &text = String(*transport, "transport");
    CheckRequestTransport(text);
    request.request_transport = text;
  }
  return {
      DecodeRequestKey(Member(value, "request_key"), "request_key"),
      String(Member(value, "source_label"), "source_label"),
  };
}

std::string_view Transport(const core::RequestTransportDTO value) {
  switch (value) {
  case core::RequestTransportDTO::kRos:
    return "ros";
  case core::RequestTransportDTO::kHttp:
    return "http";
  case core::RequestTransportDTO::kInternal:
    return "internal";
  case core::RequestTransportDTO::kWs:
    return "ws";
  case core::RequestTransportDTO::kMcp:
    return "mcp";
  }
  return {};
}

std::string_view Assurance(const core::RequestAssuranceDTO value) {
  switch (value) {
  case core::RequestAssuranceDTO::kUnverified:
    return "unverified";
  case core::RequestAssuranceDTO::kExternallyAuthenticated:
    return "externally_authenticated";
  }
  return {};
}

CanonicalValue Attribution(const core::RequestAttributionDTO &value) {
  CanonicalValue::Object members{
      {"assurance", CanonicalValue(std::string(Assurance(value.assurance)))},
      {"principal_id", value.principal_id.has_value()
                           ? CanonicalValue(*value.principal_id)
                           : CanonicalValue(nullptr)},
      {"transport", CanonicalValue(std::string(Transport(value.transport)))},
  };
  if (value.client_address.known())
    members.emplace_back("client_address",
                         CanonicalValue(core::FormatClientAddress(value.client_address)));
  return CanonicalValue(std::move(members));
}

core::RequestAttributionDTO DecodeAttribution(const CanonicalValue &value) {
  const bool with_address =
      value.is_object() && value.find_object_member("client_address") != nullptr;
  ExactObject(value, with_address ? 4U : 3U, "request attribution");
  std::optional<std::string> client_address;
  if (with_address)
    client_address = String(Member(value, "client_address"), "client_address");
  const auto &transport_text = String(Member(value, "transport"), "transport");
  const auto &assurance_text = String(Member(value, "assurance"), "assurance");
  const auto &principal = Member(value, "principal_id");
  return CheckedAttribution(
      transport_text, assurance_text,
      std::holds_alternative<std::nullptr_t>(principal.storage())
          ? std::nullopt
          : std::optional<std::string>(String(principal, "principal_id")),
      std::move(client_address));
}

CanonicalValue RequestOperation(const core::SceneOperationRequestDTO &value,
                                const MeshDigestField mesh_digest) {
  return std::visit(
      [mesh_digest](const auto &request) -> CanonicalValue {
        using T = std::decay_t<decltype(request)>;
        if constexpr (std::is_same_v<T, core::AddObjectRequestDTO>) {
          CanonicalValue::Object object{
              {"frame_ref", RequestFrame(request.frame_ref)},
              {"kind", CanonicalValue("add_object")},
              {"pose", Pose(request.pose)},
              {"scene_resource_id",
               CanonicalValue(request.scene_resource_id.value())},
              {"shape", Shape(request.shape, mesh_digest)},
          };
          AppendMass(object, request.mass_kg);
          return CanonicalValue(std::move(object));
        } else if constexpr (std::is_same_v<T, core::UpsertObjectRequestDTO>) {
          CanonicalValue::Object object{
              {"frame_ref", RequestFrame(request.frame_ref)},
              {"kind", CanonicalValue("upsert_object")},
              {"pose", Pose(request.pose)},
              {"scene_resource_id",
               CanonicalValue(request.scene_resource_id.value())},
              {"shape", Shape(request.shape, mesh_digest)},
          };
          AppendMass(object, request.mass_kg);
          return CanonicalValue(std::move(object));
        } else if constexpr (std::is_same_v<T, core::RemoveObjectRequestDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("remove_object")},
              {"scene_resource_id",
               CanonicalValue(request.scene_resource_id.value())},
          });
        } else if constexpr (std::is_same_v<T,
                                            core::UpdateObjectPoseRequestDTO>) {
          CanonicalValue::Object object{
              {"expected_attached",
               request.expected_attached.has_value()
                   ? CanonicalValue(*request.expected_attached)
                   : CanonicalValue(nullptr)},
              {"frame_ref", RequestFrame(request.frame_ref)},
              {"kind", CanonicalValue("update_object_pose")},
              {"pose", Pose(request.pose)},
              {"provider_evidence",
               request.provider_evidence.has_value()
                   ? ProviderEvidence(*request.provider_evidence)
                   : CanonicalValue(nullptr)},
              {"scene_resource_id",
               CanonicalValue(request.scene_resource_id.value())},
          };
          return CanonicalValue(std::move(object));
        } else if constexpr (std::is_same_v<
                                 T, core::AttachCarriedObjectRequestDTO>) {
          CanonicalValue::Object object{
              {"carried_object_attachment_id",
               CanonicalValue(request.carried_object_attachment_id.value())},
              {"command_target_id",
               CanonicalValue(request.command_target_id.value())},
              {"controllable_component_id",
               CanonicalValue(request.controllable_component_id.value())},
              {"expected_component_attachment_revisions",
               StrongArray(request.expected_component_attachment_revisions)},
              {"frame_role_id", CanonicalValue(request.frame_role_id.value())},
              {"kind", CanonicalValue("attach_carried_object")},
              {"scene_resource_id",
               CanonicalValue(request.scene_resource_id.value())},
              {"touch_body_roles", StrongArray(request.touch_body_roles)},
          };
          if (request.grasp_lost_bound) {
            object.emplace_back("grasp_lost_bound",
                                GraspLostBound(*request.grasp_lost_bound));
          }
          EmplaceGraspLostResponse(object, request.on_grasp_lost);
          if (request.carrier_component_id) {
            object.emplace_back(
                "carrier_component_id",
                CanonicalValue(request.carrier_component_id->value()));
          }
          return CanonicalValue(std::move(object));
        } else if constexpr (std::is_same_v<
                                 T, core::DetachCarriedObjectRequestDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"carried_object_attachment_id",
               CanonicalValue(request.carried_object_attachment_id.value())},
              {"expected_carried_object_attachment_revision",
               CanonicalValue(
                   request.expected_carried_object_attachment_revision
                       .value())},
              {"frame_ref", RequestFrame(request.frame_ref)},
              {"kind", CanonicalValue("detach_carried_object")},
              {"pose", Pose(request.pose)},
          });
        } else if constexpr (
            std::is_same_v<T,
                           core::DetachCarriedObjectAtCurrentPoseRequestDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"carried_object_attachment_id",
               CanonicalValue(request.carried_object_attachment_id.value())},
              {"expected_carried_object_attachment_revision",
               CanonicalValue(
                   request.expected_carried_object_attachment_revision
                       .value())},
              {"expected_command_target_id",
               CanonicalValue(request.expected_command_target_id.value())},
              {"expected_controllable_component_id",
               CanonicalValue(
                   request.expected_controllable_component_id.value())},
              {"expected_scene_resource_id",
               CanonicalValue(request.expected_scene_resource_id.value())},
              {"kind", CanonicalValue("detach_carried_object_at_current_pose")},
          });
        } else if constexpr (std::is_same_v<
                                 T, core::ReplaceObservedSetRequestDTO>) {
          // The Manager's `component` resolution is never encoded: it is
          // not the caller's intent (spec 210 §3.9.3).
          static_cast<void>(mesh_digest);
          if (request.objects.size() > core::kMaximumObservedSetObjects) {
            Fail("objects", core::ProblemKind::too_large);
          }
          CanonicalValue::Array objects;
          objects.reserve(request.objects.size());
          for (const auto &object : request.objects) {
            CanonicalValue::Object row{
                {"pose_in_cell", Pose(object.pose_in_cell)},
                {"scene_resource_id", CanonicalValue(object.scene_resource_id.value())}};
            if (object.mesh_index != 0U) {
              row.emplace_back("mesh_index", Unsigned(object.mesh_index, "mesh_index"));
            }
            objects.emplace_back(std::move(row));
          }
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("replace_observed_set")},
              {"objects", CanonicalValue(std::move(objects))},
              {"observation", Unsigned(request.observation, "observation")},
              {"perception_component_id",
               CanonicalValue(request.perception_component_id.value())},
          });
        } else {
          static_assert(
              std::is_same_v<T, core::SetCollisionPolicyRequestDTO>);
          return CanonicalValue(CanonicalValue::Object{
              {"configured_policy", Policy(request.configured_policy)},
              {"expected_configured_policy_revision",
               CanonicalValue(CanonicalValue::Object{
                   {"content_hash",
                    CanonicalValue(request.expected_configured_policy_revision
                                       .content_hash)},
                   {"revision_id",
                    Unsigned(
                        request.expected_configured_policy_revision.revision_id,
                        "expected policy revision")},
               })},
              {"kind", CanonicalValue("set_collision_policy")},
          });
        }
      },
      value);
}

core::SceneOperationRequestDTO
DecodeRequestOperation(const CanonicalValue &value) {
  if (!value.is_object()) {
    Fail("resolved_operation", core::ProblemKind::wrong_type);
  }
  const auto kind = String(Member(value, "kind"), "operation kind");
  if (kind == "add_object") {
    ExactObject(value, 5U + MassFieldCount(value), "add-object request");
    return core::AddObjectRequestDTO{
        core::SceneResourceId(
            String(Member(value, "scene_resource_id"), "scene_resource_id")),
        DecodeShape(Member(value, "shape"), MeshDigestField::kOptional),
        DecodePose(Member(value, "pose")),
        DecodeRequestFrame(Member(value, "frame_ref")),
        DecodeMass(value),
    };
  }
  if (kind == "upsert_object") {
    ExactObject(value, 5U + MassFieldCount(value), "upsert-object request");
    return core::UpsertObjectRequestDTO{
        core::SceneResourceId(
            String(Member(value, "scene_resource_id"), "scene_resource_id")),
        DecodeShape(Member(value, "shape"), MeshDigestField::kOptional),
        DecodePose(Member(value, "pose")),
        DecodeRequestFrame(Member(value, "frame_ref")),
        DecodeMass(value),
    };
  }
  if (kind == "remove_object") {
    ExactObject(value, 2U, "remove-object request");
    return core::RemoveObjectRequestDTO{
        core::SceneResourceId(
            String(Member(value, "scene_resource_id"), "scene_resource_id")),
    };
  }
  if (kind == "update_object_pose") {
    ExactObject(value, 6U, "update-object-pose request");
    std::optional<core::SceneObjectProviderEvidenceDTO> provider_evidence;
    const auto &provider = Member(value, "provider_evidence");
    if (!std::holds_alternative<std::nullptr_t>(provider.storage())) {
      provider_evidence = DecodeProviderEvidence(provider);
    }
    std::optional<bool> expected_attached;
    const auto &attached = Member(value, "expected_attached");
    if (!std::holds_alternative<std::nullptr_t>(attached.storage())) {
      expected_attached = Boolean(attached, "expected_attached");
    }
    return core::UpdateObjectPoseRequestDTO{
        core::SceneResourceId(
            String(Member(value, "scene_resource_id"), "scene_resource_id")),
        DecodePose(Member(value, "pose")),
        DecodeRequestFrame(Member(value, "frame_ref")),
        std::move(provider_evidence),
        expected_attached,
    };
  }
  if (kind == "attach_carried_object") {
    const auto *bound = value.find_object_member("grasp_lost_bound");
    const auto *response = value.find_object_member("on_grasp_lost");
    const auto *carrier = value.find_object_member("carrier_component_id");
    ExactObject(value,
                8U + (bound ? 1U : 0U) + (response ? 1U : 0U) +
                    (carrier ? 1U : 0U),
                "attach-carried-object request");
    return core::AttachCarriedObjectRequestDTO{
        core::CarriedObjectAttachmentId(
            String(Member(value, "carried_object_attachment_id"),
                   "carried_object_attachment_id")),
        core::SceneResourceId(
            String(Member(value, "scene_resource_id"), "scene_resource_id")),
        core::ControllableComponentId(
            String(Member(value, "controllable_component_id"),
                   "controllable_component_id")),
        core::CommandTargetId(
            String(Member(value, "command_target_id"), "command_target_id")),
        core::FrameRoleId(
            String(Member(value, "frame_role_id"), "frame_role_id")),
        DecodeStrongArray<core::CollisionBodyRoleId>(
            Member(value, "touch_body_roles"), "touch_body_roles"),
        DecodeStrongArray<core::ComponentAttachmentRevision>(
            Member(value, "expected_component_attachment_revisions"),
            "expected_component_attachment_revisions"),
        bound ? std::optional(DecodeGraspLostBound(*bound)) : std::nullopt,
        response ? std::optional(DecodeGraspLostResponse(*response))
                 : std::nullopt,
        carrier ? std::optional(core::ControllableComponentId(
                      String(*carrier, "carrier_component_id")))
                : std::nullopt,
    };
  }
  if (kind == "detach_carried_object") {
    ExactObject(value, 5U, "detach-carried-object request");
    return core::DetachCarriedObjectRequestDTO{
        core::CarriedObjectAttachmentId(
            String(Member(value, "carried_object_attachment_id"),
                   "carried_object_attachment_id")),
        core::CarriedObjectAttachmentRevision(
            String(Member(value, "expected_carried_object_attachment_revision"),
                   "expected_carried_object_attachment_revision")),
        DecodePose(Member(value, "pose")),
        DecodeRequestFrame(Member(value, "frame_ref")),
    };
  }
  if (kind == "detach_carried_object_at_current_pose") {
    ExactObject(value, 6U, "detach-carried-object-at-current-pose request");
    return core::DetachCarriedObjectAtCurrentPoseRequestDTO{
        core::CarriedObjectAttachmentId(
            String(Member(value, "carried_object_attachment_id"),
                   "carried_object_attachment_id")),
        core::CarriedObjectAttachmentRevision(
            String(Member(value, "expected_carried_object_attachment_revision"),
                   "expected_carried_object_attachment_revision")),
        core::SceneResourceId(
            String(Member(value, "expected_scene_resource_id"),
                   "expected_scene_resource_id")),
        core::ControllableComponentId(
            String(Member(value, "expected_controllable_component_id"),
                   "expected_controllable_component_id")),
        core::CommandTargetId(
            String(Member(value, "expected_command_target_id"),
                   "expected_command_target_id")),
    };
  }
  if (kind == "replace_observed_set") {
    ExactObject(value, 4U, "replace-observed-set request");
    const auto &rows = Array(Member(value, "objects"), "objects");
    if (rows.size() > core::kMaximumObservedSetObjects) {
      Fail("objects", core::ProblemKind::too_large);
    }
    core::ReplaceObservedSetRequestDTO request{
        core::ControllableComponentId(String(
            Member(value, "perception_component_id"),
            "perception_component_id")),
        DecodeUnsigned(Member(value, "observation"), "observation"),
        {},
    };
    request.objects.reserve(rows.size());
    for (const auto &row : rows) {
      const auto *mesh = row.find_object_member("mesh_index");
      ExactObject(row, mesh == nullptr ? 2U : 3U, "observed object");
      request.objects.push_back(core::ObservedObjectDTO{
          core::SceneResourceId(
              String(Member(row, "scene_resource_id"), "scene_resource_id")),
          DecodePose(Member(row, "pose_in_cell")),
          DecodeMeshIndex(mesh, "mesh_index"),
      });
    }
    return request;
  }
  if (kind == "set_collision_policy") {
    ExactObject(value, 3U, "set-collision-policy request");
    const auto &expected = Member(value, "expected_configured_policy_revision");
    ExactObject(expected, 2U, "expected collision-policy revision");
    return core::SetCollisionPolicyRequestDTO{
        DecodePolicy(Member(value, "configured_policy")),
        core::CollisionPolicyRevision{
            DecodeUnsigned(Member(expected, "revision_id"),
                           "expected policy revision_id"),
            String(Member(expected, "content_hash"),
                   "expected policy content_hash"),
        },
    };
  }
  Fail("scene_operation.kind", core::ProblemKind::unsupported);
}

CanonicalValue ResolvedOperation(const core::ResolvedSceneOperationDTO &value) {
  return std::visit(
      [](const auto &operation) -> CanonicalValue {
        using T = std::decay_t<decltype(operation)>;
        if constexpr (std::is_same_v<T, core::ResolvedUpsertSceneObjectDTO>) {
          CanonicalValue::Object result{
              {"kind", CanonicalValue("upsert_object")},
              {"object", Object(operation.object)}};
          if (operation.attachment)
            result.emplace_back("attachment",
                                Attachment(*operation.attachment));
          return CanonicalValue(std::move(result));
        } else if constexpr (std::is_same_v<
                                 T, core::ResolvedRemoveSceneObjectDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("remove_object")},
              {"scene_resource_id",
               CanonicalValue(operation.scene_resource_id.value())},
          });
        } else if constexpr (std::is_same_v<
                                 T, core::ResolvedAttachCarriedObjectDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"attachment", Attachment(operation.attachment)},
              {"kind", CanonicalValue("attach_carried_object")},
              {"object", Object(operation.object)},
          });
        } else if constexpr (std::is_same_v<
                                 T, core::ResolvedDetachCarriedObjectDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"kind", CanonicalValue("detach_carried_object")},
              {"object", Object(operation.object)},
              {"removed_attachment_id",
               CanonicalValue(operation.removed_attachment_id.value())},
              {"removed_attachment_revision",
               CanonicalValue(operation.removed_attachment_revision.value())},
          });
        } else if constexpr (std::is_same_v<
                                 T, core::ResolvedReplaceObservedSetDTO>) {
          CanonicalValue::Array added;
          added.reserve(operation.added.size());
          for (const auto &object : operation.added) {
            added.emplace_back(Object(object));
          }
          return CanonicalValue(CanonicalValue::Object{
              {"added", CanonicalValue(std::move(added))},
              {"kind", CanonicalValue("replace_observed_set")},
              {"perception_component_id",
               CanonicalValue(operation.perception_component_id.value())},
              {"removed", StrongArray(operation.removed)},
          });
        } else {
          static_assert(std::is_same_v<T, core::ResolvedCollisionPolicyDTO>);
          return CanonicalValue(CanonicalValue::Object{
              {"configured_policy", Policy(operation.configured_policy)},
              {"effective_policy", Policy(operation.effective_policy)},
              {"kind", CanonicalValue("set_collision_policy")},
          });
        }
      },
      value);
}

core::ResolvedSceneOperationDTO
DecodeResolvedOperation(const CanonicalValue &value) {
  const auto kind = String(Member(value, "kind"), "resolved operation kind");
  if (kind == "upsert_object") {
    const auto *attachment = value.find_object_member("attachment");
    ExactObject(value, attachment ? 3U : 2U,
                "resolved upsert-object operation");
    return core::ResolvedUpsertSceneObjectDTO{
        DecodeObject(Member(value, "object")),
        attachment ? std::optional(DecodeAttachment(*attachment))
                   : std::nullopt};
  }
  if (kind == "remove_object") {
    ExactObject(value, 2U, "resolved remove-object operation");
    return core::ResolvedRemoveSceneObjectDTO{core::SceneResourceId(
        String(Member(value, "scene_resource_id"), "scene_resource_id"))};
  }
  if (kind == "attach_carried_object") {
    ExactObject(value, 3U, "resolved attach-carried-object operation");
    return core::ResolvedAttachCarriedObjectDTO{
        DecodeObject(Member(value, "object")),
        DecodeAttachment(Member(value, "attachment"))};
  }
  if (kind == "detach_carried_object") {
    ExactObject(value, 4U, "resolved detach-carried-object operation");
    return core::ResolvedDetachCarriedObjectDTO{
        DecodeObject(Member(value, "object")),
        core::CarriedObjectAttachmentId(String(
            Member(value, "removed_attachment_id"),
            "removed_attachment_id")),
        core::CarriedObjectAttachmentRevision(String(
            Member(value, "removed_attachment_revision"),
            "removed_attachment_revision"))};
  }
  if (kind == "replace_observed_set") {
    ExactObject(value, 4U, "resolved replace-observed-set operation");
    const auto &added = Array(Member(value, "added"), "added");
    auto removed = DecodeStrongArray<core::SceneResourceId>(
        Member(value, "removed"), "removed");
    // A replacement removes at most the set's members and adds at most one
    // set's rows.
    if (added.size() > core::kMaximumObservedSetObjects ||
        removed.size() > core::kMaximumObservedSetObjects) {
      Fail(added.size() > core::kMaximumObservedSetObjects ? "added" : "removed",
           core::ProblemKind::too_large);
    }
    core::ResolvedReplaceObservedSetDTO result{
        core::ControllableComponentId(String(
            Member(value, "perception_component_id"),
            "perception_component_id")),
        std::move(removed),
        {},
    };
    result.added.reserve(added.size());
    for (const auto &object : added) {
      result.added.push_back(DecodeObject(object));
    }
    return result;
  }
  if (kind == "set_collision_policy") {
    ExactObject(value, 3U, "resolved collision-policy operation");
    return core::ResolvedCollisionPolicyDTO{
        DecodePolicy(Member(value, "configured_policy")),
        DecodePolicy(Member(value, "effective_policy"))};
  }
  Fail("resolved_operation.kind", core::ProblemKind::unsupported);
}

CanonicalValue ResolvedFrame(const core::ResolvedFrameDTO &value) {
  return std::visit(
      [](const auto &frame) -> CanonicalValue {
        using T = std::decay_t<decltype(frame)>;
        if constexpr (std::is_same_v<T, core::ResolvedCellFrameDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"cell_id", CanonicalValue(frame.cell_id.value())},
              {"compiled_frame_name",
               CanonicalValue(frame.compiled_frame_name)},
              {"kind", CanonicalValue("cell")},
          });
        } else if constexpr (std::is_same_v<
                                 T, core::ResolvedComponentModelFrameDTO>) {
          return CanonicalValue(CanonicalValue::Object{
              {"compiled_frame_name",
               CanonicalValue(frame.compiled_frame_name)},
              {"controllable_component_id",
               CanonicalValue(frame.controllable_component_id.value())},
              {"frame_role_id", CanonicalValue(frame.frame_role_id.value())},
              {"kind", CanonicalValue("component")},
              {"model_instance_id",
               CanonicalValue(frame.model_instance_id.value())},
              {"model_revision",
               CanonicalValue(frame.model_revision.value())},
          });
        } else {
          return CanonicalValue(CanonicalValue::Object{
              {"compiled_frame_name",
               CanonicalValue(frame.compiled_frame_name)},
              {"frame_role_id", CanonicalValue(frame.frame_role_id.value())},
              {"kind", CanonicalValue("passive")},
              {"model_instance_id",
               CanonicalValue(frame.model_instance_id.value())},
              {"model_revision",
               CanonicalValue(frame.model_revision.value())},
          });
        }
      },
      value);
}

core::ResolvedFrameDTO DecodeResolvedFrame(const CanonicalValue &value) {
  const auto kind = String(Member(value, "kind"), "resolved frame kind");
  if (kind == "cell") {
    ExactObject(value, 3U, "resolved cell frame");
    return core::ResolvedCellFrameDTO{
        core::CellId(String(Member(value, "cell_id"), "cell_id")),
        String(Member(value, "compiled_frame_name"),
               "compiled_frame_name")};
  }
  if (kind == "component") {
    ExactObject(value, 6U, "resolved component frame");
    return core::ResolvedComponentModelFrameDTO{
        core::ControllableComponentId(String(
            Member(value, "controllable_component_id"),
            "controllable_component_id")),
        core::ModelInstanceId(String(Member(value, "model_instance_id"),
                                     "model_instance_id")),
        core::FrameRoleId(
            String(Member(value, "frame_role_id"), "frame_role_id")),
        String(Member(value, "compiled_frame_name"),
               "compiled_frame_name"),
        core::ModelRevision(
            String(Member(value, "model_revision"), "model_revision"))};
  }
  if (kind == "passive") {
    ExactObject(value, 5U, "resolved passive frame");
    return core::ResolvedPassiveModelFrameDTO{
        core::ModelInstanceId(String(Member(value, "model_instance_id"),
                                     "model_instance_id")),
        core::FrameRoleId(
            String(Member(value, "frame_role_id"), "frame_role_id")),
        String(Member(value, "compiled_frame_name"),
               "compiled_frame_name"),
        core::ModelRevision(
            String(Member(value, "model_revision"), "model_revision"))};
  }
  Fail("resolved_frame.kind", core::ProblemKind::unsupported);
}

CanonicalValue
ProjectionLeaseBinding(const core::ProjectionLeaseBindingDTO &value) {
  if (!value.valid()) {
    Fail("projection_lease_binding", core::ProblemKind::invalid_value);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"projection_lease_id",
       CanonicalValue(value.projection_lease_id.value())},
      {"projection_revision", Projection(value.projection_revision)},
  });
}

core::ProjectionLeaseBindingDTO
DecodeProjectionLeaseBinding(const CanonicalValue &value) {
  ExactObject(value, 2U, "projection lease binding");
  core::ProjectionLeaseBindingDTO result{
      DecodeProjection(Member(value, "projection_revision")),
      core::ProjectionLeaseId(String(Member(value, "projection_lease_id"),
                                     "projection_lease_id"))};
  if (!result.valid()) {
    Fail("projection_lease_binding", core::ProblemKind::integrity_failed);
  }
  return result;
}

CanonicalValue SceneFrameResolutionReceipt(
    const core::SceneFrameResolutionReceiptDTO &value) {
  if (!value.valid()) {
    Fail("scene_frame_resolution_receipt", core::ProblemKind::invalid_value);
  }
  return CanonicalValue(CanonicalValue::Object{
      {"component_attachment_revisions",
       StrongArray(value.component_attachment_revisions)},
      {"frame_pose_in_cell", Pose(value.frame_pose_in_cell)},
      {"predicted_state_digest",
       value.predicted_state_digest.has_value()
           ? CanonicalValue(value.predicted_state_digest->value())
           : CanonicalValue(nullptr)},
      {"projection_binding", ProjectionLeaseBinding(value.projection_binding)},
      {"resolution_evidence_digest",
       CanonicalValue(value.resolution_evidence_digest.value())},
      {"resolved_frame", ResolvedFrame(value.resolved_frame)},
  });
}

core::SceneFrameResolutionReceiptDTO
DecodeSceneFrameResolutionReceipt(const CanonicalValue &value) {
  ExactObject(value, 6U, "scene-frame resolution receipt");
  std::optional<core::ContentDigest> predicted_state_digest;
  const auto &predicted = Member(value, "predicted_state_digest");
  if (!std::holds_alternative<std::nullptr_t>(predicted.storage())) {
    predicted_state_digest = core::ContentDigest(
        String(predicted, "predicted_state_digest"));
  }
  core::SceneFrameResolutionReceiptDTO result{
      DecodeResolvedFrame(Member(value, "resolved_frame")),
      DecodePose(Member(value, "frame_pose_in_cell")),
      DecodeStrongArray<core::ComponentAttachmentRevision>(
          Member(value, "component_attachment_revisions"),
          "component_attachment_revisions"),
      DecodeProjectionLeaseBinding(Member(value, "projection_binding")),
      std::move(predicted_state_digest),
      core::ContentDigest(String(Member(value, "resolution_evidence_digest"),
                                 "resolution_evidence_digest"))};
  if (!result.valid()) {
    Fail("scene_frame_resolution_receipt", core::ProblemKind::integrity_failed);
  }
  return result;
}

core::SceneUpdateStatusDTO DecodeSceneUpdateStatus(
    const CanonicalValue &value) {
  const auto status = String(value, "scene update status");
  if (status == "geometry_changed") {
    return core::SceneUpdateStatusDTO::kGeometryChanged;
  }
  if (status == "freshness_only") {
    return core::SceneUpdateStatusDTO::kFreshnessOnly;
  }
  if (status == "no_op") {
    return core::SceneUpdateStatusDTO::kNoOp;
  }
  Fail("update_status", core::ProblemKind::unsupported);
}

CanonicalValue Snapshot(const core::LogicalSceneSnapshotDTO &snapshot) {
  if (!snapshot.locally_valid()) {
    Fail("logical_scene", core::ProblemKind::invalid_value);
  }
  CanonicalValue::Array objects;
  objects.reserve(snapshot.objects.size());
  for (const auto &object : snapshot.objects) {
    objects.emplace_back(Object(object));
  }
  CanonicalValue::Array attachments;
  attachments.reserve(snapshot.carried_object_attachments.size());
  for (const auto &attachment : snapshot.carried_object_attachments) {
    attachments.emplace_back(Attachment(attachment));
  }
  return CanonicalValue(CanonicalValue::Object{
      {"carried_object_attachments", CanonicalValue(std::move(attachments))},
      {"cell_id", CanonicalValue(snapshot.cell_id.value())},
      {"configured_collision_policy",
       Policy(snapshot.configured_collision_policy)},
      {"objects", CanonicalValue(std::move(objects))},
      {"policy_epoch", Unsigned(snapshot.policy_epoch, "policy_epoch")},
      {"revision",
       CanonicalValue(CanonicalValue::Object{
           {"content_hash",
            CanonicalValue(snapshot.revision.content_hash.value())},
           {"revision_id",
            Unsigned(snapshot.revision.revision_id, "scene revision")},
           {"scene_id", CanonicalValue(snapshot.revision.scene_id.value())},
       })},
      {"topology_epoch", Unsigned(snapshot.topology_epoch, "topology_epoch")},
      {"transaction_sequence",
       Unsigned(snapshot.transaction_sequence, "transaction_sequence")},
  });
}

// The Program runner's current cycle status carried by a Reset scene
// authorization (OD-139); the Kernel validates it in memory.
CanonicalValue ProgramCycleStatus(const core::ProgramCycleStatusDTO &status) {
  const auto optional_unsigned = [](const auto &value, const std::string_view label) {
    return value ? Unsigned(value->value(), label) : CanonicalValue(nullptr);
  };
  CanonicalValue accepted(nullptr);
  if (status.accepted_reset) {
    const auto &reset = *status.accepted_reset;
    accepted = CanonicalValue(CanonicalValue::Object{
        {"reload_initial_scene", CanonicalValue(reset.reload_initial_scene)},
        {"request_key", RequestKeyValue(reset.request_key)},
        {"request_payload_digest", CanonicalValue(reset.request_payload_digest.value())},
        {"reset_claim_generation",
         optional_unsigned(reset.reset_claim_generation, "reset_claim_generation")},
        {"reset_robot_position", CanonicalValue(reset.reset_robot_position)}});
  }
  return CanonicalValue(CanonicalValue::Object{
      {"accepted_reset", std::move(accepted)},
      {"cycle_claim_generation",
       optional_unsigned(status.cycle_claim_generation, "cycle_claim_generation")},
      {"cycle_generation", Unsigned(status.cycle_generation, "cycle_generation")},
      {"program_run_id", optional_unsigned(status.program_run_id, "program_run_id")},
      {"state", CanonicalValue(std::string(core::to_string(status.state)))},
      {"terminal_or_settlement_reference",
       status.terminal_or_settlement_reference
           ? CanonicalValue(status.terminal_or_settlement_reference->value())
           : CanonicalValue(nullptr)}});
}

core::ProgramCycleStatusDTO DecodeProgramCycleStatus(const CanonicalValue &value) {
  ExactObject(value, 6U, "Program cycle status");
  const auto optional_unsigned = [](const CanonicalValue &member, const std::string_view label) {
    return member.is_null() ? std::optional<std::uint64_t>{}
                            : std::optional{DecodeUnsigned(member, label)};
  };
  const auto state = CheckedProgramCycleState(String(Member(value, "state"), "state"));
  core::ProgramCycleStatusDTO result;
  result.cycle_generation = DecodeUnsigned(Member(value, "cycle_generation"), "cycle_generation");
  result.state = state;
  if (const auto run = optional_unsigned(Member(value, "program_run_id"), "program_run_id"))
    result.program_run_id = core::ProgramRunNumber(*run);
  if (const auto claim = optional_unsigned(Member(value, "cycle_claim_generation"),
                                           "cycle_claim_generation"))
    result.cycle_claim_generation = core::CellAdmissionClaimGeneration(*claim);
  if (const auto &reference = Member(value, "terminal_or_settlement_reference");
      !reference.is_null())
    result.terminal_or_settlement_reference =
        core::ContentDigest(String(reference, "terminal_or_settlement_reference"));
  if (const auto &reset = Member(value, "accepted_reset"); !reset.is_null()) {
    ExactObject(reset, 5U, "accepted Program Reset");
    core::AcceptedProgramResetDTO accepted{
        DecodeRequestKey(Member(reset, "request_key"), "request_key"),
        core::ContentDigest(String(Member(reset, "request_payload_digest"), "request_payload_digest")),
        Boolean(Member(reset, "reload_initial_scene"), "reload_initial_scene"),
        Boolean(Member(reset, "reset_robot_position"), "reset_robot_position"),
        std::nullopt};
    if (const auto claim = optional_unsigned(Member(reset, "reset_claim_generation"),
                                             "reset_claim_generation"))
      accepted.reset_claim_generation = core::CellAdmissionClaimGeneration(*claim);
    result.accepted_reset = std::move(accepted);
  }
  return result;
}

CanonicalValue ProgramResetSceneAuthorization(
    const core::ProgramResetSceneAuthorizationDTO &authorization) {
  if (!core::ValidateProgramResetSceneAuthorization(authorization).ok()) {
    Fail("program_reset_scene_authorization", core::ProblemKind::invalid_value);
  }
  if (authorization.reset_claim) {
    const auto& reset = *authorization.reset_claim;
    return CanonicalValue(CanonicalValue::Object{
        {"cycle_generation", Unsigned(reset.cycle_generation, "cycle_generation")},
        {"program_cycle_status", ProgramCycleStatus(authorization.program_cycle_status)},
        {"reset_claim", CanonicalValue(CanonicalValue::Object{
            {"request_key", RequestKeyValue(reset.request_key)},
            {"request_payload_digest", CanonicalValue(reset.request_payload_digest.value())},
            {"reset_claim_generation", Unsigned(reset.reset_claim_generation.value(), "reset_claim_generation")}})},
    });
  }
  return CanonicalValue(CanonicalValue::Object{
      {"cycle_claim_generation",
       Unsigned(authorization.cycle_claim_generation.value(),
                "cycle_claim_generation")},
      {"program_cycle_status", ProgramCycleStatus(authorization.program_cycle_status)},
      {"program_run_id", Unsigned(authorization.program_run_id.value(), "program_run_id")},
      {"terminal_or_settlement_reference",
       CanonicalValue(
           authorization.terminal_or_settlement_reference.value())},
  });
}

core::ProgramResetSceneAuthorizationDTO DecodeProgramResetSceneAuthorization(
    const CanonicalValue &value) {
  if (value.is_object() && value.find_object_member("reset_claim") != nullptr) {
    ExactObject(value, 3U, "idle Program Reset scene authorization");
    const auto& reset = Member(value, "reset_claim");
    ExactObject(reset, 3U, "idle Program Reset identity");
    core::ProgramResetSceneAuthorizationDTO result{
        core::ProgramRunNumber(0U), core::CellAdmissionClaimGeneration(0U), core::ContentDigest(""),
        core::ProgramResetClaimSceneAuthorizationDTO{
            DecodeUnsigned(Member(value, "cycle_generation"), "cycle_generation"),
            DecodeRequestKey(Member(reset, "request_key"), "request_key"),
            core::ContentDigest(String(Member(reset, "request_payload_digest"), "request_payload_digest")),
            core::CellAdmissionClaimGeneration(DecodeUnsigned(Member(reset, "reset_claim_generation"), "reset_claim_generation"))},
        DecodeProgramCycleStatus(Member(value, "program_cycle_status"))};
    CheckProgramResetSceneAuthorization(result);
    return result;
  }
  ExactObject(value, 4U, "Program Reset scene authorization");
  core::ProgramResetSceneAuthorizationDTO result{
      core::ProgramRunNumber(DecodeUnsigned(Member(value, "program_run_id"), "program_run_id")),
      core::CellAdmissionClaimGeneration(DecodeUnsigned(
          Member(value, "cycle_claim_generation"),
          "cycle_claim_generation")),
      core::ContentDigest(String(
          Member(value, "terminal_or_settlement_reference"),
          "terminal_or_settlement_reference")),
      std::nullopt,
      DecodeProgramCycleStatus(Member(value, "program_cycle_status")),
  };
  CheckProgramResetSceneAuthorization(result);
  return result;
}

CanonicalValue
ProgramNodeEvidence(const core::ProgramNodeAdmissionEvidenceDTO &evidence) {
  return CanonicalValue(CanonicalValue::Object{
      {"program_run_id", Unsigned(evidence.program_run_id.value(), "program_run_id")},
      {"parent_program_cycle_claim_generation",
       CanonicalValue(static_cast<double>(
           evidence.parent_program_cycle_claim_generation.value()))},
      {"node_instance_id", CanonicalValue(evidence.node_instance_id)},
      {"node_attempt_id",
       Unsigned(evidence.node_attempt_id.value(), "node_attempt_id")},
      {"owner_api", CanonicalValue(evidence.owner_api)}});
}

core::ProgramNodeAdmissionEvidenceDTO
DecodeProgramNodeEvidence(const CanonicalValue &value) {
  ExactObject(value, 5U, "Program node evidence");
  return {core::ProgramRunNumber(DecodeUnsigned(Member(value, "program_run_id"), "Program run")),
          core::CellAdmissionClaimGeneration(DecodeUnsigned(
              Member(value, "parent_program_cycle_claim_generation"),
              "parent claim")),
          String(Member(value, "node_instance_id"), "node instance"),
          core::NodeAttemptNumber(
              DecodeUnsigned(Member(value, "node_attempt_id"), "node attempt")),
          String(Member(value, "owner_api"), "owner API")};
}

} // namespace

std::string EncodeRequest(const core::SceneTransactionRequestDTO &request,
                          const bool with_caller) {
  auto context = RequestContext(request.request_context);
  if (with_caller &&
      (request.request_id.has_value() || request.request_transport.has_value())) {
    auto members = context.as_object();
    if (request.request_id.has_value())
      members.emplace_back("request_id", CanonicalValue(*request.request_id));
    if (request.request_transport.has_value())
      members.emplace_back("transport", CanonicalValue(*request.request_transport));
    context = CanonicalValue(std::move(members));
  }
  CanonicalValue::Object fields{
      {"attribution", Attribution(request.attribution)},
      {"expected_admission_generation",
       request.expected_admission_generation.has_value()
           ? CanonicalValue(static_cast<double>(
                 request.expected_admission_generation->value()))
           : CanonicalValue(nullptr)},
      {"expected_projection_revision",
       Projection(request.expected_projection_revision)},
      {"operation",
       RequestOperation(request.operation, MeshDigestField::kOptional)},
      {"program_reset_scene_authorization",
       request.program_reset_scene_authorization.has_value()
           ? ProgramResetSceneAuthorization(
                 *request.program_reset_scene_authorization)
           : CanonicalValue(nullptr)},
      {"request_context", std::move(context)},
  };
  if (request.program_node_evidence.has_value())
    fields.emplace_back("program_node_evidence",
                        ProgramNodeEvidence(*request.program_node_evidence));
  return ci::canonical_json(CanonicalValue(std::move(fields)));
}

std::string
EncodeRequestDigestInput(const core::SceneTransactionRequestDTO &request) {
  CanonicalValue::Object fields{
      {"expected_projection_revision",
       Projection(request.expected_projection_revision)},
      {"operation",
       RequestOperation(request.operation, MeshDigestField::kOmitted)},
      {"program_reset_scene_authorization",
       request.program_reset_scene_authorization.has_value()
           ? ProgramResetSceneAuthorization(
                 *request.program_reset_scene_authorization)
           : CanonicalValue(nullptr)},
      {"request_context", RequestContext(request.request_context)},
  };
  if (request.program_node_evidence.has_value())
    fields.emplace_back("program_node_evidence",
                        ProgramNodeEvidence(*request.program_node_evidence));
  return ci::canonical_json(CanonicalValue(std::move(fields)));
}

core::SceneTransactionRequestDTO DecodeRequest(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    Fail("scene_transaction_request", core::ProblemKind::not_canonical);
  }
  return DecodeRequest(root);
}

core::SceneTransactionRequestDTO DecodeRequest(const CanonicalValue &root) {
  const auto *node_evidence = root.find_object_member("program_node_evidence");
  ExactObject(root, node_evidence == nullptr ? 6U : 7U,
              "scene transaction request");
  std::optional<core::AdmissionGeneration> expected_admission_generation;
  const auto &encoded_admission =
      Member(root, "expected_admission_generation");
  if (!encoded_admission.is_null()) {
    expected_admission_generation = core::AdmissionGeneration(
        DecodeUnsigned(encoded_admission, "expected_admission_generation"));
  }
  std::optional<core::ProgramResetSceneAuthorizationDTO>
      program_reset_scene_authorization;
  const auto &encoded_reset_authorization =
      Member(root, "program_reset_scene_authorization");
  if (!encoded_reset_authorization.is_null()) {
    program_reset_scene_authorization =
        DecodeProgramResetSceneAuthorization(encoded_reset_authorization);
  }
  core::SceneTransactionRequestDTO request{
      {},
      DecodeAttribution(Member(root, "attribution")),
      DecodeProjection(Member(root, "expected_projection_revision")),
      DecodeRequestOperation(Member(root, "operation")),
      expected_admission_generation,
      program_reset_scene_authorization,
      node_evidence == nullptr
          ? std::nullopt
          : std::optional{DecodeProgramNodeEvidence(*node_evidence)},
  };
  request.request_context =
      DecodeSceneRequestContext(Member(root, "request_context"), request);
  CheckRequest(request);
  return request;
}


std::string
EncodeResolvedOperation(const core::ResolvedSceneOperationDTO &operation) {
  return ci::canonical_json(ResolvedOperation(operation));
}

std::string EncodeSnapshot(const core::LogicalSceneSnapshotDTO &snapshot) {
  return ci::canonical_json(Snapshot(snapshot));
}

core::LogicalSceneSnapshotDTO DecodeSnapshot(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    Fail("logical_scene", core::ProblemKind::not_canonical);
  }
  ExactObject(root, 8U, "logical scene snapshot");
  const auto &revision = Member(root, "revision");
  ExactObject(revision, 3U, "scene revision");
  core::LogicalSceneSnapshotDTO snapshot{
      core::SceneRevision{
          core::SceneId(String(Member(revision, "scene_id"), "scene_id")),
          DecodeUnsigned(Member(revision, "revision_id"), "revision_id"),
          core::ContentDigest(
              String(Member(revision, "content_hash"), "content_hash")),
      },
      core::CellId(String(Member(root, "cell_id"), "cell_id")),
      DecodeUnsigned(Member(root, "transaction_sequence"),
                     "transaction_sequence"),
      DecodeUnsigned(Member(root, "topology_epoch"), "topology_epoch"),
      DecodeUnsigned(Member(root, "policy_epoch"), "policy_epoch"),
      DecodePolicy(Member(root, "configured_collision_policy")),
      {},
      {},
  };
  for (const auto &object : Array(Member(root, "objects"), "objects")) {
    snapshot.objects.emplace_back(DecodeObject(object));
  }
  for (const auto &attachment :
       Array(Member(root, "carried_object_attachments"),
             "carried_object_attachments")) {
    snapshot.carried_object_attachments.emplace_back(
        DecodeAttachment(attachment));
  }
  if (!snapshot.locally_valid() ||
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          snapshot) != snapshot.revision.content_hash ||
      core::logical_scene_identity::ComputeCollisionPolicyContentDigest(
          snapshot.configured_collision_policy)
              .value() !=
          snapshot.configured_collision_policy.revision.content_hash) {
    Fail("logical_scene", core::ProblemKind::integrity_failed);
  }
  for (const auto &attachment : snapshot.carried_object_attachments) {
    if (core::logical_scene_identity::ComputeCarriedObjectAttachmentRevision(
            attachment) != attachment.carried_object_attachment_revision) {
      Fail("logical_scene.carried_object_attachments", core::ProblemKind::stale);
    }
  }
  return snapshot;
}

} // namespace manyforge::scene::logical_scene_codec_internal

namespace manyforge::scene::transaction_rules {
namespace {

namespace core = manyforge::core;

[[noreturn]] void Fail(const std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

} // namespace

core::RequestAttributionDTO
CheckedAttribution(const std::string_view transport_text,
                   const std::string_view assurance_text,
                   std::optional<std::string> principal_id,
                   std::optional<std::string> client_address) {
  core::RequestTransportDTO transport;
  if (transport_text == "ros") {
    transport = core::RequestTransportDTO::kRos;
  } else if (transport_text == "http") {
    transport = core::RequestTransportDTO::kHttp;
  } else if (transport_text == "internal") {
    transport = core::RequestTransportDTO::kInternal;
  } else if (transport_text == "ws") {
    transport = core::RequestTransportDTO::kWs;
  } else if (transport_text == "mcp") {
    transport = core::RequestTransportDTO::kMcp;
  } else {
    Fail("attribution.transport", core::ProblemKind::unsupported);
  }
  core::RequestAssuranceDTO assurance;
  if (assurance_text == "unverified") {
    assurance = core::RequestAssuranceDTO::kUnverified;
  } else if (assurance_text == "externally_authenticated") {
    assurance = core::RequestAssuranceDTO::kExternallyAuthenticated;
  } else {
    Fail("attribution.assurance", core::ProblemKind::unsupported);
  }
  core::RequestAttributionDTO result{
      transport,
      assurance,
      std::move(principal_id),
  };
  if (client_address.has_value()) {
    const auto parsed = core::ParseClientAddress(*client_address);
    if (!parsed.has_value()) {
      Fail("attribution.client_address", core::ProblemKind::invalid_value);
    }
    result.client_address = *parsed;
  }
  if (!result.locally_valid()) {
    Fail("attribution", core::ProblemKind::invalid_value);
  }
  return result;
}

void CheckRequestTransport(const std::string_view transport) {
  if (transport != "http" && transport != "ws" && transport != "mcp") {
    Fail("request_context.transport", core::ProblemKind::unsupported);
  }
}

core::ProgramCycleStateDTO CheckedProgramCycleState(const std::string_view text) {
  for (const auto candidate : {core::ProgramCycleStateDTO::kIdleAfterReset,
                               core::ProgramCycleStateDTO::kStarting,
                               core::ProgramCycleStateDTO::kRunning,
                               core::ProgramCycleStateDTO::kStopping,
                               core::ProgramCycleStateDTO::kTerminalAwaitingReset,
                               core::ProgramCycleStateDTO::kInterventionOrRecovery,
                               core::ProgramCycleStateDTO::kResetting,
                               core::ProgramCycleStateDTO::kRecoveryRequired}) {
    if (core::to_string(candidate) == text) return candidate;
  }
  Fail("program_cycle_status", core::ProblemKind::unsupported);
}

void CheckProgramResetSceneAuthorization(
    const core::ProgramResetSceneAuthorizationDTO &authorization) {
  if (!core::ValidateProgramResetSceneAuthorization(authorization).ok()) {
    Fail("program_reset_scene_authorization", core::ProblemKind::invalid_value);
  }
}

void CheckRequestId(const std::string_view text) {
  if (text.empty() || text.size() > 64U ||
      !std::all_of(text.begin(), text.end(), [](const char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
      })) {
    Fail("request_context.request_id", core::ProblemKind::invalid_identifier);
  }
}

double CheckedMass(const double mass_kg) {
  if (mass_kg <= 0.0) {
    Fail("payload.mass_kg", core::ProblemKind::out_of_range);
  }
  return mass_kg;
}

void CheckGraspLostResponse(const core::GraspLostResponseDTO &response) {
  if (response.is_default()) {
    Fail("on_grasp_lost", core::ProblemKind::not_canonical);
  }
  if (!response.valid()) {
    Fail("on_grasp_lost", core::ProblemKind::missing);
  }
}

void CheckMeshContentDigest(const std::string_view digest) {
  if (!core::IsExactLowercaseSha256Digest(std::string(digest))) {
    Fail("mesh_content_digest", core::ProblemKind::invalid_identifier);
  }
}

core::RequestKey CheckedRequestKey(const std::string_view text,
                                   const std::string_view label) {
  const auto key = core::ParseRequestKey(std::string(text));
  if (!key.has_value()) {
    Fail(label, core::ProblemKind::invalid_identifier);
  }
  return *key;
}

void CheckRequest(const core::SceneTransactionRequestDTO &request) {
  if (!request.attribution.locally_valid() ||
      !request.expected_projection_revision.valid()) {
    Fail("scene_transaction_request", core::ProblemKind::invalid_value);
  }
}

} // namespace manyforge::scene::transaction_rules

namespace manyforge::scene {

namespace ci = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

using ci::CanonicalValue;

std::string
EncodeLogicalSceneSnapshot(const core::LogicalSceneSnapshotDTO &snapshot) {
  return logical_scene_codec_internal::EncodeSnapshot(snapshot);
}

core::LogicalSceneSnapshotDTO
DecodeLogicalSceneSnapshot(const std::string_view bytes) {
  return logical_scene_codec_internal::DecodeSnapshot(bytes);
}

std::string EncodeResolvedSceneOperation(
    const core::ResolvedSceneOperationDTO &operation) {
  return logical_scene_codec_internal::EncodeResolvedOperation(operation);
}

core::ResolvedSceneOperationDTO
DecodeResolvedSceneOperation(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    throw core::ProblemError("resolved_operation", core::ProblemKind::not_canonical);
  }
  return logical_scene_codec_internal::DecodeResolvedOperation(root);
}

std::string EncodeSceneTransaction(
    const core::SceneTransactionDTO &transaction) {
  CanonicalValue resolution = nullptr;
  if (transaction.resolution_evidence_digest.has_value()) {
    resolution = CanonicalValue(
        transaction.resolution_evidence_digest->value());
  }
  return ci::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"attribution",
       logical_scene_codec_internal::Attribution(transaction.attribution)},
      {"original_request_digest",
       CanonicalValue(transaction.original_request_digest.value())},
      {"prior_projection_revision",
       logical_scene_codec_internal::Projection(
           transaction.prior_projection_revision)},
      {"proposed_projection_revision",
       logical_scene_codec_internal::Projection(
           transaction.proposed_projection_revision)},
      {"request_key",
       logical_scene_codec_internal::RequestKeyValue(transaction.request_key)},
      {"resolution_evidence_digest", std::move(resolution)},
      {"resolved_operation",
       logical_scene_codec_internal::ResolvedOperation(
           transaction.resolved_operation)},
      {"transaction_sequence",
       logical_scene_codec_internal::Unsigned(
           transaction.transaction_sequence, "transaction_sequence")},
  }));
}

core::SceneTransactionDTO
DecodeSceneTransaction(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    throw core::ProblemError("scene_transaction", core::ProblemKind::not_canonical);
  }
  logical_scene_codec_internal::ExactObject(root, 8U, "scene transaction");
  std::optional<core::ContentDigest> resolution;
  const auto &encoded_resolution =
      logical_scene_codec_internal::Member(root,
                                           "resolution_evidence_digest");
  if (!std::holds_alternative<std::nullptr_t>(
          encoded_resolution.storage())) {
    resolution = core::ContentDigest(logical_scene_codec_internal::String(
        encoded_resolution, "resolution_evidence_digest"));
  }
  core::SceneTransactionDTO transaction{
      logical_scene_codec_internal::DecodeRequestKey(
          logical_scene_codec_internal::Member(root, "request_key"),
          "request_key"),
      logical_scene_codec_internal::DecodeAttribution(
          logical_scene_codec_internal::Member(root, "attribution")),
      logical_scene_codec_internal::DecodeUnsigned(
          logical_scene_codec_internal::Member(root, "transaction_sequence"),
          "transaction_sequence"),
      logical_scene_codec_internal::DecodeProjection(
          logical_scene_codec_internal::Member(
              root, "prior_projection_revision")),
      logical_scene_codec_internal::DecodeProjection(
          logical_scene_codec_internal::Member(
              root, "proposed_projection_revision")),
      core::ContentDigest(logical_scene_codec_internal::String(
          logical_scene_codec_internal::Member(root,
                                               "original_request_digest"),
          "original_request_digest")),
      logical_scene_codec_internal::DecodeResolvedOperation(
          logical_scene_codec_internal::Member(root, "resolved_operation")),
      std::move(resolution)};
  if (transaction.transaction_sequence == 0U ||
      !transaction.attribution.locally_valid() ||
      !transaction.prior_projection_revision.valid() ||
      !transaction.proposed_projection_revision.valid() ||
      transaction.original_request_digest.empty()) {
    throw core::ProblemError("scene_transaction", core::ProblemKind::invalid_value);
  }
  return transaction;
}

std::string EncodeResolvedSceneCandidatePreviewRequest(
    const core::ResolvedSceneCandidatePreviewRequestDTO &request) {
  const auto encoded_request =
      logical_scene_codec_internal::EncodeRequest(request.request);
  const auto parsed_request =
      deployment::parse_strict_json_model_yaml(encoded_request);
  return ci::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"frame_resolution",
       request.frame_resolution.has_value()
           ? logical_scene_codec_internal::SceneFrameResolutionReceipt(
                 *request.frame_resolution)
           : CanonicalValue(nullptr)},
      {"request", parsed_request.root()},
  }));
}

core::ResolvedSceneCandidatePreviewRequestDTO
DecodeResolvedSceneCandidatePreviewRequest(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    throw core::ProblemError("scene_candidate_request", core::ProblemKind::not_canonical);
  }
  return DecodeResolvedSceneCandidatePreviewRequest(root);
}

core::ResolvedSceneCandidatePreviewRequestDTO
DecodeResolvedSceneCandidatePreviewRequest(const CanonicalValue &root) {
  logical_scene_codec_internal::ExactObject(root, 2U,
                                             "scene candidate request");
  std::optional<core::SceneFrameResolutionReceiptDTO> frame_resolution;
  const auto &encoded_frame =
      logical_scene_codec_internal::Member(root, "frame_resolution");
  if (!std::holds_alternative<std::nullptr_t>(encoded_frame.storage())) {
    frame_resolution =
        logical_scene_codec_internal::DecodeSceneFrameResolutionReceipt(
            encoded_frame);
  }
  return core::ResolvedSceneCandidatePreviewRequestDTO{
      logical_scene_codec_internal::DecodeRequest(
          logical_scene_codec_internal::Member(root, "request")),
      std::move(frame_resolution)};
}

std::string EncodeSceneCandidatePreview(
    const core::SceneCandidatePreviewDTO &preview) {
  if (!preview.valid()) {
    throw core::ProblemError("scene_candidate", core::ProblemKind::invalid_value);
  }
  return ci::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"effective_collision_policy",
       logical_scene_codec_internal::Policy(
           preview.effective_collision_policy)},
      {"logical_scene",
       logical_scene_codec_internal::Snapshot(*preview.logical_scene)},
      {"prior_projection_revision",
       logical_scene_codec_internal::Projection(
           preview.prior_projection_revision)},
      {"proposed_projection_revision",
       logical_scene_codec_internal::Projection(
           preview.proposed_projection_revision)},
      {"request_digest", CanonicalValue(preview.request_digest.value())},
      {"resolution_evidence_digest",
       preview.resolution_evidence_digest.has_value()
           ? CanonicalValue(preview.resolution_evidence_digest->value())
           : CanonicalValue(nullptr)},
      {"resolved_operation",
       logical_scene_codec_internal::ResolvedOperation(
           preview.resolved_operation)},
      {"update_status",
       CanonicalValue(std::string(core::to_string(preview.update_status)))},
  }));
}

core::SceneCandidatePreviewDTO
DecodeSceneCandidatePreview(const std::string_view bytes) {
  const auto parsed = deployment::parse_strict_json_model_yaml(bytes);
  const auto &root = parsed.root();
  if (ci::canonical_json(root) != bytes) {
    throw core::ProblemError("scene_candidate", core::ProblemKind::not_canonical);
  }
  logical_scene_codec_internal::ExactObject(root, 8U, "scene candidate");
  std::optional<core::ContentDigest> resolution_evidence_digest;
  const auto &encoded_resolution = logical_scene_codec_internal::Member(
      root, "resolution_evidence_digest");
  if (!std::holds_alternative<std::nullptr_t>(
          encoded_resolution.storage())) {
    resolution_evidence_digest = core::ContentDigest(
        logical_scene_codec_internal::String(
            encoded_resolution, "resolution_evidence_digest"));
  }
  auto snapshot = std::make_shared<const core::LogicalSceneSnapshotDTO>(
      logical_scene_codec_internal::DecodeSnapshot(ci::canonical_json(
          logical_scene_codec_internal::Member(root, "logical_scene"))));
  core::SceneCandidatePreviewDTO result{
      core::ContentDigest(logical_scene_codec_internal::String(
          logical_scene_codec_internal::Member(root, "request_digest"),
          "request_digest")),
      logical_scene_codec_internal::DecodeProjection(
          logical_scene_codec_internal::Member(
              root, "prior_projection_revision")),
      logical_scene_codec_internal::DecodeProjection(
          logical_scene_codec_internal::Member(
              root, "proposed_projection_revision")),
      std::move(snapshot),
      logical_scene_codec_internal::DecodeResolvedOperation(
          logical_scene_codec_internal::Member(root, "resolved_operation")),
      logical_scene_codec_internal::DecodePolicy(
          logical_scene_codec_internal::Member(
              root, "effective_collision_policy")),
      logical_scene_codec_internal::DecodeSceneUpdateStatus(
          logical_scene_codec_internal::Member(root, "update_status")),
      std::move(resolution_evidence_digest)};
  if (!result.valid()) {
    throw core::ProblemError("scene_candidate", core::ProblemKind::invalid_value);
  }
  return result;
}

} // namespace manyforge::scene

namespace manyforge::scene {

std::string EncodeCanonicalSceneTransactionRequest(
    const core::SceneTransactionRequestDTO &request) {
  return logical_scene_codec_internal::EncodeRequest(request, true);
}

core::SceneTransactionRequestDTO
DecodeCanonicalSceneTransactionRequest(const std::string_view bytes) {
  return logical_scene_codec_internal::DecodeRequest(bytes);
}

core::SceneTransactionRequestDTO
DecodeSceneTransactionRequest(const CanonicalValue &value) {
  return logical_scene_codec_internal::DecodeRequest(value);
}

} // namespace manyforge::scene
