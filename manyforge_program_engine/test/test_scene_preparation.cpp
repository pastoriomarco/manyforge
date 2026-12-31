// S2.4 / RP-09: scene preparation of the Applied Program (runtime.py
// `prepare_applied_scene`; production_ports.py `prepare_initial_scene`,
// `verify_initial_scene`, `clear_applied_scene`). The Manager's L2 answers
// are posted by hand; F8 by hand. Reference tests:
// test_production_ports.py `exact_cell_frame_initial_scene_is_a_read_only_
// fast_path`, `scene_initialization_upserts_only_the_changed_authored_
// object`, `scene_initialization_does_not_retry_unknown_authoring_error`,
// `prepared_scene_verification_accepts_a_newer_revision_of_the_same_scene`,
// `scene_initialization_adds_pick_resources_last` (the order is the
// source's, S2.7; the engine commits in it), `empty_apply_clears_scene_
// through_owner_transactions`, `empty_apply_supersession_stops_before_next_
// scene_write`, `empty_apply_refused_detach_keeps_the_part`; CHANGED by NM-5:
// `scene_initialization_retries_no_effect_admission_race_with_new_identity`
// (the retry waits for the next pushed F8/F17 change, no poll); test_runtime.py
// `runtime_rejects_a_stale_applied_selection_before_tree_admission`.
//
// Typed frames (C5, OD-470 (b)): each sent request is encoded by the
// generated encoder (as the link port does) and recorded as its catalog
// command and its body's canonical JSON; each answer is the verified frame
// the Manager would send: a result built from today's JSON by the production
// reader (schema_json::FromCanonicalValue), a refusal encoded as the Manager
// encodes it (manager_daemon.cpp SendRefusal: the code's own typed arm with
// no members here: its code, reason, details and producer, never text).

#include <gtest/gtest.h>

