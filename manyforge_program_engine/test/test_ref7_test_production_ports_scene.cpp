#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "manyforge_program_engine/run_starter.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"

#include <manyforge_scene/scene_transaction_codec.hpp>

#include <algorithm>
#include <initializer_list>
#include <set>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue SceneText(std::string value) { return CanonicalValue(std::move(value)); }
CanonicalValue SceneObjectValue(Object value) { return CanonicalValue(std::move(value)); }
CanonicalValue SceneArrayValue(Array value) { return CanonicalValue(std::move(value)); }

Object Projection(std::string revision, std::string scene = "scene") {
  return {{"retained_bundle_id", SceneText("bundle")},
          {"graph_revision", SceneText("graph")},
          {"scene_revision", SceneObjectValue({{"scene_id", SceneText(std::move(scene))},
                                               {"revision_id", SceneText(std::move(revision))}})}};
}

CanonicalValue Attachment(std::string id, std::string resource) {
  return SceneObjectValue({{"carried_object_attachment_id", SceneText(std::move(id))},
                           {"carried_object_attachment_revision", SceneText("attachment-revision")},
                           {"scene_resource_id", SceneText(std::move(resource))}});
}

Object View(std::string revision, std::initializer_list<const char *> ids, Array attachments = {},
            std::string scene = "scene") {
  Array objects;
  for (const char *id : ids) objects.push_back(SceneObjectValue({{"scene_resource_id", SceneText(id)}}));
  return {
      {"projection_revision", SceneObjectValue(Projection(std::move(revision), std::move(scene)))},
      {"logical_scene", SceneObjectValue({{"cell_id", SceneText("cell")},
                                          {"objects", SceneArrayValue(std::move(objects))},
                                          {"carried_object_attachments", SceneArrayValue(std::move(attachments))}})}};
}

struct SceneRig final : SceneTargetSource, ScenePreparationSink, LoopClient {
  explicit SceneRig(ScenePreparation::Options options)
      : requests(engine.loop), job(requests, engine.loop, keys, *this, *this, std::move(options)) {
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.loop.SetClient(*this);
    engine.PostFact(std::string(el::kFactCell), {}, {{"admission_generation", IntegerValue(41)}});
    engine.Settle();
    job.Start();
    engine.Settle();
  }

  ~SceneRig() override { engine.loop.ForgetOwnerSink(job); }

  std::variant<SceneTarget, TypedError> FromApplied(const Object &) override {
    return SceneTarget{SceneCapture{"sha256:applied", SceneText("p1"), "binding", "bundle", "graph"}, targets};
  }

  void OnOperatorCommand(OperatorCommand) override {}
  void OnGlobalFact(const el::Fact &) override { job.OnSceneFact(); }
  void OnSceneStep(std::string_view) override {}
  void OnScenePrepared(std::variant<Object, TypedError> value) override { outcome = std::move(value); }

  const el::Request &Last() const { return manager.sent.back(); }

  void Answer(std::variant<Object, el::LinkError> value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = Last().request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }

  void Reply(Object value) { Answer(std::move(value)); }

  void Refuse(std::string code, std::string message, Object details = {}) {
    Answer(el::LinkError{std::move(code), std::move(message), std::move(details), "manager"});
  }


  void Activation(std::string digest = "sha256:applied") {
    Reply({{"apply_id", IntegerValue(3)},
           {"apply_generation", IntegerValue(1)},
           {"record_digest", SceneText(std::move(digest))},
           {"scene_initialization", SceneText("initialize")}});
  }

  void OpenClear(Object view) {
    Reply({{"record_digest", SceneText("sha256:applied")},
           {"program_revision", CanonicalValue()},
           {"retained_bundle_id", SceneText("bundle")},
           {"graph_revision", SceneText("graph")}});
    Activation();
    Reply(std::move(view));
  }

  static Object Applied() {
    return {{"source", SceneObjectValue({{"record_digest", SceneText("sha256:applied")}})},
            {"scenario_id", SceneText("s")},
            {"source_document_digest", SceneText("sha256:doc")},
            {"program_revision", SceneText("p1")},
            {"program_binding_id", SceneText("binding")}};
  }

