#include "manyforge_headless/scene_runtime_pose_projector.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/geometry/pose_math.hpp>
#include <manyforge_core/types/carried_object_lost.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/cell_kinematic_index.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::headless {
namespace {

namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;
namespace link = manyforge::link;

using content_identity::CanonicalValue;

constexpr std::string_view kPoseObservationPayloadApiVersion =
    "manyforge.ros_pose_observation.v2";
// A simulation entity pose with one reference-relative pose per configured
// robot/gripper base, all read in the same source snapshot.
constexpr std::string_view kReferencedSimulationPoseKind =
    "simulation_entity_pose_with_references.v1";
constexpr std::string_view kRelativeToAttachedPolicy =
    "continuous_relative_to_attached";
constexpr std::string_view kPoseApplicationRequestApiVersion =
    "manyforge.scene_runtime_pose_application.v1";
constexpr std::size_t kMaximumTextBytes = 1024U;

/// The producer every refusal of this projector names.
constexpr std::string_view kPoseProducer = "component_manager";

/// A pose refusal: `code` with its arm empty, at the projector's producer.
[[nodiscard]] core::ErrorDTO Refused(const std::string_view code) {
  auto error = core::MakeError(code);
  error.producer = std::string(kPoseProducer);
  return error;
}

/// A pose refusal carrying the members the code names on its arm.
[[nodiscard]] core::ErrorDTO Refused(const std::string_view code,
                                     link::ErrorDetailsScenePoseT details) {
  auto error = core::MakeError(code, std::move(details));
  error.producer = std::string(kPoseProducer);
  return error;
}

/// The `scene_pose` members of one refusal, its scene resource only.
[[nodiscard]] link::ErrorDetailsScenePoseT
ScenePose(const std::string_view scene_resource_id) {
  link::ErrorDetailsScenePoseT details;
  details.scene_resource_id = std::string(scene_resource_id);
  return details;
}

/// `cause` as `error`'s typed cause (C18).
[[nodiscard]] core::ErrorDTO WithCause(core::ErrorDTO error,
                                       core::ErrorDTO cause) {
  core::SetCause(error, std::move(cause));
  return error;
}

/// The scene owner's failure: `scene_runtime_pose_scene_unavailable` with the
/// caught error as its typed cause (C18); the caught error keeps its own code
/// and producer, and any other exception's text is marked outside text.
[[nodiscard]] core::ErrorDTO SceneFailure(const std::exception &error) {
  return WithCause(
      Refused(core::error_codes::kSceneRuntimePoseSceneUnavailable),
      core::CauseOf(error, core::error_codes::kSceneRuntimePoseSceneUnavailable,
                    kPoseProducer));
}

/// The scene owner's typed failure for `scene_resource_id`: the same code with
/// the owner's error as its cause.
[[nodiscard]] core::ErrorDTO
SceneFailure(core::ErrorDTO cause, const std::string_view scene_resource_id) {
  return WithCause(Refused(core::error_codes::kSceneRuntimePoseSceneUnavailable,
                           ScenePose(scene_resource_id)),
                   std::move(cause));
}

const CanonicalValue &Member(const CanonicalValue &value,
                             const std::string_view name) {
  const auto *member = value.find_object_member(name);
  if (member == nullptr) {
    throw core::ProblemError(std::string(name), core::ProblemKind::missing);
  }
  return *member;
}

void ExactObject(const CanonicalValue &value, const std::size_t size,
                 const std::string_view label) {
  if (!value.is_object() || value.as_object().size() != size) {
    throw core::ProblemError(std::string(label),
                             core::ProblemKind::unknown_member);
  }
}

const std::string &Text(const CanonicalValue &value,
                        const std::string_view label,
                        const bool allow_empty = false) {
  const auto *text = std::get_if<std::string>(&value.storage());
  if (text == nullptr) {
    throw core::ProblemError(std::string(label), core::ProblemKind::wrong_type);
  }
  if (!allow_empty && text->empty()) {
    throw core::ProblemError(std::string(label), core::ProblemKind::empty);
  }
  if (text->size() > kMaximumTextBytes) {
    throw core::ProblemError(std::string(label), core::ProblemKind::too_large);
  }
  if (!content_identity::is_utf8_nfc(*text)) {
    throw core::ProblemError(std::string(label),
                             core::ProblemKind::not_canonical);
  }
  return *text;
}

double Number(const CanonicalValue &value, const std::string_view label) {
  const auto *number = std::get_if<double>(&value.storage());
  if (number == nullptr) {
    throw core::ProblemError(std::string(label), core::ProblemKind::wrong_type);
  }
  if (!std::isfinite(*number)) {
    throw core::ProblemError(std::string(label), core::ProblemKind::not_finite);
  }
  return *number;
}

const CanonicalValue::Array &Array(const CanonicalValue &value,
                                   const std::size_t size,
                                   const std::string_view label) {
  const auto *array = std::get_if<CanonicalValue::Array>(&value.storage());
  if (array == nullptr) {
    throw core::ProblemError(std::string(label), core::ProblemKind::wrong_type);
  }
  if (array->size() != size) {
    throw core::ProblemError(std::string(label),
                             core::ProblemKind::cardinality);
  }
  return *array;
}

std::optional<std::int64_t> SourceTimestampNs(const CanonicalValue &value) {
  if (std::holds_alternative<std::nullptr_t>(value.storage())) {
    return std::nullopt;
  }
  try {
    return content_identity::parse_nonnegative_int64(value);
  } catch (const content_identity::CanonicalValueError &) {
    throw core::ProblemError("pose.source_stamp_ns", core::ProblemKind::invalid_value);
  }
}

void ValidateSource(const std::string_view kind, const CanonicalValue &source) {
  if (kind == "simulation_entity_pose") {
    ExactObject(source, 1U, "simulation pose source");
    static_cast<void>(Text(Member(source, "entity"), "simulation entity"));
    return;
  }
  if (kind != "detection3d_pose") {
    throw core::ProblemError("pose payload kind",
                             core::ProblemKind::unsupported);
  }
  ExactObject(source, 5U, "Detection3D pose source");
  static_cast<void>(
      Text(Member(source, "class_id"), "detection class_id", true));
  const auto confidence =
      Number(Member(source, "confidence"), "detection confidence");
  static_cast<void>(Text(Member(source, "detection_id"), "detection id", true));
  const auto variance = Number(Member(source, "max_position_variance_m2"),
                               "detection max_position_variance_m2");
  static_cast<void>(Text(Member(source, "topic"), "detection topic"));
  if (confidence < 0.0 || confidence > 1.0) {
    throw core::ProblemError("detection confidence",
                             core::ProblemKind::out_of_range);
  }
  if (variance < 0.0) {
    throw core::ProblemError("detection max_position_variance_m2",
                             core::ProblemKind::out_of_range);
  }
}

struct DecodedReference final {
  std::string controllable_component_id;
  std::string command_target_id;
  std::string gripper_link;
  std::string entity;
  std::string link;
  std::string source_header_frame_id;
  bool coherent{};
  std::optional<core::Pose3DTO> pose_in_reference;
};

struct DecodedPose final {
  core::Pose3DTO pose;
  std::vector<DecodedReference> references;
};

core::Pose3DTO DecodeRigidPose(const CanonicalValue &pose,
                               const std::string &label) {
  const auto &position =
      Array(Member(pose, "position_m"), 3U, label + " position_m");
  const auto &orientation =
      Array(Member(pose, "orientation_xyzw"), 4U, label + " orientation_xyzw");
  core::Pose3DTO result{
      {Number(position[0], label + " position x"),
       Number(position[1], label + " position y"),
       Number(position[2], label + " position z")},
      {Number(orientation[0], label + " orientation x"),
       Number(orientation[1], label + " orientation y"),
       Number(orientation[2], label + " orientation z"),
       Number(orientation[3], label + " orientation w")},
  };
  const auto norm_squared = result.orientation.x * result.orientation.x +
                            result.orientation.y * result.orientation.y +
                            result.orientation.z * result.orientation.z +
                            result.orientation.w * result.orientation.w;
  if (!std::isfinite(norm_squared) || norm_squared <= 0.0 ||
      std::abs(norm_squared - 1.0) > 1.0e-6) {
    throw core::ProblemError(label + " orientation",
                             core::ProblemKind::not_canonical);
  }
  const auto inverse_norm = 1.0 / std::sqrt(norm_squared);
  result.orientation.x *= inverse_norm;
  result.orientation.y *= inverse_norm;
  result.orientation.z *= inverse_norm;
  result.orientation.w *= inverse_norm;
  return result;
}

DecodedReference DecodeReference(const CanonicalValue &reference) {
  ExactObject(reference, 8U, "pose reference");
  const auto *coherent =
      std::get_if<bool>(&Member(reference, "coherent").storage());
  if (coherent == nullptr) {
    throw core::ProblemError("reference coherent",
                             core::ProblemKind::wrong_type);
  }
  DecodedReference result{
      Text(Member(reference, "controllable_component_id"),
           "reference controllable_component_id"),
      Text(Member(reference, "command_target_id"),
           "reference command_target_id"),
      Text(Member(reference, "gripper_link"), "reference gripper_link"),
      Text(Member(reference, "entity"), "reference entity"),
      Text(Member(reference, "link"), "reference link"),
      Text(Member(reference, "source_header_frame_id"),
           "reference source_header_frame_id"),
      *coherent,
      std::nullopt};
  const auto &pose = Member(reference, "pose_in_reference");
  if (!std::holds_alternative<std::nullptr_t>(pose.storage())) {
    ExactObject(pose, 2U, "reference pose");
    result.pose_in_reference = DecodeRigidPose(pose, "reference pose");
  }
  return result;
}

std::vector<DecodedReference>
DecodeReferences(const CanonicalValue &references) {
  const auto *values = std::get_if<CanonicalValue::Array>(&references.storage());
  if (values == nullptr) {
    throw core::ProblemError("pose references", core::ProblemKind::wrong_type);
  }
  if (values->empty()) {
    throw core::ProblemError("pose references", core::ProblemKind::empty);
  }
  std::vector<DecodedReference> result;
  result.reserve(values->size());
  std::set<std::pair<std::string, std::string>> keys;
  for (const auto &value : *values) {
    auto decoded = DecodeReference(value);
    if (!keys.emplace(decoded.controllable_component_id,
                      decoded.command_target_id).second)
      throw core::ProblemError("pose references", core::ProblemKind::duplicate);
    result.push_back(std::move(decoded));
  }
  return result;
}

DecodedPose DecodePose(const CanonicalValue &payload) {
  const auto *kind_value = payload.find_object_member("kind");
  const bool referenced =
      kind_value != nullptr && kind_value->is_string() &&
      kind_value->as_string() == kReferencedSimulationPoseKind;
  ExactObject(payload, referenced ? 5U : 4U, "pose observation payload");
  if (Text(Member(payload, "api_version"), "pose payload api_version") !=
      kPoseObservationPayloadApiVersion) {
    throw core::ProblemError("pose payload api_version",
                             core::ProblemKind::version_unsupported);
  }
  const auto &kind = Text(Member(payload, "kind"), "pose payload kind");
  ValidateSource(referenced ? std::string_view("simulation_entity_pose")
                            : std::string_view(kind),
                 Member(payload, "source"));
  const auto &pose = Member(payload, "pose");
  ExactObject(pose, 5U, "pose payload pose");
  if (Text(Member(pose, "frame_kind"), "pose frame_kind") != "cell_frame") {
    throw core::ProblemError("pose frame_kind",
                             core::ProblemKind::unsupported);
  }
  static_cast<void>(Text(Member(pose, "frame_id"), "pose frame_id"));
  static_cast<void>(SourceTimestampNs(Member(pose, "source_stamp_ns")));
  return {DecodeRigidPose(pose, "pose"),
          referenced ? DecodeReferences(Member(payload, "references"))
                     : std::vector<DecodedReference>{}};
}

const core::CapabilityProviderBindingDTO *SelectProvider(
    const std::span<const core::CapabilityProviderBindingDTO> bindings,
    const core::CellId &cell_id) {
  const core::CapabilityProviderBindingDTO *selected = nullptr;
  for (const auto &binding : bindings) {
    if (binding.capability_id.value() != "scene.edit.update_pose" ||
        binding.scope != core::CapabilityScope::kCellGlobal) {
      continue;
    }
    const auto *target =
        std::get_if<core::CellGlobalCapabilityProviderTargetDTO>(
            &binding.target);
    if (target == nullptr || target->cell_id != cell_id) {
      continue;
    }
    if (selected != nullptr) {
      throw core::ProblemError(
          "capability_provider_bindings.scene.edit.update_pose",
          core::ProblemKind::duplicate);
    }
    selected = &binding;
  }
  if (selected == nullptr) {
    throw core::ProblemError(
        "capability_provider_bindings.scene.edit.update_pose",
        core::ProblemKind::missing);
  }
  return selected;
}

// URDF origin: translation, then fixed-axis roll, pitch and yaw.
core::Pose3DTO JointOrigin(const deployment::UrdfOriginIr &origin) {
  const auto half = [&](const std::size_t axis) {
    return 0.5 * origin.rpy_rad[axis];
  };
  const double cr = std::cos(half(0)), sr = std::sin(half(0));
  const double cp = std::cos(half(1)), sp = std::sin(half(1));
  const double cy = std::cos(half(2)), sy = std::sin(half(2));
  return {{origin.xyz_m[0], origin.xyz_m[1], origin.xyz_m[2]},
          {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
           cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy}};
}

// The attachment row of an attached object in the admitted projection.
core::Result<core::CarriedObjectAttachmentDTO>
CurrentAttachment(const core::ISceneAuthority &scene_authority,
                  const core::ProjectionRevisionDTO &projection,
                  const core::SceneObjectStateDTO &object_state) {
  using Reply = core::Result<core::CarriedObjectAttachmentDTO>;
  const auto snapshot = scene_authority.LogicalSnapshot();
  if (snapshot == nullptr ||
      snapshot->revision != projection.scene_revision) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseProjectionChanged));
  }
  const auto attachment = std::find_if(
      snapshot->carried_object_attachments.begin(),
      snapshot->carried_object_attachments.end(), [&](const auto &entry) {
        return object_state.carried_object_attachment_id ==
                   entry.carried_object_attachment_id &&
               entry.scene_resource_id == object_state.scene_resource_id;
      });
  if (attachment == snapshot->carried_object_attachments.end()) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseSceneUnavailable,
                ScenePose(object_state.scene_resource_id.value())));
  }
  return Reply::Ok(*attachment);
}