#include "link_frame_support.hpp"
#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace sj = link::schema_json;
using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue T(const std::string &text) { return CanonicalValue(text); }
[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(CanonicalValue::Array array) { return CanonicalValue(std::move(array)); }
[[nodiscard]] CanonicalValue N(const double value) { return CanonicalValue(value); }
[[nodiscard]] CanonicalValue B(const bool value) { return CanonicalValue(value); }

[[nodiscard]] const CanonicalValue *Find(const Object &object, const std::string &name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

// --- Today's JSON of the answers (their schema tables, every member). ---

[[nodiscard]] CanonicalValue Box() {
  return O({{"type", T("box")}, {"box_dimensions_m", O({{"x_m", N(0.1)}, {"y_m", N(0.1)}, {"z_m", N(0.1)}})}});
}
[[nodiscard]] CanonicalValue PoseAt(const double x) {
  return O({{"position_m", O({{"x_m", N(x)}, {"y_m", N(0.0)}, {"z_m", N(0.0)}})},
            {"orientation", O({{"x", N(0.0)}, {"y", N(0.0)}, {"z", N(0.0)}, {"w", N(1.0)}})}});
}

/// An initial-scene operation as SceneTargetSource makes it (the box and
/// pose above; its cell-frame `cell_id` left empty, filled from the scene
/// view).
[[nodiscard]] SceneAddObject Add(const std::string &id, const double x = 0.0) {
  return {id, SceneCommitBox{{0.1, 0.1, 0.1}}, intent::Pose{{1.0, 0.0, 0.0, 0.0}, {x, 0.0, 0.0}},
          SceneCommitCellFrame{}, std::nullopt};
}

[[nodiscard]] CanonicalValue SceneObject(const std::string &id, const double x = 0.0) {
  return O({{"scene_resource_id", T(id)},
            {"collision_shapes", A({Box()})},
            {"placement", O({{"kind", T("cell_fixed")}, {"cell_id", T("cell")}, {"pose_in_cell", PoseAt(x)}})}});
}

[[nodiscard]] CanonicalValue Revision(const double revision) {
  return O({{"retained_bundle_id", T("bundle")}, {"graph_revision", T("graph")},
            {"scene_revision", O({{"scene_id", T("scene-1")}, {"content_hash", T("sha256:scene")},
                                  {"revision_id", N(revision)}})}});
}

[[nodiscard]] CanonicalValue Attachment(const std::string &id, const std::string &part) {
  return O({{"carried_object_attachment_id", T(id)},
            {"carried_object_attachment_revision", T("1")},
            {"carrier_frame_ref", O({{"kind", T("component_frame")}, {"controllable_component_id", T("gripper")},
                                     {"frame_role_id", T("tcp")}, {"model_instance_id", T("gripper-model")}})},
            {"command_target_id", T("gripper")},
            {"controllable_component_id", T("gripper")},
            {"pose_in_carrier_frame", PoseAt(0.0)},
            {"scene_resource_id", T(part)},
            {"touch_body_roles", A({})}});
}

/// `scene_owner_read`'s answer.
[[nodiscard]] Object View(CanonicalValue::Array objects, const double revision = 1.0,
                          CanonicalValue::Array attachments = {}) {
  return {{"projection_revision", Revision(revision)},
          {"logical_scene",
           O({{"cell_id", T("cell")},
              {"objects", A(std::move(objects))},
              {"carried_object_attachments", A(std::move(attachments))},
              {"configured_collision_policy",
               O({{"allowed_touch_link_pairs", A({})}, {"policy_id", T("policy")},
                  {"require_full_diagnostics", B(false)},
                  {"revision", O({{"content_hash", T("sha256:policy")}, {"revision_id", N(1.0)}})},
                  {"static_body_ids", A({})}})},
              {"policy_epoch", N(1.0)},
              {"revision", O({{"scene_id", T("scene-1")}, {"content_hash", T("sha256:scene")},
                              {"revision_id", N(revision)}})},
              {"topology_epoch", N(1.0)},
              {"transaction_sequence", N(revision)}})}};
}

/// The Applied selection's value (AppliedSelection).
[[nodiscard]] Object Selection(const std::string &record_digest = "sha256:applied") {
  return {{"assistant_mode", T("optional")},
          {"assistant_projection", CanonicalValue()},
          {"baseline_program_binding_id", T("binding")},
          {"deployment_revision", T("deployment")},
          {"graph_revision", T("graph")},
          {"node_environment_digest", T("sha256:environment")},
          {"owner_identities", A({})},
          {"preparation_digest", T("sha256:preparation")},
          {"program", T("p1")},
          {"program_binding", T("binding")},
          {"program_frame_facts",
           O({{"identities", O({{"graph_revision", T("graph")}, {"program_binding_id", T("binding")},
                                {"program_revision", T("p1")}, {"record_digest", T(record_digest)},
                                {"retained_bundle_id", T("bundle")}})}})},
          {"program_binding_id", T("binding")},
          {"program_revision", T("p1")},
          {"retained_bundle_id", T("bundle")},
          {"source_document_digest", T("sha256:doc")},
          {"scenario_id", T("s")},
          {"project_path", T("/projects/s")},
          {"schema_version", T("manyforge.applied_selection.v1")},
          {"simulation_scene", CanonicalValue()},
          {"source", O({{"record_digest", T(record_digest)}, {"semantic_content_digest", T("sha256:semantic")},
                        {"source_generation", N(1.0)}, {"source_owner_id", T("manager")}})}};
}
/// A run-start read's result: `{read, value}` (ManagerRunStartRead results).
[[nodiscard]] Object Read(const std::string &read, Object value) {
  return {{"read", T(read)}, {"value", O(std::move(value))}};
}
[[nodiscard]] Object Applied(const std::string &record_digest = "sha256:applied") {
  return Read("applied_selection", Selection(record_digest));
}

[[nodiscard]] Object ProgramArtifact() {
  return {{"program_revision", T("p1")},
          {"program", O({{"api_version", T("manyforge.program.v5")},
                         {"program_revision", T("p1")},
                         {"program_profile", T("standard")},
                         {"catalog", O({{"api_version", T("manyforge.node_catalog.v1")},
                                        {"content_version", T("1")}})},
                         {"scene", A({})},
                         {"tree", O({{"node_id", T("sequence")}, {"instance_id", T("root")},
                                     {"parameters", O({})}, {"children", A({})}})}})}};
}
[[nodiscard]] Object BindingArtifact() {
  return {{"program_binding_id", T("binding")},
          {"program_binding",
           O({{"api_version", T("manyforge.program_binding.v1")},
              {"collision_body_bindings", A({})},
              {"collision_rule_bodies", A({})},
              {"component_bindings", A({})},
              {"frame_bindings", A({})},
              {"graph_revision", T("graph")},
              {"node_environment", O({{"catalog_digest", T("sha256:catalog")}, {"catalog_id", T("catalog")},
                                      {"content_version", T("1")}, {"environment_digest", T("sha256:env")}})},
              {"node_policies", A({})},
              {"program_binding_id", T("binding")},
              {"program_revision", T("p1")},
              {"provenance", O({{"binding_compiler_contract_digest", T("sha256:compiler")},
                                {"resolved_output_records", A({})},
                                {"source_records", A({})}})},
              {"retained_bundle_id", T("bundle")},
              {"signal_bindings", A({})},
              {"target_bindings", A({})}})}};
}

/// `scene_commit`'s answer, committed at `revision`.
[[nodiscard]] Object Committed(const double revision) {
  return {{"committed_projection_revision", Revision(revision)},
          {"error", CanonicalValue()},
          {"projection_status", T("committed")},
          {"replay_status", T("accepted_new")},
          {"request_key", T("key")},
          {"transaction_sequence", N(revision)},
          {"update_status", T("geometry_changed")}};
}

[[nodiscard]] CanonicalValue Origin() {
  return O({{"kind", T("scenario")}, {"project_path", T("/projects/s")}, {"scenario_id", T("s")},
            {"source_document_digest", T("sha256:doc")}});
}

// --- The fakes. ---

class FakeClock final : public MonotonicClock {
 public:
  [[nodiscard]] Nanoseconds Now() const noexcept override { return 1'000 * kSecond; }
};

class NoLog final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

/// A request as its link carries it: its catalog command (`scene_commit`)
/// and its body's canonical JSON.
struct SentRequest {
  std::uint64_t request_id{};
  std::string arm;
  std::string command;
  Object members;
};

/// `request` encoded with `request_id` by the generated encoder (as the link
/// port does) and read back through the production writer.
[[nodiscard]] SentRequest Recorded(const OutgoingRequest &request, const std::uint64_t request_id) {
  const auto &l2 = std::get<OutgoingRequest::L2>(request.frame);
  link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
  encoder.Begin();
  const link::L2RequestFrameIn frame{request_id, std::nullopt, nullptr, &l2.element, l2.body};
  link::L2FrameIn root;
  root.message = {link::L2Message::request, &frame};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
  if (encoder.failed() || bytes.empty())
    throw std::logic_error("the sent request does not encode");
  const auto *sent = link::GetL2Frame(bytes.data())->message_as_request();
  const auto &requests = sj::EnumAt(sj::EnumIndex("L2Request"));
  for (std::size_t i = 1; i < requests.count; ++i)
    if (requests.values[i].value == static_cast<std::int64_t>(sent->body_type()))
      return {request_id, requests.values[i].name, requests.values[i].command,
              sj::ToCanonicalValue(static_cast<const flatbuffers::Table *>(sent->body()), requests.values[i].table)
                  .as_object()};
  throw std::logic_error("the sent request has no catalog row");
}

class ManagerSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request, std::optional<RunId>,
                                               const link::NodeAddressIn *) override {
    const std::uint64_t id = next++;
    sent.push_back(Recorded(request, id));
    return id;
  }
  void SendRunCapacity(RunId, std::uint32_t, bool) override {}
  std::uint64_t next{1U};
  std::vector<SentRequest> sent;
};

[[nodiscard]] std::vector<std::uint8_t> Copy(const std::uint8_t *data, const std::size_t size) {
  return {data, data + size};
}

/// The `result` of request `request_id` (arm `arm`) with today's JSON `value`.
[[nodiscard]] std::vector<std::uint8_t> ResultBytes(const std::uint64_t request_id, const std::string &arm,
                                                    Object value) {
  flatbuffers::FlatBufferBuilder builder;
  const auto frame = sj::FromCanonicalValue(
      builder, sj::TableIndex("L2ResultFrame"),
      O({{"request_id", IntegerValue(static_cast<std::int64_t>(request_id))}, {"value", O(std::move(value))}}),
      {{"L2Result", arm}});
  builder.Finish(link::CreateL2Frame(builder, link::L2Message::result, frame), link::L2FrameIdentifier());
  return Copy(builder.GetBufferPointer(), builder.GetSize());
}

/// The Manager's refusal of request `request_id`: `code`'s own typed arm
/// without members (manager_daemon.cpp SendRefusal).
[[nodiscard]] std::vector<std::uint8_t> RefusalBytes(const std::uint64_t request_id, const std::string &code) {
  const link::LinkErrorIn error = engine_link::CodeError(code, std::nullopt, "manager");
  link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
  encoder.Begin();
  // As manager_daemon.cpp SendRefusal: the error encoded first
  // (engine_link::EncodeError builds the arm's empty table).
  link::LinkErrorIn built;
  built.built = engine_link::EncodeError(encoder, error);
  const link::L2ResultFrameIn result{request_id, {}, &built};
  link::L2FrameIn root;
  root.message = {link::L2Message::result, &result};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L2FrameIdentifier());
  if (encoder.failed() || bytes.empty())
    throw std::logic_error("the refusal does not encode");
  return Copy(bytes.data(), bytes.size());
}