  void OpenPreparation() {
    Reply(Applied());
    Reply({{"read", SceneText("applied_program")},
           {"value", SceneObjectValue({{"program", SceneObjectValue({{"scene", SceneArrayValue({})}})}})}});
    Reply({{"read", SceneText("applied_binding")},
           {"value", SceneObjectValue({{"program_binding", SceneObjectValue({})}})}});
  }

  void Committed(std::string revision) {
    Reply({{"committed_projection_revision", SceneObjectValue(Projection(std::move(revision)))}});
  }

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
  std::vector<Object> targets;
  std::optional<std::variant<Object, TypedError>> outcome;
  ScenePreparation job;
};

ScenePreparation::Options ClearOptions() {
  return {ScenePreparation::Mode::kClear, std::string("sha256:applied"), std::nullopt, std::nullopt};
}

Object PopulatedScene() {
  return View("r1", {"old-part", "old-support"},
              {SceneObjectValue({{"carried_object_attachment_id", SceneText("attachment.old")},
                                 {"carried_object_attachment_revision", SceneText("attachment-revision")},
                                 {"scene_resource_id", SceneText("old-part")},
                                 {"controllable_component_id", SceneText("robot.1")},
                                 {"command_target_id", SceneText("arm.command")}})});
}

const CanonicalValue *SceneMember(const Object &value, std::string_view name) {
  for (const auto &[key, member] : value)
    if (key == name) return &member;
  return nullptr;
}

CanonicalValue Operation(const Object &transaction) { return *SceneMember(transaction, "operation"); }

Object AuthoredObject(std::string id) {
  return {{"kind", SceneText("add_object")},
          {"scene_resource_id", SceneText(std::move(id))},
          {"shape", SceneObjectValue({})},
          {"pose", SceneObjectValue({})},
          {"frame_ref", SceneObjectValue({{"kind", SceneText("cell_frame")}, {"cell_id", SceneText("")}})}};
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
    rig.Refuse("manager_command_unavailable", "Applied selection unavailable");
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
  const Object cause{{"reason", SceneText("timeout")}, {"component_id", SceneText("manager")}};
  rig.Refuse("manager_command_unavailable", "Manager request timed out", cause);
  EXPECT_EQ(rig.Transactions().size(), 1U);
  const auto *outcome = rig.ClearOutcome();
  ASSERT_NE(outcome, nullptr);
  EXPECT_EQ(*outcome->find_object_member("state"), SceneText("unknown"));
  EXPECT_EQ(*outcome->find_object_member("reason"), SceneText("scene_outcome_unknown"));
  EXPECT_EQ(*outcome->find_object_member("cause_code"), SceneText("manager_command_unavailable"));
  EXPECT_EQ(*outcome->find_object_member("cause_details"), SceneObjectValue(cause));
  EXPECT_EQ(*outcome->find_object_member("last_observed_remaining"),
            SceneArrayValue({SceneText("old-part"), SceneText("old-support")}));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_empty_apply_refused_detach_keeps_the_part
// A no-effect detach refusal keeps the carried part and clearing continues with its support.
TEST(ProductionSceneClearReference, RefusedDetachKeepsTheCarriedPart) {
  SceneRig rig(ClearOptions());
  rig.OpenClear(PopulatedScene());
  rig.Activation();
  rig.Refuse("missing_reference", "carrier unavailable", {{"projection_status", SceneText("not_attempted")}});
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
            SceneArrayValue({SceneObjectValue({{"resource_id", SceneText("old-part")},
                                               {"code", SceneText("missing_reference")},
                                               {"message", SceneText("carrier unavailable")}})}));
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
    Object details{{"reason", SceneText("delivery_unknown")}};
    if (uncertain_projection) details.emplace_back("projection_status", SceneText("failed_projection_uncertain"));
    rig.Refuse("authoring_not_ready", "outcome unconfirmed", std::move(details));
    rig.engine.PostFact(std::string(el::kFactCell), {}, {{"admission_generation", IntegerValue(42)}});
    rig.engine.Settle();
    EXPECT_EQ(rig.Transactions().size(), 1U);
    ASSERT_TRUE(rig.outcome.has_value());
    const auto *failure = std::get_if<TypedError>(&*rig.outcome);
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->code, "program_scene_preparation_failed");
    const auto *cause = SceneMember(failure->details, "cause_code");
    ASSERT_NE(cause, nullptr);
    EXPECT_EQ(*cause, SceneText("authoring_not_ready"));
    const auto *cause_details = SceneMember(failure->details, "cause_details");
    ASSERT_NE(cause_details, nullptr);
    EXPECT_EQ(*cause_details->find_object_member("reason"), SceneText("delivery_unknown"));
  }
}

