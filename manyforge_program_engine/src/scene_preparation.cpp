#include "manyforge_program_engine/scene_preparation.hpp"

#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace el = engine_link;
using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}
[[nodiscard]] const Object *ObjectMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}
[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}
[[nodiscard]] CanonicalValue Str(const std::string_view text) { return CanonicalValue(std::string(text)); }
[[nodiscard]] std::string Canonical(const CanonicalValue &value) {
  return content_identity::canonical_json(value);
}
[[nodiscard]] bool Same(const CanonicalValue &a, const CanonicalValue &b) { return Canonical(a) == Canonical(b); }

[[nodiscard]] TypedError Failure(std::string message, Object details = {}) {
  TypedError error;
  error.code = std::string(codes::kProgramScenePreparationFailed);
  error.message = std::move(message);
  error.details = std::move(details);
  return error;
}

[[nodiscard]] TypedError Stale(std::string message) {
  TypedError error;
  error.code = std::string(codes::kProgramRunAppliedSelectionStale);
  error.message = std::move(message);
  return error;
}

/// The typed cause of a refused request, kept as the failure's cause
/// (`cause_code`, `cause_producer`; runtime.py `_prepare_scene_after_reset`).
[[nodiscard]] TypedError CauseOf(const el::LinkError &error, std::string message) {
  return Failure(std::move(message), {{"cause_code", Str(error.code)},
                                      {"cause_producer", Str(error.producer)},
                                      {"cause_message", Str(error.message)}});
}

[[nodiscard]] bool ComponentFrame(const Object &operation) {
  const Object *frame = ObjectMember(operation, "frame_ref");
  return frame != nullptr && Text(*frame, "kind") == "component_frame";
}

[[nodiscard]] Object Element(const std::string_view kind) { return {{"kind", Str(kind)}}; }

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
      Read(LinkId::kManager, "manager", "applied_status", {}, Await::kClearStatus);
    else
      Read(LinkId::kManager, "manager", "manager_status", {}, Await::kClearStatus);
    return;
  }
  Read(LinkId::kManager, "manager", "applied_selection", {}, Await::kApplied);
}

void ScenePreparation::Read(const LinkId link, const std::string_view element, std::string command,
                            Object members, const Await then) {
  auto sent = requests_.Send(run_, link, OutgoingRequest{Element(element), std::move(command), std::move(members), false},
                             *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    TypedError failure = Failure(refused->message, {{"cause_code", Str(refused->code)},
                                                    {"cause_producer", Str(refused->producer)}});
    Fail(std::move(failure));
    return;
  }
  pending_ = std::get<RequestRef>(sent);
  await_ = then;
}

std::optional<CanonicalValue> ScenePreparation::AdmissionGeneration() const {
  const Object *cell = loop_.LatestFact(CellFactKey());
  if (cell == nullptr)
    return std::nullopt;
  const CanonicalValue *generation = Member(*cell, "admission_generation");
  return generation != nullptr ? std::optional<CanonicalValue>(*generation) : std::nullopt;
}

// ---------------------------------------------------------------------------
// The scene view (`_read_view`) and the comparisons.
// ---------------------------------------------------------------------------

std::variant<ScenePreparation::View, TypedError> ScenePreparation::ViewOf(const Object &reply) const {
  const Object *active = ObjectMember(reply, "projection_revision");
  const Object *snapshot = ObjectMember(reply, "logical_scene");
  if (active == nullptr || snapshot == nullptr)
    return Failure("the logical-scene owner's read is malformed");
  if (Text(*active, "retained_bundle_id") != target_.capture.retained_bundle_id ||
      Text(*active, "graph_revision") != target_.capture.graph_revision)
    return Failure("logical-scene owner and captured Program deployment disagree");
  View view;
  view.projection_revision = *active;
  view.cell_id = Text(*snapshot, "cell_id");
  if (const CanonicalValue *objects = Member(*snapshot, "objects"); objects != nullptr && objects->is_array())
    for (const auto &item : objects->as_array())
      if (item.is_object())
        view.objects.emplace(Text(item.as_object(), "scene_resource_id"), item.as_object());
  if (const CanonicalValue *attached = Member(*snapshot, "carried_object_attachments");
      attached != nullptr && attached->is_array())
    for (const auto &item : attached->as_array())
      if (item.is_object())
        view.attachments.push_back(item.as_object());
  return view;
}

