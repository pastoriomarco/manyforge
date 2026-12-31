#include "manyforge_program_engine/scene_preparation.hpp"

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <set>
#include <utility>
#include <variant>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;

using link::schema_json::FindMember;
[[nodiscard]] const Object *ObjectMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}
/// The text member `name` as a view into `object`; empty when absent.
[[nodiscard]] std::string_view TextView(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? std::string_view(value->as_string()) : std::string_view();
}
[[nodiscard]] CanonicalValue Str(const std::string_view text) { return CanonicalValue(std::string(text)); }
[[nodiscard]] std::string_view TextOf(const flatbuffers::String *text) {
  return text != nullptr ? std::string_view(text->c_str(), text->size()) : std::string_view();
}
[[nodiscard]] std::string Canonical(const CanonicalValue &value) {
  return content_identity::canonical_json(value);
}
[[nodiscard]] bool Same(const CanonicalValue &a, const CanonicalValue &b) { return Canonical(a) == Canonical(b); }

/// The preparation's failure: the reason the census gives the site and, when
/// a refusal caused it, that refusal whole as the typed cause (C18).
[[nodiscard]] TypedError Failure(const ErrorReason reason, const link::LinkError *cause = nullptr) {
  return TypedError::Make(codes::kProgramScenePreparationFailed, reason,
                          ErrorParts{.producer = kEngineProducer, .cause = cause});
}

[[nodiscard]] TypedError Stale(const ErrorReason reason) {
  return TypedError::Make(codes::kProgramRunAppliedSelectionStale, reason);
}

/// A refusal or error as the schema's LinkError JSON form (the whole typed
/// error: code, reason, details, producer, cause, outside text), for the P1
/// clear outcome's `error`.
[[nodiscard]] CanonicalValue ErrorJson(const link::LinkError &error) {
  return link::schema_json::ToCanonicalValue(
      reinterpret_cast<const flatbuffers::Table *>(&error), link::schema_json::TableIndex("LinkError"));
}

/// The same error as its ErrorCause JSON form: a cause has no cause
/// (OD-511 (d)), for the P1 clear outcome's `cause`.
[[nodiscard]] CanonicalValue ErrorCauseJson(const link::LinkError &error) {
  CanonicalValue::Object members = ErrorJson(error).as_object();
  std::erase_if(members, [](const auto &member) { return member.first == "cause"; });
  return CanonicalValue(std::move(members));
}

/// F8's admission generation as the reply shows it (null before F8).
[[nodiscard]] CanonicalValue Generation(const std::optional<std::uint64_t> generation) {
  return generation.has_value() ? IntegerValue(static_cast<std::int64_t>(*generation)) : CanonicalValue();
}

[[nodiscard]] bool ComponentFrame(const SceneAddObject &operation) {
  return std::holds_alternative<SceneCommitComponentFrame>(operation.frame_ref);
}

// --- The typed requests (their `*In` views, built at the send). -----------

// The reads' empty commands.
const link::ManagerAppliedSelectionCommandIn kSelectionCommand{};
const link::ManagerAppliedStatusCommandIn kAppliedStatusCommand{};
const link::ManagerCommittedActivationCommandIn kActivationCommand{};
const link::ManagerManagerStatusCommandIn kManagerStatusCommand{};
const link::SceneSceneOwnerReadCommandIn kOwnerReadCommand{};

[[nodiscard]] bool Unsigned(const CanonicalValue *value, std::uint64_t &into) {
  if (value == nullptr || !value->is_number() || value->as_number() < 0.0)
    return false;
  into = static_cast<std::uint64_t>(value->as_number());
  return true;
}
/// An omittable or nullable count: nullopt when absent or null.
[[nodiscard]] std::optional<std::uint64_t> OptionalUnsigned(const Object &object, const std::string_view name) {
  std::uint64_t value = 0U;
  return Unsigned(FindMember(object, name), value) ? std::optional<std::uint64_t>(value) : std::nullopt;
}
[[nodiscard]] std::optional<std::string_view> OptionalText(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? std::optional<std::string_view>(value->as_string()) : std::nullopt;
}
[[nodiscard]] bool RequiredText(const Object &object, const std::string_view name, std::string_view &into) {
  const auto value = OptionalText(object, name);
  if (!value.has_value())
    return false;
  into = *value;
  return true;
}

/// One scene operation's `*In` views (SceneOperation), over the typed
/// operation's own data (the queued commit's, S2-HANDBACK-W2 item 10):
/// valid while the operation is unchanged; lives for the Send call.
class OperationWire {
 public:
  explicit OperationWire(const SceneCommitOperation &operation) {
    std::visit([this](const auto &arm) { Read(arm); }, operation);
  }
  OperationWire(const OperationWire &) = delete;
  OperationWire &operator=(const OperationWire &) = delete;

  [[nodiscard]] link::UnionIn<link::SceneOperation> value() const noexcept { return value_; }

