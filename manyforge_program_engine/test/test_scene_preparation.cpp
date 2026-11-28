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

#include "engine_test_support.hpp"

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/scene_preparation.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue T(const std::string &text) { return CanonicalValue(text); }
[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(CanonicalValue::Array array) { return CanonicalValue(std::move(array)); }

[[nodiscard]] const CanonicalValue *Find(const Object &object, const std::string &name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

[[nodiscard]] CanonicalValue Box() { return O({{"kind", T("box")}, {"size_m", A({CanonicalValue(0.1)})}}); }
[[nodiscard]] CanonicalValue PoseAt(const double x) {
  return O({{"position_m", O({{"x_m", CanonicalValue(x)}, {"y_m", CanonicalValue(0.0)}, {"z_m", CanonicalValue(0.0)}})}});
}

[[nodiscard]] Object Add(const std::string &id, const double x = 0.0) {
  return {{"kind", T("add_object")}, {"scene_resource_id", T(id)}, {"shape", Box()},
          {"pose", PoseAt(x)}, {"frame_ref", O({{"kind", T("cell_frame")}})}};
}

[[nodiscard]] CanonicalValue SceneObject(const std::string &id, const double x = 0.0) {
  return O({{"scene_resource_id", T(id)},
            {"collision_shapes", A({Box()})},
            {"placement", O({{"kind", T("cell_fixed")}, {"cell_id", T("cell")}, {"pose_in_cell", PoseAt(x)}})}});
}

[[nodiscard]] Object View(CanonicalValue::Array objects, const std::string &revision = "r1",
                          CanonicalValue::Array attachments = {}) {
  return {{"projection_revision",
           O({{"retained_bundle_id", T("bundle")}, {"graph_revision", T("graph")},
              {"scene_revision", O({{"scene_id", T("scene-1")}, {"revision_id", T(revision)}})}})},
          {"logical_scene", O({{"cell_id", T("cell")}, {"objects", A(std::move(objects))},
                               {"carried_object_attachments", A(std::move(attachments))}})}};
}

[[nodiscard]] Object Applied() {
  return {{"source", O({{"record_digest", T("sha256:applied")}})}, {"scenario_id", T("s")},
          {"source_document_digest", T("sha256:doc")}, {"program_revision", T("p1")},
          {"program_binding_id", T("binding")}};
}

[[nodiscard]] Object Committed(const std::string &revision) {
  return {{"committed_projection_revision",
           O({{"retained_bundle_id", T("bundle")}, {"graph_revision", T("graph")},
              {"scene_revision", O({{"scene_id", T("scene-1")}, {"revision_id", T(revision)}})}})}};
}

class Targets final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const Object &) override {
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
  void OnGlobalFact(const el::Fact &) override {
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
      : requests(engine.loop) {
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.loop.SetClient(forward);
    targets.operations = std::move(operations);
    engine.PostFact(std::string(el::kFactCell), {}, {{"admission_generation", IntegerValue(41)}});
    engine.Settle();
    job = std::make_unique<ScenePreparation>(requests, engine.loop, keys, targets, outcome, std::move(options));
    forward.job = job.get();
    job->Start();
    engine.Settle();
  }
  ~SceneRig() { engine.loop.ForgetOwnerSink(*job); }

  [[nodiscard]] const el::Request &Last() const { return manager.sent.back(); }
  /// The selection, then the two artifacts it names, read by identity (S2.7).
  void AnswerSelection(Object selection = Applied()) {
    Answer(std::move(selection));
    if (outcome.outcome.has_value())
      return;  // refused at the selection
    EXPECT_EQ(Last().command, "applied_program");
    EXPECT_EQ(*Find(Last().members, "program_revision"), T("p1"));
    Answer({{"read", T("applied_program")}, {"value", O({{"program", O({{"scene", A({})}})}})}});
    EXPECT_EQ(Last().command, "applied_binding");
    EXPECT_EQ(*Find(Last().members, "program_binding_id"), T("binding"));
    Answer({{"read", T("applied_binding")}, {"value", O({{"program_binding", O({})}})}});
  }
  void Answer(Object value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = Last().request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }
  void Refuse(const std::string &code, Object details = {}) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = Last().request_id;
    result.outcome = el::LinkError{code, "refused", std::move(details), "manager"};
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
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

  Engine engine;
  FakeSender manager;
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
  rig.AnswerSelection({{"read", T("applied_selection")}, {"value", O(Applied())}});  // S1.10's reply
  EXPECT_EQ(rig.Last().command, "scene_owner_read");
  rig.Answer(View({SceneObject("a")}));
  rig.Answer(View({SceneObject("a")}));      // verify_initial_scene
  rig.Answer(Applied());                     // unchanged during preparation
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
  rig.Answer(Committed("r2"));
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"upsert_object:b", "remove_object:c"}));
  rig.Answer(Committed("r3"));
  rig.Answer(View({SceneObject("a"), SceneObject("b", 0.5)}, "r3"));  // verified readback
  rig.Answer(View({SceneObject("a"), SceneObject("b", 0.5)}, "r3"));  // verify
  rig.Answer(Applied());
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_TRUE(std::holds_alternative<Object>(*rig.outcome.outcome));
}