/// F8 `cell` with `admission_generation`.
[[nodiscard]] std::vector<std::uint8_t> CellFactBytes(const double admission_generation) {
  const Object value{{"admission_generation", N(admission_generation)},
                     {"authoring_allowed", B(true)},
                     {"runtime_faults", O({{"operation_journal_write_fault", CanonicalValue()},
                                           {"program_runner_loss", CanonicalValue()},
                                           {"kernel_internal_fault", CanonicalValue()}})},
                     {"cell_latch", O({{"causes", A({})}, {"latched", B(false)}})},
                     {"component_states", A({})},
                     {"rule_holds", A({})},
                     {"execution_blocks", A({})},
                     // OD-510 (6): no physical composition (publication 0, capacities 0).
                     {"publication_generation", N(0.0)},
                     {"capacities", CellCapacities(0)},
                     // OD-650 round 4: null with no composition.
                     {"rule_catalog", CanonicalValue()}};
  flatbuffers::FlatBufferBuilder builder;
  const auto frame = sj::FromCanonicalValue(
      builder, sj::TableIndex("L1FactFrame"),
      O({{"fact", O({{"subject", O({})}, {"value", O(value)}})}, {"edges", A({})}, {"edge_count", N(0.0)}}),
      {{"L1Fact", "cell"}});
  builder.Finish(link::CreateL1Frame(builder, link::L1Message::fact, frame), link::L1FrameIdentifier());
  return Copy(builder.GetBufferPointer(), builder.GetSize());
}