 private:
  void Read(const SceneAddObject &operation) {
    value_ = {link::SceneOperation::add_object, &add_};
    Placed(operation, add_);
  }
  void Read(const SceneUpsertObject &operation) {
    value_ = {link::SceneOperation::upsert_object, &upsert_};
    Placed(operation, upsert_);
  }
  void Read(const SceneRemoveObject &operation) {
    value_ = {link::SceneOperation::remove_object, &remove_};
    remove_.scene_resource_id = operation.scene_resource_id;
  }
  void Read(const SceneDetachCarriedObject &operation) {
    value_ = {link::SceneOperation::detach_carried_object, &detach_};
    detach_.carried_object_attachment_id = operation.carried_object_attachment_id;
    detach_.expected_carried_object_attachment_revision = operation.expected_carried_object_attachment_revision;
    detach_.frame_ref = Frame(operation.frame_ref);
    detach_.pose = Pose(operation.pose);
  }
  void Read(const SceneDetachCarriedObjectAtCurrentPose &operation) {
    value_ = {link::SceneOperation::detach_carried_object_at_current_pose, &detach_at_current_pose_};
    auto &in = detach_at_current_pose_;
    in.carried_object_attachment_id = operation.carried_object_attachment_id;
    in.expected_carried_object_attachment_revision = operation.expected_carried_object_attachment_revision;
    in.expected_command_target_id = operation.expected_command_target_id;
    in.expected_controllable_component_id = operation.expected_controllable_component_id;
    in.expected_scene_resource_id = operation.expected_scene_resource_id;
  }
  template <class In>
  void Placed(const SceneAddObject &operation, In &in) {
    in.scene_resource_id = operation.scene_resource_id;
    in.frame_ref = Frame(operation.frame_ref);
    in.pose = Pose(operation.pose);
    in.shape = Shape(operation.shape);
    in.mass_kg = operation.mass_kg;
  }
  [[nodiscard]] const link::PoseIn *Pose(const intent::Pose &pose) {
    position_.x_m = pose.position_m.x_m;
    position_.y_m = pose.position_m.y_m;
    position_.z_m = pose.position_m.z_m;
    orientation_.w = pose.orientation.w;
    orientation_.x = pose.orientation.x;
    orientation_.y = pose.orientation.y;
    orientation_.z = pose.orientation.z;
    pose_.orientation = &orientation_;
    pose_.position_m = &position_;
    return &pose_;
  }
  [[nodiscard]] link::UnionIn<link::SceneTransactionFrameRef> Frame(const SceneCommitFrame &frame) {
    using U = link::SceneTransactionFrameRef;
    if (const auto *cell = std::get_if<SceneCommitCellFrame>(&frame)) {
      cell_frame_.cell_id = cell->cell_id;
      return {U::cell_frame, &cell_frame_};
    }
    if (const auto *component = std::get_if<SceneCommitComponentFrame>(&frame)) {
      component_frame_.controllable_component_id = component->controllable_component_id;
      component_frame_.frame_role_id = component->frame_role_id;
      component_frame_.model_instance_id = component->model_instance_id;
      return {U::component_frame, &component_frame_};
    }
    scene_resource_.scene_resource_id = std::get<SceneCommitResourceFrame>(frame).scene_resource_id;
    return {U::scene_resource, &scene_resource_};
  }
  [[nodiscard]] link::UnionIn<link::RequestCollisionShape> Shape(const SceneCommitShape &shape) {
    using U = link::RequestCollisionShape;
    const auto triple = [this](const intent::PositionM &value) {
      dimensions_.x_m = value.x_m;
      dimensions_.y_m = value.y_m;
      dimensions_.z_m = value.z_m;
      return &dimensions_;
    };
    if (const auto *box = std::get_if<SceneCommitBox>(&shape)) {
      box_.box_dimensions_m = triple(box->box_dimensions_m);
      return {U::box, &box_};
    }
    if (const auto *sphere = std::get_if<SceneCommitSphere>(&shape)) {
      sphere_.sphere_radius_m = sphere->sphere_radius_m;
      return {U::sphere, &sphere_};
    }
    if (const auto *cylinder = std::get_if<SceneCommitCylinder>(&shape)) {
      cylinder_.cylinder_height_m = cylinder->cylinder_height_m;
      cylinder_.cylinder_radius_m = cylinder->cylinder_radius_m;
      return {U::cylinder, &cylinder_};
    }
    // A mesh without its digest: the Manager fills it.
    const auto &mesh = std::get<SceneCommitMesh>(shape);
    mesh_.mesh_resource_uri = mesh.mesh_resource_uri;
    mesh_.mesh_scale = triple(mesh.mesh_scale);
    return {U::mesh, &mesh_};
  }

  link::PositionMIn position_;
  link::QuaternionIn orientation_;
  link::PoseIn pose_;
  link::PositionMIn dimensions_;
  link::BoxShapeIn box_;
  link::SphereShapeIn sphere_;
  link::CylinderShapeIn cylinder_;
  link::RequestMeshShapeIn mesh_;
  link::CellFrameRefIn cell_frame_;
  link::ComponentFrameRefIn component_frame_;
  link::SceneResourceFrameRefIn scene_resource_;
  link::AddObjectOperationIn add_;
  link::UpsertObjectOperationIn upsert_;
  link::RemoveObjectOperationIn remove_;
  link::DetachCarriedObjectOperationIn detach_;
  link::DetachCarriedObjectAtCurrentPoseOperationIn detach_at_current_pose_;
  link::UnionIn<link::SceneOperation> value_;
};

/// The `*In` views of a projection revision; lives for the Send call.
class RevisionWire {
 public:
  template <class Revision>
  explicit RevisionWire(const Revision &revision)
      : scene_{revision.content_hash, revision.revision_id, revision.scene_id, {}},
        projection_{revision.graph_revision, revision.retained_bundle_id, &scene_, {}} {}
  RevisionWire(const RevisionWire &) = delete;
  RevisionWire &operator=(const RevisionWire &) = delete;
  [[nodiscard]] const link::ProjectionRevisionIn *in() const noexcept { return &projection_; }

 private:
  link::SceneRevisionIn scene_;
  link::ProjectionRevisionIn projection_;
};

/// The `*In` views of a Reset's `program_reset_scene_authorization`
/// (OD-139; its two shapes, the cycle owner's object); lives for the Send
/// call.
class AuthorizationWire {
 public:
  AuthorizationWire() = default;
  AuthorizationWire(const AuthorizationWire &) = delete;
  AuthorizationWire &operator=(const AuthorizationWire &) = delete;

  /// False when it lacks a member the schema requires (an engine defect).
  [[nodiscard]] bool Read(const Object &authorization) {
    authorization_.cycle_generation = OptionalUnsigned(authorization, "cycle_generation");
    authorization_.cycle_claim_generation = OptionalUnsigned(authorization, "cycle_claim_generation");
    authorization_.program_run_id = OptionalUnsigned(authorization, "program_run_id");
    authorization_.terminal_or_settlement_reference =
        OptionalText(authorization, "terminal_or_settlement_reference");
    if (const Object *claim = ObjectMember(authorization, "reset_claim")) {
      authorization_.reset_claim = &claim_;
      if (!RequiredText(*claim, "request_key", claim_.request_key) ||
          !RequiredText(*claim, "request_payload_digest", claim_.request_payload_digest) ||
          !Unsigned(FindMember(*claim, "reset_claim_generation"), claim_.reset_claim_generation))
        return false;
    }
    const Object *status = ObjectMember(authorization, "program_cycle_status");
    authorization_.program_cycle_status = &status_;
    return status != nullptr && Status(*status);
  }
  [[nodiscard]] const link::ProgramResetSceneAuthorizationIn *in() const noexcept { return &authorization_; }

 private:
  [[nodiscard]] bool Status(const Object &status) {
    status_.program_run_id = OptionalUnsigned(status, "program_run_id");
    status_.cycle_claim_generation = OptionalUnsigned(status, "cycle_claim_generation");
    status_.terminal_or_settlement_reference = OptionalText(status, "terminal_or_settlement_reference");
    if (const Object *reset = ObjectMember(status, "accepted_reset")) {
      status_.accepted_reset = &accepted_;
      const CanonicalValue *reload = FindMember(*reset, "reload_initial_scene");
      const CanonicalValue *position = FindMember(*reset, "reset_robot_position");
      if (!RequiredText(*reset, "request_key", accepted_.request_key) ||
          !RequiredText(*reset, "request_payload_digest", accepted_.request_payload_digest) || reload == nullptr ||
          !reload->is_bool() || position == nullptr || !position->is_bool())
        return false;
      accepted_.reload_initial_scene = reload->as_bool();
      accepted_.reset_robot_position = position->as_bool();
      accepted_.reset_claim_generation = OptionalUnsigned(*reset, "reset_claim_generation");
    }
    const std::string_view state = TextView(status, "state");
    for (const link::ProgramCycleState value : link::EnumValuesProgramCycleState())
      if (state == link::EnumNameProgramCycleState(value)) {
        status_.state = value;
        return Unsigned(FindMember(status, "cycle_generation"), status_.cycle_generation);
      }
    return false;
  }