bool ScenePreparation::ObjectMatches(const View &view, const Object &operation) const {
  const auto current = view.objects.find(Text(operation, "scene_resource_id"));
  if (current == view.objects.end())
    return false;
  if (const CanonicalValue *evidence = Member(current->second, "provider_evidence");
      evidence != nullptr && !evidence->is_null())
    return false;
  // A mesh's content digest is resolved content, not intent: not compared.
  CanonicalValue::Array shapes;
  if (const CanonicalValue *list = Member(current->second, "collision_shapes"); list != nullptr && list->is_array())
    for (const auto &shape : list->as_array()) {
      if (!shape.is_object())
        return false;
      Object kept;
      for (const auto &[name, value] : shape.as_object())
        if (name != "mesh_content_digest")
          kept.emplace_back(name, value);
      shapes.emplace_back(std::move(kept));
    }
  const CanonicalValue *shape = Member(operation, "shape");
  if (shape == nullptr || !Same(CanonicalValue(std::move(shapes)), CanonicalValue(CanonicalValue::Array{*shape})))
    return false;
  // Component-frame intent is resolved by the owner: always committed again.
  const Object *frame = ObjectMember(operation, "frame_ref");
  if (frame == nullptr || Text(*frame, "kind") != "cell_frame")
    return false;
  const CanonicalValue *placement = Member(current->second, "placement");
  const CanonicalValue *pose = Member(operation, "pose");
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
    if (const CanonicalValue *scene = Member(*revision, "scene_id"))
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
  CanonicalValue admission;  // null unless an authored commit without a Reset authorization
  CanonicalValue authorization;
  if (authored) {
    if (options_.reset_authorization.has_value()) {
      authorization = CanonicalValue(*options_.reset_authorization);
    } else if (const auto generation = AdmissionGeneration()) {
      admission = *generation;
    } else {
      Fail(Failure("the authoring admission generation (F8) is not known yet"));
      return;
    }
  }
  const Object transaction{
      {"request_context",
       CanonicalValue(Object{{"request_key", Str(keys_.Next())},
                             {"source_label", Str("manyforge.behavior.program_scene")}})},
      {"attribution", CanonicalValue(Object{{"assurance", Str("unverified")},
                                            {"principal_id", CanonicalValue()},
                                            {"transport", Str("http")}})},
      {"expected_projection_revision", CanonicalValue(expected_)},
      {"operation", CanonicalValue(Wire(operation))},
      {"expected_admission_generation", admission},
      {"program_reset_scene_authorization", authorization}};
  in_flight_ = std::move(operation);
  Read(LinkId::kManager, "scene", "scene_commit", {{"transaction", CanonicalValue(transaction)}}, Await::kCommit);
}

Object ScenePreparation::Wire(const Object &operation) {
  // The clear's detach names its object for the result only; the owner's
  // operation has no such member.
  if (Text(operation, "kind") != "detach_carried_object")
    return operation;
  Object wire;
  for (const auto &[name, value] : operation)
    if (name != "scene_resource_id")
      wire.emplace_back(name, value);
  return wire;
}

void ScenePreparation::Converge() {
  // `prepare_initial_scene`: always against the current objects.
  // Component-frame objects still need a commit so the owner resolves
  // their frame. Only the post-commit check can accept the resolved pose.
  if (std::none_of(target_.operations.begin(), target_.operations.end(), ComponentFrame) && Matches(view_)) {
    proof_ = Proof(view_);
    Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kVerifyRead);
    return;
  }
  expected_ = view_.projection_revision;
  commits_.clear();
  if (!detached_ && !view_.attachments.empty()) {
    for (const auto &attachment : view_.attachments)
      commits_.push_back(
          {{"kind", Str("detach_carried_object_at_current_pose")},
           {"carried_object_attachment_id", Str(Text(attachment, "carried_object_attachment_id"))},
           {"expected_carried_object_attachment_revision",
            Str(Text(attachment, "carried_object_attachment_revision"))},
           {"expected_scene_resource_id", Str(Text(attachment, "scene_resource_id"))},
           {"expected_controllable_component_id", Str(Text(attachment, "controllable_component_id"))},
           {"expected_command_target_id", Str(Text(attachment, "command_target_id"))}});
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
    Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kViewAfterDetach);
    return;
  }
  Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kVerifyBuild);
}