Object PreparedObjectView(std::string revision, const std::vector<Object> &operations, std::string scene = "scene") {
  Array objects;
  for (const auto &operation : operations) {
    objects.push_back(
        SceneObjectValue({{"scene_resource_id", *SceneMember(operation, "scene_resource_id")},
                          {"collision_shapes", SceneArrayValue({*SceneMember(operation, "shape")})},
                          {"placement", SceneObjectValue({{"kind", SceneText("cell_fixed")},
                                                          {"cell_id", SceneText("cell")},
                                                          {"pose_in_cell", *SceneMember(operation, "pose")}})}}));
  }
  return {{"projection_revision", SceneObjectValue(Projection(std::move(revision), std::move(scene)))},
          {"logical_scene", SceneObjectValue({{"cell_id", SceneText("cell")},
                                              {"objects", SceneArrayValue(std::move(objects))},
                                              {"carried_object_attachments", SceneArrayValue({})}})}};
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_initialization_adds_pick_resources_last
// Convergence detaches the old part, writes the sorted targets and verifies the owner's resolved frame.
TEST(ProductionScenePreparationReference, ComponentFrameObjectIsPreparedBeforeThePickObject) {
  SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
  Object table = AuthoredObject("table");
  const CanonicalValue component_frame = SceneObjectValue({{"kind", SceneText("component_frame")},
                                                           {"controllable_component_id", SceneText("robot.1")},
                                                           {"model_instance_id", SceneText("robot.1.model")},
                                                           {"frame_role_id", SceneText("base")}});
  table.back().second = component_frame;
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
  auto built = source.FromApplied(
      {{"program", SceneObjectValue({{"scene", SceneArrayValue({row("graspable", true), row("table", false)})}})},
       {"program_binding", SceneObjectValue({{"program_binding_id", SceneText("binding")},
                                             {"frame_bindings", SceneArrayValue({})},
                                             {"target_bindings", SceneArrayValue({})}})}});
  const auto *target = std::get_if<SceneTarget>(&built);
  ASSERT_NE(target, nullptr);
  ASSERT_EQ(target->operations.size(), 2U);
  EXPECT_EQ(*SceneMember(target->operations[0], "scene_resource_id"), SceneText("table"));
  EXPECT_EQ(*SceneMember(target->operations[1], "scene_resource_id"), SceneText("graspable"));
  for (const auto &operation : target->operations) {
    EXPECT_EQ(*SceneMember(operation, "kind"), SceneText("add_object"));
    std::set<std::string> names;
    for (const auto &[name, value] : operation) {
      static_cast<void>(value);
      names.insert(name);
    }
    EXPECT_EQ(names, (std::set<std::string>{"kind", "scene_resource_id", "shape", "pose", "frame_ref"}));
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_exact_cell_frame_initial_scene_is_a_read_only_fast_path
// A fresh scene preparation compares native owner snapshots for all authored shapes.
TEST(ProductionScenePreparationReference, EachMatchingCellFrameShapeNeedsNoWrite) {
  const auto vector = [](double x, double y, double z) {
    return SceneObjectValue({{"x_m", Num(x)}, {"y_m", Num(y)}, {"z_m", Num(z)}});
  };
  const auto binding_value =
      SceneObjectValue({{"program_binding_id", SceneText("binding")}, {"target_bindings", SceneArrayValue({})}});
  auto captured = ProgramBindingView::Read(binding_value, {}, 0U);
  const auto *binding = std::get_if<std::unique_ptr<ProgramBindingView>>(&captured);
  ASSERT_NE(binding, nullptr);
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
    SCOPED_TRACE(SceneMember(authored, "type")->as_string());
    auto shape = (*binding)->SceneShape(SceneObjectValue(authored));
    ASSERT_TRUE(std::holds_alternative<CanonicalValue>(shape));
    Object operation = AuthoredObject("graspable");
    operation[2].second = std::get<CanonicalValue>(std::move(shape));
    operation[3].second = SceneObjectValue(
        {{"position_m", vector(0.3, 0.0, 0.2)},
         {"orientation", SceneObjectValue({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
    Object live = operation;
    live[2].second = SceneObjectValue(published);
    SceneRig rig({ScenePreparation::Mode::kPrepare, std::string("sha256:applied"), std::nullopt, std::nullopt});
    rig.targets = {operation};
    rig.OpenPreparation();
    rig.Reply(PreparedObjectView("r1", {live}));
    ASSERT_EQ(rig.Last().command, "scene_owner_read");
    rig.Reply(PreparedObjectView("r1", {live}));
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
      const auto *proof = SceneMember(*prepared, "prepared_scene");
      ASSERT_NE(proof, nullptr);
      EXPECT_EQ(proof->find_object_member("projection_revision"), nullptr);
    } else {
      ASSERT_TRUE(rig.outcome.has_value());
      const auto *failure = std::get_if<TypedError>(&*rig.outcome);
      ASSERT_NE(failure, nullptr);
      EXPECT_NE(failure->message.find("changed before Program capture"), std::string::npos);
    }
    EXPECT_TRUE(rig.Transactions().empty());
  }
}

// KEEP-AS-REFERENCE test_production_ports.py::test_scene_rejected_by_stop_stays_unstarted_until_a_newer_release
// The Manager's no-effect refusal for a Stop fence carries the fence's typed
// code (OD-448), the Kernel's hold revision as text in its details.
TEST(ProductionSceneNodeReference, StopFenceRefusalKeepsSceneAttemptUnstarted) {
  Rig rig;
  auto action = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("graspable")}}, "remove");
  auto context = rig.Context("remove");
  context.facts[SceneRevisionFactKey()] = {{"projection_revision", SceneObjectValue(Projection("r1"))}};
  context.facts[CellFactKey()] = {{"admission_generation", IntegerValue(41)}};
  ASSERT_TRUE(action->Enter(context).running());
  el::Result refusal;
  refusal.request_id = context.LastRef().request_id;
  refusal.outcome = el::LinkError{"program_node_stop_fence_active",
                                  "held by Stop",
                                  {{"hold_revision", SceneText("1")},
                                   {"projection_status", SceneText("not_attempted")}},
                                  "manager"};
  const auto result = action->Resume(context, LinkFrame{LinkId::kManager, refusal});
  ASSERT_TRUE(result.not_started());
  // OD-440: the cause is the Stop that held it, typed, with its hold revision.
  ASSERT_TRUE(result.failure().has_value());
  EXPECT_EQ(result.failure()->code, "program_node_stop_fence_active");
  EXPECT_EQ(result.failure()->details, (Object{{"hold_revision", IntegerValue(1)}}));
  ASSERT_EQ(context.sent.size(), 1U);
  const auto *first_transaction = SceneMember(context.Last().members, "transaction");
  const Object &first = first_transaction != nullptr ? first_transaction->as_object() : context.Last().members;
  const auto key = *SceneMember(first, "request_context")->find_object_member("request_key");
  action.reset();
  auto next = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("graspable")}}, "remove");
  auto released = rig.Context("remove");
  released.facts = context.facts;
  released.facts[CellFactKey()] = {{"admission_generation", IntegerValue(42)}};
  ASSERT_TRUE(next->Enter(released).running());
  ASSERT_EQ(released.sent.size(), 1U);
  const auto *second_transaction = SceneMember(released.Last().members, "transaction");
  const Object &second = second_transaction != nullptr ? second_transaction->as_object() : released.Last().members;
  EXPECT_NE(*SceneMember(second, "request_context")->find_object_member("request_key"), key);
  EXPECT_TRUE(next->Resume(released, ResultOf(released.LastRef(), {})).succeeded());
}