// Unchanged within the deadband; a zero bound compares that axis exactly.
bool WithinDeadband(const core::Pose3DTO &current,
                    const core::Pose3DTO &observed,
                    const SceneRuntimePoseDeadband &deadband) {
  if (current == observed) {
    return true;
  }
  const auto distance = SceneRuntimePoseDistanceBetween(current, observed);
  return (deadband.translation_m > 0.0
              ? distance.translation_m <= deadband.translation_m
              : current.position_m == observed.position_m) &&
         (deadband.rotation_rad > 0.0
              ? distance.rotation_rad <= deadband.rotation_rad
              : current.orientation == observed.orientation);
}

struct CarrierPose final {
  core::Pose3DTO observed_in_carrier;
  core::CarriedObjectAttachmentDTO attachment;
  core::ComponentSceneFrameRefDTO carrier;
  SceneRuntimePoseMeasurement measurement;
};

// The observed reference-relative object pose composed onto the attachment's
// carrier frame, with the attachment row. The relative pose must come from
// one source instant.
core::Result<CarrierPose>
RelativeCarrierPose(const core::ISceneAuthority &scene_authority,
                    const SceneRuntimeReferenceLinkResolver &resolver,
                    const core::ProjectionRevisionDTO &projection,
                    const core::SceneObjectStateDTO &object_state,
                    const DecodedPose &decoded) {
  using Reply = core::Result<CarrierPose>;
  if (decoded.references.empty()) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceMissing,
                ScenePose(object_state.scene_resource_id.value())));
  }
  auto attachment = CurrentAttachment(scene_authority, projection, object_state);
  if (!attachment.ok()) {
    return Reply::Err(attachment.error());
  }
  const auto holder_id = attachment.value().controllable_component_id.value();
  const auto holder_target_id = attachment.value().command_target_id.value();
  const auto selected = std::find_if(
      decoded.references.begin(), decoded.references.end(),
      [&](const auto &reference) {
        return reference.controllable_component_id == holder_id &&
               reference.command_target_id == holder_target_id;
      });
  if (selected == decoded.references.end()) {
    link::ErrorDetailsScenePoseT details =
        ScenePose(object_state.scene_resource_id.value());
    details.holder_component_id = holder_id;
    details.holder_command_target_id = holder_target_id;
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceMissing,
                std::move(details)));
  }
  if (std::count_if(decoded.references.begin(), decoded.references.end(),
                     [&](const auto &reference) {
                       return reference.controllable_component_id == holder_id &&
                              reference.command_target_id == holder_target_id;
                     }) != 1) {
    link::ErrorDetailsScenePoseT details =
        ScenePose(object_state.scene_resource_id.value());
    details.holder_component_id = holder_id;
    details.holder_command_target_id = holder_target_id;
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceUnresolved,
                std::move(details)));
  }
  const auto &reference = *selected;
  link::ErrorDetailsScenePoseT reference_details;
  reference_details.holder_component_id = holder_id;
  reference_details.holder_command_target_id = holder_target_id;
  reference_details.gripper_link = reference.gripper_link;
  reference_details.measured_entity = reference.entity;
  reference_details.measured_link = reference.link;
  if (!reference.pose_in_reference.has_value()) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceUnavailable,
                reference_details));
  }
  if (!reference.coherent) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceNotCoherent,
                reference_details));
  }
  const auto *carrier = std::get_if<core::ComponentSceneFrameRefDTO>(
      &attachment.value().carrier_frame_ref);
  if (carrier == nullptr || !resolver) {
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceUnresolved,
                reference_details));
  }
  auto carrier_in_reference = resolver(projection.retained_bundle_id, *carrier,
                                       reference.gripper_link);
  if (!carrier_in_reference.ok()) {
    return Reply::Err(carrier_in_reference.error());
  }
  const auto observed_in_carrier = core::multiply_poses(
      core::inverse_pose(
          carrier_in_reference.value().carrier_in_reference),
      *reference.pose_in_reference);
  SceneRuntimePoseMeasurement measurement{
      SceneRuntimePoseHolder{attachment.value().controllable_component_id,
                             attachment.value().command_target_id,
                             reference.gripper_link},
      SceneRuntimeMeasuredBody{reference.entity, reference.link},
      reference.source_header_frame_id ==
              carrier_in_reference.value().carrier_link_name
          ? std::nullopt
          : std::optional(reference.source_header_frame_id),
      *carrier,
      observed_in_carrier,
      std::nullopt,
      std::nullopt};
  return Reply::Ok(CarrierPose{
      observed_in_carrier, attachment.value(), *carrier,
      std::move(measurement)});
}

} // namespace