void ScenePreparation::Verified(const View &view) {
  // `verify_initial_scene`: the proof still identifies the scene.
  if (!proof_.has_value() || !Same(CanonicalValue(*proof_), CanonicalValue(Proof(view))) ||
      !view.attachments.empty()) {
    Fail(Failure("prepared logical scene changed before Program capture"));
    return;
  }
  Read(LinkId::kManager, "manager", "applied_selection", {}, Await::kAppliedAgain);
}

// ---------------------------------------------------------------------------
// Answers.
// ---------------------------------------------------------------------------

void ScenePreparation::OnAnswer(const RequestRef request, const ReceiverAnswer &frame) {
  if (finished_ || pending_ != std::optional<RequestRef>(request))
    return;
  const auto *result = std::get_if<el::Result>(&frame);
  if (result == nullptr)
    return;
  pending_.reset();
  const Await was = std::exchange(await_, Await::kNone);
  if (!result->ok()) {
    const auto &error = std::get<el::LinkError>(result->outcome);
    const std::string projection_status = Text(error.details, "projection_status");
    const bool no_effect = projection_status == "not_attempted" || projection_status == "rejected_rollback_proven";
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
                {"message", Str(error.message)}, {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      const std::string id = Text(*in_flight_, "scene_resource_id");
      if (!no_effect) {
        Object cause_details;
        for (const auto &[name, value] : error.details)
          if (name != "projection_status")
            cause_details.emplace_back(name, value);
        Finish({{"state", Str("unknown")}, {"resource_id", Str(id)}, {"reason", Str("scene_outcome_unknown")},
                {"message", Str(error.message)}, {"cause_code", Str(error.code)},
                {"cause_details", CanonicalValue(std::move(cause_details))},
                {"last_observed_remaining", CanonicalValue(std::move(remaining))},
                {"refused", CanonicalValue(std::move(refused))}});
        return;
      }
      if (Text(*in_flight_, "kind") == "detach_carried_object") {
        refused_.push_back({{"resource_id", Str(id)}, {"code", Str(error.code)}, {"message", Str(error.message)}});
        std::erase_if(commits_, [&](const Object &operation) {
          return Text(operation, "kind") == "remove_object" && Text(operation, "scene_resource_id") == id;
        });
        ClearNext();
        return;
      }
      Finish({{"state", Str("failed")}, {"resource_id", Str(id)}, {"reason", Str(error.code)},
              {"message", Str(error.message)}, {"owner_refused", CanonicalValue(true)},
              {"last_observed_remaining", CanonicalValue(std::move(remaining))},
              {"refused", CanonicalValue(std::move(refused))}});
      return;
    }
    if (was == Await::kCommit && error.code == "authoring_not_ready" && no_effect) {
      // The runner re-read after a short poll; the engine waits for the
      // next pushed F8 or F17 change, visibly, with no deadline.
      sink_.OnSceneStep("waiting_for_scene_authoring");
      commits_.push_front(*in_flight_);
      await_ = Await::kAuthoring;
      return;
    }
    auto failure = CauseOf(error, "the scene preparation was refused: " + error.message);
    if (was == Await::kCommit && !no_effect)
      failure.details.emplace_back("cause_details", CanonicalValue(error.details));
    Fail(std::move(failure));
    return;
  }
  const Object &reply = std::get<Object>(result->outcome);
  // The manager element's reads answer `{read, value}` (S1.10,
  // manager_daemon.cpp `RunStartReadResponse`); the scene element's answer
  // is the reply itself.
  const Object *inner = Member(reply, "read") != nullptr ? ObjectMember(reply, "value") : nullptr;
  const Object &value = inner != nullptr ? *inner : reply;
  switch (was) {
    case Await::kApplied: {
      const Object *source = ObjectMember(value, "source");
      if (source == nullptr || Text(*source, "record_digest").empty() ||
          (options_.expected_record_digest.has_value() &&
           Text(*source, "record_digest") != *options_.expected_record_digest)) {
        Fail(Stale("Applied Program changed before scene preparation"));
        return;
      }
      if (Text(value, "scenario_id").empty() || Text(value, "source_document_digest").empty()) {
        Fail(Stale("Applied Program omitted its Scenario identity"));
        return;
      }
      applied_ = value;
      selection_ = value;
      const CanonicalValue *revision = Member(value, "program_revision");
      if (revision == nullptr) {
        Fail(Stale("Applied Program omitted its Program revision"));
        return;
      }
      Read(LinkId::kManager, "manager", "applied_program", {{"program_revision", *revision}},
           Await::kAppliedProgram);
      return;
    }
    case Await::kAppliedProgram:
    case Await::kAppliedBinding: {
      // The artifacts replace the identities the selection named.
      const char *member = was == Await::kAppliedProgram ? "program" : "program_binding";
      const CanonicalValue *artifact = Member(value, member);
      if (artifact == nullptr || !artifact->is_object()) {
        Fail(Stale(std::string("the Manager's read omitted the Applied ") + member));
        return;
      }
      bool replaced = false;
      for (auto &[name, slot] : applied_)
        if (name == member) {
          slot = *artifact;
          replaced = true;
        }
      if (!replaced)
        applied_.emplace_back(member, *artifact);
      if (was == Await::kAppliedProgram) {
        const CanonicalValue *binding = Member(applied_, "program_binding_id");
        Read(LinkId::kManager, "manager", "applied_binding",
             {{"program_binding_id", binding != nullptr ? *binding : CanonicalValue()}}, Await::kAppliedBinding);
        return;
      }
      auto target = targets_.FromApplied(applied_);
      if (auto *refused = std::get_if<TypedError>(&target)) {
        Fail(Failure(refused->message, {{"cause_code", Str(refused->code)}}));
        return;
      }
      target_ = std::move(std::get<SceneTarget>(target));
      Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kView);
      return;
    }
    case Await::kView:
    case Await::kViewAfterDetach:
    case Await::kViewAfterWait: {
      auto view = ViewOf(value);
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
          for (auto &[name, frame] : operation)
            if (name == "frame_ref" && frame.is_object() && Text(frame.as_object(), "kind") == "cell_frame") {
              Object filled;
              for (const auto &[field, member] : frame.as_object())
                filled.emplace_back(field, field == "cell_id" ? Str(view_.cell_id) : member);
              frame = CanonicalValue(std::move(filled));
            }
      if (was == Await::kViewAfterWait) {
        expected_ = view_.projection_revision;  // resend the commit at the new revision
        NextCommit();
        return;
      }
      Converge();
      return;
    }
    case Await::kCommit: {
      const Object *committed = ObjectMember(value, "committed_projection_revision");
      if (committed == nullptr || Text(*committed, "retained_bundle_id") != target_.capture.retained_bundle_id ||
          Text(*committed, "graph_revision") != target_.capture.graph_revision) {
        Fail(Failure("scene commit changed captured structural or lineage identity"));
        return;
      }
      expected_ = *committed;
      in_flight_.reset();
      if (options_.mode == Mode::kClear) {
        Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kClearViewAfterCommit);
        return;
      }
      NextCommit();
      return;
    }
    case Await::kVerifyBuild: {
      auto view = ViewOf(value);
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
      Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kVerifyRead);
      return;
    }
    case Await::kVerifyRead: {
      auto view = ViewOf(value);
      if (auto *refused = std::get_if<TypedError>(&view)) {
        Fail(std::move(*refused));
        return;
      }
      view_ = std::get<View>(view);
      Verified(view_);
      return;
    }
    case Await::kAppliedAgain: {
      if (!Same(CanonicalValue(value), CanonicalValue(selection_))) {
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
              {"admission_generation", AdmissionGeneration().value_or(CanonicalValue())},
              {"prepared_scene", CanonicalValue(*proof_)},
              // What a Reset's History row names (OD-305).
              {"scene_revision", revision != nullptr ? CanonicalValue(*revision) : CanonicalValue()}});
      return;
    }
    case Await::kClearStatus: {
      // The Applied status (digest variant) or the canonical empty Scene.
      if (options_.expected_record_digest.has_value()) {
        if (!Member(value, "program_revision") || !Member(value, "program_revision")->is_null() ||
            Text(value, "record_digest") != *options_.expected_record_digest) {
          Fail(Stale("Applied Scene changed before clearing"));
          return;
        }
        applied_ = value;
        Read(LinkId::kManager, "manager", "committed_activation", {}, Await::kClearActivation);
        return;
      }
      // ManagerStatusProjection (applied_program_projection.cpp:997-1010)
      // returns {schema_version, source, status: {active: {canonical_empty,
      // retained_bundle_id, graph_revision, publication: {publication_generation}}}}.
      const Object *status = ObjectMember(value, "status");
      const Object *active = status != nullptr ? ObjectMember(*status, "active") : nullptr;
      const Object *publication = active != nullptr ? ObjectMember(*active, "publication") : nullptr;
      const CanonicalValue *empty = active != nullptr ? Member(*active, "canonical_empty") : nullptr;
      if (publication == nullptr || empty == nullptr || !empty->is_bool() || !empty->as_bool() ||
          !options_.expected_publication_generation.has_value() ||
          Member(*publication, "publication_generation") == nullptr ||
          !Same(*Member(*publication, "publication_generation"), *options_.expected_publication_generation)) {
        Fail(Stale("Applied Scene changed before clearing"));
        return;
      }
      applied_ = *active;
      target_.capture.retained_bundle_id = Text(applied_, "retained_bundle_id");
      target_.capture.graph_revision = Text(applied_, "graph_revision");
      Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kView);
      return;
    }
    case Await::kClearActivation: {
      if (Text(value, "scene_initialization") != "initialize" ||
          Text(value, "record_digest") != *options_.expected_record_digest) {
        Fail(Stale("Applied Scene changed before clearing"));
        return;
      }
      committed_activation_ = value;
      target_.capture.retained_bundle_id = Text(applied_, "retained_bundle_id");
      target_.capture.graph_revision = Text(applied_, "graph_revision");
      Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kView);
      return;
    }
    case Await::kClearCurrent: {
      // `is_current`: the same Apply (or the same canonical empty Scene).
      bool current = false;
      if (committed_activation_.has_value()) {
        const auto same = [&](const std::string_view name) {
          const CanonicalValue *a = Member(value, name);
          const CanonicalValue *b = Member(*committed_activation_, name);
          return a != nullptr && b != nullptr && Same(*a, *b);
        };
        current = same("apply_id") && same("apply_generation") && same("record_digest");
      } else if (const Object *status = ObjectMember(value, "status")) {
        const Object *active = ObjectMember(*status, "active");
        const Object *publication = active != nullptr ? ObjectMember(*active, "publication") : nullptr;
        const CanonicalValue *empty = active != nullptr ? Member(*active, "canonical_empty") : nullptr;
        current = publication != nullptr && empty != nullptr && empty->is_bool() && empty->as_bool() &&
                  Member(*publication, "publication_generation") != nullptr &&
                  Same(*Member(*publication, "publication_generation"), *options_.expected_publication_generation);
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
      expected_ = view_.projection_revision;
      Commit(std::move(next));
      return;
    }
    case Await::kClearViewAfterCommit: {
      auto view = ViewOf(value);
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
               {{"cause_code", Str(lost.closed != nullptr ? std::string_view(lost.closed->code)
                                                           : LinkConnectionLostCode(lost.link))}}));
}

