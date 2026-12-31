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
#include <exception>
#include <string>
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

core::Pose3DTO DecodePose(const CanonicalValue &payload) {
  ExactObject(payload, 4U, "pose observation payload");
  if (Text(Member(payload, "api_version"), "pose payload api_version") !=
      kPoseObservationPayloadApiVersion) {
    throw core::ProblemError("pose payload api_version",
                             core::ProblemKind::version_unsupported);
  }
  const auto &kind = Text(Member(payload, "kind"), "pose payload kind");
  ValidateSource(kind,
                 Member(payload, "source"));
  const auto &pose = Member(payload, "pose");
  ExactObject(pose, 5U, "pose payload pose");
  if (Text(Member(pose, "frame_kind"), "pose frame_kind") != "cell_frame") {
    throw core::ProblemError("pose frame_kind",
                             core::ProblemKind::unsupported);
  }
  static_cast<void>(Text(Member(pose, "frame_id"), "pose frame_id"));
  static_cast<void>(SourceTimestampNs(Member(pose, "source_stamp_ns")));
  return DecodeRigidPose(pose, "pose");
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
    SceneRuntimeCarrierStopRequester carrier_stop_requester,
    SceneRuntimeCarriedObjectLostSignalPublisher signal_publisher)
    : scene_authority_(scene_authority), cell_id_(std::move(cell_id)),
      mint_request_key_(std::move(mint_request_key)),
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
       policy != "before_planning" &&
       policy != "between_nodes")) {
    return core::Result<SceneRuntimePoseApplicationResult>::Err(
        Refused(core::error_codes::kSceneRuntimePoseObservationIneligible));
  }

  const core::CapabilityProviderBindingDTO *provider = nullptr;
  core::Pose3DTO decoded;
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
        projection, std::nullopt};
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
         projection, std::nullopt});
  }
  const auto &update_pose = decoded;
  const core::SceneTransactionFrameRefDTO update_frame =
      core::CellSceneFrameRefDTO{cell_id_};
  const std::optional<bool> expected_attached =
      (policy == "continuous" || policy == "between_nodes")
          ? std::nullopt
          : std::optional(false);
  // Observation order (stale or repeated samples) is enforced per source by
  // the scene runtime before an observation reaches this projector.
  const bool same_origin = object_state.provider_evidence == evidence;
  std::optional<core::Pose3DTO> current_pose;
  if (!object_state.attached && same_origin) {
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
         std::nullopt});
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
      *committed.committed_projection_revision, committed.update_status};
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

core::Result<SceneRuntimePoseApplicationResult>
SceneRuntimePoseProjector::GripperOpeningLost(
    const core::CarriedObjectAttachmentDTO &attachment,
    const core::ProjectionRevisionDTO &projection,
    double opening, double minimum, double maximum, bool overclosed) {
  link::ErrorDetailsScenePoseT details;
  details.actual_position = opening;
  details.min_position = minimum;
  details.max_position = maximum;
  const auto request_key = mint_request_key_();
  auto response = attachment.on_grasp_lost.value_or(core::GraspLostResponseDTO{});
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
  if (response.stop_motion) request_stop();
  // 2. The gripper's system signal, for every response, sent without waiting.
  if (signal_publisher_) {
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
  // Detach only at the carried Scene pose. The grip cannot locate a dropped part.
  if (overclosed && response.detach_on_overclose) {
    try {
      const auto carried = scene_authority_.GetObjectPose(attachment.scene_resource_id);
      if (carried.ok()) {
        const auto detached = Commit(
            mint_request_key_(), projection,
            core::DetachCarriedObjectRequestDTO{
                attachment.carried_object_attachment_id,
                attachment.carried_object_attachment_revision, carried.value(),
                core::CellSceneFrameRefDTO{cell_id_}});
        sent.detach = detached.success;
        sent.detach_result = detached.success ? "detached" : "refused";
      }
    } catch (const std::exception &) {
      sent.detach_result = "failed";
    }
  }
  sent.raise_alarm = response.raise_alarm;
  details.detach = sent.detach;
  const auto reason = sent.detach ? link::ErrorReason::gripper_overclosed_detached_estimate
                                  : link::ErrorReason::gripper_left_held_range;
  last_carried_object_loss_ = std::move(sent);

  details.scene_resource_id = attachment.scene_resource_id.value();
  details.carried_object_attachment_id =
      attachment.carried_object_attachment_id.value();
  details.controllable_component_id =
      attachment.controllable_component_id.value();
  details.command_target_id = attachment.command_target_id.value();
  details.stop_motion = response.stop_motion;

  auto error = core::MakeError(core::kCarriedObjectLostReason, reason, std::move(details));
  error.producer = std::string(kPoseProducer);
  return core::Result<SceneRuntimePoseApplicationResult>::Err(std::move(error));
}

} // namespace manyforge::headless
