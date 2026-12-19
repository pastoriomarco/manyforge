// S2.8: reference tests of manyforge_program_runner/tests/test_gateway_calls.py
// (reference test area "Request sending"), the engine's half. The
// runner's cell admission client and Kernel client over the core's gateway
// are replaced by the engine's requests on its kept link to the execution
// host (D10): what stays is what the engine accepts as an answer and that a
// refusal keeps its code. The host half (how the request reaches today's
// Kernel command) is manyforge_roboplan/test/test_ref_test_gateway_calls.cpp.
// The cycle rig is test_cycle_owner.cpp's, cut to the run start's claim.
// No sleep: a fake clock.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_command_support.hpp"

#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"


namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

class Replies final : public CommandReplies {
 public:
  void Accepted(const std::uint64_t reply, const CycleOwner::Row &row) override {
    accepted.emplace_back(reply, CycleOwner::View(row));
  }
  void Refused(const std::uint64_t reply, TypedError refusal) override {
    refused.emplace_back(reply, std::move(refusal));
  }
  void Answered(const std::uint64_t reply, CanonicalValue value) override {
    answered.emplace_back(reply, std::move(value));
  }
  void Previewed(const std::uint64_t reply, NodePreviewReply) override { answered.emplace_back(reply, CanonicalValue()); }
  std::vector<std::pair<std::uint64_t, Object>> accepted;
  std::vector<std::pair<std::uint64_t, TypedError>> refused;
  std::vector<std::pair<std::uint64_t, CanonicalValue>> answered;
};

/// P2: nothing is subscribed (the run start's claim publishes nothing here).
class NoStatus final : public StatusPublisher {
 public:
  std::optional<StatusChange> Prepare() override { return std::nullopt; }
  void Publish() override {}
};

class Starter final : public RunStarter {
 public:
  explicit Starter(Engine &engine) : engine_(engine) {}
  std::variant<Described, TypedError> Describe(RunId, const StartRunRequest &, const AppliedProgram &,
                                               const AppliedRuleCatalog &) override {
    Described described;
    described.owner.node_ids = {"a"};
    OwnedLeaf leaf;
    leaf.node_id = "logic.wait_for_value";
    described.owner.leaves = {{"a", leaf}};
    return described;
  }
  std::optional<TypedError> ReconcileStoredValues(const AppliedProgram &) override { return std::nullopt; }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &, RunnerKeyMinter &) override {
    RunSetup setup;
    setup.root = Leaf("a");
    setup.leaves = &engine_.leaves;
    return setup;
  }
  std::optional<TypedError> ResetStoredValues(RunId, const AppliedProgram &) override { return std::nullopt; }
  void Release(RunId) override {}

 private:
  Engine &engine_;
};

class NoScene final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &) override {
    SceneTarget target;
    target.capture = SceneCapture{"sha256:applied", CanonicalValue("p1"), "binding", "bundle", "graph"};
    return target;
  }
};

// --- The run start's reads, each its schema table's every member. ---

[[nodiscard]] CanonicalValue Arr0() { return CanonicalValue(CanonicalValue::Array{}); }
[[nodiscard]] CanonicalValue O(Object members) { return CanonicalValue(std::move(members)); }

[[nodiscard]] Object Read(const std::string &read, CanonicalValue value) {
  return {{"read", Text(read)}, {"value", std::move(value)}};
}

[[nodiscard]] CanonicalValue Selection() {
  return O({{"assistant_mode", Text("optional")},
            {"assistant_projection", CanonicalValue()},
            {"baseline_program_binding_id", Text("binding")},
            {"deployment_revision", Text("deployment")},
            {"graph_revision", Text("graph")},
            {"node_environment_digest", Text("sha256:environment")},
            {"owner_identities", Arr0()},
            {"preparation_digest", Text("sha256:preparation")},
            {"program", Text("p1")},
            {"program_binding", Text("binding")},
            {"program_frame_facts",
             O({{"identities", O({{"graph_revision", Text("graph")}, {"program_binding_id", Text("binding")},
                                  {"program_revision", Text("p1")}, {"record_digest", Text("sha256:applied")},
                                  {"retained_bundle_id", Text("bundle")}})}})},
            {"program_binding_id", Text("binding")},
            {"program_revision", Text("p1")},
            {"project_path", Text("/projects/s")},
            {"retained_bundle_id", Text("bundle")},
            {"scenario_id", Text("s")},
            {"schema_version", Text("manyforge.applied_selection.v1")},
            {"simulation_scene", CanonicalValue()},
            {"source", O({{"record_digest", Text("sha256:applied")}, {"semantic_content_digest", Text("sha256:semantic")},
                          {"source_generation", IntegerValue(1)}, {"source_owner_id", Text("manager")}})},
            {"source_document_digest", Text("sha256:doc")}});
}