class Targets final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &applied) override {
    // The selection and both artifacts are kept, typed.
    EXPECT_NE(applied.selection(), nullptr);
    EXPECT_NE(applied.program(), nullptr);
    EXPECT_NE(applied.binding(), nullptr);
    SceneTarget target;
    target.capture = SceneCapture{"sha256:applied", T("p1"), "binding", "bundle", "graph"};
    target.operations = operations;
    return target;
  }
  std::vector<SceneAddObject> operations;
};

class Outcome final : public ScenePreparationSink {
 public:
  void OnSceneStep(const std::string_view step) override { steps.emplace_back(step); }
  void OnScenePrepared(std::variant<Object, TypedError> value) override { outcome = std::move(value); }
  std::vector<std::string> steps;
  std::optional<std::variant<Object, TypedError>> outcome;
};

/// Stands in for the cycle owner: F8 and F17 reach the job (OnGlobalFact).
class Forward final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand) override {}
  void OnGlobalFact(const LinkFrame &) override {
    if (job != nullptr)
      job->OnSceneFact();
  }
  ScenePreparation *job{nullptr};
};

struct SceneRig {
  explicit SceneRig(std::vector<SceneAddObject> operations,
                    ScenePreparation::Options options = {ScenePreparation::Mode::kPrepare,
                                                         std::string("sha256:applied"), std::nullopt,
                                                         std::nullopt})
      : loop(clock, log), requests(loop) {
    loop.AttachLink(LinkId::kManager, manager);
    loop.SetClient(forward);
    targets.operations = std::move(operations);
    PostCell(41.0);
    job = std::make_unique<ScenePreparation>(requests, loop, keys, targets, outcome, std::move(options));
    forward.job = job.get();
    job->Start();
    Settle();
  }
  ~SceneRig() { loop.ForgetOwnerSink(*job); }
  SceneRig(const SceneRig &) = delete;
  SceneRig &operator=(const SceneRig &) = delete;