void ScenePreparation::OnSceneFact() {
  if (finished_ || await_ != Await::kAuthoring)
    return;
  sink_.OnSceneStep("preparing_scene");
  Read(LinkId::kManager, "scene", "scene_owner_read", {}, Await::kViewAfterWait);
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
                          {"carried_object_attachment_id", Str(Text(attachment, "carried_object_attachment_id"))},
                          {"expected_carried_object_attachment_revision",
                           Str(Text(attachment, "carried_object_attachment_revision"))},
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
                          {"scene_resource_id", Str(Text(attachment, "scene_resource_id"))}});
    for (const auto &[id, object] : view_.objects) {
      static_cast<void>(object);
      commits_.push_back({{"kind", Str("remove_object")}, {"scene_resource_id", Str(id)}});
    }
  }
  if (!commits_.empty() || clear_ids_.empty()) {
    if (commits_.empty())
      clear_ids_.push_back("final");  // the last is_current check, once
    Read(LinkId::kManager, "manager",
         committed_activation_.has_value() ? "committed_activation" : "manager_status", {}, Await::kClearCurrent);
    return;
  }
  std::set<std::string> remaining;
  for (const auto &[id, object] : view_.objects) {
    static_cast<void>(object);
    remaining.insert(id);
  }
  for (const auto &attachment : view_.attachments)
    remaining.insert(Text(attachment, "scene_resource_id"));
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
              {"admission_generation", AdmissionGeneration().value_or(CanonicalValue())},
              {"prepared_scene", CanonicalValue(std::move(prepared))}};
  }
  sink_.OnScenePrepared(std::move(result));
}

}  // namespace manyforge::program_engine