TEST(ScenePreparation, ANewerRevisionOfTheSameSceneStillVerifies) {
  SceneRig rig({Add("a")});
  rig.AnswerSelection();
  rig.Answer(View({SceneObject("a")}, "r1"));
  rig.Answer(View({SceneObject("a")}, "r9"));  // a pose source advanced the revision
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
  rig.Refuse("authoring_not_ready", {{"projection_status", T("not_attempted")}});
  EXPECT_EQ(rig.outcome.steps.back(), "waiting_for_scene_authoring");
  const std::size_t sent = rig.manager.sent.size();
  rig.engine.PostFact(std::string(el::kFactCell), {}, {{"admission_generation", IntegerValue(42)}});
  rig.engine.Settle();
  ASSERT_EQ(rig.manager.sent.size(), sent + 1U);
  EXPECT_EQ(rig.Last().command, "scene_owner_read");
  rig.Answer(View({}, "r2"));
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
  EXPECT_EQ(failure.code, "program_scene_preparation_failed");
  EXPECT_EQ(*Find(failure.details, "cause_code"), T("scene_projection_revision_stale"));
  EXPECT_EQ(*Find(failure.details, "cause_producer"), T("manager"));
}

TEST(ScenePreparation, AnAppliedProgramThatChangedIsStale) {
  SceneRig rig({Add("a")});
  Object other = Applied();
  other.front().second = O({{"record_digest", T("sha256:other")}});
  rig.AnswerSelection(std::move(other));
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  EXPECT_EQ(std::get<TypedError>(*rig.outcome.outcome).code, "program_run_applied_selection_stale");
}

// --- The clear of an empty Applied Scene. ---

[[nodiscard]] ScenePreparation::Options ClearOptions() {
  return {ScenePreparation::Mode::kClear, std::string("sha256:applied"), std::nullopt, std::nullopt};
}

[[nodiscard]] Object AppliedStatus() {
  return {{"record_digest", T("sha256:applied")}, {"program_revision", CanonicalValue()},
          {"retained_bundle_id", T("bundle")}, {"graph_revision", T("graph")}};
}

[[nodiscard]] Object Activation(const std::string &digest = "sha256:applied") {
  return {{"apply_id", IntegerValue(3)}, {"apply_generation", IntegerValue(1)}, {"record_digest", T(digest)},
          {"scene_initialization", T("initialize")}};
}

TEST(SceneClear, AnEmptyApplyClearsTheSceneThroughOwnerTransactions) {
  SceneRig rig({}, ClearOptions());
  EXPECT_EQ(rig.Last().command, "applied_status");
  rig.Answer(AppliedStatus());
  rig.Answer(Activation());
  rig.Answer(View({SceneObject("a"), SceneObject("b")}));
  rig.Answer(Activation());  // is_current before the write
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:a"}));
  rig.Answer(Committed("r2"));
  rig.Answer(View({SceneObject("b")}, "r2"));
  rig.Answer(Activation());
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"remove_object:a", "remove_object:b"}));
  rig.Answer(Committed("r3"));
  rig.Answer(View({}, "r3"));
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
  rig.Answer(View({}, "r1",
                  {O({{"carried_object_attachment_id", T("att")},
                      {"carried_object_attachment_revision", T("1")},
                      {"scene_resource_id", T("part")}})}));
  rig.Answer(Activation());
  ASSERT_EQ(rig.Commits(), (std::vector<std::string>{"detach_carried_object:"}));
  rig.Refuse("carried_object_attachment_stale", {{"projection_status", T("not_attempted")}});
  rig.Answer(Activation());  // the last check
  ASSERT_TRUE(rig.outcome.outcome.has_value());
  const auto &scene = Find(std::get<Object>(*rig.outcome.outcome), "prepared_scene")->as_object();
  EXPECT_EQ(*Find(scene, "state"), T("partial"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