  void Settle() {
    while (loop.Turn()) {
    }
  }
  /// A verified frame of `link`, handed to the loop as its port does.
  void Deliver(const LinkId link, const std::vector<std::uint8_t> &bytes) {
    ASSERT_TRUE(engine_link::Verify(WireLink(link), std::span<const std::uint8_t>(bytes)));
    const auto frame =
        LinkFrame::Of(link, std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
    ASSERT_TRUE(frame.has_value());
    loop.Arrive(*frame);
    Settle();
  }
  void PostCell(const double admission_generation) {
    Deliver(LinkId::kExecutionHost, CellFactBytes(admission_generation));
  }

  [[nodiscard]] const SentRequest &Last() const { return manager.sent.back(); }
  /// The selection, then the two artifacts it names, read by identity (S2.7).
  void AnswerSelection(Object selection = Applied()) {
    Answer(std::move(selection));
    if (outcome.outcome.has_value())
      return;  // refused at the selection
    EXPECT_EQ(Last().command, "applied_program");
    EXPECT_EQ(*Find(Last().members, "program_revision"), T("p1"));
    Answer(Read("applied_program", ProgramArtifact()));
    EXPECT_EQ(Last().command, "applied_binding");
    EXPECT_EQ(*Find(Last().members, "program_binding_id"), T("binding"));
    Answer(Read("applied_binding", BindingArtifact()));
  }
  /// The last request's result (its own arm) with today's JSON `value`.
  void Answer(Object value) { Deliver(LinkId::kManager, ResultBytes(Last().request_id, Last().arm, std::move(value))); }
  void Refuse(const std::string &code) { Deliver(LinkId::kManager, RefusalBytes(Last().request_id, code)); }
  /// The scene owner's failed commit (OD-499 (47)): the commit's result
  /// with the owner's typed `error` (`code`, `reason`, its arm's `details`)
  /// and its typed `projection_status` (manager_daemon.cpp SendSceneCommit).
  void FailCommit(const std::string &code, Object details, const std::string &projection_status,
                  const std::optional<ErrorReason> reason = std::nullopt) {
    Object error{{"code", T(code)}, {"details", O(std::move(details))}, {"producer", T("manager")}};
    if (reason.has_value())
      error.emplace_back("reason", T(std::string(link::EnumNameErrorReason(*reason))));
    Answer({{"committed_projection_revision", CanonicalValue()},
            {"error", O(std::move(error))},
            {"projection_status", T(projection_status)},
            {"replay_status", T("accepted_new")},
            {"request_key", T("key")},
            {"transaction_sequence", CanonicalValue()},
            {"update_status", CanonicalValue()}});
  }
  [[nodiscard]] std::vector<std::string> Commits() const {
    std::vector<std::string> kinds;
    for (const auto &request : manager.sent)
      if (request.command == "scene_commit") {
        const auto &operation = Find(Find(request.members, "transaction")->as_object(), "operation")->as_object();
        kinds.push_back(Find(operation, "kind")->as_string() + ":" +
                        (Find(operation, "scene_resource_id") != nullptr
                             ? Find(operation, "scene_resource_id")->as_string()
                             : std::string()));
      }
    return kinds;
  }

  FakeClock clock;
  NoLog log;
  EventLoop loop;
  ManagerSender manager;
  Forward forward;
  LoopOwnerRequests requests;
  RunnerKeyMinter keys;
  Targets targets;
  Outcome outcome;
  std::unique_ptr<ScenePreparation> job;
};

TEST(ScenePreparation, AnExactCellFrameSceneIsAReadOnlyFastPath) {
  SceneRig rig({Add("a")});
  EXPECT_EQ(rig.Last().command, "applied_selection");
  rig.AnswerSelection();  // S1.10's reply
  EXPECT_EQ(rig.Last().command, "scene_owner_read");
  rig.Answer(View({SceneObject("a")}));
  rig.Answer(View({SceneObject("a")}));  // verify_initial_scene
  rig.Answer(Applied());                 // unchanged during preparation
  EXPECT_TRUE(rig.Commits().empty());
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &prepared = std::get<Object>(*rig.outcome.outcome);
  EXPECT_EQ(*Find(prepared, "status"), T("prepared"));
  EXPECT_EQ(*Find(prepared, "admission_generation"), IntegerValue(41));
  EXPECT_EQ(*Find(Find(prepared, "prepared_scene")->as_object(), "schema_version"),
            T("manyforge.prepared_program_scene.v1"));
}

// The desired-scene digest is an identity over today's canonical JSON of the
// operations: the typed target hashes to the bytes the JSON operations did
// (each shape, the mass, the cell frame named by the view).
TEST(ScenePreparation, TheDesiredSceneDigestIsTheDigestOfTheOperationsJson) {
  SceneAddObject sphere = Add("b", 0.5);
  sphere.shape = SceneCommitSphere{0.2};
  sphere.mass_kg = 1.5;
  SceneAddObject cylinder = Add("c", -0.25);
  cylinder.shape = SceneCommitCylinder{0.3, 0.05};
  cylinder.pose.orientation = {0.5, 0.5, -0.5, 0.5};
  SceneAddObject mesh = Add("d", 1.0);
  mesh.shape = SceneCommitMesh{"asset://part.stl", {1.0, 2.0, 3.0}};
  SceneRig rig({Add("a"), sphere, cylinder, mesh});
  rig.AnswerSelection();
  const auto owner = [](const std::string &id, CanonicalValue shape, CanonicalValue pose) {
    return O({{"scene_resource_id", T(id)},
              {"collision_shapes", A({std::move(shape)})},
              {"placement", O({{"kind", T("cell_fixed")}, {"cell_id", T("cell")}, {"pose_in_cell", std::move(pose)}})}});
  };
  const CanonicalValue turned =
      O({{"position_m", O({{"x_m", N(-0.25)}, {"y_m", N(0.0)}, {"z_m", N(0.0)}})},
         {"orientation", O({{"x", N(0.5)}, {"y", N(-0.5)}, {"z", N(0.5)}, {"w", N(0.5)}})}});
  CanonicalValue::Array objects{
      owner("a", Box(), PoseAt(0.0)),
      owner("b", O({{"type", T("sphere")}, {"sphere_radius_m", N(0.2)}}), PoseAt(0.5)),
      owner("c", O({{"type", T("cylinder")}, {"cylinder_height_m", N(0.3)}, {"cylinder_radius_m", N(0.05)}}), turned),
      owner("d",
            O({{"type", T("mesh")}, {"mesh_content_digest", T("sha256:" + std::string(64U, 'a'))},
               {"mesh_resource_uri", T("asset://part.stl")},
               {"mesh_scale", O({{"x_m", N(1.0)}, {"y_m", N(2.0)}, {"z_m", N(3.0)}})}}),
            PoseAt(1.0))};
  rig.Answer(View(objects));
  rig.Answer(View(objects));  // verify_initial_scene
  rig.Answer(Applied());
  EXPECT_TRUE(rig.Commits().empty());  // every object matched, typed
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto *prepared = std::get_if<Object>(&*rig.outcome.outcome);
  ASSERT_NE(prepared, nullptr);
  // The operations as the JSON SceneTargetSource made before they were
  // typed, the cell-frame `cell_id` filled from the view.
  const CanonicalValue cell = O({{"kind", T("cell_frame")}, {"cell_id", T("cell")}});
  const CanonicalValue::Array operations{
      O({{"kind", T("add_object")}, {"scene_resource_id", T("a")}, {"shape", Box()}, {"pose", PoseAt(0.0)},
         {"frame_ref", cell}}),
      O({{"kind", T("add_object")}, {"scene_resource_id", T("b")},
         {"shape", O({{"type", T("sphere")}, {"sphere_radius_m", N(0.2)}})}, {"pose", PoseAt(0.5)},
         {"frame_ref", cell}, {"mass_kg", N(1.5)}}),
      O({{"kind", T("add_object")}, {"scene_resource_id", T("c")},
         {"shape", O({{"type", T("cylinder")}, {"cylinder_radius_m", N(0.05)}, {"cylinder_height_m", N(0.3)}})},
         {"pose", turned}, {"frame_ref", cell}}),
      O({{"kind", T("add_object")}, {"scene_resource_id", T("d")},
         {"shape", O({{"type", T("mesh")}, {"mesh_resource_uri", T("asset://part.stl")},
                      {"mesh_scale", O({{"x_m", N(1.0)}, {"y_m", N(2.0)}, {"z_m", N(3.0)}})}})},
         {"pose", PoseAt(1.0)}, {"frame_ref", cell}})};
  const CanonicalValue document = O({{"applied_record_digest", T("sha256:applied")},
                                     {"program_revision", T("p1")},
                                     {"program_binding_id", T("binding")},
                                     {"retained_bundle_id", T("bundle")},
                                     {"graph_revision", T("graph")},
                                     {"objects", A(operations)}});
  EXPECT_EQ(*Find(Find(*prepared, "prepared_scene")->as_object(), "desired_scene_digest"),
            T(content_identity::sha256_digest(content_identity::canonical_json(document))));
}

TEST(ScenePreparation, OnlyTheChangedObjectIsUpsertedAndAnExtraOneRemovedInTheSourcesOrder) {
  SceneRig rig({Add("a"), Add("b", 0.5)});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a"), SceneObject("b"), SceneObject("c")}));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"upsert_object:b"}));
  const auto &transaction = Find(rig.Last().members, "transaction")->as_object();
  EXPECT_EQ(*Find(transaction, "expected_admission_generation"), IntegerValue(41));
  // The cell-frame pose names the view's cell.
  EXPECT_EQ(*Find(Find(Find(transaction, "operation")->as_object(), "frame_ref")->as_object(), "cell_id"),
            T("cell"));
  rig.Answer(Committed(2.0));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"upsert_object:b", "remove_object:c"}));
  rig.Answer(Committed(3.0));
  rig.Answer(View({SceneObject("a"), SceneObject("b", 0.5)}, 3.0));  // verified readback
  rig.Answer(View({SceneObject("a"), SceneObject("b", 0.5)}, 3.0));  // verify
  rig.Answer(Applied());
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome.outcome));
}