std::vector<core::ControllableComponentId>
SceneRuntimeCarrierStopComponents(const core::CellGraphDTO &graph,
                                  const core::ControllableComponentId &holder) {
  auto components = deployment::CellKinematicIndex(graph).ancestors_of(holder);
  components.push_back(holder);
  std::sort(components.begin(), components.end());
  return components;
}

SceneRuntimePoseDistance
SceneRuntimePoseDistanceBetween(const core::Pose3DTO &from,
                                const core::Pose3DTO &to) noexcept {
  const auto dx = to.position_m.x_m - from.position_m.x_m;
  const auto dy = to.position_m.y_m - from.position_m.y_m;
  const auto dz = to.position_m.z_m - from.position_m.z_m;
  const auto &a = from.orientation;
  const auto &b = to.orientation;
  const auto dot = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) /
                   std::sqrt((a.x * a.x + a.y * a.y + a.z * a.z + a.w * a.w) *
                             (b.x * b.x + b.y * b.y + b.z * b.z + b.w * b.w));
  return {std::sqrt(dx * dx + dy * dy + dz * dz),
          2.0 * std::acos(std::min(1.0, dot))};
}

core::Result<core::Pose3DTO>
SceneRuntimeFixedLinkTransform(const deployment::UrdfDocumentIr &urdf,
                               const std::string_view reference_link,
                               const std::string_view target_link) {
  using Reply = core::Result<core::Pose3DTO>;
  const auto known = [&](const std::string_view link) {
    return std::any_of(urdf.links.begin(), urdf.links.end(),
                       [&](const auto &entry) { return entry.name == link; });
  };
  if (!known(reference_link) || !known(target_link)) {
    link::ErrorDetailsScenePoseT details;
    details.reference_link = std::string(reference_link);
    details.carrier_link = std::string(target_link);
    return Reply::Err(
        Refused(core::error_codes::kSceneRuntimePoseReferenceLinkUnknown,
                std::move(details)));
  }
  std::map<std::string_view, const deployment::UrdfJointIr *> parent_joints;
  for (const auto &joint : urdf.joints) {
    parent_joints.emplace(joint.child_link_name, &joint);
  }
  struct Step final {
    std::string_view link;
    core::Pose3DTO start_in_link;
    bool fixed;
  };
  // Each start link's chain to the model root: its pose in every ancestor and
  // whether only fixed joints lie between them.
  const auto chain = [&](const std::string_view start) {
    std::vector<Step> steps{{start, core::Pose3DTO{}, true}};
    for (auto found = parent_joints.find(start);
         found != parent_joints.end() && steps.size() <= urdf.joints.size();
         found = parent_joints.find(steps.back().link)) {
      const auto &joint = *found->second;
      steps.push_back(
          {joint.parent_link_name,
           core::multiply_poses(JointOrigin(joint.origin),
                                steps.back().start_in_link),
           steps.back().fixed &&
               joint.type == deployment::UrdfJointType::kFixed});
    }
    return steps;
  };
  const auto from_reference = chain(reference_link);
  for (const auto &target : chain(target_link)) {
    const auto common = std::find_if(
        from_reference.begin(), from_reference.end(),
        [&](const Step &step) { return step.link == target.link; });
    if (common == from_reference.end()) {
      continue;
    }
    if (!common->fixed || !target.fixed) {
      break;
    }
    return Reply::Ok(core::multiply_poses(
        core::inverse_pose(common->start_in_link), target.start_in_link));
  }
  link::ErrorDetailsScenePoseT details;
  details.reference_link = std::string(reference_link);
  details.carrier_link = std::string(target_link);
  return Reply::Err(
      Refused(core::error_codes::kSceneRuntimePoseReferenceNotFixed,
              std::move(details)));
}