  link::AcceptedProgramResetIn accepted_;
  link::ProgramCycleStatusIn status_;
  link::ResetClaimIdentityIn claim_;
  link::ProgramResetSceneAuthorizationIn authorization_;
};

/// A projection revision copied from its verified table.
template <class Revision>
[[nodiscard]] Revision RevisionOf(const link::ProjectionRevision &revision) {
  const auto *scene = revision.scene_revision();
  return {std::string(TextOf(revision.graph_revision())), std::string(TextOf(revision.retained_bundle_id())),
          std::string(TextOf(scene->content_hash())), scene->revision_id(), std::string(TextOf(scene->scene_id()))};
}

/// The value table of a result this job reads; null for any other arm.
[[nodiscard]] const void *ValueOf(const link::L2ResultFrame &result) {
  switch (result.value_type()) {
    case link::L2Result::manager_applied_selection:
      return result.value_as_manager_applied_selection()->value();
    case link::L2Result::manager_applied_program:
      return result.value_as_manager_applied_program()->value();
    case link::L2Result::manager_applied_binding:
      return result.value_as_manager_applied_binding()->value();
    case link::L2Result::manager_applied_status:
      return result.value_as_manager_applied_status()->value();
    case link::L2Result::manager_committed_activation:
      return result.value_as_manager_committed_activation()->value();
    case link::L2Result::manager_manager_status:
      return result.value_as_manager_manager_status()->value();
    case link::L2Result::scene_scene_owner_read:
      return result.value_as_scene_scene_owner_read();
    case link::L2Result::scene_scene_commit:
      return result.value_as_scene_scene_commit();
    default:
      return nullptr;
  }
}

/// `table` (schema table `name`) as today's JSON: a JSON edge (the proof's
/// identity and the reply), owed until the reply is typed.
[[nodiscard]] Object JsonEdge(const void *table, const std::string_view name) {
  return link::schema_json::ToCanonicalValue(static_cast<const flatbuffers::Table *>(table),
                                             link::schema_json::TableIndex(name))
      .as_object();
}

/// A count as the schema's JSON writer spells it (a number up to 2^53 - 1,
/// else its decimal text), to compare with a count the caller holds as JSON.
[[nodiscard]] CanonicalValue CountJson(const std::uint64_t count) {
  return count <= 9'007'199'254'740'991ULL ? CanonicalValue(static_cast<double>(count))
                                           : CanonicalValue(std::to_string(count));
}

/// The canonical empty Scene of the expected publication
/// (ManagerStatusProjection: status.active {canonical_empty, publication}).
[[nodiscard]] bool CanonicalEmptyAt(const link::ManagerStatusProjection *status,
                                    const std::optional<CanonicalValue> &publication_generation) {
  const auto *active = status != nullptr ? status->status()->active() : nullptr;
  return active != nullptr && active->canonical_empty() && publication_generation.has_value() &&
         Same(CountJson(active->publication()->publication_generation()), *publication_generation);
}

// --- The digest edge (`_desired_scene_digest`). ------------------------------
// The desired-scene digest is an identity over the canonical JSON (RFC 8785)
// of the initial scene's operations, as the runner wrote them. This is the
// one place a typed operation becomes JSON: member names and values exactly
// as before the operations were typed (the members' order is free: RFC 8785
// sorts them). Used by DesiredDigest only.

[[nodiscard]] CanonicalValue XyzJson(const intent::PositionM &value) {
  return CanonicalValue(Object{{"x_m", CanonicalValue(value.x_m)},
                               {"y_m", CanonicalValue(value.y_m)},
                               {"z_m", CanonicalValue(value.z_m)}});
}

[[nodiscard]] CanonicalValue ShapeJson(const SceneCommitShape &shape) {
  if (const auto *box = std::get_if<SceneCommitBox>(&shape))
    return CanonicalValue(Object{{"type", Str("box")}, {"box_dimensions_m", XyzJson(box->box_dimensions_m)}});
  if (const auto *sphere = std::get_if<SceneCommitSphere>(&shape))
    return CanonicalValue(Object{{"type", Str("sphere")}, {"sphere_radius_m", CanonicalValue(sphere->sphere_radius_m)}});
  if (const auto *cylinder = std::get_if<SceneCommitCylinder>(&shape))
    return CanonicalValue(Object{{"type", Str("cylinder")},
                                 {"cylinder_radius_m", CanonicalValue(cylinder->cylinder_radius_m)},
                                 {"cylinder_height_m", CanonicalValue(cylinder->cylinder_height_m)}});
  const auto &mesh = std::get<SceneCommitMesh>(shape);
  return CanonicalValue(Object{{"type", Str("mesh")},
                               {"mesh_resource_uri", Str(mesh.mesh_resource_uri)},
                               {"mesh_scale", XyzJson(mesh.mesh_scale)}});
}

[[nodiscard]] CanonicalValue PoseJson(const intent::Pose &pose) {
  return CanonicalValue(Object{{"position_m", XyzJson(pose.position_m)},
                               {"orientation", CanonicalValue(Object{{"x", CanonicalValue(pose.orientation.x)},
                                                                     {"y", CanonicalValue(pose.orientation.y)},
                                                                     {"z", CanonicalValue(pose.orientation.z)},
                                                                     {"w", CanonicalValue(pose.orientation.w)}})}});
}

[[nodiscard]] CanonicalValue FrameJson(const SceneCommitFrame &frame) {
  if (const auto *cell = std::get_if<SceneCommitCellFrame>(&frame))
    return CanonicalValue(Object{{"kind", Str("cell_frame")}, {"cell_id", Str(cell->cell_id)}});
  if (const auto *component = std::get_if<SceneCommitComponentFrame>(&frame))
    return CanonicalValue(Object{{"kind", Str("component_frame")},
                                 {"controllable_component_id", Str(component->controllable_component_id)},
                                 {"model_instance_id", Str(component->model_instance_id)},
                                 {"frame_role_id", Str(component->frame_role_id)}});
  return CanonicalValue(Object{{"kind", Str("scene_resource")},
                               {"scene_resource_id", Str(std::get<SceneCommitResourceFrame>(frame).scene_resource_id)}});
}