/// `object` as a live pose source left it.
[[nodiscard]] CanonicalValue Observed(const CanonicalValue &object) {
  Object observed = object.as_object();
  observed.emplace_back("provider_evidence",
                        O({{"provider_instance_id", T("poses")}, {"provider_manifest_id", T("poses")},
                           {"provider_manifest_revision", T("1")}, {"provider_source_epoch", T("1")}}));
  return O(std::move(observed));
}

// An object a live source has moved is always restored. The source may move it
// again before the check: that pose is accepted, nothing else about the object.
TEST(ScenePreparation, ALivePoseAfterTheRestoreIsAccepted) {
  Object wrong_shape = SceneObject("a").as_object();
  for (auto &[name, value] : wrong_shape)
    if (name == "collision_shapes")
      value = A({Box(), Box()});
  const struct {
    const char *name;
    CanonicalValue object;
    bool prepared;
  } cases[] = {{"moved", Observed(SceneObject("a", 0.7)), true},
               {"same pose", Observed(SceneObject("a")), true},
               {"no live source", SceneObject("a", 0.7), false},
               {"wrong shape", Observed(O(wrong_shape)), false}};
  for (const auto &test : cases) {
    SCOPED_TRACE(test.name);
    SceneRig rig({Add("a")});
    rig.AnswerSelection();
    rig.Answer(View({Observed(SceneObject("a"))}));
    ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"upsert_object:a"}));
    rig.Answer(Committed(2.0));
    rig.Answer(View({test.object}, 3.0));
    if (test.prepared) {
      rig.Answer(View({test.object}, 3.0));
      rig.Answer(Applied());
    }
    ASSERT_TRUE(rig.outcome.outcome.has_value());
    EXPECT_EQ(std::holds_alternative<Object>(*rig.outcome.outcome), test.prepared);
    if (!test.prepared) {
      EXPECT_EQ(std::get<TypedError>(*rig.outcome.outcome).reason(), ErrorReason::scene_not_published);
    }
  }
}

/// A perception component's observed-set member (OD-465, spec 210 §3.9.3).
[[nodiscard]] CanonicalValue SetMember(const std::string &id) {
  Object object = SceneObject(id).as_object();
  object.emplace_back("observed_set", O({{"perception_component_id", T("bin_perception")}}));
  return O(std::move(object));
}

// OD-465 (6): run start keeps the observed set: its members are neither
// matched, removed nor part of the proof.
TEST(ScenePreparation, RunStartKeepsTheObservedSet) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a"), SetMember("bin_perception.part.1.0"), SceneObject("c")}));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:c"}));
  rig.Answer(Committed(2.0));
  rig.Answer(View({SceneObject("a"), SetMember("bin_perception.part.1.0")}, 2.0));  // verified readback
  rig.Answer(View({SceneObject("a"), SetMember("bin_perception.part.1.0")}, 2.0));  // verify
  rig.Answer(Applied());
  EXPECT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:c"}));
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome.outcome));
}