std::string
SceneRuntimePoseProviderSourceEpoch(const PoseSourceObservation &observation) {
  return content_identity::sha256_digest(
      content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
          {"api_version",
           CanonicalValue(std::string(kPoseApplicationRequestApiVersion))},
          {"source_epoch", CanonicalValue(observation.source_epoch)},
          {"source_id", CanonicalValue(observation.key.source_id)},
      })));
}

SceneRuntimePoseProjector::SceneRuntimePoseProjector(
    core::ISceneAuthority &scene_authority, core::CellId cell_id,
    SceneRuntimeRequestKeyMinter mint_request_key,
    SceneRuntimeReferenceLinkResolver reference_resolver,
    SceneRuntimeCarrierStopRequester carrier_stop_requester,
    SceneRuntimeCarriedObjectLostSignalPublisher signal_publisher)
    : scene_authority_(scene_authority), cell_id_(std::move(cell_id)),
      mint_request_key_(std::move(mint_request_key)),
      reference_resolver_(std::move(reference_resolver)),
      carrier_stop_requester_(std::move(carrier_stop_requester)),
      signal_publisher_(std::move(signal_publisher)) {
  if (cell_id_.empty()) {
    throw core::ProblemError("pose_projector.cell_id",
                             core::ProblemKind::empty);
  }
  if (!mint_request_key_) {
    throw core::ProblemError("pose_projector.mint_request_key",
                             core::ProblemKind::missing);
  }
}

