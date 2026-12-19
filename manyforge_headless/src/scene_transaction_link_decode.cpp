// The scene transaction request from the link's typed table (l2.fbs
// SceneTransactionRequest): the engine's `scene_commit` on L2 decoded
// straight into the core DTO by the Manager (OD-497 (20) M2; OD-499 (47): the
// typed decoder lives in headless, manyforge_scene stays independent of the
// link schema). The schema's verifier carries the members, their presence
// and kinds; this file adds what the JSON form checked beyond them (finite
// numbers, safe integers, known enum values, NFC UTF-8 text, the idle/run
// Reset shapes) and calls the scene's shared request rules
// (manyforge_scene/scene_transaction_rules.hpp), so each rule has one
// definition.

#include "scene_transaction_link_decode.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/observed_set.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/l2_generated.h>
#include <manyforge_scene/scene_transaction_rules.hpp>

namespace manyforge::headless::detail {
namespace {

namespace ci = manyforge::content_identity;
namespace core = manyforge::core;
namespace codec = manyforge::scene::transaction_rules;

constexpr std::uint64_t kMaximumSafeIntegral = 9007199254740991ULL;

[[noreturn]] void Fail(const std::string &path, const core::ProblemKind kind) {
  throw core::ProblemError(path, kind);
}

/// A required string (the verifier proved it present): NFC UTF-8, as every
/// JSON string.
std::string Text(const flatbuffers::String *value, const std::string_view label) {
  if (value == nullptr) Fail(std::string(label), core::ProblemKind::missing);
  if (!ci::is_utf8_nfc(value->string_view()))
    Fail(std::string(label), core::ProblemKind::not_canonical);
  return value->str();
}

std::optional<std::string> OptionalText(const flatbuffers::String *value,
                                        const std::string_view label) {
  return value == nullptr ? std::nullopt : std::optional(Text(value, label));
}

double Number(const double value, const std::string_view label) {
  if (!std::isfinite(value)) Fail(std::string(label), core::ProblemKind::not_finite);
  return value;
}

std::uint64_t Unsigned(const std::uint64_t value, const std::string_view label) {
  if (value > kMaximumSafeIntegral)
    Fail(std::string(label), core::ProblemKind::out_of_range);
  return value;
}

template <typename T>
const T &Required(const T *value, const std::string_view label) {
  if (value == nullptr) Fail(std::string(label), core::ProblemKind::missing);
  return *value;
}

template <typename Strong>
std::vector<Strong>
StrongArray(const flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>> *values,
            const std::string_view label) {
  const auto &array = Required(values, label);
  std::vector<Strong> result;
  result.reserve(array.size());
  for (const auto *entry : array) result.emplace_back(Text(entry, label));
  return result;
}

core::Vector3DTO Vector(const link::PositionM &value) {
  return {Number(value.x_m(), "x_m"), Number(value.y_m(), "y_m"),
          Number(value.z_m(), "z_m")};
}

core::Pose3DTO Pose(const link::Pose *value) {
  const auto &pose = Required(value, "pose");
  const auto &orientation = Required(pose.orientation(), "orientation");
  core::Pose3DTO result;
  result.position_m = Vector(Required(pose.position_m(), "position_m"));
  result.orientation = {
      Number(orientation.x(), "orientation.x"),
      Number(orientation.y(), "orientation.y"),
      Number(orientation.z(), "orientation.z"),
      Number(orientation.w(), "orientation.w"),
  };
  return result;
}

/// RequestCollisionShape: a mesh's `mesh_content_digest` is optional in a
/// request (the Manager fills it before the owner sees the request).
core::CollisionShapeDTO Shape(const link::RequestCollisionShape type, const void *value) {
  switch (type) {
  case link::RequestCollisionShape::box:
    return core::BoxShapeDTO{Vector(Required(
        Required(static_cast<const link::BoxShape *>(value), "shape").box_dimensions_m(),
        "box_dimensions_m"))};
  case link::RequestCollisionShape::sphere:
    return core::SphereShapeDTO{Number(
        Required(static_cast<const link::SphereShape *>(value), "shape").sphere_radius_m(),
        "sphere_radius_m")};
  case link::RequestCollisionShape::cylinder: {
    const auto &cylinder = Required(static_cast<const link::CylinderShape *>(value), "shape");
    return core::CylinderShapeDTO{
        Number(cylinder.cylinder_radius_m(), "cylinder_radius_m"),
        Number(cylinder.cylinder_height_m(), "cylinder_height_m"),
    };
  }
  case link::RequestCollisionShape::mesh: {
    const auto &mesh = Required(static_cast<const link::RequestMeshShape *>(value), "shape");
    std::string content_digest;
    if (mesh.mesh_content_digest() != nullptr) {
      content_digest = Text(mesh.mesh_content_digest(), "mesh_content_digest");
      codec::CheckMeshContentDigest(content_digest);
    }
    return core::MeshShapeDTO{
        Text(mesh.mesh_resource_uri(), "mesh_resource_uri"),
        Vector(Required(mesh.mesh_scale(), "mesh_scale")),
        std::move(content_digest),
    };
  }
  default:
    Fail("shape.type", core::ProblemKind::unsupported);
  }
}

core::SceneTransactionFrameRefDTO Frame(const link::SceneTransactionFrameRef type,
                                        const void *value) {
  switch (type) {
  case link::SceneTransactionFrameRef::cell_frame:
    return core::ToSceneTransactionFrameRef(core::CellSceneFrameRefDTO{core::CellId(Text(
        Required(static_cast<const link::CellFrameRef *>(value), "frame_ref").cell_id(),
        "cell_id"))});
  case link::SceneTransactionFrameRef::component_frame: {
    const auto &frame = Required(static_cast<const link::ComponentFrameRef *>(value), "frame_ref");
    return core::ToSceneTransactionFrameRef(core::ComponentSceneFrameRefDTO{
        core::ControllableComponentId(
            Text(frame.controllable_component_id(), "controllable_component_id")),
        core::ModelInstanceId(Text(frame.model_instance_id(), "model_instance_id")),
        core::FrameRoleId(Text(frame.frame_role_id(), "frame_role_id")),
    });
  }
  case link::SceneTransactionFrameRef::passive_model_frame: {
    const auto &frame =
        Required(static_cast<const link::PassiveModelFrameRef *>(value), "frame_ref");
    return core::ToSceneTransactionFrameRef(core::PassiveModelSceneFrameRefDTO{
        core::ModelInstanceId(Text(frame.model_instance_id(), "model_instance_id")),
        core::FrameRoleId(Text(frame.frame_role_id(), "frame_role_id")),
    });
  }
  case link::SceneTransactionFrameRef::scene_resource:
    return core::SceneResourceSceneFrameRefDTO{core::SceneResourceId(Text(
        Required(static_cast<const link::SceneResourceFrameRef *>(value), "frame_ref")
            .scene_resource_id(),
        "scene_resource_id"))};
  default:
    Fail("scene_frame.kind", core::ProblemKind::unsupported);
  }
}

double Mass(const flatbuffers::Optional<double> mass_kg) {
  return mass_kg.has_value() ? codec::CheckedMass(Number(*mass_kg, "mass_kg")) : 0.0;
}

core::CollisionPolicySnapshot Policy(const link::CollisionPolicy *value) {
  const auto &policy_value = Required(value, "configured_policy");
  const auto &revision = Required(policy_value.revision(), "revision");
  core::CollisionPolicySnapshot policy;
  policy.policy_id = Text(policy_value.policy_id(), "policy_id");
  policy.revision = {
      Unsigned(revision.revision_id(), "policy revision_id"),
      Text(revision.content_hash(), "policy content_hash"),
  };
  for (const auto *body : Required(policy_value.static_body_ids(), "static_body_ids"))
    policy.static_body_ids.emplace_back(Text(body, "collision body"));
  for (const auto *pair :
       Required(policy_value.allowed_touch_link_pairs(), "allowed_touch_link_pairs"))
    policy.allowed_touch_link_pairs.push_back(
        {Text(Required(pair, "collision pair").body_a(), "body_a"),
         Text(pair->body_b(), "body_b")});
  policy.require_full_diagnostics = policy_value.require_full_diagnostics();
  return policy;
}

core::SceneOperationRequestDTO Operation(const link::SceneTransactionRequest &request) {
  switch (request.operation_type()) {
  case link::SceneOperation::add_object: {
    const auto &operation = Required(request.operation_as_add_object(), "operation");
    return core::AddObjectRequestDTO{
        core::SceneResourceId(Text(operation.scene_resource_id(), "scene_resource_id")),
        Shape(operation.shape_type(), operation.shape()),
        Pose(operation.pose()),
        Frame(operation.frame_ref_type(), operation.frame_ref()),
        Mass(operation.mass_kg()),
    };
  }
  case link::SceneOperation::upsert_object: {
    const auto &operation = Required(request.operation_as_upsert_object(), "operation");
    return core::UpsertObjectRequestDTO{
        core::SceneResourceId(Text(operation.scene_resource_id(), "scene_resource_id")),
        Shape(operation.shape_type(), operation.shape()),
        Pose(operation.pose()),
        Frame(operation.frame_ref_type(), operation.frame_ref()),
        Mass(operation.mass_kg()),
    };
  }
  case link::SceneOperation::remove_object:
    return core::RemoveObjectRequestDTO{core::SceneResourceId(
        Text(Required(request.operation_as_remove_object(), "operation").scene_resource_id(),
             "scene_resource_id"))};
  case link::SceneOperation::update_object_pose: {
    const auto &operation = Required(request.operation_as_update_object_pose(), "operation");
    std::optional<core::SceneObjectProviderEvidenceDTO> provider_evidence;
    if (const auto *provider = operation.provider_evidence(); provider != nullptr)
      provider_evidence = core::SceneObjectProviderEvidenceDTO{
          core::ProviderInstanceId(Text(provider->provider_instance_id(), "provider_instance_id")),
          core::ProviderManifestId(Text(provider->provider_manifest_id(), "provider_manifest_id")),
          core::ProviderManifestRevision(
              Text(provider->provider_manifest_revision(), "provider_manifest_revision")),
          Text(provider->provider_source_epoch(), "provider_source_epoch"),
      };
    const auto expected_attached = operation.expected_attached();
    return core::UpdateObjectPoseRequestDTO{
        core::SceneResourceId(Text(operation.scene_resource_id(), "scene_resource_id")),
        Pose(operation.pose()),
        Frame(operation.frame_ref_type(), operation.frame_ref()),
        std::move(provider_evidence),
        expected_attached.has_value() ? std::optional<bool>(*expected_attached) : std::nullopt,
    };
  }
  case link::SceneOperation::attach_carried_object: {
    const auto &operation = Required(request.operation_as_attach_carried_object(), "operation");
    std::optional<core::CarriedObjectGraspLostBoundDTO> bound;
    if (const auto *value = operation.grasp_lost_bound(); value != nullptr)
      // Positivity is the scene owner's attach rule.
      bound = core::CarriedObjectGraspLostBoundDTO{
          Number(value->translation_m(), "grasp-lost translation_m"),
          Number(value->rotation_rad(), "grasp-lost rotation_rad")};
    std::optional<core::GraspLostResponseDTO> response;
    if (const auto *value = operation.on_grasp_lost(); value != nullptr) {
      response = core::GraspLostResponseDTO{
          value->raise_alarm(), value->stop_motion(),
          OptionalText(value->set_key(), "on_grasp_lost.set_key"), value->detach()};
      codec::CheckGraspLostResponse(*response);
    }
    return core::AttachCarriedObjectRequestDTO{
        core::CarriedObjectAttachmentId(
            Text(operation.carried_object_attachment_id(), "carried_object_attachment_id")),
        core::SceneResourceId(Text(operation.scene_resource_id(), "scene_resource_id")),
        core::ControllableComponentId(
            Text(operation.controllable_component_id(), "controllable_component_id")),
        core::CommandTargetId(Text(operation.command_target_id(), "command_target_id")),
        core::FrameRoleId(Text(operation.frame_role_id(), "frame_role_id")),
        StrongArray<core::CollisionBodyRoleId>(operation.touch_body_roles(), "touch_body_roles"),
        StrongArray<core::ComponentAttachmentRevision>(
            operation.expected_component_attachment_revisions(),
            "expected_component_attachment_revisions"),
        std::move(bound),
        std::move(response),
        operation.carrier_component_id() == nullptr
            ? std::nullopt
            : std::optional(core::ControllableComponentId(
                  Text(operation.carrier_component_id(), "carrier_component_id"))),
    };
  }
  case link::SceneOperation::detach_carried_object: {
    const auto &operation = Required(request.operation_as_detach_carried_object(), "operation");
    return core::DetachCarriedObjectRequestDTO{
        core::CarriedObjectAttachmentId(
            Text(operation.carried_object_attachment_id(), "carried_object_attachment_id")),
        core::CarriedObjectAttachmentRevision(
            Text(operation.expected_carried_object_attachment_revision(),
                 "expected_carried_object_attachment_revision")),
        Pose(operation.pose()),
        Frame(operation.frame_ref_type(), operation.frame_ref()),
    };
  }
  case link::SceneOperation::detach_carried_object_at_current_pose: {
    const auto &operation =
        Required(request.operation_as_detach_carried_object_at_current_pose(), "operation");
    return core::DetachCarriedObjectAtCurrentPoseRequestDTO{
        core::CarriedObjectAttachmentId(
            Text(operation.carried_object_attachment_id(), "carried_object_attachment_id")),
        core::CarriedObjectAttachmentRevision(
            Text(operation.expected_carried_object_attachment_revision(),
                 "expected_carried_object_attachment_revision")),
        core::SceneResourceId(
            Text(operation.expected_scene_resource_id(), "expected_scene_resource_id")),
        core::ControllableComponentId(Text(operation.expected_controllable_component_id(),
                                           "expected_controllable_component_id")),
        core::CommandTargetId(
            Text(operation.expected_command_target_id(), "expected_command_target_id")),
    };
  }
  case link::SceneOperation::replace_observed_set: {
    const auto &operation =
        Required(request.operation_as_replace_observed_set(), "operation");
    const auto &objects = Required(operation.objects(), "objects");
    if (objects.size() > core::kMaximumObservedSetObjects)
      Fail("objects", core::ProblemKind::too_large);
    core::ReplaceObservedSetRequestDTO result{
        core::ControllableComponentId(
            Text(operation.perception_component_id(), "perception_component_id")),
        Unsigned(operation.observation(), "observation"),
        {},
    };
    result.objects.reserve(objects.size());
    for (const auto *row : objects) {
      const auto &object = Required(row, "objects");
      result.objects.push_back(core::ObservedObjectDTO{
          core::SceneResourceId(Text(object.scene_resource_id(), "scene_resource_id")),
          Pose(object.pose_in_cell()),
          object.mesh_index().value_or(0U),
      });
    }
    return result;
  }
  case link::SceneOperation::set_collision_policy: {
    const auto &operation = Required(request.operation_as_set_collision_policy(), "operation");
    const auto &expected = Required(operation.expected_configured_policy_revision(),
                                    "expected_configured_policy_revision");
    return core::SetCollisionPolicyRequestDTO{
        Policy(operation.configured_policy()),
        core::CollisionPolicyRevision{
            Unsigned(expected.revision_id(), "expected policy revision_id"),
            Text(expected.content_hash(), "expected policy content_hash"),
        },
    };
  }
  default:
    Fail("operation.kind", core::ProblemKind::unsupported);
  }
}

core::ProjectionRevisionDTO Projection(const link::ProjectionRevision *value) {
  const auto &projection = Required(value, "expected_projection_revision");
  const auto &scene = Required(projection.scene_revision(), "scene_revision");
  core::ProjectionRevisionDTO result{
      core::RetainedBundleId(Text(projection.retained_bundle_id(), "retained_bundle_id")),
      core::GraphRevision(Text(projection.graph_revision(), "graph_revision")),
      core::SceneRevision{
          core::SceneId(Text(scene.scene_id(), "scene_id")),
          Unsigned(scene.revision_id(), "revision_id"),
          core::ContentDigest(Text(scene.content_hash(), "content_hash")),
      },
  };
  if (!result.valid()) Fail("projection_revision", core::ProblemKind::invalid_value);
  return result;
}

core::ProgramCycleStatusDTO CycleStatus(const link::ProgramCycleStatus *value) {
  const auto &status = Required(value, "program_cycle_status");
  const auto optional_unsigned = [](const flatbuffers::Optional<std::uint64_t> member,
                                    const std::string_view label) {
    return member.has_value() ? std::optional{Unsigned(*member, label)}
                              : std::optional<std::uint64_t>{};
  };
  const auto state = codec::CheckedProgramCycleState(link::EnumNameProgramCycleState(status.state()));
  core::ProgramCycleStatusDTO result;
  result.cycle_generation = Unsigned(status.cycle_generation(), "cycle_generation");
  result.state = state;
  if (const auto run = optional_unsigned(status.program_run_id(), "program_run_id"))
    result.program_run_id = core::ProgramRunNumber(*run);
  if (const auto claim =
          optional_unsigned(status.cycle_claim_generation(), "cycle_claim_generation"))
    result.cycle_claim_generation = core::CellAdmissionClaimGeneration(*claim);
  if (const auto *reference = status.terminal_or_settlement_reference(); reference != nullptr)
    result.terminal_or_settlement_reference =
        core::ContentDigest(Text(reference, "terminal_or_settlement_reference"));
  if (const auto *reset = status.accepted_reset(); reset != nullptr) {
    core::AcceptedProgramResetDTO accepted{
        codec::CheckedRequestKey(Text(reset->request_key(), "request_key"), "request_key"),
        core::ContentDigest(Text(reset->request_payload_digest(), "request_payload_digest")),
        reset->reload_initial_scene(), reset->reset_robot_position(), std::nullopt};
    if (const auto claim =
            optional_unsigned(reset->reset_claim_generation(), "reset_claim_generation"))
      accepted.reset_claim_generation = core::CellAdmissionClaimGeneration(*claim);
    result.accepted_reset = std::move(accepted);
  }
  return result;
}

/// The two Reset shapes, told apart by `reset_claim` (the JSON form's exact
/// member counts: idle 3, run 4).
core::ProgramResetSceneAuthorizationDTO
ResetAuthorization(const link::ProgramResetSceneAuthorization &value) {
  if (const auto *reset = value.reset_claim(); reset != nullptr) {
    if (!value.cycle_generation().has_value() || value.cycle_claim_generation().has_value() ||
        value.program_run_id().has_value() || value.terminal_or_settlement_reference() != nullptr)
      Fail("reset_scene_authorization", core::ProblemKind::unknown_member);
    core::ProgramResetSceneAuthorizationDTO result{
        core::ProgramRunNumber(0U), core::CellAdmissionClaimGeneration(0U), core::ContentDigest(""),
        core::ProgramResetClaimSceneAuthorizationDTO{
            Unsigned(*value.cycle_generation(), "cycle_generation"),
            codec::CheckedRequestKey(Text(reset->request_key(), "request_key"), "request_key"),
            core::ContentDigest(Text(reset->request_payload_digest(), "request_payload_digest")),
            core::CellAdmissionClaimGeneration(
                Unsigned(reset->reset_claim_generation(), "reset_claim_generation"))},
        CycleStatus(value.program_cycle_status())};
    codec::CheckProgramResetSceneAuthorization(result);
    return result;
  }
  if (value.cycle_generation().has_value() || !value.cycle_claim_generation().has_value() ||
      !value.program_run_id().has_value() || value.terminal_or_settlement_reference() == nullptr)
    Fail("reset_scene_authorization", core::ProblemKind::unknown_member);
  core::ProgramResetSceneAuthorizationDTO result{
      core::ProgramRunNumber(Unsigned(*value.program_run_id(), "program_run_id")),
      core::CellAdmissionClaimGeneration(
          Unsigned(*value.cycle_claim_generation(), "cycle_claim_generation")),
      core::ContentDigest(
          Text(value.terminal_or_settlement_reference(), "terminal_or_settlement_reference")),
      std::nullopt,
      CycleStatus(value.program_cycle_status()),
  };
  codec::CheckProgramResetSceneAuthorization(result);
  return result;
}

core::ProgramNodeAdmissionEvidenceDTO NodeEvidence(const link::ProgramNodeEvidence &value) {
  return {core::ProgramRunNumber(Unsigned(value.program_run_id(), "Program run")),
          core::CellAdmissionClaimGeneration(
              Unsigned(value.parent_program_cycle_claim_generation(), "parent claim")),
          Text(value.node_instance_id(), "node instance"),
          core::NodeAttemptNumber(Unsigned(value.node_attempt_id(), "node attempt")),
          Text(value.owner_api(), "owner API")};
}

} // namespace

core::SceneTransactionRequestDTO
DecodeSceneTransactionRequest(const link::SceneTransactionRequest &request) {
  std::optional<core::AdmissionGeneration> expected_admission_generation;
  if (const auto generation = request.expected_admission_generation(); generation.has_value())
    expected_admission_generation =
        core::AdmissionGeneration(Unsigned(*generation, "expected_admission_generation"));
  std::optional<core::ProgramResetSceneAuthorizationDTO> program_reset_scene_authorization;
  if (const auto *authorization = request.program_reset_scene_authorization();
      authorization != nullptr)
    program_reset_scene_authorization = ResetAuthorization(*authorization);
  const auto &attribution = Required(request.attribution(), "attribution");
  core::SceneTransactionRequestDTO result{
      {},
      codec::CheckedAttribution(link::EnumNameAttributionTransport(attribution.transport()),
                                link::EnumNameAttributionAssurance(attribution.assurance()),
                                OptionalText(attribution.principal_id(), "principal_id"),
                                OptionalText(attribution.client_address(), "client_address")),
      Projection(request.expected_projection_revision()),
      Operation(request),
      expected_admission_generation,
      std::move(program_reset_scene_authorization),
      request.program_node_evidence() == nullptr
          ? std::nullopt
          : std::optional{NodeEvidence(*request.program_node_evidence())},
  };
  const auto &context = Required(request.request_context(), "request_context");
  if (const auto *request_id = context.request_id(); request_id != nullptr) {
    auto text = Text(request_id, "request_id");
    codec::CheckRequestId(text);
    result.request_id = std::move(text);
  }
  if (const auto transport = context.transport(); transport.has_value()) {
    std::string text(link::EnumNameRequestContextTransport(*transport));
    codec::CheckRequestTransport(text);
    result.request_transport = std::move(text);
  }
  result.request_context = {
      codec::CheckedRequestKey(Text(context.request_key(), "request_key"), "request_key"),
      Text(context.source_label(), "source_label"),
  };
  codec::CheckRequest(result);
  return result;
}

} // namespace manyforge::headless::detail