// A Reset's restore (with its scene authorization) removes the set's members.
TEST(ScenePreparation, AResetRestoreRemovesTheObservedSet) {
  const Object authorization{
      {"program_run_id", IntegerValue(1)},
      {"cycle_claim_generation", IntegerValue(3)},
      {"terminal_or_settlement_reference", T("terminal")},
      {"program_cycle_status",
       O({{"cycle_generation", IntegerValue(2)},
          {"state", T("resetting")},
          {"program_run_id", IntegerValue(1)},
          {"cycle_claim_generation", IntegerValue(3)},
          {"terminal_or_settlement_reference", T("terminal")},
          {"accepted_reset", CanonicalValue()}})}};
  SceneRig rig({Add("a")}, {ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt,
                            authorization, true});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a"), SetMember("bin_perception.part.1.0")}));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:bin_perception.part.1.0"}));
  const auto &transaction = Find(rig.Last().members, "transaction")->as_object();
  EXPECT_EQ(*Find(transaction, "program_reset_scene_authorization"), O(authorization));
}

// OD-468 (12): every Program Reset's restore removes the set, also without
// a scene authorization (its commits carry the admission generation).
TEST(ScenePreparation, AResetRestoreWithoutAuthorizationRemovesTheObservedSet) {
  SceneRig rig({Add("a")}, {ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt,
                            std::nullopt, true});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a"), SetMember("bin_perception.part.1.0")}));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:bin_perception.part.1.0"}));
  const auto &transaction = Find(rig.Last().members, "transaction")->as_object();
  EXPECT_TRUE(Find(transaction, "program_reset_scene_authorization")->is_null());
  EXPECT_EQ(*Find(transaction, "expected_admission_generation"), IntegerValue(41));
}

TEST(ScenePreparation, ANewerRevisionOfTheSameSceneStillVerifies) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a")}, 1.0));
  rig.Answer(View({SceneObject("a")}, 9.0));  // a pose source advanced the revision
  rig.Answer(Applied());
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome.outcome));
}

// CHANGED by NM-5: the runner polled for 2 s; the engine waits, visibly, for
// the next pushed F8 or F17 change, reads again and resends with a new key.
TEST(ScenePreparation, AnAuthoringRaceWaitsForThePushedChangeAndRetriesWithANewKey) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  ASSERT_EQ(rig.Commits().size(), 1U);
  const auto first_key = Find(Find(Find(rig.Last().members, "transaction")->as_object(), "request_context")
                                  ->as_object(),
                              "request_key")->as_string();
  // OD-499 (47): the owner's no-effect failure is the commit's typed result.
  rig.FailCommit("authoring_not_ready", {}, "not_attempted");
  EXPECT_EQ(rig.outcome.steps.back(), "waiting_for_scene_authoring");
  const std::size_t sent = rig.manager.sent.size();
  rig.PostCell(42.0);
  ASSERT_EQ(rig.manager.sent.size(), sent + 1U);
  EXPECT_EQ(rig.Last().command, "scene_owner_read");
  rig.Answer(View({}, 2.0));
  ASSERT_EQ(rig.Commits().size(), 2U);
  const auto &transaction = Find(rig.Last().members, "transaction")->as_object();
  EXPECT_NE(Find(Find(transaction, "request_context")->as_object(), "request_key")->as_string(), first_key);
  EXPECT_EQ(*Find(transaction, "expected_admission_generation"), IntegerValue(42));
}

TEST(ScenePreparation, AnotherRefusalFailsWithItsTypedCause) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  rig.Refuse("scene_projection_revision_stale");
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &failure = std::get<TypedError>(*rig.outcome.outcome);
  EXPECT_EQ(failure.code(), "program_scene_preparation_failed");
  EXPECT_EQ(failure.reason(), std::optional<ErrorReason>(ErrorReason::owner_refused));
  // Its arm (program_run) shows only its nullable run members, null here.
  for (const auto &[name, value] : PresentedDetails(failure))
    EXPECT_TRUE(value.is_null()) << name;
  // The refusal is the failure's typed cause (C18; no details, OD-547 (3)): a refusal is a
  // request the Manager answered without the owner's outcome (no status).
  const link::ErrorCause *cause = failure.cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "scene_projection_revision_stale");
  EXPECT_EQ(cause->producer()->string_view(), "manager");
}

// OD-499 (60) P7 (C18/C19): an uncertain commit keeps its cause's typed
// reason whatever its code (here manager_command_unavailable's
// `limit_expired`), not only authoring_not_ready's.
TEST(ScenePreparation, AnUncertainCommitKeepsTheTypedDetailsOfEveryArm) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  rig.FailCommit("manager_command_unavailable", {}, "failed_projection_uncertain", ErrorReason::limit_expired);
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &failure = std::get<TypedError>(*rig.outcome.outcome);
  EXPECT_EQ(failure.code(), "program_scene_preparation_failed");
  EXPECT_EQ(failure.reason(), std::optional<ErrorReason>(ErrorReason::owner_refused));
  const link::ErrorCause *cause = failure.cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "manager_command_unavailable");
  EXPECT_EQ(cause->reason(), std::optional<ErrorReason>(ErrorReason::limit_expired));
}