/// An initial-scene operation as the digest's JSON.
[[nodiscard]] CanonicalValue OperationJson(const SceneAddObject &operation) {
  Object json{{"kind", Str("add_object")},
              {"scene_resource_id", Str(operation.scene_resource_id)},
              {"shape", ShapeJson(operation.shape)},
              {"pose", PoseJson(operation.pose)},
              {"frame_ref", FrameJson(operation.frame_ref)}};
  if (operation.mass_kg.has_value())
    json.emplace_back("mass_kg", CanonicalValue(*operation.mass_kg));
  return CanonicalValue(std::move(json));
}

/// A verified collision shape (l2.fbs CollisionShape) as the request's
/// shape: a mesh without its content digest (resolved content, not intent);
/// nullopt for no arm (NONE: a malformed read).
[[nodiscard]] std::optional<SceneCommitShape> ShapeOf(const link::CollisionShape type, const void *value) {
  const auto xyz = [](const link::PositionM *p) { return intent::PositionM{p->x_m(), p->y_m(), p->z_m()}; };
  switch (type) {
    case link::CollisionShape::box:
      return SceneCommitBox{xyz(static_cast<const link::BoxShape *>(value)->box_dimensions_m())};
    case link::CollisionShape::sphere:
      return SceneCommitSphere{static_cast<const link::SphereShape *>(value)->sphere_radius_m()};
    case link::CollisionShape::cylinder: {
      const auto *cylinder = static_cast<const link::CylinderShape *>(value);
      return SceneCommitCylinder{cylinder->cylinder_height_m(), cylinder->cylinder_radius_m()};
    }
    case link::CollisionShape::mesh: {
      const auto *mesh = static_cast<const link::MeshShape *>(value);
      return SceneCommitMesh{std::string(TextOf(mesh->mesh_resource_uri())), xyz(mesh->mesh_scale())};
    }
    default:
      return std::nullopt;
  }
}

[[nodiscard]] intent::Pose PoseOf(const link::Pose &pose) {
  const link::Quaternion &q = *pose.orientation();
  const link::PositionM &p = *pose.position_m();
  return intent::Pose{{q.w(), q.x(), q.y(), q.z()}, {p.x_m(), p.y_m(), p.z_m()}};
}

/// The object an operation names, for the clear's result (none for a
/// detach at the current pose, which names only its expected object).
[[nodiscard]] std::string ResourceIdOf(const SceneCommitOperation &operation) {
  if (const auto *add = std::get_if<SceneAddObject>(&operation))
    return add->scene_resource_id;
  if (const auto *upsert = std::get_if<SceneUpsertObject>(&operation))
    return upsert->scene_resource_id;
  if (const auto *remove = std::get_if<SceneRemoveObject>(&operation))
    return remove->scene_resource_id;
  if (const auto *detach = std::get_if<SceneDetachCarriedObject>(&operation))
    return detach->scene_resource_id;
  return std::string();
}

}  // namespace

ScenePreparation::ScenePreparation(OwnerRequests &requests, const EventLoop &loop, RunnerKeyMinter &keys,
                                   SceneTargetSource &targets, ScenePreparationSink &sink, Options options,
                                   const RunId context_run)
    : requests_(requests), loop_(loop), keys_(keys), targets_(targets), sink_(sink),
      options_(std::move(options)), run_(context_run) {}

ScenePreparation::~ScenePreparation() = default;

void ScenePreparation::Start() {
  sink_.OnSceneStep("preparing_scene");
  if (options_.mode == Mode::kClear) {
    if (options_.expected_record_digest.has_value())
      Send(ManagerRead(link::L2Request::manager_applied_status, &kAppliedStatusCommand), Await::kClearStatus);
    else
      Send(ManagerRead(link::L2Request::manager_manager_status, &kManagerStatusCommand), Await::kClearStatus);
    return;
  }
  Send(ManagerRead(link::L2Request::manager_applied_selection, &kSelectionCommand), Await::kApplied);
}

void ScenePreparation::Send(const OutgoingRequest &request, const Await then) {
  auto sent = requests_.Send(run_, request, *this);
  if (const auto *refused = std::get_if<TypedError>(&sent)) {
    Fail(Failure(ErrorReason::owner_refused, &refused->error()));
    return;
  }
  pending_ = std::get<RequestRef>(sent);
  await_ = then;
}

void ScenePreparation::ReadScene(const Await then) {
  OutgoingRequest request;
  request.frame = OutgoingRequest::L2{link::L2ElementIn{}, {link::L2Request::scene_scene_owner_read, &kOwnerReadCommand}};
  Send(request, then);
}

std::optional<std::uint64_t> ScenePreparation::AdmissionGeneration() const {
  const KeptFact *kept = loop_.LatestFact(CellFactKey());
  const auto *cell = kept != nullptr ? kept->as<link::CellValue>() : nullptr;
  if (cell == nullptr)
    return std::nullopt;
  return cell->admission_generation();
}

link::L2Result ScenePreparation::Expected(const Await was) const {
  switch (was) {
    case Await::kApplied:
    case Await::kAppliedAgain:
      return link::L2Result::manager_applied_selection;
    case Await::kAppliedProgram:
      return link::L2Result::manager_applied_program;
    case Await::kAppliedBinding:
      return link::L2Result::manager_applied_binding;
    case Await::kView:
    case Await::kViewAfterDetach:
    case Await::kViewAfterWait:
    case Await::kVerifyBuild:
    case Await::kVerifyRead:
    case Await::kClearViewAfterCommit:
      return link::L2Result::scene_scene_owner_read;
    case Await::kCommit:
      return link::L2Result::scene_scene_commit;
    case Await::kClearStatus:
      return options_.expected_record_digest.has_value() ? link::L2Result::manager_applied_status
                                                         : link::L2Result::manager_manager_status;
    case Await::kClearActivation:
      return link::L2Result::manager_committed_activation;
    case Await::kClearCurrent:
      return committed_activation_.has_value() ? link::L2Result::manager_committed_activation
                                               : link::L2Result::manager_manager_status;
    case Await::kNone:
    case Await::kAuthoring:
      break;
  }
  return link::L2Result::NONE;
}

// ---------------------------------------------------------------------------
// The scene view (`_read_view`) and the comparisons.
// ---------------------------------------------------------------------------