core::Result<SceneRuntimePoseApplicationResult>
SceneRuntimePoseProjector::Apply(
    const std::span<const core::CapabilityProviderBindingDTO> provider_bindings,
    const core::RetainedBundleId &active_retained_bundle_id,
    const core::GraphRevision &active_graph_revision,
    const PoseSourceObservation &observation,
    const std::optional<SceneRuntimePoseApplicationResult> &prior_application,
    const std::string_view apply_policy,
    const SceneRuntimePoseDeadband deadband) {
  const auto policy = apply_policy.empty()
                          ? std::string_view(observation.key.policy_id)
                          : apply_policy;
  if (!observation.valid() || observation.source_epoch_order == 0U ||
      observation.source_sequence == 0U ||
      observation.payload_quality != PoseSourceQuality::kGood ||
      !observation.eligible ||
      (policy != "continuous_unattached" && policy != "continuous" &&
       policy != kRelativeToAttachedPolicy && policy != "before_planning" &&
       policy != "between_nodes")) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseObservationIneligible));
  }

  const core::CapabilityProviderBindingDTO *provider = nullptr;
  DecodedPose decoded;
  try {
    provider = SelectProvider(provider_bindings, cell_id_);
  } catch (const core::ProblemError &error) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        error.AsError<link::ErrorDetailsValidationProblemT>(
            core::error_codes::kSceneRuntimePoseProviderInvalid, std::nullopt,
            kPoseProducer));
  }
  try {
    decoded = DecodePose(observation.payload);
  } catch (const core::ProblemError &error) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        error.AsError<link::ErrorDetailsValidationProblemT>(
            core::error_codes::kSceneRuntimePosePayloadInvalid, std::nullopt,
            kPoseProducer));
  }

  core::ProjectionRevisionDTO projection;
  try {
    projection = scene_authority_.CurrentProjectionRevision();
  } catch (const std::exception &error) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        SceneFailure(error));
  }
  if (!projection.valid() ||
      projection.retained_bundle_id != active_retained_bundle_id ||
      projection.graph_revision != active_graph_revision) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseProjectionChanged));
  }

  // The logical scene carries the provider identity only; the observation's
  // sequence and times stay in the scene runtime.
  core::SceneObjectProviderEvidenceDTO evidence{
      provider->provider_instance_id,
      provider->provider_manifest_id,
      provider->provider_manifest_revision,
      SceneRuntimePoseProviderSourceEpoch(observation),
  };
  if (!evidence.valid()) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseEvidenceInvalid));
  }

  // The Manager's class 1 key of this observation's scene request (contract
  // 1.4): minted once here, never resent.
  const auto request_key = mint_request_key_();
  core::SceneObjectStateDTO object_state{
      core::SceneResourceId(observation.key.object_id), false, false,
      std::nullopt, std::nullopt};
  try {
    object_state = scene_authority_.GetObjectState(
        core::SceneResourceId(observation.key.object_id));
  } catch (const std::exception &error) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        SceneFailure(error));
  }
  if (!object_state.exists) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseObjectMissing,
                ScenePose(observation.key.object_id)));
  }
  if (object_state.attached &&
      (policy == "before_planning" || policy == "continuous_unattached")) {
    auto result = SceneRuntimePoseApplicationResult{
        SceneRuntimePoseApplicationStatus::kSkippedAttached, request_key,
        projection, std::nullopt, std::nullopt};
    return core::Result<SceneRuntimePoseApplicationResult>::Ok(
        std::move(result));
  }

  if (object_state.attached &&
      object_state.provider_evidence == std::optional(evidence) &&
      prior_application && prior_application->valid() &&
      (prior_application->status ==
           SceneRuntimePoseApplicationStatus::kCommitted ||
       prior_application->status ==
           SceneRuntimePoseApplicationStatus::kAlreadyApplied)) {
    // The Manager supplied this exact observation's retained success. A carrier
    // may have moved since; never reapply the same old world observation to it.
    return core::Result<SceneRuntimePoseApplicationResult>::Ok(
        {SceneRuntimePoseApplicationStatus::kAlreadyApplied, request_key,
         projection, std::nullopt, prior_application->pose_measurement});
  }
  if (!object_state.attached) {
    ForgetGraspBaseline(observation.key.object_id);
  }
  core::Pose3DTO update_pose = decoded.pose;
  core::SceneTransactionFrameRefDTO update_frame =
      core::CellSceneFrameRefDTO{cell_id_};
  std::optional<bool> expected_attached =
      (policy == "continuous" || policy == "between_nodes")
          ? std::nullopt
          : std::optional(false);
  // Observation order (stale or repeated samples) is enforced per source by
  // the scene runtime before an observation reaches this projector.
  const bool same_origin = object_state.provider_evidence == evidence;
  // The object's pose already in the scene in the update frame, when the
  // update frame is the cell or the attachment's carrier.
  std::optional<core::Pose3DTO> current_pose;
  std::optional<SceneRuntimePoseMeasurement> pose_measurement;
  if (object_state.attached && policy == kRelativeToAttachedPolicy) {
    core::Result<CarrierPose> carried;
    try {
      carried = RelativeCarrierPose(scene_authority_, reference_resolver_,
                                    projection, object_state, decoded);
    } catch (const std::exception &error) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          SceneFailure(error));
    }
    if (!carried.ok()) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          carried.error());
    }
    auto measurement = std::move(carried.value().measurement);
    if (const auto grasp = MeasureGrasp(carried.value().attachment,
                                        carried.value().observed_in_carrier)) {
      measurement.baseline_offset = grasp->baseline_offset;
      measurement.drift = grasp->drift;
      if (grasp->lost)
        return CarriedObjectLost(carried.value().attachment, grasp->drift,
                                 projection, request_key, decoded.pose,
                                 measurement);
    }
    update_pose = carried.value().observed_in_carrier;
    update_frame = carried.value().carrier;
    current_pose = carried.value().attachment.pose_in_carrier_frame;
    expected_attached = true;
    pose_measurement = std::move(measurement);
  } else if (object_state.attached && policy == "continuous") {
    // The cell-frame observation expressed on the carrier through the
    // object's current resolved pose: the measured carried offset. Without
    // an exact current attachment row this sample is applied unchecked, as
    // before; the scene owner resolves the carrier itself.
    try {
      const auto attachment =
          CurrentAttachment(scene_authority_, projection, object_state);
      if (attachment.ok() && attachment.value().grasp_lost_check) {
        const auto object_pose = scene_authority_.GetObjectPose(
            core::SceneResourceId(observation.key.object_id));
        if (!object_pose.ok()) {
          return core::Result<SceneRuntimePoseApplicationResult>::Err(
              SceneFailure(object_pose.error(), observation.key.object_id));
        }
        const auto measured = core::multiply_poses(
            core::multiply_poses(attachment.value().pose_in_carrier_frame,
                                 core::inverse_pose(object_pose.value())),
            decoded.pose);
        if (const auto grasp = MeasureGrasp(attachment.value(), measured)) {
          if (grasp->lost) {
            return CarriedObjectLost(attachment.value(), grasp->drift,
                                     projection, request_key, decoded.pose,
                                     std::nullopt);
          }
          if (const auto *carrier =
                  std::get_if<core::ComponentSceneFrameRefDTO>(
                      &attachment.value().carrier_frame_ref)) {
            pose_measurement = SceneRuntimePoseMeasurement{
                std::nullopt,
                std::string("cell frame"),
                std::nullopt,
                *carrier,
                measured,
                grasp->baseline_offset,
                grasp->drift};
          }
        }
      }
    } catch (const std::exception &error) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          SceneFailure(error));
    }
  } else if (!object_state.attached && same_origin) {
    core::Result<core::Pose3DTO> cell_pose;
    try {
      cell_pose = scene_authority_.GetObjectPose(
          core::SceneResourceId(observation.key.object_id));
    } catch (const std::exception &error) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          SceneFailure(error));
    }
    if (!cell_pose.ok()) {
      return core::Result<SceneRuntimePoseApplicationResult>::Err(
          SceneFailure(cell_pose.error(), observation.key.object_id));
    }
    current_pose = cell_pose.value();
  }
  // A same-origin sample of the pose already in the scene, within the
  // binding's deadband (exact by default), changes nothing: no transaction,
  // no new revision.
  if (same_origin && current_pose &&
      WithinDeadband(*current_pose, update_pose, deadband)) {
    return core::Result<SceneRuntimePoseApplicationResult>::Ok(
        {SceneRuntimePoseApplicationStatus::kUnchanged, request_key, projection,
         std::nullopt, pose_measurement});
  }

  std::optional<core::SceneCommitResultDTO> submitted;
  try {
    submitted = Commit(request_key, projection,
                       core::UpdateObjectPoseRequestDTO{
                           core::SceneResourceId(observation.key.object_id),
                           update_pose,
                           update_frame,
                           evidence,
                           expected_attached,
                       });
  } catch (const std::exception &error) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        SceneFailure(error));
  }
  const auto &committed = *submitted;
  if (!committed.presence_valid()) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseCommitInvalid));
  }
  if (!committed.success) {
    link::ErrorDetailsScenePoseT details;
    details.projection_status =
        std::string(core::to_string(committed.projection_status));
    details.replay_status =
        std::string(core::to_string(committed.replay_status));
    auto error = Refused(core::error_codes::kSceneRuntimePoseCommitFailed,
                         std::move(details));
    if (committed.error.has_value()) {
      core::DetailsOf<link::ErrorDetailsScenePoseT>(error)->scene_error_code =
          committed.error->code;
      core::SetCause(error, *committed.error);
    }
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        std::move(error));
  }
  auto result = SceneRuntimePoseApplicationResult{
      SceneRuntimePoseApplicationStatus::kCommitted, committed.request_key,
      *committed.committed_projection_revision, committed.update_status,
      pose_measurement};
  if (!result.valid()) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseCommitInvalid));
  }
  return core::Result<SceneRuntimePoseApplicationResult>::Ok(std::move(result));
}