// OD-499 (47): a failed commit the owner proved without effect fails the
// preparation with its cause, and no uncertain-commit details.
TEST(ScenePreparation, ANoEffectFailedCommitFailsWithoutUncertainDetails) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  rig.FailCommit("scene_projection_revision_stale", {}, "rejected_rollback_proven");
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &failure = std::get<TypedError>(*rig.outcome.outcome);
  EXPECT_EQ(failure.code(), "program_scene_preparation_failed");
  EXPECT_EQ(failure.reason(), std::optional<ErrorReason>(ErrorReason::owner_refused));
  // The preparation's arm (program_run) holds only its nullable run members,
  // null here: the owner's error is the whole cause, and the failure names
  // no uncertain-commit details.
  for (const auto &[name, value] : PresentedDetails(failure))
    EXPECT_TRUE(value.is_null()) << name;
  const link::ErrorCause *cause = failure.cause();
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(cause->code()->string_view(), "scene_projection_revision_stale");
}

// OD-499 (47): a refused commit (the Manager answered without the owner's
// outcome) is not proven without effect: authoring_not_ready refused that
// way is not retried.
TEST(ScenePreparation, ARefusedCommitIsNotRetriedAsANoEffectAuthoringRace) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  rig.Refuse("authoring_not_ready");
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_EQ(std::get<TypedError>(*rig.outcome.outcome).code(), "program_scene_preparation_failed");
  EXPECT_EQ(rig.Commits().size(), 1U);
}

TEST(ScenePreparation, AnAppliedProgramThatChangedIsStale) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection(Applied("sha256:other"));
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_EQ(std::get<TypedError>(*rig.outcome.outcome).code(), "program_run_applied_selection_stale");
}

// --- The clear of an empty Applied Scene. ---

[[nodiscard]] ScenePreparation::Options ClearOptions() {
  return {ScenePreparation::Mode::kClear, std::string("sha256:applied"), std::nullopt, std::nullopt};
}

[[nodiscard]] Object AppliedStatus() {
  return Read("applied_status", {{"deployment_revision", T("deployment")},
                                 {"executable", B(false)},
                                 {"graph_revision", T("graph")},
                                 {"non_executable", CanonicalValue()},
                                 {"program", CanonicalValue()},
                                 {"program_binding_id", CanonicalValue()},
                                 {"program_revision", CanonicalValue()},
                                 {"record_digest", T("sha256:applied")},
                                 {"retained_bundle_id", T("bundle")},
                                 {"origin", Origin()},
                                 {"schema_version", T("manyforge.applied_status.v1")}});
}

[[nodiscard]] Object Activation(const std::string &digest = "sha256:applied") {
  return Read("committed_activation", {{"apply_generation", N(1.0)},
                                       {"apply_id", N(3.0)},
                                       {"program", CanonicalValue()},
                                       {"program_frame_facts", CanonicalValue()},
                                       {"program_binding_id", CanonicalValue()},
                                       {"retained_bundle_id", T("bundle")},
                                       {"graph_revision", T("graph")},
                                       {"publication_generation", N(1.0)},
                                       {"record_digest", T(digest)},
                                       {"origin", Origin()},
                                       {"scene_initialization", T("initialize")},
                                       {"schema_version", T("manyforge.committed_activation.v1")}});
}

TEST(SceneClear, AnEmptyApplyClearsTheSceneThroughOwnerTransactions) {
  SceneRig rig({}, ClearOptions());
  EXPECT_EQ(rig.Last().command, "applied_status");
  rig.Answer(AppliedStatus());
  rig.Answer(Activation());
  rig.Answer(View({SceneObject("a"), SceneObject("b")}));
  rig.Answer(Activation());  // is_current before the write
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:a"}));
  rig.Answer(Committed(2.0));
  rig.Answer(View({SceneObject("b")}, 2.0));
  rig.Answer(Activation());
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:a", "remove_object:b"}));
  rig.Answer(Committed(3.0));
  rig.Answer(View({}, 3.0));
  rig.Answer(Activation());  // the last check
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &prepared = std::get<Object>(*rig.outcome.outcome);
  EXPECT_EQ(*Find(Find(prepared, "prepared_scene")->as_object(), "state"), T("succeeded"));
}

TEST(SceneClear, ASupersededApplyStopsBeforeTheNextSceneWrite) {
  SceneRig rig({}, ClearOptions());
  rig.Answer(AppliedStatus());
  rig.Answer(Activation());
  rig.Answer(View({SceneObject("a")}));
  rig.Answer(Activation("sha256:newer"));  // another Apply arrived
  EXPECT_TRUE(rig.Commits().empty());
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_EQ(*Find(Find(std::get<Object>(*rig.outcome.outcome), "prepared_scene")->as_object(), "state"),
            T("superseded"));
}

TEST(SceneClear, ARefusedDetachKeepsThePart) {
  SceneRig rig({}, ClearOptions());
  rig.Answer(AppliedStatus());
  rig.Answer(Activation());
  rig.Answer(View({}, 1.0, {Attachment("att", "part")}));
  rig.Answer(Activation());
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"detach_carried_object:"}));
  // OD-499 (47): the owner's no-effect failure is the commit's typed result.
  rig.FailCommit("carried_object_attachment_stale", {}, "not_attempted");
  rig.Answer(Activation());  // the last check
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &scene = Find(std::get<Object>(*rig.outcome.outcome), "prepared_scene")->as_object();
  EXPECT_EQ(*Find(scene, "state"), T("partial"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