std::variant<ScenePreparation::View, TypedError> ScenePreparation::ViewOf(
    const link::SceneSceneOwnerReadResult *reply) const {
  if (reply == nullptr)
    return Failure(ErrorReason::owner_read_malformed);
  const link::ProjectionRevision &active = *reply->projection_revision();
  const link::LogicalSceneSnapshot &snapshot = *reply->logical_scene();
  if (TextOf(active.retained_bundle_id()) != target_.capture.retained_bundle_id ||
      TextOf(active.graph_revision()) != target_.capture.graph_revision)
    return Failure(ErrorReason::deployment_mismatch);
  View view;
  view.revision = RevisionOf<Revision>(active);
  view.projection_revision = JsonEdge(&active, "ProjectionRevision");
  view.cell_id = TextOf(snapshot.cell_id());
  // Ordinary Prepare and run start keep the observed set outside the
  // authored match, removal and proof. A Reset restore includes it.
  const bool keep_observed_set = options_.mode == Mode::kPrepare && !options_.program_reset;
  for (const auto *object : *snapshot.objects()) {
    if (keep_observed_set && object->observed_set() != nullptr)
      continue;
    ViewObject kept;
    kept.provider_evidence = object->provider_evidence() != nullptr;
    const auto *types = object->collision_shapes_type();
    const auto *shapes = object->collision_shapes();
    for (flatbuffers::uoffset_t i = 0U; i < shapes->size(); ++i) {
      auto shape = ShapeOf(types->Get(i), shapes->Get(i));
      if (!shape.has_value())
        return Failure(ErrorReason::owner_read_malformed);
      kept.collision_shapes.push_back(std::move(*shape));
    }
    if (const auto *fixed = object->placement_as_cell_fixed())
      kept.cell_fixed = CellFixed{std::string(TextOf(fixed->cell_id())), PoseOf(*fixed->pose_in_cell())};
    view.objects.emplace(TextOf(object->scene_resource_id()), std::move(kept));
  }
  for (const auto *attachment : *snapshot.carried_object_attachments())
    view.attachments.push_back({std::string(TextOf(attachment->carried_object_attachment_id())),
                                std::string(TextOf(attachment->carried_object_attachment_revision())),
                                std::string(TextOf(attachment->scene_resource_id())),
                                std::string(TextOf(attachment->controllable_component_id())),
                                std::string(TextOf(attachment->command_target_id()))});
  return view;
}

bool ScenePreparation::ObjectMatches(const View &view, const SceneAddObject &operation,
                                     const Compare compare) const {
  // Typed, the same answer as the comparison of their canonical JSON: the
  // strings exactly, the numbers by value (RFC 8785 spells each finite
  // double apart, and -0.0 as 0.0).
  const auto current = view.objects.find(operation.scene_resource_id);
  if (current == view.objects.end())
    return false;
  const ViewObject &object = current->second;
  if (object.provider_evidence && compare == Compare::kAuthored)
    return false;
  if (object.collision_shapes.size() != 1U || object.collision_shapes.front() != operation.shape)
    return false;
  // Component-frame intent is resolved by the owner: always committed again.
  if (!std::holds_alternative<SceneCommitCellFrame>(operation.frame_ref))
    return false;
  return object.cell_fixed.has_value() && object.cell_fixed->cell_id == view.cell_id &&
         (object.provider_evidence || object.cell_fixed->pose_in_cell == operation.pose);
}

bool ScenePreparation::Matches(const View &view, const Compare compare) const {
  if (!view.attachments.empty())
    return false;
  std::vector<std::string_view> ids;
  for (const auto &operation : target_.operations)
    ids.push_back(operation.scene_resource_id);
  std::sort(ids.begin(), ids.end());
  if (!std::equal(ids.begin(), ids.end(), view.objects.begin(), view.objects.end(),
                  [](const std::string_view id, const auto &object) { return id == object.first; }))
    return false;
  return std::all_of(target_.operations.begin(), target_.operations.end(),
                     [&](const SceneAddObject &operation) {
                       return ComponentFrame(operation) || ObjectMatches(view, operation, compare);
                     });
}

Object ScenePreparation::Identity(const View &view) {
  // The prepared scene's identity, not its revision or owner epoch.
  Object identity;
  for (const auto &[name, value] : view.projection_revision)
    if (name != "scene_revision")
      identity.emplace_back(name, value);
  if (const Object *revision = ObjectMember(view.projection_revision, "scene_revision"))
    if (const CanonicalValue *scene = FindMember(*revision, "scene_id"))
      identity.emplace_back("scene_id", *scene);
  return identity;
}

std::string ScenePreparation::DesiredDigest() const {
  // `_desired_scene_digest`, over the canonical JSON spelling (RFC 8785):
  // the digest edge, the operations rendered as their JSON (OperationJson).
  CanonicalValue::Array objects;
  for (const auto &operation : target_.operations)
    objects.push_back(OperationJson(operation));
  const Object document{{"applied_record_digest", Str(target_.capture.applied_record_digest)},
                        {"program_revision", target_.capture.program_revision},
                        {"program_binding_id", Str(target_.capture.program_binding_id)},
                        {"retained_bundle_id", Str(target_.capture.retained_bundle_id)},
                        {"graph_revision", Str(target_.capture.graph_revision)},
                        {"objects", CanonicalValue(std::move(objects))}};
  return content_identity::sha256_digest(Canonical(CanonicalValue(document)));
}

Object ScenePreparation::Proof(const View &view) const {
  return {{"schema_version", Str("manyforge.prepared_program_scene.v1")},
          {"applied_record_digest", Str(target_.capture.applied_record_digest)},
          {"program_revision", target_.capture.program_revision},
          {"program_binding_id", Str(target_.capture.program_binding_id)},
          {"retained_bundle_id", Str(target_.capture.retained_bundle_id)},
          {"graph_revision", Str(target_.capture.graph_revision)},
          {"desired_scene_digest", Str(DesiredDigest())},
          {"scene_identity", CanonicalValue(Identity(view))}};
}

// ---------------------------------------------------------------------------
// The commits (`_commit`).
// ---------------------------------------------------------------------------

void ScenePreparation::Commit(SceneCommitOperation operation) {
  const bool authored = std::holds_alternative<SceneAddObject>(operation) ||
                        std::holds_alternative<SceneUpsertObject>(operation) ||
                        std::holds_alternative<SceneRemoveObject>(operation);
  // Null unless an authored commit without a Reset authorization.
  std::optional<std::uint64_t> admission;
  const bool authorize = authored && options_.reset_authorization.has_value();
  if (authored && !authorize) {
    admission = AdmissionGeneration();
    if (!admission.has_value()) {
      Fail(Failure(ErrorReason::authoring_generation_unknown));
      return;
    }
  }
  const std::string request_key = keys_.Next();
  in_flight_ = std::move(operation);
  // The typed views over the commit's own data, for this Send only.
  const OperationWire wire(*in_flight_);
  AuthorizationWire authorization;
  if (authorize && !authorization.Read(*options_.reset_authorization)) {
    Fail(Failure(ErrorReason::reset_authorization_incomplete));
    return;
  }
  const RevisionWire expected(expected_);
  const link::SceneRequestContextIn context{request_key, "manyforge.behavior.program_scene", std::nullopt,
                                            std::nullopt};
  const link::RequestAttributionIn attribution{link::AttributionAssurance::unverified, std::nullopt,
                                               link::AttributionTransport::http, std::nullopt};
  const link::SceneTransactionRequestIn transaction{&attribution,
                                                    admission,
                                                    expected.in(),
                                                    wire.value(),
                                                    authorize ? authorization.in() : nullptr,
                                                    &context,
                                                    nullptr};
  const link::SceneSceneCommitCommandIn command{&transaction};
  OutgoingRequest request;
  request.frame = OutgoingRequest::L2{link::L2ElementIn{}, {link::L2Request::scene_scene_commit, &command}};
  Send(request, Await::kCommit);
}