[[nodiscard]] CanonicalValue ProgramArtifact() {
  return O({{"program",
             O({{"api_version", Text("manyforge.program.v5")},
                {"blackboard", O({{"keys", Arr0()}, {"namespaces", Arr0()}})},
                {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
                {"program_profile", Text("manyforge-cell-v1")},
                {"program_revision", Text("p1")},
                {"tree", O({{"children", Arr0()}, {"instance_id", Text("a")}, {"node_id", Text("logic.wait_for_value")},
                            {"parameters", O({})}})}})},
            {"program_revision", Text("p1")}});
}

[[nodiscard]] CanonicalValue Environment(const char *digest) {
  return O({{"catalog_digest", Text(std::string(params::kCatalogDigest))},
            {"catalog_id", Text(std::string(params::kCatalogId))},
            {"content_version", Text(std::string(params::kContentVersion))},
            {"environment_digest", Text(digest)}});
}

[[nodiscard]] CanonicalValue BindingArtifact() {
  return O({{"program_binding",
             O({{"api_version", Text("manyforge.program_binding.v1")},
                {"collision_body_bindings", Arr0()},
                {"collision_rule_bodies", Arr0()},
                {"component_bindings", Arr0()},
                {"frame_bindings", Arr0()},
                {"graph_revision", Text("graph")},
                {"node_environment", Environment("sha256:environment")},
                {"node_policies", Arr0()},
                {"program_binding_id", Text("binding")},
                {"program_revision", Text("p1")},
                {"provenance", O({{"binding_compiler_contract_digest", Text("sha256:compiler")},
                                  {"resolved_output_records", Arr0()},
                                  {"source_records", Arr0()}})},
                {"retained_bundle_id", Text("bundle")},
                {"signal_bindings", Arr0()},
                {"target_bindings", Arr0()}})},
            {"program_binding_id", Text("binding")}});
}

[[nodiscard]] CanonicalValue FrameFacts() {
  return O({{"applied_record_digest", Text("sha256:applied")},
            {"program_binding_id", Text("binding")},
            {"program_revision", Text("p1")},
            {"retained_bundle_id", Text("bundle")},
            {"graph_revision", Text("graph")},
            {"components", Arr0()},
            {"frames", Arr0()}});
}

[[nodiscard]] CanonicalValue ManagerGraph() {
  return O({{"schema_version", Text("manyforge.manager_graph_projection.v2")},
            {"source", O({{"available", CanonicalValue(true)},
                          {"freshness", Text("fresh")},
                          {"known_gaps", Arr0()},
                          {"projection_generation", IntegerValue(1)},
                          {"receiver_age_ns", CanonicalValue()},
                          {"source_content_digest", Text("sha256:graph-source")},
                          {"source_generation", IntegerValue(1)},
                          {"source_owner_id", Text("manager")}})},
            {"retained_bundle_id", Text("bundle")},
            {"graph_revision", Text("graph")},
            {"cell_graph", O({{"api_version", Text("manyforge.cell_graph.v1")},
                              {"cell_id", Text("cell")},
                              {"graph_revision", Text("graph")},
                              {"model_instances", Arr0()},
                              {"controllable_components", Arr0()},
                              {"runtime_units", Arr0()},
                              {"control_domains", Arr0()},
                              {"control_bindings", Arr0()},
                              {"component_attachments", Arr0()}})}});
}

/// The selection's active node environment (OD-470 (ay): the start's join),
/// the installed palette's the same.
[[nodiscard]] CanonicalValue NodeEnvironment() {
  return O({{"availability", O({{"binding_context", Text("unselected")},
                                {"execution_available", CanonicalValue(true)},
                                {"implementations", Arr0()},
                                {"manager_runtime_converged", CanonicalValue(true)},
                                {"portable_authoring_available", CanonicalValue(true)},
                                {"reason_codes", Arr0()}})},
            {"capability_offers", Arr0()},
            {"catalog_digest", Text(std::string(params::kCatalogDigest))},
            {"catalog_id", Text(std::string(params::kCatalogId))},
            {"content_version", Text(std::string(params::kContentVersion))},
            {"environment_digest", Text("sha256:environment")},
            {"graph_revision", Text("graph")},
            {"package_environment", Environment("sha256:environment")},
            {"retained_bundle_id", Text("bundle")},
            {"schema_version", Text("manyforge.node_environment_projection.v1")},
            {"source", O({{"available", CanonicalValue(true)},
                          {"freshness", Text("fresh")},
                          {"known_gaps", Arr0()},
                          {"projection_generation", IntegerValue(1)},
                          {"receiver_age_ns", CanonicalValue()},
                          {"selection_projection_generation", IntegerValue(1)},
                          {"selection_source_content_digest", Text("sha256:selection")},
                          {"selection_source_generation", IntegerValue(1)},
                          {"selection_source_owner_id", Text("manager")},
                          {"source_content_digest", Text("sha256:source")},
                          {"source_generation", IntegerValue(1)},
                          {"source_owner_id", Text("manager")},
                          {"source_owner_kind", Text("manager")}})},
            {"installed_environment_digest", Text("sha256:environment")}});
}

[[nodiscard]] CanonicalValue Readiness() {
  return O({{"blocked_reasons", Arr0()},
            {"can_execute", CanonicalValue(true)},
            {"can_resume", CanonicalValue(false)},
            {"motion_clear", CanonicalValue(true)}});
}

/// The host's `targets` reply: the captured bundle served, no robot (the
/// end-effector TCP check has nothing to refuse).
[[nodiscard]] Object Targets() {
  return {{"identity", O({{"active_publication_generation", IntegerValue(1)},
                          {"application_start_id", Text("3f9a00000000002a")},
                          {"cell_id", Text("cell")},
                          {"control_management_mode", Text("component_lifecycle")},
                          {"graph_revision", Text("graph")},
                          {"retained_bundle_id", Text("bundle")},
                          {"schema_version", Text("manyforge.execution_identity.v3")}})},
          {"targets", O({{"components", Arr0()}, {"schema_version", Text("manyforge.execution_targets.v5")}})}};
}

/// F8 `cell` (CellValue, every member) at `admission_generation`.
[[nodiscard]] Object Cell(const std::int64_t admission_generation) {
  return {{"admission_generation", IntegerValue(admission_generation)},
          {"authoring_allowed", CanonicalValue(true)},
          {"cell_latch", O({{"causes", Arr0()}, {"latched", CanonicalValue(false)}})},
          {"component_states", Arr0()},
          {"execution_blocks", Arr0()},
          // OD-510 (6): the targets reply's publication, with the host's capacities.
          {"publication_generation", IntegerValue(1)},
          {"capacities", CellCapacities()},
          // OD-650 round 4: the rule catalog installed for the Applied selection (none).
          {"rule_catalog", O({{"retained_bundle_id", Text("bundle")},
                                  {"graph_revision", Text("graph")},
                                  {"program_binding_id", Text("binding")},
                                  {"rule_ids", Arr0()},
                                  {"read_keys", Arr0()}})},
          {"rule_holds", Arr0()},
          {"runtime_faults", O({{"operation_journal_write_fault", CanonicalValue()},
                                {"program_runner_loss", CanonicalValue()},
                                {"kernel_internal_fault", CanonicalValue()}})}};
}

struct CycleRig {
  CycleRig()
      : requests(engine.loop), starter(engine),
        owner(engine.clock, engine.loop, requests, starter, replies, status, scenes) {
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
    engine.PostFact("cell", {}, Cell(41));
    engine.Settle();
  }

  void Post(const std::uint64_t reply, const std::string &kind, const Object &members, std::string key) {
    engine.loop.OperatorCommandArrived(TypedCommand(reply, kind, members, std::move(key)));
    engine.Settle();
  }
  [[nodiscard]] const SentRequest *Last(const std::string &command) const {
    const SentRequest *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  [[nodiscard]] static Object Applied() { return Read("applied_selection", Selection()); }
  void AnswerManager(Object value) {
    const SentRequest &last = manager.sent.back();
    Deliver(engine.loop, ResultFrame(LinkId::kManager, last.request_id, last.arm, std::move(value)));
    engine.Settle();
  }
  void AnswerHost(const std::string &command, Object value) {
    const SentRequest *sent = Last(command);
    ASSERT_NE(sent, nullptr) << command;
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, sent->request_id, sent->arm, std::move(value)));
    engine.Settle();
  }
  /// R13 up to the claim (test_cycle_owner.cpp `StartToClaim`).
  void StartToClaim() {
    Post(1U, "start_run",
         {{"request_key", Text("k-start")}, {"expected_applied_record_digest", Text("sha256:applied")},
          {"scenario_id", Text("s")}, {"source_document_digest", Text("sha256:doc")},
          {"draft_program_revision", Text("p1")}},
         "k-start");
    AnswerManager(Applied());
    AnswerManager(Read("applied_program", ProgramArtifact()));
    AnswerManager(Read("applied_binding", BindingArtifact()));
    AnswerManager(Read("program_frame_facts", FrameFacts()));
    AnswerManager(Read("manager_graph", ManagerGraph()));
    AnswerManager(Read("node_environment", NodeEnvironment()));
    AnswerManager(Read("run_readiness", Readiness()));
    AnswerHost("targets", Targets());
  }

  Engine engine;
  LoopOwnerRequests requests;
  Starter starter;
  Replies replies;
  NoStatus status;
  NoScene scenes;
  FakeSender manager;
  CycleOwner owner;
};