core::SceneCommitResultDTO
SceneRuntimePoseProjector::Commit(const core::RequestKey request_key,
                                  const core::ProjectionRevisionDTO &projection,
                                  core::SceneOperationRequestDTO operation) {
  core::SceneTransactionRequestDTO request{
      core::PublicRequestContextDTO{request_key, "scene_runtime_pose_source"},
      {},
      projection,
      std::move(operation),
      std::nullopt,
  };
  return scene_authority_.Commit(request);
}

std::optional<SceneRuntimePoseProjector::GraspMeasurement>
SceneRuntimePoseProjector::MeasureGrasp(
    const core::CarriedObjectAttachmentDTO &attachment,
    const core::Pose3DTO &measured_in_carrier) {
  if (!attachment.grasp_lost_check) {
    return std::nullopt;
  }
  // The baseline is the first measured carried offset of this attachment, so
  // the comparison never mixes the stream's frames with the scene's own
  // attach-time offset (they can differ by a fixed frame or symmetry offset
  // plus the real grasp error).
  std::lock_guard lock(grasp_baselines_mutex_);
  const auto found = grasp_baselines_.find(attachment.scene_resource_id.value());
  if (found == grasp_baselines_.end() ||
      found->second.carried_object_attachment_id !=
          attachment.carried_object_attachment_id) {
    grasp_baselines_.insert_or_assign(
        attachment.scene_resource_id.value(),
        GraspBaseline{attachment.carried_object_attachment_id,
                      measured_in_carrier});
    return GraspMeasurement{measured_in_carrier, {}, false};
  }
  if (found->second.lost) {
    return std::nullopt;
  }
  auto &baseline = found->second.measured_in_carrier;
  if (!baseline) baseline = measured_in_carrier;
  const auto &bound = attachment.grasp_lost_check->bound;
  const auto distance = SceneRuntimePoseDistanceBetween(*baseline, measured_in_carrier);
  return GraspMeasurement{
      *baseline, distance,
      distance.translation_m > bound.translation_m ||
          distance.rotation_rad > bound.rotation_rad};
}

