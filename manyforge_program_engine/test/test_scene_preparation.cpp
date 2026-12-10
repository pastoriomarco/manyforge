// S2.4 / RP-09: scene preparation of the Applied Program (runtime.py
// `prepare_applied_scene`; production_ports.py `prepare_initial_scene`,
// `verify_initial_scene`, `clear_applied_scene`). The Manager's L2 answers
// are posted by hand; F8 by hand. References (PHASE0-TEST-INVENTORY.md):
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
// encodes it (manager_daemon.cpp SendRefusal: the `authoring_not_ready` arm,
// else the fallback arm, the text details as `rest_members`).

#include <gtest/gtest.h>

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"

#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <algorithm>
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

/// An initial-scene operation as SceneTargetSource makes it (its cell-frame
/// `cell_id` left empty, filled from the scene view).
[[nodiscard]] Object Add(const std::string &id, const double x = 0.0) {
  return {{"kind", T("add_object")}, {"scene_resource_id", T(id)}, {"shape", Box()},
          {"pose", PoseAt(x)}, {"frame_ref", O({{"kind", T("cell_frame")}, {"cell_id", T("")}})}};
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
  return {{"assistant_mode", T("forbidden")},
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

/// The Manager's refusal of request `request_id`: `code`, its text details
/// (manager_daemon.cpp SendRefusal).
[[nodiscard]] std::vector<std::uint8_t> RefusalBytes(
    const std::uint64_t request_id, const std::string &code,
    const std::vector<std::pair<std::string, std::string>> &details) {
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  for (const auto &[key, value] : details)
    members.push_back({key, value});
  std::sort(members.begin(), members.end(),
            [](const link::ExecutionErrorDetailEntryIn &a, const link::ExecutionErrorDetailEntryIn &b) { return a.key < b.key; });
  link::LinkErrorIn error{code, "refused", {}, "manager", std::nullopt, std::nullopt};
  link::HistTextValueIdentityIn generation;
  link::HistErrorDetailsAuthoringNotReadyIn not_ready;
  link::HistErrorDetailsFallbackIn fallback;
  if (code == "authoring_not_ready") {
    const auto at = std::find_if(members.begin(), members.end(),
                                 [](const link::ExecutionErrorDetailEntryIn &entry) { return entry.key == "admission_generation"; });
    if (at != members.end()) {
      generation.value = at->value;
      not_ready.admission_generation = {link::HistErrorDetailsAuthoringNotReadyAdmissionGenerationValue::string_value,
                                        &generation};
      members.erase(at);
    }
    if (!members.empty())
      not_ready.rest_members = link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()};
    error.details = {link::HistErrorDetails::authoring_not_ready, &not_ready};
  } else {
    if (!members.empty())
      fallback.rest_members = link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()};
    error.details = {link::HistErrorDetails::fallback, &fallback};
  }
  const link::L2ResultFrameIn result{request_id, {}, &error};
  link::L2FrameIn root;
  root.message = {link::L2Message::result, &result};
  link::Encoder encoder(16U * 1024U * 1024U, 1U << 16U, false);
  encoder.Begin();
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
                     {"capacities", O({
                                        {"components", N(0.0)},
                                        {"participants", N(0.0)},
                                        {"participant_resources", N(0.0)},
                                        {"resources", N(0.0)},
                                        {"io_signals", N(0.0)},
                                        {"rules", N(0.0)},
                                        {"rule_read_keys", N(0.0)},
                                        {"rule_inputs", N(0.0)},
                                        {"stop_participants", N(0.0)},
                                        {"component_streams", N(0.0)},
                                        {"scene_resources", N(0.0)},
                                        {"component_targets", N(0.0)},
                                        {"program_bindings", N(0.0)},
                                        {"system_signals", N(0.0)},
                                        {"target_frames", N(0.0)},
                                        {"target_joints", N(0.0)},
                                        {"planning_capabilities", N(0.0)},
                                        {"control_domains", N(0.0)}})}};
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
  std::vector<Object> operations;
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
  explicit SceneRig(std::vector<Object> operations,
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
  void Refuse(const std::string &code, const std::vector<std::pair<std::string, std::string>> &details = {}) {
    Deliver(LinkId::kManager, RefusalBytes(Last().request_id, code, details));
  }
  /// The scene owner's failed commit (OD-499 (47)): the commit's result
  /// with the owner's typed `error` (`code`, its `details` shape) and
  /// its typed `projection_status` (manager_daemon.cpp SendSceneCommit).
  void FailCommit(const std::string &code, Object details, const std::string &projection_status) {
    Answer({{"committed_projection_revision", CanonicalValue()},
            {"error", O({{"code", T(code)}, {"message", T("refused")}, {"details", O(std::move(details))},
                         {"producer", T("manager")}})},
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
  const Object details = PresentedDetails(failure);
  EXPECT_EQ(*Find(details, "cause_code"), T("scene_projection_revision_stale"));
  EXPECT_EQ(*Find(details, "cause_producer"), T("manager"));
  EXPECT_EQ(*Find(details, "cause_message"), T("refused"));
  // The commit's outcome is unknown (no projection status): its details too.
  EXPECT_NE(Find(details, "cause_details"), nullptr);
}

// OD-499 (60) P7 (C18/C19): an uncertain commit keeps its cause's typed
// details whatever their arm (here manager_command_unavailable's reason),
// not only the fallback's and authoring_not_ready's.
TEST(ScenePreparation, AnUncertainCommitKeepsTheTypedDetailsOfEveryArm) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({}));
  rig.FailCommit("manager_command_unavailable", {{"reason", T("limit_expired")}}, "failed_projection_uncertain");
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &failure = std::get<TypedError>(*rig.outcome.outcome);
  EXPECT_EQ(failure.code(), "program_scene_preparation_failed");
  const Object details = PresentedDetails(failure);
  EXPECT_EQ(*Find(details, "cause_code"), T("manager_command_unavailable"));
  ASSERT_NE(Find(details, "cause_details"), nullptr);
  EXPECT_EQ(*Find(details, "cause_details"), O({{"reason", T("limit_expired")}}));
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
  const Object details = PresentedDetails(failure);
  EXPECT_EQ(*Find(details, "cause_code"), T("scene_projection_revision_stale"));
  EXPECT_EQ(Find(details, "cause_details"), nullptr);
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
                                 {"message", CanonicalValue()},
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