// KEEP-AS-REFERENCE test_gateway_calls.py::test_a_claim_of_another_intent_is_not_this_acquisition
// (the run start's claim; the Reset's is CycleOwner.AnIdleResetClaimWhoseReceiptNamesAnotherIntentFails):
// a claim whose intent is not the one sent is no acquisition: no run is
// opened (OD-470 (bd) C-081: the claim the host holds is kept and the cycle
// ends terminal, `program_cycle_reconciliation_required`; before: refused
// `execution_command_response_invalid`; the code is not this case's
// assertion).
TEST(GatewayCallsReference, AClaimOfAnotherIntentIsNotThisAcquisition) {
  CycleRig rig;
  rig.StartToClaim();
  const SentRequest *acquire = rig.Last("cell_admission_acquire");
  ASSERT_NE(acquire, nullptr);
  Object other = Member(acquire->members, "request").as_object();
  for (auto &[name, value] : other)
    if (name == "request_key")
      value = Text(std::string(32U, 'b'));
  rig.AnswerHost("cell_admission_acquire",
                 {{"claim", CanonicalValue(Object{{"accepted_at_ns", IntegerValue(5)},
                                                  {"acquired_admission_generation", IntegerValue(41)},
                                                  {"claim_generation", IntegerValue(3)},
                                                  {"intent", CanonicalValue(other)}})}});
  // Were the claim taken, Applied is read again next (and then the run opened).
  if (!rig.manager.sent.empty() && rig.manager.sent.back().command == "applied_selection")
    rig.AnswerManager(CycleRig::Applied());
  EXPECT_EQ(rig.Last("open_run"), nullptr);
  EXPECT_NE(rig.owner.state(), CycleState::kRunning);
  EXPECT_EQ(rig.engine.loop.FindRun(1U), nullptr);
}

// KEEP-AS-REFERENCE test_gateway_calls.py::test_core_refusals_and_selection_rejections_keep_their_codes
// (the cell Stop half; the Halt release half is the run owner's, see the
// notes): a refused cell Stop keeps its code and producer.
TEST(GatewayCallsReference, ARefusedCellStopKeepsItsCodeAndProducer) {
  Rig rig;
  auto action = rig.Make("kernel.cell_stop", {});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "cell_stop");
  const LeafStep refused = JudgeAct(*action, context, RefusalOf(context.LastRef(), "stop_rejected"));
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code(), "stop_rejected");
  EXPECT_EQ(refused.failure()->producer(), "kernel");
}

}  // namespace
}  // namespace manyforge::program_engine::test