void ScenePreparation::Converge() {
  // `prepare_initial_scene`: always against the current objects.
  // Component-frame objects still need a commit so the owner resolves
  // their frame. Only the post-commit check can accept the resolved pose.
  if (std::none_of(target_.operations.begin(), target_.operations.end(), ComponentFrame) &&
      Matches(view_, Compare::kAuthored)) {
    proof_ = Proof(view_);
    ReadScene(Await::kVerifyRead);
    return;
  }
  expected_ = view_.revision;
  commits_.clear();
  if (!detached_ && !view_.attachments.empty()) {
    for (const auto &attachment : view_.attachments)
      commits_.emplace_back(SceneDetachCarriedObjectAtCurrentPose{
          attachment.carried_object_attachment_id, attachment.carried_object_attachment_revision,
          attachment.scene_resource_id, attachment.controllable_component_id, attachment.command_target_id});
  } else {
    detached_ = true;
    std::set<std::string_view> desired;
    for (const auto &operation : target_.operations) {
      desired.insert(operation.scene_resource_id);
      if (ObjectMatches(view_, operation, Compare::kAuthored))
        continue;
      if (view_.objects.contains(operation.scene_resource_id))
        commits_.emplace_back(SceneUpsertObject{operation});
      else
        commits_.emplace_back(std::in_place_type<SceneAddObject>, operation);
    }
    for (const auto &[id, object] : view_.objects) {
      static_cast<void>(object);
      if (!desired.contains(id))
        commits_.emplace_back(SceneRemoveObject{id});
    }
  }
  NextCommit();
}

void ScenePreparation::NextCommit() {
  if (!commits_.empty()) {
    SceneCommitOperation next = std::move(commits_.front());
    commits_.pop_front();
    Commit(std::move(next));
    return;
  }
  if (!detached_) {
    // After the detaches: read again, then the objects (`if view.attachments`).
    detached_ = true;
    ReadScene(Await::kViewAfterDetach);
    return;
  }
  ReadScene(Await::kVerifyBuild);
}

void ScenePreparation::Verified(const View &view) {
  // `verify_initial_scene`: the proof still identifies the scene.
  if (!proof_.has_value() || !Same(CanonicalValue(*proof_), CanonicalValue(Proof(view))) ||
      !view.attachments.empty()) {
    Fail(Failure(ErrorReason::prepared_scene_changed));
    return;
  }
  Send(ManagerRead(link::L2Request::manager_applied_selection, &kSelectionCommand), Await::kAppliedAgain);
}

// ---------------------------------------------------------------------------
// Answers.
// ---------------------------------------------------------------------------