void SceneRuntimePoseProjector::ForgetGraspBaseline(
    const std::string &scene_resource_id) {
  std::lock_guard lock(grasp_baselines_mutex_);
  grasp_baselines_.erase(scene_resource_id);
}

void SceneRuntimePoseProjector::MarkGraspLost(
    const std::string &scene_resource_id) {
  std::lock_guard lock(grasp_baselines_mutex_);
  if (const auto found = grasp_baselines_.find(scene_resource_id);
      found != grasp_baselines_.end()) {
    found->second.lost = true;
  }
}

core::Result<SceneRuntimePoseApplicationResult>
SceneRuntimePoseProjector::CarriedObjectLost(
    const core::CarriedObjectAttachmentDTO &attachment,
    const SceneRuntimePoseDistance &distance,
    const core::ProjectionRevisionDTO &projection,
    const core::RequestKey request_key,
    const core::Pose3DTO &observed_in_cell,
    std::optional<SceneRuntimePoseMeasurement> pose_measurement) {
  const auto &bound = attachment.grasp_lost_check->bound;
  link::ErrorDetailsScenePoseT details;
  details.translation_m = distance.translation_m;
  details.rotation_rad = distance.rotation_rad;
  details.bound_translation_m = bound.translation_m;
  details.bound_rotation_rad = bound.rotation_rad;
  const auto *measured_body =
      pose_measurement
          ? std::get_if<SceneRuntimeMeasuredBody>(
                &pose_measurement->measured_against)
          : nullptr;
  if (pose_measurement && pose_measurement->holder && measured_body) {
    details.holder_component_id =
        pose_measurement->holder->controllable_component_id.value();
    details.holder_command_target_id =
        pose_measurement->holder->command_target_id.value();
    details.gripper_link = pose_measurement->holder->gripper_link;
    details.measured_entity = measured_body->entity;
    details.measured_link = measured_body->link;
  }
  return RespondToLoss(attachment, projection, request_key, &observed_in_cell,
                       std::move(details));
}