// KEEP-AS-REFERENCE test_production_ports.py::test_stale_scene_projection_fails_before_a_node_commit
// A newer fact from a different deployment cannot authorize an old run's scene write.
TEST(ProductionSceneNodeReference, StaleDeploymentFailsBeforeSendingACommit) {
  Rig rig;
  auto captured = ProgramBindingView::Read(SceneObjectValue({{"program_binding_id", SceneText("binding")},
                                                             {"program_revision", SceneText("p1")},
                                                             {"retained_bundle_id", SceneText("bundle")},
                                                             {"graph_revision", SceneText("graph")},
                                                             {"target_bindings", SceneArrayValue({})}}),
                                           {}, 3U);
  auto *binding = std::get_if<std::unique_ptr<ProgramBindingView>>(&captured);
  ASSERT_NE(binding, nullptr);
  rig.services.binding = binding->get();
  auto action = rig.Make("scene.remove_object", {{"scene_resource_id", SceneText("missing")}}, "remove");
  auto context = rig.Context("remove");
  auto changed = Projection("r1");
  changed[1].second = SceneText("different-graph");
  context.facts[SceneRevisionFactKey()] = {{"projection_revision", SceneObjectValue(changed)}};
  const auto result = action->Enter(context);
  EXPECT_TRUE(context.sent.empty());
  ASSERT_TRUE(result.failed());
  EXPECT_NE(result.failure()->message.find("captured Program deployment"), std::string::npos);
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
  context.facts[SceneRevisionFactKey()] = {{"projection_revision", projection}};
  context.facts[CellFactKey()] = {{"admission_generation", IntegerValue(41)}};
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
    const auto *transaction = SceneMember(*members, "transaction");
    ASSERT_NE(transaction, nullptr);
    SCOPED_TRACE(content_identity::canonical_json(*transaction));
    ASSERT_TRUE(transaction->is_object());
    EXPECT_EQ(*SceneMember(transaction->as_object(), "attribution"), attribution);
    EXPECT_EQ(*SceneMember(transaction->as_object(), "expected_projection_revision"), projection);
    EXPECT_EQ(*SceneMember(transaction->as_object(), "expected_admission_generation"), IntegerValue(41));
    EXPECT_TRUE(SceneMember(transaction->as_object(), "program_reset_scene_authorization")->is_null());
    const auto *request_context = SceneMember(transaction->as_object(), "request_context");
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
    EXPECT_EQ(*SceneMember(transaction, "program_reset_scene_authorization"), SceneObjectValue(authorization));
    EXPECT_TRUE(SceneMember(transaction, "expected_admission_generation")->is_null());
    rig.Committed("r" + std::to_string(i + 1U));
  }
  EXPECT_TRUE(std::none_of(rig.manager.sent.begin(), rig.manager.sent.end(),
                           [](const auto &request) { return request.command == "cell_admission_get"; }));
}

// KEEP-AS-REFERENCE test_production_ports.py::test_idle_scene_restoration_reuses_the_exact_applied_program_convergence
// Reset restores the same Applied target after an idle edit and verifies the restored result.
TEST(ProductionScenePreparationReference, IdleResetRestoresTheExactAppliedObject) {
  const Object authorization = IdleResetAuthorization();
  Object target = AuthoredObject("graspable");
  const auto pose_at = [](double x) {
    return SceneObjectValue(
        {{"position_m", SceneObjectValue({{"x_m", Num(x)}, {"y_m", Num(0.0)}, {"z_m", Num(0.2)}})},
         {"orientation", SceneObjectValue({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
  };
  target[3].second = pose_at(0.3);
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

  Object edited = target;
  edited[3].second = pose_at(0.7);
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
  EXPECT_EQ(*SceneMember(restored[0], "program_reset_scene_authorization"), SceneObjectValue(authorization));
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