void ScenePreparation::OnAnswer(const RequestRef request, const LinkFrame &frame) {
  if (finished_ || pending_ != std::optional<RequestRef>(request) || !frame.is_result())
    return;
  pending_.reset();
  const Await was = std::exchange(await_, Await::kNone);
  // A failed commit is the scene owner's typed `error` with its typed
  // `projection_status` (OD-499 (47)); a refusal is a request the Manager
  // answered without the owner's outcome (no status: not proven without
  // effect).
  const link::L2ResultFrame *answered = frame.l2_result();
  const link::SceneSceneCommitResult *failed_commit =
      was == Await::kCommit && answered != nullptr ? answered->value_as_scene_scene_commit() : nullptr;
  if (failed_commit != nullptr && failed_commit->error() == nullptr)
    failed_commit = nullptr;
  const link::LinkError *error = failed_commit != nullptr ? failed_commit->error() : frame.refusal();
  if (error != nullptr) {
    const std::string_view code = TextOf(error->code());
    const bool no_effect = failed_commit != nullptr &&
                           (failed_commit->projection_status() == link::SceneProjectionCommitStatus::not_attempted ||
                            failed_commit->projection_status() ==
                                link::SceneProjectionCommitStatus::rejected_rollback_proven);
    if (options_.mode == Mode::kClear && (was == Await::kClearCurrent || was == Await::kCommit)) {
      CanonicalValue::Array remaining;
      for (const auto &[id, object] : view_.objects) {
        static_cast<void>(object);
        remaining.emplace_back(id);
      }
      CanonicalValue::Array refused;
      for (const auto &row : refused_)
        refused.emplace_back(row);
      if (was == Await::kClearCurrent) {
        Finish({{"state", Str("failed")}, {"reason", Str("apply_status_unavailable")},
                {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      const std::string id = ResourceIdOf(*in_flight_);
      if (!no_effect) {
        Finish({{"state", Str("unknown")}, {"resource_id", Str(id)}, {"reason", Str("scene_outcome_unknown")},
                {"cause", ErrorCauseJson(*error)},
                {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      if (std::holds_alternative<SceneDetachCarriedObject>(*in_flight_)) {
        refused_.push_back({{"resource_id", Str(id)}, {"error", ErrorJson(*error)}});
        std::erase_if(commits_, [&](const SceneCommitOperation &operation) {
          const auto *remove = std::get_if<SceneRemoveObject>(&operation);
          return remove != nullptr && remove->scene_resource_id == id;
        });
        ClearNext();
        return;
      }
      Finish({{"state", Str("failed")}, {"resource_id", Str(id)}, {"reason", Str("owner_refused")},
              {"owner_refused", CanonicalValue(true)}, {"cause", ErrorCauseJson(*error)},
              {"last_observed_remaining", CanonicalValue(std::move(remaining))},
              {"refused", CanonicalValue(std::move(refused))}});
      return;
    }
    if (was == Await::kCommit && code == codes::kAuthoringNotReady && no_effect) {
      // The runner re-read after a short poll; the engine waits for the
      // next pushed F8 or F17 change, visibly, with no deadline.
      sink_.OnSceneStep("waiting_for_scene_authoring");
      commits_.push_front(*in_flight_);
      await_ = Await::kAuthoring;
      return;
    }
    // The refusal is the failure's typed cause, whole (C18).
    Fail(Failure(ErrorReason::owner_refused, error));
  }
  // The awaited read's value table, typed; an answer of another arm has
  // none, which each step refuses as it refuses a malformed one.
  const link::L2ResultFrame *result = frame.l2_result();
  const void *value = result != nullptr && result->value_type() == Expected(was) ? ValueOf(*result) : nullptr;
  switch (was) {
    case Await::kApplied: {
      const auto *selection = static_cast<const link::AppliedSelection *>(value);
      const std::string_view record_digest =
          selection != nullptr ? TextOf(selection->source()->record_digest()) : std::string_view();
      if (record_digest.empty() ||
          (options_.expected_record_digest.has_value() && record_digest != *options_.expected_record_digest)) {
        Fail(Stale(ErrorReason::changed_before_scene_preparation));
        return;
      }
      if (TextOf(selection->scenario_id()).empty() || TextOf(selection->source_document_digest()).empty()) {
        Fail(Stale(ErrorReason::scenario_identity_missing));
        return;
      }
      applied_.Keep(AppliedProgram::Part::kSelection, frame.message(), selection);
      const link::ManagerAppliedProgramCommandIn command{TextOf(selection->program_revision())};
      Send(ManagerRead(link::L2Request::manager_applied_program, &command), Await::kAppliedProgram);
      return;
    }
    case Await::kAppliedProgram:
    case Await::kAppliedBinding: {
      // The artifacts the selection named, kept beside it.
      if (value == nullptr) {
        link::ErrorDetailsProgramSelectionIn details;
        details.part = was == Await::kAppliedProgram
                           ? link::ErrorDetailsProgramSelectionPart::program
                           : link::ErrorDetailsProgramSelectionPart::program_binding;
        Fail(TypedError::Encode(codes::kProgramRunAppliedSelectionStale,
                                ErrorReason::applied_part_missing, details));
        return;
      }
      if (was == Await::kAppliedProgram) {
        applied_.Keep(AppliedProgram::Part::kProgram, frame.message(), value);
        const link::ManagerAppliedBindingCommandIn command{TextOf(applied_.selection()->program_binding_id())};
        Send(ManagerRead(link::L2Request::manager_applied_binding, &command), Await::kAppliedBinding);
        return;
      }
      applied_.Keep(AppliedProgram::Part::kBinding, frame.message(), value);
      auto target = targets_.FromApplied(applied_);
      if (auto *refused = std::get_if<TypedError>(&target)) {
        Fail(Failure(ErrorReason::owner_refused, &refused->error()));
        return;
      }
      target_ = std::move(std::get<SceneTarget>(target));
      ReadScene(Await::kView);
      return;
    }
    case Await::kView:
    case Await::kViewAfterDetach:
    case Await::kViewAfterWait: {
      auto view = ViewOf(static_cast<const link::SceneSceneOwnerReadResult *>(value));
      if (auto *refused = std::get_if<TypedError>(&view)) {
        Fail(std::move(*refused));
        return;
      }
      View next = std::move(std::get<View>(view));
      if (was != Await::kView && (next.cell_id != view_.cell_id ||
                                  !Same(CanonicalValue(Identity(next)), CanonicalValue(Identity(view_))))) {
        Fail(Failure(ErrorReason::scene_identity_changed));
        return;
      }
      view_ = std::move(next);
      if (options_.mode == Mode::kClear) {
        ClearNext();
        return;
      }
      if (was == Await::kView)
        // `_initial_pose_and_frame`: a cell-frame pose names the view's cell.
        for (auto &operation : target_.operations)
          if (auto *cell = std::get_if<SceneCommitCellFrame>(&operation.frame_ref))
            cell->cell_id = view_.cell_id;
      if (was == Await::kViewAfterWait) {
        expected_ = view_.revision;  // resend the commit at the new revision
        NextCommit();
        return;
      }
      Converge();
      return;
    }
    case Await::kCommit: {
      const auto *commit = static_cast<const link::SceneSceneCommitResult *>(value);
      const link::ProjectionRevision *committed = commit != nullptr ? commit->committed_projection_revision() : nullptr;
      if (committed == nullptr || TextOf(committed->retained_bundle_id()) != target_.capture.retained_bundle_id ||
          TextOf(committed->graph_revision()) != target_.capture.graph_revision) {
        Fail(Failure(ErrorReason::commit_identity_changed));
        return;
      }
      expected_ = RevisionOf<Revision>(*committed);
      in_flight_.reset();
      if (options_.mode == Mode::kClear) {
        ReadScene(Await::kClearViewAfterCommit);
        return;
      }
      NextCommit();
      return;
    }
    case Await::kVerifyBuild: {
      auto view = ViewOf(static_cast<const link::SceneSceneOwnerReadResult *>(value));
      if (auto *refused = std::get_if<TypedError>(&view)) {
        Fail(std::move(*refused));
        return;
      }
      const View &verified = std::get<View>(view);
      if (!Same(CanonicalValue(Identity(verified)), CanonicalValue(Identity(view_))) || !verified.attachments.empty() ||
          !Matches(verified, Compare::kRestored)) {
        Fail(Failure(ErrorReason::scene_not_published));
        return;
      }
      proof_ = Proof(verified);
      ReadScene(Await::kVerifyRead);
      return;
    }
    case Await::kVerifyRead: {
      auto view = ViewOf(static_cast<const link::SceneSceneOwnerReadResult *>(value));
      if (auto *refused = std::get_if<TypedError>(&view)) {
        Fail(std::move(*refused));
        return;
      }
      view_ = std::move(std::get<View>(view));
      Verified(view_);
      return;
    }
    case Await::kAppliedAgain: {
      // The same selection: compared by its canonical bytes (an identity
      // edge), the first one kept since it was read.
      const auto *selection = static_cast<const link::AppliedSelection *>(value);
      if (selection == nullptr || link::schema_json::CanonicalJsonOf(selection, "AppliedSelection") !=
                                      link::schema_json::CanonicalJsonOf(applied_.selection(), "AppliedSelection")) {
        Fail(Stale(ErrorReason::changed_during_scene_preparation));
        return;
      }
      const Object *revision = ObjectMember(view_.projection_revision, "scene_revision");
      Finish({{"schema_version", Str("manyforge.program_scene_preparation.v1")},
              {"status", Str("prepared")},
              {"applied_record_digest", options_.expected_record_digest.has_value()
                                            ? Str(*options_.expected_record_digest)
                                            : CanonicalValue()},
              {"program_revision", target_.capture.program_revision},
              {"admission_generation", Generation(AdmissionGeneration())},
              {"prepared_scene", CanonicalValue(*proof_)},
              // What a Reset's History row names (OD-305).
              {"scene_revision", revision != nullptr ? CanonicalValue(*revision) : CanonicalValue()}});
      return;
    }
    case Await::kClearStatus: {
      // The Applied status (digest variant) or the canonical empty Scene.
      if (options_.expected_record_digest.has_value()) {
        const auto *status = static_cast<const link::AppliedStatus *>(value);
        if (status == nullptr || status->program_revision() != nullptr ||
            TextOf(status->record_digest()) != *options_.expected_record_digest) {
          Fail(Stale(ErrorReason::scene_changed_before_clear));
          return;
        }
        target_.capture.retained_bundle_id = TextOf(status->retained_bundle_id());
        target_.capture.graph_revision = TextOf(status->graph_revision());
        Send(ManagerRead(link::L2Request::manager_committed_activation, &kActivationCommand), Await::kClearActivation);
        return;
      }
      // ManagerStatusProjection (applied_program_projection.cpp:997-1010):
      // status.active {canonical_empty, retained_bundle_id, graph_revision,
      // publication {publication_generation}}.
      const auto *status = static_cast<const link::ManagerStatusProjection *>(value);
      if (!CanonicalEmptyAt(status, options_.expected_publication_generation)) {
        Fail(Stale(ErrorReason::scene_changed_before_clear));
        return;
      }
      const link::L2ManagerActive &active = *status->status()->active();
      target_.capture.retained_bundle_id = TextOf(active.retained_bundle_id());
      target_.capture.graph_revision = TextOf(active.graph_revision());
      ReadScene(Await::kView);
      return;
    }
    case Await::kClearActivation: {
      const auto *activation = static_cast<const link::CommittedActivation *>(value);
      if (activation == nullptr || activation->scene_initialization() != link::SceneInitialization::initialize ||
          TextOf(activation->record_digest()) != *options_.expected_record_digest) {
        Fail(Stale(ErrorReason::scene_changed_before_clear));
        return;
      }
      committed_activation_ = Activation{activation->apply_id(), activation->apply_generation(),
                                         std::string(TextOf(activation->record_digest()))};
      ReadScene(Await::kView);
      return;
    }
    case Await::kClearCurrent: {
      // `is_current`: the same Apply (or the same canonical empty Scene).
      bool current = false;
      if (committed_activation_.has_value()) {
        const auto *activation = static_cast<const link::CommittedActivation *>(value);
        current = activation != nullptr && activation->apply_id() == committed_activation_->apply_id &&
                  activation->apply_generation() == committed_activation_->apply_generation &&
                  TextOf(activation->record_digest()) == committed_activation_->record_digest;
      } else {
        current = CanonicalEmptyAt(static_cast<const link::ManagerStatusProjection *>(value),
                                   options_.expected_publication_generation);
      }
      if (!current) {
        CanonicalValue::Array remaining;
        for (const auto &[id, object] : view_.objects) {
          static_cast<void>(object);
          remaining.emplace_back(id);
        }
        Finish({{"state", Str("superseded")}, {"last_observed_remaining", CanonicalValue(std::move(remaining))}});
        return;
      }
      if (commits_.empty()) {
        ClearNext();
        return;
      }
      SceneCommitOperation next = std::move(commits_.front());
      commits_.pop_front();
      expected_ = view_.revision;
      Commit(std::move(next));
      return;
    }
    case Await::kClearViewAfterCommit: {
      auto view = ViewOf(static_cast<const link::SceneSceneOwnerReadResult *>(value));
      if (auto *refused = std::get_if<TypedError>(&view)) {
        Fail(std::move(*refused));
        return;
      }
      view_ = std::move(std::get<View>(view));
      ClearNext();
      return;
    }
    case Await::kNone:
    case Await::kAuthoring:
      return;
  }
}

void ScenePreparation::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  if (finished_ || pending_ != std::optional<RequestRef>(request))
    return;
  pending_.reset();
  Fail(Failure(ErrorReason::link_lost, lost.error()));
}

void ScenePreparation::OnSceneFact() {
  if (finished_ || await_ != Await::kAuthoring)
    return;
  sink_.OnSceneStep("preparing_scene");
  ReadScene(Await::kViewAfterWait);
}

// ---------------------------------------------------------------------------
// The clear of an empty Applied Scene (`clear_applied_scene`).
// ---------------------------------------------------------------------------

void ScenePreparation::ClearNext() {
  // Each write is one transaction; the current Apply is checked before each.
  if (commits_.empty() && !detached_) {
    detached_ = true;
    // Each in the cell frame at the identity pose.
    for (const auto &attachment : view_.attachments)
      commits_.emplace_back(SceneDetachCarriedObject{attachment.carried_object_attachment_id,
                                                     attachment.carried_object_attachment_revision,
                                                     SceneCommitCellFrame{view_.cell_id},
                                                     intent::Pose{{1.0, 0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}},
                                                     attachment.scene_resource_id});
    for (const auto &[id, object] : view_.objects) {
      static_cast<void>(object);
      commits_.emplace_back(SceneRemoveObject{id});
    }
  }
  if (!commits_.empty() || clear_ids_.empty()) {
    if (commits_.empty())
      clear_ids_.push_back("final");  // the last is_current check, once
    if (committed_activation_.has_value())
      Send(ManagerRead(link::L2Request::manager_committed_activation, &kActivationCommand), Await::kClearCurrent);
    else
      Send(ManagerRead(link::L2Request::manager_manager_status, &kManagerStatusCommand), Await::kClearCurrent);
    return;
  }
  std::set<std::string> remaining;
  for (const auto &[id, object] : view_.objects) {
    static_cast<void>(object);
    remaining.insert(id);
  }
  for (const auto &attachment : view_.attachments)
    remaining.insert(attachment.scene_resource_id);
  CanonicalValue::Array left;
  for (const auto &id : remaining)
    left.emplace_back(id);
  CanonicalValue::Array refused;
  for (const auto &row : refused_)
    refused.emplace_back(row);
  if (!remaining.empty() && refused_.empty()) {
    Finish({{"state", Str("failed")}, {"reason", Str("scene_changed")},
            {"last_observed_remaining", CanonicalValue(std::move(left))}});
    return;
  }
  Finish({{"state", Str(remaining.empty() ? "succeeded" : "partial")},
          {"last_observed_remaining", CanonicalValue(std::move(left))},
          {"refused", CanonicalValue(std::move(refused))}});
}

// ---------------------------------------------------------------------------

void ScenePreparation::Fail(TypedError error) {
  if (finished_)
    return;
  finished_ = true;
  await_ = Await::kNone;
  sink_.OnScenePrepared(std::move(error));
}

void ScenePreparation::Finish(Object result) {
  if (finished_)
    return;
  finished_ = true;
  await_ = Await::kNone;
  if (options_.mode == Mode::kClear) {
    Object prepared{{"schema_version", Str("manyforge.empty_scene_clear.v1")}};
    for (auto &member : result)
      prepared.push_back(std::move(member));
    result = {{"schema_version", Str("manyforge.program_scene_preparation.v1")},
              {"status", Str("prepared")},
              {"applied_record_digest", options_.expected_record_digest.has_value()
                                            ? Str(*options_.expected_record_digest)
                                            : CanonicalValue()},
              {"program_revision", CanonicalValue()},
              {"admission_generation", Generation(AdmissionGeneration())},
              {"prepared_scene", CanonicalValue(std::move(prepared))}};
  }
  sink_.OnScenePrepared(std::move(result));
}

}  // namespace manyforge::program_engine
