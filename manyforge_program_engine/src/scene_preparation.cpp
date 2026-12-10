#include "manyforge_program_engine/scene_preparation.hpp"

#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;

using link::schema_json::FindMember;
[[nodiscard]] const Object *ObjectMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}
[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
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

/// The preparation's failure with what it names of its cause (error_details.fbs
/// HistErrorDetailsProgramScenePreparationFailed): each member given is
/// written, an empty text included; `cause_details` are the refusal's text
/// details by key.
[[nodiscard]] TypedError Failure(const std::string_view message,
                                 const std::optional<std::string_view> cause_code = std::nullopt,
                                 const std::optional<std::string_view> cause_producer = std::nullopt,
                                 const std::optional<std::string_view> cause_message = std::nullopt,
                                 const std::optional<link::Seq<link::ExecutionErrorDetailEntryIn>> cause_details = std::nullopt) {
  link::HistErrorDetailsProgramScenePreparationFailedCauseDetailsIn details;
  if (cause_details.has_value() && cause_details->size != 0U)
    details.rest_members = cause_details;
  const link::HistErrorDetailsProgramScenePreparationFailedIn shape{
      cause_code, cause_details.has_value() ? &details : nullptr, cause_message, cause_producer};
  return TypedError::Encode(codes::kProgramScenePreparationFailed, message, shape);
}

[[nodiscard]] TypedError Stale(const std::string_view message) {
  return TypedError::Plain(codes::kProgramRunAppliedSelectionStale, message);
}

/// A refused or failed request's typed details, every arm (OD-499 (60) P7,
/// C18/C19), as their JSON object sorted by key, read once at this cold
/// edge (the one generated converter); as text members (a string as it
/// is, any other value as its canonical JSON) for the failure's
/// `cause_details` (HistErrorDetailsProgramScenePreparationFailedCauseDetails:
/// text only).
class CauseDetails {
 public:
  explicit CauseDetails(const link::LinkError &error) {
    const CanonicalValue json = link::schema_json::ToCanonicalValue(
        reinterpret_cast<const flatbuffers::Table *>(&error), link::schema_json::TableIndex("LinkError"));
    if (const CanonicalValue *details = json.find_object_member("details"); details != nullptr && details->is_object())
      object_ = details->as_object();
    std::sort(object_.begin(), object_.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    texts_.reserve(object_.size());
    for (const auto &[key, value] : object_)
      texts_.push_back(value.is_string() ? value.as_string() : content_identity::canonical_json(value));
    for (std::size_t i = 0U; i < object_.size(); ++i)
      entries_.push_back({object_[i].first, texts_[i]});
  }
  CauseDetails(const CauseDetails &) = delete;
  CauseDetails &operator=(const CauseDetails &) = delete;
  /// Every member, as text.
  [[nodiscard]] link::Seq<link::ExecutionErrorDetailEntryIn> All() const noexcept { return {entries_.data(), entries_.size()}; }
  /// Every member, typed as the error carries it.
  [[nodiscard]] const Object &object() const noexcept { return object_; }

 private:
  Object object_;
  std::vector<std::string> texts_;
  std::vector<link::ExecutionErrorDetailEntryIn> entries_;
};

/// F8's admission generation as the reply shows it (null before F8).
[[nodiscard]] CanonicalValue Generation(const std::optional<std::uint64_t> generation) {
  return generation.has_value() ? IntegerValue(static_cast<std::int64_t>(*generation)) : CanonicalValue();
}

[[nodiscard]] bool ComponentFrame(const Object &operation) {
  const Object *frame = ObjectMember(operation, "frame_ref");
  return frame != nullptr && Text(*frame, "kind") == "component_frame";
}

// --- The typed requests (their `*In` views, built at the send). -----------

// The reads' empty commands.
const link::ManagerAppliedSelectionCommandIn kSelectionCommand{};
const link::ManagerAppliedStatusCommandIn kAppliedStatusCommand{};
const link::ManagerCommittedActivationCommandIn kActivationCommand{};
const link::ManagerManagerStatusCommandIn kManagerStatusCommand{};
const link::SceneSceneOwnerReadCommandIn kOwnerReadCommand{};

[[nodiscard]] bool Number(const Object &object, const std::string_view name, double &into) {
  const CanonicalValue *value = FindMember(object, name);
  if (value == nullptr || !value->is_number())
    return false;
  into = value->as_number();
  return true;
}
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
[[nodiscard]] bool Position(const Object *object, link::PositionMIn &into) {
  return object != nullptr && Number(*object, "x_m", into.x_m) && Number(*object, "y_m", into.y_m) &&
         Number(*object, "z_m", into.z_m);
}

/// One scene operation's `*In` views (SceneOperation), over its object's
/// own data (the queued commit's, S2-HANDBACK-W2 item 10): valid while the
/// object is unchanged; lives for the Send call.
class OperationWire {
 public:
  OperationWire() = default;
  OperationWire(const OperationWire &) = delete;
  OperationWire &operator=(const OperationWire &) = delete;

  /// From an operation as SceneTargetSource and this job make it
  /// (`add_object`, `upsert_object`, `remove_object`,
  /// `detach_carried_object`, `detach_carried_object_at_current_pose`);
  /// false when it lacks a member the schema requires (an engine defect).
  [[nodiscard]] bool Read(const Object &operation) {
    const std::string_view kind = TextView(operation, "kind");
    if (kind == "add_object") {
      value_ = {link::SceneOperation::add_object, &add_};
      return Placed(operation, add_);
    }
    if (kind == "upsert_object") {
      value_ = {link::SceneOperation::upsert_object, &upsert_};
      return Placed(operation, upsert_);
    }
    if (kind == "remove_object") {
      value_ = {link::SceneOperation::remove_object, &remove_};
      return RequiredText(operation, "scene_resource_id", remove_.scene_resource_id);
    }
    if (kind == "detach_carried_object") {
      // Its `scene_resource_id` names the object for the clear's result
      // only; the owner's operation has no such member.
      value_ = {link::SceneOperation::detach_carried_object, &detach_};
      detach_.pose = &pose_;
      return RequiredText(operation, "carried_object_attachment_id", detach_.carried_object_attachment_id) &&
             RequiredText(operation, "expected_carried_object_attachment_revision",
                          detach_.expected_carried_object_attachment_revision) &&
             Frame(ObjectMember(operation, "frame_ref"), detach_.frame_ref) && Pose(ObjectMember(operation, "pose"));
    }
    if (kind == "detach_carried_object_at_current_pose") {
      value_ = {link::SceneOperation::detach_carried_object_at_current_pose, &detach_at_current_pose_};
      auto &in = detach_at_current_pose_;
      return RequiredText(operation, "carried_object_attachment_id", in.carried_object_attachment_id) &&
             RequiredText(operation, "expected_carried_object_attachment_revision",
                          in.expected_carried_object_attachment_revision) &&
             RequiredText(operation, "expected_command_target_id", in.expected_command_target_id) &&
             RequiredText(operation, "expected_controllable_component_id", in.expected_controllable_component_id) &&
             RequiredText(operation, "expected_scene_resource_id", in.expected_scene_resource_id);
    }
    return false;
  }
  [[nodiscard]] link::UnionIn<link::SceneOperation> value() const noexcept { return value_; }

 private:
  template <class In>
  [[nodiscard]] bool Placed(const Object &operation, In &in) {
    in.pose = &pose_;
    double mass = 0.0;
    if (Number(operation, "mass_kg", mass))
      in.mass_kg = mass;
    return RequiredText(operation, "scene_resource_id", in.scene_resource_id) &&
           Frame(ObjectMember(operation, "frame_ref"), in.frame_ref) && Pose(ObjectMember(operation, "pose")) &&
           Shape(ObjectMember(operation, "shape"), in.shape);
  }
  [[nodiscard]] bool Pose(const Object *pose) {
    if (pose == nullptr)
      return false;
    const Object *orientation = ObjectMember(*pose, "orientation");
    pose_.position_m = &position_;
    pose_.orientation = &orientation_;
    return Position(ObjectMember(*pose, "position_m"), position_) && orientation != nullptr &&
           Number(*orientation, "x", orientation_.x) && Number(*orientation, "y", orientation_.y) &&
           Number(*orientation, "z", orientation_.z) && Number(*orientation, "w", orientation_.w);
  }
  [[nodiscard]] bool Frame(const Object *frame, link::UnionIn<link::SceneTransactionFrameRef> &into) {
    if (frame == nullptr)
      return false;
    const std::string_view kind = TextView(*frame, "kind");
    if (kind == "cell_frame") {
      into = {link::SceneTransactionFrameRef::cell_frame, &cell_frame_};
      return RequiredText(*frame, "cell_id", cell_frame_.cell_id);
    }
    if (kind == "component_frame") {
      into = {link::SceneTransactionFrameRef::component_frame, &component_frame_};
      return RequiredText(*frame, "controllable_component_id", component_frame_.controllable_component_id) &&
             RequiredText(*frame, "frame_role_id", component_frame_.frame_role_id) &&
             RequiredText(*frame, "model_instance_id", component_frame_.model_instance_id);
    }
    if (kind == "passive_model_frame") {
      into = {link::SceneTransactionFrameRef::passive_model_frame, &passive_model_frame_};
      return RequiredText(*frame, "frame_role_id", passive_model_frame_.frame_role_id) &&
             RequiredText(*frame, "model_instance_id", passive_model_frame_.model_instance_id);
    }
    if (kind == "scene_resource") {
      into = {link::SceneTransactionFrameRef::scene_resource, &scene_resource_};
      return RequiredText(*frame, "scene_resource_id", scene_resource_.scene_resource_id);
    }
    return false;
  }
  [[nodiscard]] bool Shape(const Object *shape, link::UnionIn<link::RequestCollisionShape> &into) {
    if (shape == nullptr)
      return false;
    const std::string_view type = TextView(*shape, "type");
    if (type == "box") {
      into = {link::RequestCollisionShape::box, &box_};
      box_.box_dimensions_m = &dimensions_;
      return Position(ObjectMember(*shape, "box_dimensions_m"), dimensions_);
    }
    if (type == "sphere") {
      into = {link::RequestCollisionShape::sphere, &sphere_};
      return Number(*shape, "sphere_radius_m", sphere_.sphere_radius_m);
    }
    if (type == "cylinder") {
      into = {link::RequestCollisionShape::cylinder, &cylinder_};
      return Number(*shape, "cylinder_height_m", cylinder_.cylinder_height_m) &&
             Number(*shape, "cylinder_radius_m", cylinder_.cylinder_radius_m);
    }
    if (type == "mesh") {
      into = {link::RequestCollisionShape::mesh, &mesh_};
      mesh_.mesh_scale = &dimensions_;
      mesh_.mesh_content_digest = OptionalText(*shape, "mesh_content_digest");
      return RequiredText(*shape, "mesh_resource_uri", mesh_.mesh_resource_uri) &&
             Position(ObjectMember(*shape, "mesh_scale"), dimensions_);
    }
    return false;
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
  link::PassiveModelFrameRefIn passive_model_frame_;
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

/// `table` (schema table `name`) as today's JSON: a JSON edge, owed until
/// SceneTarget and the reply are typed.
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
    Fail(Failure(refused->message(), refused->code(), refused->producer()));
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
    return Failure("the logical-scene owner's read is malformed");
  const link::ProjectionRevision &active = *reply->projection_revision();
  const link::LogicalSceneSnapshot &snapshot = *reply->logical_scene();
  if (TextOf(active.retained_bundle_id()) != target_.capture.retained_bundle_id ||
      TextOf(active.graph_revision()) != target_.capture.graph_revision)
    return Failure("logical-scene owner and captured Program deployment disagree");
  View view;
  view.revision = RevisionOf<Revision>(active);
  view.projection_revision = JsonEdge(&active, "ProjectionRevision");
  view.cell_id = TextOf(snapshot.cell_id());
  for (const auto *object : *snapshot.objects())
    view.objects.emplace(TextOf(object->scene_resource_id()), JsonEdge(object, "SceneObject"));
  for (const auto *attachment : *snapshot.carried_object_attachments())
    view.attachments.push_back({std::string(TextOf(attachment->carried_object_attachment_id())),
                                std::string(TextOf(attachment->carried_object_attachment_revision())),
                                std::string(TextOf(attachment->scene_resource_id())),
                                std::string(TextOf(attachment->controllable_component_id())),
                                std::string(TextOf(attachment->command_target_id()))});
  return view;
}

bool ScenePreparation::ObjectMatches(const View &view, const Object &operation) const {
  const auto current = view.objects.find(Text(operation, "scene_resource_id"));
  if (current == view.objects.end())
    return false;
  if (const CanonicalValue *evidence = FindMember(current->second, "provider_evidence");
      evidence != nullptr && !evidence->is_null())
    return false;
  // A mesh's content digest is resolved content, not intent: not compared.
  CanonicalValue::Array shapes;
  if (const CanonicalValue *list = FindMember(current->second, "collision_shapes"); list != nullptr && list->is_array())
    for (const auto &shape : list->as_array()) {
      if (!shape.is_object())
        return false;
      Object kept;
      for (const auto &[name, value] : shape.as_object())
        if (name != "mesh_content_digest")
          kept.emplace_back(name, value);
      shapes.emplace_back(std::move(kept));
    }
  const CanonicalValue *shape = FindMember(operation, "shape");
  if (shape == nullptr || !Same(CanonicalValue(std::move(shapes)), CanonicalValue(CanonicalValue::Array{*shape})))
    return false;
  // Component-frame intent is resolved by the owner: always committed again.
  const Object *frame = ObjectMember(operation, "frame_ref");
  if (frame == nullptr || Text(*frame, "kind") != "cell_frame")
    return false;
  const CanonicalValue *placement = FindMember(current->second, "placement");
  const CanonicalValue *pose = FindMember(operation, "pose");
  return placement != nullptr && pose != nullptr &&
         Same(*placement, CanonicalValue(Object{{"kind", Str("cell_fixed")},
                                                {"cell_id", Str(view.cell_id)},
                                                {"pose_in_cell", *pose}}));
}

bool ScenePreparation::Matches(const View &view) const {
  if (!view.attachments.empty())
    return false;
  std::vector<std::string> ids;
  for (const auto &operation : target_.operations)
    ids.push_back(Text(operation, "scene_resource_id"));
  std::sort(ids.begin(), ids.end());
  std::vector<std::string> current;
  for (const auto &[id, object] : view.objects) {
    static_cast<void>(object);
    current.push_back(id);
  }
  if (current != ids)
    return false;
  return std::all_of(target_.operations.begin(), target_.operations.end(),
                     [&](const Object &operation) {
                       return ComponentFrame(operation) || ObjectMatches(view, operation);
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
  // `_desired_scene_digest`, over the canonical JSON spelling (RFC 8785).
  CanonicalValue::Array objects;
  for (const auto &operation : target_.operations)
    objects.emplace_back(operation);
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

void ScenePreparation::Commit(Object operation) {
  const std::string kind = Text(operation, "kind");
  const bool authored = kind == "add_object" || kind == "upsert_object" || kind == "remove_object" ||
                        kind == "update_object_pose" || kind == "set_collision_policy";
  // Null unless an authored commit without a Reset authorization.
  std::optional<std::uint64_t> admission;
  const bool authorize = authored && options_.reset_authorization.has_value();
  if (authored && !authorize) {
    admission = AdmissionGeneration();
    if (!admission.has_value()) {
      Fail(Failure("the authoring admission generation (F8) is not known yet"));
      return;
    }
  }
  const std::string request_key = keys_.Next();
  in_flight_ = std::move(operation);
  // The typed views over the commit's own data, for this Send only.
  OperationWire wire;
  if (!wire.Read(*in_flight_)) {
    Fail(Failure("the scene operation " + kind + " lacks a member the scene transaction requires"));
    return;
  }
  AuthorizationWire authorization;
  if (authorize && !authorization.Read(*options_.reset_authorization)) {
    Fail(Failure("the Reset's scene authorization lacks a member the scene transaction requires"));
    return;
  }
  const RevisionWire expected(expected_);
  const link::SceneRequestContextIn context{request_key, "manyforge.behavior.program_scene", std::nullopt,
                                            std::nullopt};
  const link::RequestAttributionIn attribution{link::AttributionAssurance::unverified, std::nullopt,
                                               link::AttributionTransport::http};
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
  if (std::none_of(target_.operations.begin(), target_.operations.end(), ComponentFrame) && Matches(view_)) {
    proof_ = Proof(view_);
    ReadScene(Await::kVerifyRead);
    return;
  }
  expected_ = view_.revision;
  commits_.clear();
  if (!detached_ && !view_.attachments.empty()) {
    for (const auto &attachment : view_.attachments)
      commits_.push_back(
          {{"kind", Str("detach_carried_object_at_current_pose")},
           {"carried_object_attachment_id", Str(attachment.carried_object_attachment_id)},
           {"expected_carried_object_attachment_revision", Str(attachment.carried_object_attachment_revision)},
           {"expected_scene_resource_id", Str(attachment.scene_resource_id)},
           {"expected_controllable_component_id", Str(attachment.controllable_component_id)},
           {"expected_command_target_id", Str(attachment.command_target_id)}});
  } else {
    detached_ = true;
    std::set<std::string> desired;
    for (const auto &operation : target_.operations) {
      const std::string id = Text(operation, "scene_resource_id");
      desired.insert(id);
      if (ObjectMatches(view_, operation))
        continue;
      Object replacement = operation;
      if (view_.objects.contains(id))
        for (auto &[name, value] : replacement)
          if (name == "kind")
            value = Str("upsert_object");
      commits_.push_back(std::move(replacement));
    }
    for (const auto &[id, object] : view_.objects) {
      static_cast<void>(object);
      if (!desired.contains(id))
        commits_.push_back({{"kind", Str("remove_object")}, {"scene_resource_id", Str(id)}});
    }
  }
  NextCommit();
}

void ScenePreparation::NextCommit() {
  if (!commits_.empty()) {
    Object next = std::move(commits_.front());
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
    Fail(Failure("prepared logical scene changed before Program capture"));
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
    const std::string_view message = TextOf(error->message());
    const CauseDetails details(*error);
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
                {"message", Str(message)}, {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      const std::string id = Text(*in_flight_, "scene_resource_id");
      if (!no_effect) {
        Finish({{"state", Str("unknown")}, {"resource_id", Str(id)}, {"reason", Str("scene_outcome_unknown")},
                {"message", Str(message)}, {"cause_code", Str(code)},
                {"cause_details", CanonicalValue(details.object())},
                {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      if (Text(*in_flight_, "kind") == "detach_carried_object") {
        refused_.push_back({{"resource_id", Str(id)}, {"code", Str(code)}, {"message", Str(message)}});
        std::erase_if(commits_, [&](const Object &operation) {
          return Text(operation, "kind") == "remove_object" && Text(operation, "scene_resource_id") == id;
        });
        ClearNext();
        return;
      }
      Finish({{"state", Str("failed")}, {"resource_id", Str(id)}, {"reason", Str(code)},
              {"message", Str(message)}, {"owner_refused", CanonicalValue(true)},
              {"last_observed_remaining", CanonicalValue(std::move(remaining))},
              {"refused", CanonicalValue(std::move(refused))}});
      return;
    }
    if (was == Await::kCommit && code == "authoring_not_ready" && no_effect) {
      // The runner re-read after a short poll; the engine waits for the
      // next pushed F8 or F17 change, visibly, with no deadline.
      sink_.OnSceneStep("waiting_for_scene_authoring");
      commits_.push_front(*in_flight_);
      await_ = Await::kAuthoring;
      return;
    }
    // The refusal is kept as the failure's cause (`cause_code`,
    // `cause_producer`, `cause_message`; runtime.py
    // `_prepare_scene_after_reset`); an uncertain commit's whole details too
    // (`cause_details`).
    Fail(Failure("the scene preparation was refused: " + std::string(message), code, TextOf(error->producer()),
                 message,
                 was == Await::kCommit && !no_effect ? std::optional<link::Seq<link::ExecutionErrorDetailEntryIn>>(details.All())
                                                     : std::nullopt));
    return;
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
        Fail(Stale("Applied Program changed before scene preparation"));
        return;
      }
      if (TextOf(selection->scenario_id()).empty() || TextOf(selection->source_document_digest()).empty()) {
        Fail(Stale("Applied Program omitted its Scenario identity"));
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
        Fail(Stale(std::string("the Manager's read omitted the Applied ") +
                   (was == Await::kAppliedProgram ? "program" : "program_binding")));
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
        Fail(Failure(refused->message(), refused->code()));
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
        Fail(Failure("logical scene changed identity during initialization"));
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
          for (auto &[name, frame_ref] : operation)
            if (name == "frame_ref" && frame_ref.is_object() &&
                Text(frame_ref.as_object(), "kind") == "cell_frame") {
              Object filled;
              for (const auto &[field, member] : frame_ref.as_object())
                filled.emplace_back(field, field == "cell_id" ? Str(view_.cell_id) : member);
              frame_ref = CanonicalValue(std::move(filled));
            }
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
        Fail(Failure("scene commit changed captured structural or lineage identity"));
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
          !Matches(verified)) {
        Fail(Failure("logical-scene owner did not publish the exact initialized scene"));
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
        Fail(Stale("Applied Program changed during scene preparation"));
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
          Fail(Stale("Applied Scene changed before clearing"));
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
        Fail(Stale("Applied Scene changed before clearing"));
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
        Fail(Stale("Applied Scene changed before clearing"));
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
      Object next = std::move(commits_.front());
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
  Fail(Failure("the Manager link closed before the answer: the outcome is unknown",
               lost.closed != nullptr ? std::string_view(lost.closed->code) : LinkConnectionLostCode(lost.link)));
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
    for (const auto &attachment : view_.attachments)
      commits_.push_back({{"kind", Str("detach_carried_object")},
                          {"carried_object_attachment_id", Str(attachment.carried_object_attachment_id)},
                          {"expected_carried_object_attachment_revision",
                           Str(attachment.carried_object_attachment_revision)},
                          {"frame_ref", CanonicalValue(Object{{"kind", Str("cell_frame")},
                                                              {"cell_id", Str(view_.cell_id)}})},
                          {"pose", CanonicalValue(Object{
                                       {"position_m", CanonicalValue(Object{{"x_m", CanonicalValue(0.0)},
                                                                            {"y_m", CanonicalValue(0.0)},
                                                                            {"z_m", CanonicalValue(0.0)}})},
                                       {"orientation", CanonicalValue(Object{{"x", CanonicalValue(0.0)},
                                                                             {"y", CanonicalValue(0.0)},
                                                                             {"z", CanonicalValue(0.0)},
                                                                             {"w", CanonicalValue(1.0)}})}})},
                          {"scene_resource_id", Str(attachment.scene_resource_id)}});
    for (const auto &[id, object] : view_.objects) {
      static_cast<void>(object);
      commits_.push_back({{"kind", Str("remove_object")}, {"scene_resource_id", Str(id)}});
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
            {"message", Str("Scene still contains objects after clearing")},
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
