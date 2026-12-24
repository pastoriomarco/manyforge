#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"
#include <manyforge_link_schema/schema_json.hpp>

#include <manyforge_scene/scene_transaction_codec.hpp>

#include <algorithm>
#include <initializer_list>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue SceneText(std::string value) { return CanonicalValue(std::move(value)); }
CanonicalValue SceneObjectValue(Object value) { return CanonicalValue(std::move(value)); }
CanonicalValue SceneArrayValue(Array value) { return CanonicalValue(std::move(value)); }

using manyforge::link::schema_json::FindMember;

/// A scene revision `rN` as the owner's typed revision number N.
CanonicalValue RevisionNumber(const std::string &revision) {
  return IntegerValue(std::stoll(revision.substr(1U)));
}

Object Projection(std::string revision, std::string scene = "scene") {
  return {{"retained_bundle_id", SceneText("bundle")},
          {"graph_revision", SceneText("graph")},
          {"scene_revision", SceneObjectValue({{"scene_id", SceneText(std::move(scene))},
                                               {"revision_id", RevisionNumber(revision)},
                                               {"content_hash", SceneText("sha256:scene")}})}};
}

CanonicalValue IdentityPose() {
  return SceneObjectValue(
      {{"position_m", SceneObjectValue({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
       {"orientation", SceneObjectValue({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
}

CanonicalValue BoxShape() {
  return SceneObjectValue({{"type", SceneText("box")},
                           {"box_dimensions_m", SceneObjectValue({{"x_m", Num(0.1)}, {"y_m", Num(0.1)}, {"z_m", Num(0.1)}})}});
}

/// A carried-object attachment as the logical-scene owner publishes it
/// (CarriedObjectAttachment, every member).
CanonicalValue Attachment(std::string id, std::string resource, std::string component = "gripper",
                          std::string target = "gripper") {
  return SceneObjectValue(
      {{"carried_object_attachment_id", SceneText(std::move(id))},
       {"carried_object_attachment_revision", SceneText("attachment-revision")},
       {"carrier_frame_ref", SceneObjectValue({{"kind", SceneText("component_frame")},
                                               {"controllable_component_id", SceneText(component)},
                                               {"frame_role_id", SceneText("tcp")},
                                               {"model_instance_id", SceneText(component + "-model")}})},
       {"command_target_id", SceneText(std::move(target))},
       {"controllable_component_id", SceneText(component)},
       {"pose_in_carrier_frame", IdentityPose()},
       {"scene_resource_id", SceneText(std::move(resource))},
       {"touch_body_roles", SceneArrayValue({})}});
}

/// A scene object as the owner publishes it (a cell-fixed box).
CanonicalValue OwnerObject(const char *id) {
  return SceneObjectValue({{"scene_resource_id", SceneText(id)},
                           {"collision_shapes", SceneArrayValue({BoxShape()})},
                           {"placement", SceneObjectValue({{"kind", SceneText("cell_fixed")},
                                                           {"cell_id", SceneText("cell")},
                                                           {"pose_in_cell", IdentityPose()}})}});
}

/// `scene_owner_read`'s answer (SceneSceneOwnerReadResult, every member).
Object ViewOf(std::string revision, Array objects, Array attachments, std::string scene) {
  const CanonicalValue number = RevisionNumber(revision);
  return {{"projection_revision", SceneObjectValue(Projection(revision, scene))},
          {"logical_scene",
           SceneObjectValue(
               {{"cell_id", SceneText("cell")},
                {"objects", SceneArrayValue(std::move(objects))},
                {"carried_object_attachments", SceneArrayValue(std::move(attachments))},
                {"configured_collision_policy",
                 SceneObjectValue({{"allowed_touch_link_pairs", SceneArrayValue({})},
                                   {"policy_id", SceneText("policy")},
                                   {"require_full_diagnostics", CanonicalValue(false)},
                                   {"revision", SceneObjectValue({{"content_hash", SceneText("sha256:policy")},
                                                                  {"revision_id", IntegerValue(1)}})},
                                   {"static_body_ids", SceneArrayValue({})}})},
                {"policy_epoch", IntegerValue(1)},
                {"revision", SceneObjectValue({{"scene_id", SceneText(std::move(scene))},
                                               {"content_hash", SceneText("sha256:scene")},
                                               {"revision_id", number}})},
                {"topology_epoch", IntegerValue(1)},
                {"transaction_sequence", number}})}};
}

Object View(std::string revision, std::initializer_list<const char *> ids, Array attachments = {},
            std::string scene = "scene") {
  Array objects;
  for (const char *id : ids) objects.push_back(OwnerObject(id));
  return ViewOf(std::move(revision), std::move(objects), std::move(attachments), std::move(scene));
}

/// A run-start read's result: `{read, value}`.
Object Read(const std::string &read, Object value) {
  return {{"read", SceneText(read)}, {"value", SceneObjectValue(std::move(value))}};
}

CanonicalValue Origin() {
  return SceneObjectValue({{"kind", SceneText("scenario")}, {"project_path", SceneText("/projects/s")},
                           {"scenario_id", SceneText("s")}, {"source_document_digest", SceneText("sha256:doc")}});
}

/// The Applied selection (AppliedSelection, every member).
Object Selection(const std::string &record_digest = "sha256:applied") {
  return {{"assistant_mode", SceneText("optional")},
          {"assistant_projection", CanonicalValue()},
          {"baseline_program_binding_id", SceneText("binding")},
          {"deployment_revision", SceneText("deployment")},
          {"graph_revision", SceneText("graph")},
          {"node_environment_digest", SceneText("sha256:environment")},
          {"owner_identities", SceneArrayValue({})},
          {"preparation_digest", SceneText("sha256:preparation")},
          {"program", SceneText("p1")},
          {"program_binding", SceneText("binding")},
          {"program_frame_facts",
           SceneObjectValue({{"identities", SceneObjectValue({{"graph_revision", SceneText("graph")},
                                                              {"program_binding_id", SceneText("binding")},
                                                              {"program_revision", SceneText("p1")},
                                                              {"record_digest", SceneText(record_digest)},
                                                              {"retained_bundle_id", SceneText("bundle")}})}})},
          {"program_binding_id", SceneText("binding")},
          {"program_revision", SceneText("p1")},
          {"retained_bundle_id", SceneText("bundle")},
          {"source_document_digest", SceneText("sha256:doc")},
          {"scenario_id", SceneText("s")},
          {"project_path", SceneText("/projects/s")},
          {"schema_version", SceneText("manyforge.applied_selection.v1")},
          {"simulation_scene", CanonicalValue()},
          {"source", SceneObjectValue({{"record_digest", SceneText(record_digest)},
                                       {"semantic_content_digest", SceneText("sha256:semantic")},
                                       {"source_generation", IntegerValue(1)},
                                       {"source_owner_id", SceneText("manager")}})}};
}

/// The Program document (ProgramDocument) with the initial scene `scene`.
CanonicalValue ProgramDocumentOf(Array scene) {
  return SceneObjectValue(
      {{"api_version", SceneText("manyforge.program.v5")},
       {"blackboard", SceneObjectValue({{"keys", SceneArrayValue({})}, {"namespaces", SceneArrayValue({})}})},
       {"catalog", SceneObjectValue({{"api_version", SceneText("manyforge.node_catalog.v4")},
                                     {"content_version", SceneText("5.2.0")}})},
       {"program_profile", SceneText("manyforge-cell-v1")},
       {"program_revision", SceneText("p1")},
       {"scene", SceneArrayValue(std::move(scene))},
       {"tree", SceneObjectValue({{"children", SceneArrayValue({})},
                                  {"instance_id", SceneText("root")},
                                  {"node_id", SceneText("sequence")},
                                  {"parameters", SceneObjectValue({})}})}});
}

/// The Program Binding document (ProgramBindingDocument, every list empty).
CanonicalValue BindingDocument() {
  return SceneObjectValue(
      {{"api_version", SceneText("manyforge.program_binding.v1")},
       {"collision_body_bindings", SceneArrayValue({})},
       {"collision_rule_bodies", SceneArrayValue({})},
       {"component_bindings", SceneArrayValue({})},
       {"frame_bindings", SceneArrayValue({})},
       {"graph_revision", SceneText("graph")},
       {"node_environment", SceneObjectValue({{"catalog_digest", SceneText("sha256:catalog")},
                                              {"catalog_id", SceneText("manyforge_builtin")},
                                              {"content_version", SceneText("5.2.0")},
                                              {"environment_digest", SceneText("sha256:environment")}})},
       {"node_policies", SceneArrayValue({})},
       {"program_binding_id", SceneText("binding")},
       {"program_revision", SceneText("p1")},
       {"provenance", SceneObjectValue({{"binding_compiler_contract_digest", SceneText("sha256:compiler")},
                                        {"resolved_output_records", SceneArrayValue({})},
                                        {"source_records", SceneArrayValue({})}})},
       {"retained_bundle_id", SceneText("bundle")},
       {"signal_bindings", SceneArrayValue({})},
       {"target_bindings", SceneArrayValue({})}});
}

Object ProgramArtifact(Array scene = {}) {
  return {{"program", ProgramDocumentOf(std::move(scene))}, {"program_revision", SceneText("p1")}};
}
Object BindingArtifact() { return {{"program_binding", BindingDocument()}, {"program_binding_id", SceneText("binding")}}; }

/// The Applied Program as the engine reads it on L2 (applied_reads.hpp), its
/// Program's initial scene `scene`.
AppliedProgram AppliedWithScene(Array scene) {
  AppliedProgram applied;
  const auto keep = [&](const AppliedProgram::Part part, const std::string_view table, const CanonicalValue &json) {
    const OwnedTable typed(table, json);
    applied.Keep(part, typed.bytes(), typed.as<flatbuffers::Table>());
  };
  keep(AppliedProgram::Part::kSelection, "AppliedSelection", SceneObjectValue(Selection()));
  keep(AppliedProgram::Part::kProgram, "AppliedProgramArtifact", SceneObjectValue(ProgramArtifact(std::move(scene))));
  keep(AppliedProgram::Part::kBinding, "AppliedBindingArtifact", SceneObjectValue(BindingArtifact()));
  return applied;
}

/// The binding view the run start reads (no `targets` read).
std::unique_ptr<ProgramBindingView> BindingViewOf(const CanonicalValue &binding, const std::uint64_t generation) {
  const OwnedTable typed("ProgramBindingDocument", binding);
  auto read = ProgramBindingView::Read(*typed.as<link::ProgramBindingDocument>(), nullptr, generation);
  EXPECT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(read));
  if (!std::holds_alternative<std::unique_ptr<ProgramBindingView>>(read)) return nullptr;
  return std::move(std::get<std::unique_ptr<ProgramBindingView>>(read));
}

/// F8 `cell` (CellValue, every member) at `admission_generation`.
Object CellValue(const std::int64_t admission_generation) {
  return {{"admission_generation", IntegerValue(admission_generation)},
          {"authoring_allowed", CanonicalValue(true)},
          {"cell_latch", SceneObjectValue({{"causes", SceneArrayValue({})}, {"latched", CanonicalValue(false)}})},
          {"component_states", SceneArrayValue({})},
          {"execution_blocks", SceneArrayValue({})},
          // OD-510 (6): the targets reply's publication, with the host's capacities.
          {"publication_generation", IntegerValue(1)},
          {"capacities", CellCapacities()},
          // OD-650 round 4: the rule catalog installed for the Applied selection (none).
          {"rule_catalog", SceneObjectValue({{"retained_bundle_id", SceneText("bundle")},
                                  {"graph_revision", SceneText("graph")},
                                  {"program_binding_id", SceneText("binding")},
                                  {"rule_ids", SceneArrayValue({})},
                                  {"read_keys", SceneArrayValue({})}})},
          {"rule_holds", SceneArrayValue({})},
          {"runtime_faults", SceneObjectValue({{"operation_journal_write_fault", CanonicalValue()},
                                               {"program_runner_loss", CanonicalValue()},
                                               {"kernel_internal_fault", CanonicalValue()}})}};
}

/// The scene facts a node's commit reads: F17 `scene_revision` at
/// `projection` and F8 `cell` at `admission_generation`.
void SceneFacts(FakeContext &context, Object projection, const std::int64_t admission_generation) {
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               {{"attachments", SceneArrayValue({})},
                {"projection_revision", SceneObjectValue(std::move(projection))},
                {"scene_revision_id", IntegerValue(1)}},
               LinkId::kManager);
  context.Keep(CellFactKey(), "cell", {}, CellValue(admission_generation));
}

/// `scene_commit`'s answer, committed at `revision` (SceneSceneCommitResult).
Object CommitResult(const std::string &revision) {
  return {{"committed_projection_revision", SceneObjectValue(Projection(revision))},
          {"error", CanonicalValue()},
          {"projection_status", SceneText("committed")},
          {"replay_status", SceneText("accepted_new")},
          {"request_key", SceneText("key")},
          {"transaction_sequence", RevisionNumber(revision)},
          {"update_status", SceneText("geometry_changed")}};
}

struct SceneRig final : SceneTargetSource, ScenePreparationSink, LoopClient {
  explicit SceneRig(ScenePreparation::Options options)
      : requests(engine.loop), job(requests, engine.loop, keys, *this, *this, std::move(options)) {
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.loop.SetClient(*this);
    engine.PostFact("cell", {}, CellValue(41));
    engine.Settle();
    job.Start();
    engine.Settle();
  }

  ~SceneRig() override { engine.loop.ForgetOwnerSink(job); }

  std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &) override {
    return SceneTarget{SceneCapture{"sha256:applied", SceneText("p1"), "binding", "bundle", "graph"}, targets};
  }

  void OnOperatorCommand(OperatorCommand) override {}
  void OnGlobalFact(const LinkFrame &) override { job.OnSceneFact(); }
  void OnSceneStep(std::string_view) override {}
  void OnScenePrepared(std::variant<Object, TypedError> value) override { outcome = std::move(value); }

  const SentRequest &Last() const { return manager.sent.back(); }

  void Reply(Object value) {
    Deliver(engine.loop, ResultFrame(LinkId::kManager, Last().request_id, Last().arm, std::move(value)));
    engine.Settle();
  }

  /// The Manager's refusal of the last request: `code`, its reason and its
  /// typed details (error_details.fbs, by `code`).
  void Refuse(std::string code, std::optional<ErrorReason> reason, Object details = {}) {
    Deliver(engine.loop, RefusalFrame(LinkId::kManager, Last().request_id, std::move(code), std::move(details),
                                      reason, "manager"));
    engine.Settle();
  }
  /// The scene owner's failed commit of the last request (OD-499 (47)): its
  /// result with the owner's typed `error` and typed `projection_status`.
  void FailCommit(std::string code, std::optional<ErrorReason> reason, Object details, std::string projection_status) {
    Object error{{"code", SceneText(std::move(code))},
                 {"details", SceneObjectValue(std::move(details))},
                 {"producer", SceneText("manager")}};
    if (reason.has_value())
      error.emplace_back("reason", SceneText(std::string(link::EnumNameErrorReason(*reason))));
    Reply({{"committed_projection_revision", CanonicalValue()},
           {"error", SceneObjectValue(std::move(error))},
           {"projection_status", SceneText(std::move(projection_status))},
           {"replay_status", SceneText("accepted_new")},
           {"request_key", SceneText("key")},
           {"transaction_sequence", CanonicalValue()},
           {"update_status", CanonicalValue()}});
  }

  void Activation(const std::string &digest = "sha256:applied") {
    Reply(Read("committed_activation", {{"apply_generation", IntegerValue(1)},
                                        {"apply_id", IntegerValue(3)},
                                        {"program", CanonicalValue()},
                                        {"program_frame_facts", CanonicalValue()},
                                        {"program_binding_id", CanonicalValue()},
                                        {"retained_bundle_id", SceneText("bundle")},
                                        {"graph_revision", SceneText("graph")},
                                        {"publication_generation", IntegerValue(1)},
                                        {"record_digest", SceneText(digest)},
                                        {"origin", Origin()},
                                        {"scene_initialization", SceneText("initialize")},
                                        {"schema_version", SceneText("manyforge.committed_activation.v1")}}));
  }

  void OpenClear(Object view) {
    Reply(Read("applied_status", {{"deployment_revision", SceneText("deployment")},
                                  {"executable", CanonicalValue(false)},
                                  {"graph_revision", SceneText("graph")},
                                  {"non_executable", CanonicalValue()},
                                  {"program", CanonicalValue()},
                                  {"program_binding_id", CanonicalValue()},
                                  {"program_revision", CanonicalValue()},
                                  {"record_digest", SceneText("sha256:applied")},
                                  {"retained_bundle_id", SceneText("bundle")},
                                  {"origin", Origin()},
                                  {"schema_version", SceneText("manyforge.applied_status.v1")}}));
    Activation();
    Reply(std::move(view));
  }

  static Object Applied() { return Read("applied_selection", Selection()); }

  void OpenPreparation() {
    Reply(Applied());
    Reply(Read("applied_program", ProgramArtifact()));
    Reply(Read("applied_binding", BindingArtifact()));
  }

  void Committed(const std::string &revision) { Reply(CommitResult(revision)); }

  std::vector<Object> Transactions() const {
    std::vector<Object> transactions;
    for (const auto &request : manager.sent)
      if (request.command == "scene_commit")
        transactions.push_back(SceneObjectValue(request.members).find_object_member("transaction")->as_object());
    return transactions;
  }

  const CanonicalValue *ClearOutcome() const {
    if (!outcome.has_value() || !std::holds_alternative<Object>(*outcome)) return nullptr;
    for (const auto &[key, value] : std::get<Object>(*outcome))
      if (key == "prepared_scene") return &value;
    return nullptr;
  }

  Engine engine;
  FakeSender manager;
  LoopOwnerRequests requests;
  RunnerKeyMinter keys;
  std::vector<SceneAddObject> targets;
  std::optional<std::variant<Object, TypedError>> outcome;
  ScenePreparation job;
};

ScenePreparation::Options ClearOptions() {
  return {ScenePreparation::Mode::kClear, std::string("sha256:applied"), std::nullopt, std::nullopt};
}

Object PopulatedScene() {
  return View("r1", {"old-part", "old-support"}, {Attachment("attachment.old", "old-part", "robot.1", "arm.command")});
}

CanonicalValue Operation(const Object &transaction) { return *FindMember(transaction, "operation"); }

/// The typed pose at (x, 0, z), unrotated.
intent::Pose TypedPoseAt(double x, double z = 0.0) { return intent::Pose{{1.0, 0.0, 0.0, 0.0}, {x, 0.0, z}}; }

/// An initial-scene operation as SceneTargetSource makes it (BoxShape at
/// IdentityPose; its cell-frame `cell_id` left empty).
SceneAddObject AuthoredObject(std::string id) {
  return {std::move(id), SceneCommitBox{{0.1, 0.1, 0.1}}, TypedPoseAt(0.0), SceneCommitCellFrame{}, std::nullopt};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_clears_scene_through_owner_transactions
// Detach in the cell frame before removing the released part and its support.
TEST(ProductionSceneClearReference, ClearsAttachedSceneThroughOwnerTransactions) {
  SceneRig rig(ClearOptions());
  rig.OpenClear(PopulatedScene());
  rig.Activation();
  const auto detach = rig.Transactions();
  ASSERT_EQ(detach.size(), 1U);
  const CanonicalValue operation = Operation(detach[0]);
  EXPECT_EQ(*operation.find_object_member("kind"), SceneText("detach_carried_object"));
  EXPECT_EQ(*operation.find_object_member("frame_ref"),
            SceneObjectValue({{"kind", SceneText("cell_frame")}, {"cell_id", SceneText("cell")}}));
  rig.Committed("r2");
  rig.Reply(View("r2", {"old-part", "old-support"}));
  rig.Activation();
  auto writes = rig.Transactions();
  ASSERT_EQ(writes.size(), 2U);
  EXPECT_EQ(Operation(writes[1]),
            SceneObjectValue({{"kind", SceneText("remove_object")}, {"scene_resource_id", SceneText("old-part")}}));
  rig.Committed("r3");
  rig.Reply(View("r3", {"old-support"}));
  rig.Activation();
  writes = rig.Transactions();
  ASSERT_EQ(writes.size(), 3U);
  EXPECT_EQ(Operation(writes[2]),
            SceneObjectValue({{"kind", SceneText("remove_object")}, {"scene_resource_id", SceneText("old-support")}}));
  rig.Committed("r4");
  rig.Reply(View("r4", {}));
  rig.Activation();
  const auto *outcome = rig.ClearOutcome();
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(*outcome->find_object_member("state"), SceneText("succeeded"));
  EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"), SceneArrayValue({}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_supersession_stops_before_next_scene_write
// An Apply superseded after its detach preserves the last observed resources.
TEST(ProductionSceneClearReference, SupersessionAfterDetachStopsBeforeRemove) {
  SceneRig rig(ClearOptions());
  rig.OpenClear(PopulatedScene());
  rig.Activation();
  rig.Committed("r2");
  rig.Reply(View("r2", {"old-part", "old-support"}));
  rig.Activation("sha256:newer");
  EXPECT_EQ(rig.Transactions().size(), 1U);
  const auto *outcome = rig.ClearOutcome();
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(*outcome->find_object_member("state"), SceneText("superseded"));
  EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"),
            SceneArrayValue({SceneText("old-part"), SceneText("old-support")}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_unavailable_selection_stops_without_inventing_refusal
// An unavailable Apply selection after zero or one commits is a failed clear with last observed resources.
TEST(ProductionSceneClearReference, UnavailableSelectionKeepsTheObservedResources) {
  for (const bool completed_write : {false, true}) {
    SCOPED_TRACE(completed_write);
    SceneRig rig(ClearOptions());
    const auto second = Attachment("attachment.second", "old-part-2");
    rig.OpenClear(
        View("r1", {"old-part", "old-part-2", "old-support"}, {Attachment("attachment.old", "old-part"), second}));
    if (completed_write) {
      rig.Activation();
      rig.Committed("r2");
      rig.Reply(View("r2", {"old-part", "old-part-2", "old-support"}, {second}));
    }
    rig.Refuse("manager_command_unavailable", ErrorReason::limit_expired);
    EXPECT_EQ(rig.Transactions().size(), completed_write ? 1U : 0U);
    const auto *outcome = rig.ClearOutcome();
    ASSERT_NE(outcome, nullptr);
    EXPECT_EQ(*outcome->find_object_member("state"), SceneText("failed"));
    EXPECT_EQ(*outcome->find_object_member("reason"), SceneText("apply_status_unavailable"));
    EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"),
              SceneArrayValue({SceneText("old-part"), SceneText("old-part-2"), SceneText("old-support")}));
    const auto *refused = outcome->find_object_member("refused");
    if (refused != nullptr) {
      EXPECT_EQ(*refused, SceneArrayValue({}));
    }
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_unknown_preserves_typed_transport_cause_without_retry
// Preserve the typed cause when the Manager cannot confirm the first commit.
TEST(ProductionSceneClearReference, UnknownCommitKeepsItsTypedCauseAndSendsOnce) {
  SceneRig rig(ClearOptions());
  rig.OpenClear(PopulatedScene());
  rig.Activation();
  // The Manager's typed cause of a request it could not confirm (code and
  // its closed reason `limit_expired`).
  rig.Refuse("manager_command_unavailable", ErrorReason::limit_expired);
  EXPECT_EQ(rig.Transactions().size(), 1U);
  const auto *outcome = rig.ClearOutcome();
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(*outcome->find_object_member("state"), SceneText("unknown"));
  EXPECT_EQ(*outcome->find_object_member("reason"), SceneText("scene_outcome_unknown"));
  const auto *cause = outcome->find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  EXPECT_EQ(*cause, SceneObjectValue({{"code", SceneText("manager_command_unavailable")},
                                      {"reason", SceneText("limit_expired")},
                                      {"details", SceneObjectValue({})},
                                      {"producer", SceneText("manager")}}));
  EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"),
            SceneArrayValue({SceneText("old-part"), SceneText("old-support")}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_refused_detach_keeps_the_part
// A no-effect detach refusal keeps the carried part and clearing continues with its support.
TEST(ProductionSceneClearReference, RefusedDetachKeepsTheCarriedPart) {
  SceneRig rig(ClearOptions());
  rig.OpenClear(PopulatedScene());
  rig.Activation();
  // OD-499 (47): the owner's no-effect failure is the commit's typed result.
  rig.FailCommit("missing_reference", std::nullopt, {}, "not_attempted");
  rig.Activation();
  const auto writes = rig.Transactions();
  ASSERT_EQ(writes.size(), 2U);
  EXPECT_EQ(Operation(writes[1]),
            SceneObjectValue({{"kind", SceneText("remove_object")}, {"scene_resource_id", SceneText("old-support")}}));
  rig.Committed("r2");
  rig.Reply(View("r2", {"old-part"}, {Attachment("attachment.old", "old-part")}));
  rig.Activation();
  const auto *outcome = rig.ClearOutcome();
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(*outcome->find_object_member("state"), SceneText("partial"));
  EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"), SceneArrayValue({SceneText("old-part")}));
  EXPECT_EQ(*outcome->find_object_member("refused"),
            SceneArrayValue({SceneObjectValue(
                {{"resource_id", SceneText("old-part")},
                 {"error", SceneObjectValue({{"code", SceneText("missing_reference")},
                                             {"details", SceneObjectValue({})},
                                             {"producer", SceneText("manager")}})}})}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_initialization_does_not_retry_unknown_authoring_error
// Authoring may retry only after a proven no-effect refusal of the current request.
TEST(ProductionScenePreparationReference, UnknownAuthoringOutcomeCannotRetry) {
  for (const bool uncertain_projection : {false, true}) {
    SCOPED_TRACE(uncertain_projection);
    SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
    rig.targets = {AuthoredObject("part")};
    rig.OpenPreparation();
    rig.Reply(View("r1", {}));
    // OD-499 (47): a refusal (the Manager answered without the owner's
    // outcome) or the owner's failure with an uncertain projection.
    if (uncertain_projection)
      rig.FailCommit("authoring_not_ready", ErrorReason::authoring_generation_unknown, {},
                     "failed_projection_uncertain");
    else
      rig.Refuse("authoring_not_ready", ErrorReason::authoring_generation_unknown);
    rig.engine.PostFact("cell", {}, CellValue(42));
    rig.engine.Settle();
    EXPECT_EQ(rig.Transactions().size(), 1U);
    ASSERT_TRUE(rig.outcome.has_value());
    const auto *failure = std::get_if<TypedError>(&*rig.outcome);
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->code(), "program_scene_preparation_failed");
    EXPECT_TRUE(failure->has_reason(ErrorReason::owner_refused));
    // The refusal is the failure's typed cause (no details, OD-547 (3)).
    ASSERT_NE(failure->cause(), nullptr);
    EXPECT_EQ(failure->cause()->code()->string_view(), "authoring_not_ready");
  }
}

CanonicalValue XyzValue(const intent::PositionM &value) {
  return SceneObjectValue({{"x_m", Num(value.x_m)}, {"y_m", Num(value.y_m)}, {"z_m", Num(value.z_m)}});
}

/// An operation's typed pose as the owner publishes it.
CanonicalValue PoseValue(const intent::Pose &pose) {
  return SceneObjectValue({{"position_m", XyzValue(pose.position_m)},
                           {"orientation", SceneObjectValue({{"x", Num(pose.orientation.x)},
                                                             {"y", Num(pose.orientation.y)},
                                                             {"z", Num(pose.orientation.z)},
                                                             {"w", Num(pose.orientation.w)}})}});
}

/// An operation's typed box as the owner publishes it (the targets here
/// are boxes; other shapes are published by hand).
CanonicalValue BoxValue(const SceneCommitShape &shape) {
  return SceneObjectValue({{"type", SceneText("box")},
                           {"box_dimensions_m", XyzValue(std::get<SceneCommitBox>(shape).box_dimensions_m)}});
}

/// The owner's cell-fixed object for `operation`, with `shape` as published.
CanonicalValue PublishedObject(const SceneAddObject &operation, CanonicalValue shape) {
  return SceneObjectValue({{"scene_resource_id", SceneText(operation.scene_resource_id)},
                           {"collision_shapes", SceneArrayValue({std::move(shape)})},
                           {"placement", SceneObjectValue({{"kind", SceneText("cell_fixed")},
                                                           {"cell_id", SceneText("cell")},
                                                           {"pose_in_cell", PoseValue(operation.pose)}})}});
}

/// The owner's read with every member of its logical scene (ViewOf:
/// SceneSceneOwnerReadResult.logical_scene requires the collision policy,
/// the epochs, the revision and the transaction sequence).
Object PreparedView(std::string revision, Array objects, std::string scene = "scene") {
  return ViewOf(std::move(revision), std::move(objects), {}, std::move(scene));
}

Object PreparedObjectView(std::string revision, const std::vector<SceneAddObject> &operations,
                          std::string scene = "scene") {
  Array objects;
  for (const auto &operation : operations)
    objects.push_back(PublishedObject(operation, BoxValue(operation.shape)));
  return PreparedView(std::move(revision), std::move(objects), std::move(scene));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_initialization_adds_pick_resources_last
// Convergence detaches the old part, writes the sorted targets and verifies the owner's resolved frame.
TEST(ProductionScenePreparationReference, ComponentFrameObjectIsPreparedBeforeThePickObject) {
  SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
  SceneAddObject table = AuthoredObject("table");
  const CanonicalValue component_frame = SceneObjectValue({{"kind", SceneText("component_frame")},
                                                           {"controllable_component_id", SceneText("robot.1")},
                                                           {"model_instance_id", SceneText("robot.1.model")},
                                                           {"frame_role_id", SceneText("base")}});
  table.frame_ref = SceneCommitComponentFrame{"robot.1", "base", "robot.1.model"};
  rig.targets = {table, AuthoredObject("graspable")};
  rig.OpenPreparation();
  rig.Reply(PopulatedScene());
  auto writes = rig.Transactions();
  ASSERT_EQ(writes.size(), 1U);
  EXPECT_EQ(*Operation(writes[0]).find_object_member("kind"), SceneText("detach_carried_object_at_current_pose"));
  rig.Committed("r2");
  rig.Reply(View("r2", {"old-part", "old-support"}));
  const std::vector<std::pair<std::string, std::string>> mutations{{"add_object", "table"},
                                                                   {"add_object", "graspable"},
                                                                   {"remove_object", "old-part"},
                                                                   {"remove_object", "old-support"}};
  for (std::size_t i = 0; i < mutations.size(); ++i) {
    const auto &[kind, id] = mutations[i];
    writes = rig.Transactions();
    ASSERT_EQ(writes.size(), i + 2U);
    const auto operation = Operation(writes.back());
    EXPECT_EQ(*operation.find_object_member("kind"), SceneText(kind));
    EXPECT_EQ(*operation.find_object_member("scene_resource_id"), SceneText(id));
    if (id == "table") {
      EXPECT_EQ(*operation.find_object_member("frame_ref"), component_frame);
    }
    rig.Committed("r" + std::to_string(i + 3U));
  }
  rig.Reply(PreparedObjectView("r6", rig.targets));
  ASSERT_FALSE(rig.outcome.has_value());
  ASSERT_EQ(rig.Last().command, "scene_owner_read");
  rig.Reply(PreparedObjectView("r6", rig.targets));
  rig.Reply(SceneRig::Applied());
  ASSERT_TRUE(rig.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_initialization_sends_no_contact_settings
// The applied records' metadata is absent from each initial add operation.
TEST(ProductionScenePreparationReference, AuthoredMetadataNeverEntersTheAddOperations) {
  const auto row = [](std::string id, bool pick) {
    Object authored{
        {"scene_resource_id", SceneText(std::move(id))},
        {"shape", SceneObjectValue({{"type", SceneText("box")},
                                    {"box_dimensions_m", SceneArrayValue({Num(0.1), Num(0.1), Num(0.1)})}})},
        {"pose", Pose()},
        {"metadata", SceneObjectValue({{"display_hint", SceneText("retained")}})}};
    if (pick) authored.emplace_back("resource_roles", SceneArrayValue({SceneText("pick_object")}));
    return SceneObjectValue(std::move(authored));
  };
  AppliedSceneTargets source;
  // The Program's scene rows are canonical (sorted by id); the pick object
  // is still committed last.
  auto built = source.FromApplied(AppliedWithScene({row("graspable", true), row("table", false)}));
  const auto *target = std::get_if<SceneTarget>(&built);
  ASSERT_NE(target, nullptr);
  ASSERT_EQ(target->operations.size(), 2U);
  EXPECT_EQ(target->operations[0].scene_resource_id, "table");
  EXPECT_EQ(target->operations[1].scene_resource_id, "graspable");
  // Each an add_object (the typed operation) with only its scene resource,
  // shape, pose and frame: no member beyond them (no mass).
  for (const auto &operation : target->operations) {
    EXPECT_FALSE(operation.mass_kg.has_value());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_exact_cell_frame_initial_scene_is_a_read_only_fast_path
// A fresh scene preparation compares native owner snapshots for all authored shapes.
TEST(ProductionScenePreparationReference, EachMatchingCellFrameShapeNeedsNoWrite) {
  const auto vector = [](double x, double y, double z) {
    return SceneObjectValue({{"x_m", Num(x)}, {"y_m", Num(y)}, {"z_m", Num(z)}});
  };
  const std::vector<std::pair<Object, Object>> shapes{
      {{{"type", SceneText("box")}, {"box_dimensions_m", SceneArrayValue({Num(0.1), Num(0.1), Num(0.1)})}},
       {{"type", SceneText("box")}, {"box_dimensions_m", vector(0.1, 0.1, 0.1)}}},
      {{{"type", SceneText("sphere")}, {"sphere_radius_m", Num(0.1)}},
       {{"type", SceneText("sphere")}, {"sphere_radius_m", Num(0.1)}}},
      {{{"type", SceneText("cylinder")}, {"cylinder_radius_m", Num(0.1)}, {"cylinder_height_m", Num(0.2)}},
       {{"type", SceneText("cylinder")}, {"cylinder_radius_m", Num(0.1)}, {"cylinder_height_m", Num(0.2)}}},
      {{{"type", SceneText("mesh")},
        {"mesh_resource_uri", SceneText("asset://part.stl")},
        {"mesh_scale", SceneArrayValue({Num(1.0), Num(2.0), Num(3.0)})}},
       {{"type", SceneText("mesh")},
        {"mesh_resource_uri", SceneText("asset://part.stl")},
        {"mesh_scale", vector(1.0, 2.0, 3.0)},
        {"mesh_content_digest", SceneText("sha256:" + std::string(64U, 'a'))}}}};
  for (const auto &[authored, published] : shapes) {
    SCOPED_TRACE(FindMember(authored, "type")->as_string());
    // The authored row's add operation as the Applied scene source resolves
    // it through the Program Binding (its shape and pose on the wire).
    AppliedSceneTargets source;
    auto built = source.FromApplied(AppliedWithScene({SceneObjectValue(
        {{"scene_resource_id", SceneText("graspable")},
         {"shape", SceneObjectValue(authored)},
         {"pose", SceneObjectValue({{"frame_ref", SceneObjectValue({{"kind", SceneText("cell_frame")}})},
                                    {"position_m", SceneArrayValue({Num(0.3), Num(0.0), Num(0.2)})},
                                    {"orientation", SceneObjectValue({{"xyzw", SceneArrayValue({Num(0.0), Num(0.0),
                                                                                              Num(0.0), Num(1.0)})}})}})}})}));
    const auto *target = std::get_if<SceneTarget>(&built);
    ASSERT_NE(target, nullptr);
    ASSERT_EQ(target->operations.size(), 1U);
    const SceneAddObject &operation = target->operations[0];
    EXPECT_EQ(operation.pose, TypedPoseAt(0.3, 0.2));
    const CanonicalValue live = PublishedObject(operation, SceneObjectValue(published));
    SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
    rig.targets = {operation};
    rig.OpenPreparation();
    rig.Reply(PreparedView("r1", {live}));
    ASSERT_EQ(rig.Last().command, "scene_owner_read");
    rig.Reply(PreparedView("r1", {live}));
    rig.Reply(SceneRig::Applied());
    ASSERT_TRUE(rig.outcome.has_value());
    EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome));
    EXPECT_TRUE(rig.Transactions().empty());
  }
}

// KEEP-AS-REFERENCE
// test_production_ports.py::test_prepared_scene_verification_accepts_a_newer_revision_of_the_same_scene The preparation
// proof follows the identity across revisions and refuses a different logical scene.
TEST(ProductionScenePreparationReference, ProofAcceptsANewRevisionAndRejectsDifferentSceneIdentity) {
  for (const bool same_scene : {true, false}) {
    SCOPED_TRACE(same_scene);
    SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
    rig.targets = {AuthoredObject("part")};
    rig.OpenPreparation();
    rig.Reply(PreparedObjectView("r1", rig.targets));
    ASSERT_EQ(rig.Last().command, "scene_owner_read");
    rig.Reply(PreparedObjectView("r2", rig.targets, same_scene ? "scene" : "different-scene"));
    if (same_scene) {
      rig.Reply(SceneRig::Applied());
      ASSERT_TRUE(rig.outcome.has_value());
      const auto *prepared = std::get_if<Object>(&*rig.outcome);
      ASSERT_NE(prepared, nullptr);
      const auto *proof = FindMember(*prepared, "prepared_scene");
      ASSERT_NE(proof, nullptr);
      EXPECT_EQ(proof->find_object_member("projection_revision"), nullptr);
    } else {
      ASSERT_TRUE(rig.outcome.has_value());
      const auto *failure = std::get_if<TypedError>(&*rig.outcome);
      ASSERT_NE(failure, nullptr);
      EXPECT_EQ(failure->code(), "program_scene_preparation_failed");
      EXPECT_TRUE(failure->has_reason(ErrorReason::prepared_scene_changed));
    }
    EXPECT_TRUE(rig.Transactions().empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_rejected_by_stop_stays_unstarted_until_a_newer_release
// The Manager's no-effect refusal for a Stop fence carries the fence's typed
// code (OD-448), its reason and the Kernel's hold revision, typed.
TEST(ProductionSceneNodeReference, StopFenceRefusalKeepsSceneAttemptUnstarted) {
  Rig rig;
  auto action = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("graspable")}}, "remove");
  auto context = rig.Context("remove");
  SceneFacts(context, Projection("r1"), 41);
  ASSERT_TRUE(action->Enter(context).running());
  // The fence's hold revision is typed (the preemption arm's
  // `hold_revision`, unsigned).
  const auto result = JudgeAct(*action, context,
                              RefusalFrame(LinkId::kManager, context.LastRef().request_id,
                                           "program_node_stop_fence_active",
                                           {{"hold_revision", IntegerValue(1)}},
                                           ErrorReason::held_before_admission, "manager"));
  ASSERT_TRUE(result.not_started());
  // OD-440: the cause is the Stop that held it, typed, with its hold revision.
  ASSERT_TRUE(result.failure().has_value());
  EXPECT_EQ(result.failure()->code(), "program_node_stop_fence_active");
  EXPECT_EQ(PresentedDetails(*result.failure()), (Object{{"by", CanonicalValue()}, {"hold_revision", IntegerValue(1)}}));
  ASSERT_EQ(context.sent.size(), 1U);
  const auto *first_transaction = FindMember(context.Last().members, "transaction");
  const Object &first = first_transaction != nullptr ? first_transaction->as_object() : context.Last().members;
  const auto key = *FindMember(first, "request_context")->find_object_member("request_key");
  action.reset();
  auto next = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("graspable")}}, "remove");
  auto released = rig.Context("remove");
  SceneFacts(released, Projection("r1"), 42);
  ASSERT_TRUE(next->Enter(released).running());
  ASSERT_EQ(released.sent.size(), 1U);
  const auto *second_transaction = FindMember(released.Last().members, "transaction");
  const Object &second = second_transaction != nullptr ? second_transaction->as_object() : released.Last().members;
  EXPECT_NE(*FindMember(second, "request_context")->find_object_member("request_key"), key);
  EXPECT_TRUE(JudgeAct(*next, released, ResultOf(released, released.LastRef(), CommitResult("r2"))).succeeded());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_stale_scene_projection_fails_before_a_node_commit
// A newer fact from a different deployment cannot authorize an old run's scene write.
TEST(ProductionSceneNodeReference, StaleDeploymentFailsBeforeSendingACommit) {
  Rig rig;
  auto binding = BindingViewOf(BindingDocument(), 3U);
  ASSERT_NE(binding, nullptr);
  rig.services.binding = binding.get();
  auto action = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("missing")}}, "remove");
  auto context = rig.Context("remove");
  auto changed = Projection("r1");
  changed[1].second = SceneText("different-graph");
  SceneFacts(context, changed, 41);
  const auto result = action->Enter(context);
  EXPECT_TRUE(context.sent.empty());
  ASSERT_TRUE(result.failed());
  EXPECT_EQ(result.failure()->code(), "scene_program_request_failed");
  EXPECT_TRUE(result.failure()->has_reason(ErrorReason::deployment_mismatch));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_runner_scene_transactions_are_the_wire_form_headless_sent
// The scene link supplies the same transaction envelope and transaction members as the Manager command.
TEST(ProductionSceneNodeReference, SceneCommitCarriesTheManagerTransactionEnvelope) {
  const auto projection = SceneObjectValue(
      {{"retained_bundle_id", SceneText("bundle")}, {"graph_revision", SceneText("graph")},
       {"scene_revision", SceneObjectValue({{"scene_id", SceneText("sha256:" + std::string(64, 'a'))},
                                            {"revision_id", IntegerValue(1)},
                                            {"content_hash", SceneText("sha256:" + std::string(64, 'b'))}})}});
  Rig rig;
  auto action = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("graspable")}}, "remove");
  auto context = rig.Context("remove");
  SceneFacts(context, projection.as_object(), 41);
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.LastRef().link, LinkId::kManager);
  EXPECT_EQ(context.Last().command, "scene_commit");

  SceneRig prepare(ClearOptions());
  Object view = View("r1", {"graspable"});
  view.front().second = projection;
  prepare.OpenClear(std::move(view));
  prepare.Activation();
  EXPECT_EQ(prepare.Last().command, "scene_commit");

  const auto attribution = SceneObjectValue(
      {{"assurance", SceneText("unverified")}, {"principal_id", CanonicalValue()}, {"transport", SceneText("http")}});
  for (const Object *members : {&context.Last().members, &prepare.Last().members}) {
    ASSERT_EQ(members->size(), 1U);
    const auto *transaction = FindMember(*members, "transaction");
    ASSERT_NE(transaction, nullptr);
    SCOPED_TRACE(content_identity::canonical_json(*transaction));
    ASSERT_TRUE(transaction->is_object());
    EXPECT_EQ(*FindMember(transaction->as_object(), "attribution"), attribution);
    EXPECT_EQ(*FindMember(transaction->as_object(), "expected_projection_revision"), projection);
    EXPECT_EQ(*FindMember(transaction->as_object(), "expected_admission_generation"), IntegerValue(41));
    EXPECT_TRUE(FindMember(transaction->as_object(), "program_reset_scene_authorization")->is_null());
    const auto *request_context = FindMember(transaction->as_object(), "request_context");
    ASSERT_NE(request_context, nullptr);
    EXPECT_EQ(*request_context->find_object_member("source_label"), SceneText("manyforge.behavior.program_scene"));
    const auto decoded = scene::DecodeCanonicalSceneTransactionRequest(content_identity::canonical_json(*transaction));
    const auto *remove = std::get_if<core::RemoveObjectRequestDTO>(&decoded.operation);
    ASSERT_NE(remove, nullptr);
    EXPECT_EQ(remove->scene_resource_id.value(), "graspable");
  }
}

Object IdleResetAuthorization() {
  const CanonicalValue key = SceneText("40000000000000040000000000000009");
  const CanonicalValue digest = SceneText("sha256:" + std::string(64U, 'a'));
  const Object claim{
      {"request_key", key}, {"request_payload_digest", digest}, {"reset_claim_generation", IntegerValue(7)}};
  Object accepted = claim;
  accepted.emplace_back("reload_initial_scene", CanonicalValue(true));
  accepted.emplace_back("reset_robot_position", CanonicalValue(false));
  return {{"cycle_generation", IntegerValue(3)},
          {"reset_claim", SceneObjectValue(claim)},
          {"program_cycle_status", SceneObjectValue({{"cycle_generation", IntegerValue(3)},
                                                     {"state", SceneText("resetting")},
                                                     {"program_run_id", CanonicalValue()},
                                                     {"cycle_claim_generation", CanonicalValue()},
                                                     {"terminal_or_settlement_reference", CanonicalValue()},
                                                     {"accepted_reset", SceneObjectValue(accepted)}})}};
}

// KEEP-AS-REFERENCE
// test_production_ports.py::test_idle_reset_scene_preparation_forwards_exact_claim_without_authoring_admission Every
// authored transaction carries the exact Reset authorization and no ordinary admission generation.
TEST(ProductionScenePreparationReference, IdleResetForwardsItsExactAuthorization) {
  const Object authorization = IdleResetAuthorization();
  SceneRig rig({ScenePreparation::Mode::kPrepare, std::nullopt, std::nullopt, authorization});
  rig.targets = {AuthoredObject("table"), AuthoredObject("graspable")};
  rig.OpenPreparation();
  rig.Reply(View("r1", {}));
  for (std::size_t i = 1U; i <= rig.targets.size(); ++i) {
    const auto writes = rig.Transactions();
    ASSERT_EQ(writes.size(), i);
    const auto &transaction = writes.back();
    EXPECT_EQ(*FindMember(transaction, "program_reset_scene_authorization"), SceneObjectValue(authorization));
    EXPECT_TRUE(FindMember(transaction, "expected_admission_generation")->is_null());
    rig.Committed("r" + std::to_string(i + 1U));
  }
  EXPECT_TRUE(std::none_of(rig.manager.sent.begin(), rig.manager.sent.end(),
                           [](const auto &request) { return request.command == "cell_admission_get"; }));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_idle_scene_restoration_reuses_the_exact_applied_program_convergence
// Reset restores the same Applied target after an idle edit and verifies the restored result.
TEST(ProductionScenePreparationReference, IdleResetRestoresTheExactAppliedObject) {
  const Object authorization = IdleResetAuthorization();
  SceneAddObject target = AuthoredObject("graspable");
  const auto pose_at = [](double x) {
    return SceneObjectValue(
        {{"position_m", SceneObjectValue({{"x_m", Num(x)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}})},
         {"orientation", SceneObjectValue({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
  };
  target.pose = TypedPoseAt(0.3, 0.2);
  SceneRig apply({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
  apply.targets = {target};
  apply.OpenPreparation();
  apply.Reply(View("r1", {}));
  const auto initial = apply.Transactions();
  ASSERT_EQ(initial.size(), 1U);
  EXPECT_EQ(*Operation(initial[0]).find_object_member("kind"), SceneText("add_object"));
  apply.Committed("r2");
  apply.Reply(PreparedObjectView("r2", apply.targets));
  apply.Reply(PreparedObjectView("r2", apply.targets));
  apply.Reply(SceneRig::Applied());
  ASSERT_TRUE(apply.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*apply.outcome));

  SceneAddObject edited = target;
  edited.pose = TypedPoseAt(0.7, 0.2);
  SceneRig reset({ScenePreparation::Mode::kPrepare, std::nullopt, std::nullopt, authorization});
  reset.targets = {target};
  reset.OpenPreparation();
  reset.Reply(PreparedObjectView("r3", {edited}));
  const auto restored = reset.Transactions();
  ASSERT_EQ(restored.size(), 1U);
  const auto operation = Operation(restored[0]);
  EXPECT_EQ(*operation.find_object_member("kind"), SceneText("upsert_object"));
  EXPECT_EQ(*operation.find_object_member("scene_resource_id"), SceneText("graspable"));
  EXPECT_EQ(*operation.find_object_member("pose"), pose_at(0.3));
  EXPECT_EQ(*FindMember(restored[0], "program_reset_scene_authorization"), SceneObjectValue(authorization));
  reset.Committed("r4");
  reset.Reply(PreparedObjectView("r4", reset.targets));
  reset.Reply(PreparedObjectView("r4", reset.targets));
  reset.Reply(SceneRig::Applied());
  ASSERT_TRUE(reset.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*reset.outcome));
  EXPECT_EQ(reset.Transactions().size(), 1U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