core::Result<SceneRuntimePoseApplicationResult>
SceneRuntimePoseProjector::GripperOpeningLost(
    const core::CarriedObjectAttachmentDTO &attachment,
    const core::ProjectionRevisionDTO &projection,
    std::uint64_t command, double opening, double minimum, double maximum) {
  link::ErrorDetailsScenePoseT details;
  details.actual_position = opening;
  details.min_position = minimum;
  details.max_position = maximum;
  return RespondToLoss(attachment, projection, mint_request_key_(), nullptr,
                       std::move(details), command);
}

core::Result<SceneRuntimePoseApplicationResult>
SceneRuntimePoseProjector::RespondToLoss(
    const core::CarriedObjectAttachmentDTO &attachment,
    const core::ProjectionRevisionDTO &projection,
    const core::RequestKey request_key,
    const core::Pose3DTO *observed_in_cell,
    link::ErrorDetailsScenePoseT details, std::uint64_t opening_command) {
  auto response = attachment.grasp_lost_check
                      ? attachment.grasp_lost_check->response()
                      : core::GraspLostResponseDTO{};
  // A second sensor may supply the missing pose for a requested detach.
  // A new accepted grip can fail again without a new attachment.
  bool detach_only = false;
  if (attachment.grasp_lost_check) {
    std::lock_guard lock(grasp_baselines_mutex_);
    auto &baseline = grasp_baselines_.try_emplace(
        attachment.scene_resource_id.value(),
        GraspBaseline{attachment.carried_object_attachment_id, std::nullopt}).first->second;
    if (baseline.carried_object_attachment_id != attachment.carried_object_attachment_id)
      baseline = GraspBaseline{attachment.carried_object_attachment_id, std::nullopt};
    const bool regrip = opening_command && baseline.lost_command &&
                        opening_command != baseline.lost_command;
    if (!regrip && (baseline.lost || (opening_command && baseline.lost_command))) {
      if (opening_command) baseline.lost_command = opening_command;
      return core::Result<SceneRuntimePoseApplicationResult>::Ok(
          {SceneRuntimePoseApplicationStatus::kUnchanged, request_key, projection,
           std::nullopt, std::nullopt});
    }
    detach_only = observed_in_cell && baseline.lost_command;
    if (opening_command) {
      baseline.lost_command = opening_command;
      baseline.lost = baseline.lost || !response.detach;
    }
  }
  if (!observed_in_cell) response.detach = false;
  const SceneRuntimeCarriedObjectLoss loss{
      attachment.scene_resource_id, attachment.carried_object_attachment_id,
      attachment.controllable_component_id, attachment.command_target_id,
      projection.graph_revision, core::RequestKeyText(request_key),
      response.set_key};
  // 1. Stop the carrier's motion first (OD-499 (53) W2-2).
  SceneRuntimeCarriedObjectLoss sent = loss;
  const auto request_stop = [&] {
    sent.stop_requested = true;
    if (!carrier_stop_requester_) return;
    if (const auto failed = carrier_stop_requester_(sent))
      sent.stop_error = failed->code;
  };
  if (!detach_only && response.stop_motion) request_stop();
  // 2. The gripper's system signal, for every response, sent without waiting.
  if (!detach_only && signal_publisher_) {
    sent.signal_attempted = true;
    sent.raise_alarm = response.raise_alarm;
    if (const auto refused = signal_publisher_(sent)) {
      sent.signal_error = refused->code;
      response.raise_alarm = true;
      if (!response.stop_motion) {
        response.stop_motion = true;
        request_stop();
      }
    }
  }
  // 3. Detach it as an ordinary world object at the observed pose.
  if (response.detach) {
    bool detached_ok = false;
    try {
      const auto detached = Commit(
          mint_request_key_(), projection,
          core::DetachCarriedObjectRequestDTO{
              attachment.carried_object_attachment_id,
              attachment.carried_object_attachment_revision, *observed_in_cell,
              core::CellSceneFrameRefDTO{cell_id_}});
      if (detach_only && detached.success && detached.committed_projection_revision) {
        ForgetGraspBaseline(attachment.scene_resource_id.value());
        return core::Result<SceneRuntimePoseApplicationResult>::Ok(
            {SceneRuntimePoseApplicationStatus::kCommitted, detached.request_key,
             *detached.committed_projection_revision, detached.update_status, std::nullopt});
      }
      detached_ok = detached.success;
      sent.detach_result = detached_ok ? "detached" : "refused";
    } catch (const std::exception &) {
      sent.detach_result = "failed";
    }
    if (detached_ok) {
      ForgetGraspBaseline(attachment.scene_resource_id.value());
    }
  } else if (observed_in_cell) {
    MarkGraspLost(attachment.scene_resource_id.value());
  } else {
    sent.detach_result = "not_measured";
  }
  sent.raise_alarm = response.raise_alarm;
  sent.detach = response.detach;
  if (!detach_only) last_carried_object_loss_ = std::move(sent);

  details.scene_resource_id = attachment.scene_resource_id.value();
  details.carried_object_attachment_id =
      attachment.carried_object_attachment_id.value();
  details.controllable_component_id =
      attachment.controllable_component_id.value();
  details.command_target_id = attachment.command_target_id.value();
  details.stop_motion = !detach_only && response.stop_motion;
  details.detach = response.detach;
  auto error = core::MakeError(core::kCarriedObjectLostReason,
                               observed_in_cell ? link::ErrorReason::carried_object_lost
                                                : link::ErrorReason::gripper_left_held_range,
                               std::move(details));
  error.producer = std::string(kPoseProducer);
  return core::Result<SceneRuntimePoseApplicationResult>::Err(std::move(error));
}

} // namespace manyforge::headless
