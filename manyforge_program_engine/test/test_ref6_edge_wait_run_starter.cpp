// S2.8 pass 6 (DX-4268 item 1): verifies that a Program containing
// `io.wait_for_input` with `edge: "edge"` passes ProgramRunStarter::Describe
// and ProgramRunStarter::Build, opens as a runnable tree on Engine, and when
// ticked registers its watch (`register_io_watch`) with `request.trigger ==
// "edge"`.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_command_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/run_starter.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

const std::string kBundle = "sha256:" + std::string(64, 'b');
const std::string kGraph = "sha256:" + std::string(64, 'c');
const std::string kRevision = "sha256:" + std::string(64, 'd');
const std::string kBinding = "sha256:" + std::string(64, 'e');
const std::string kEnvironment = "sha256:" + std::string(64, 'f');
const std::string kRecord = "sha256:" + std::string(64, '1');
const std::string kDocument = "sha256:" + std::string(64, '2');
const std::string kStart = "3f9a00000000002a";

[[nodiscard]] CanonicalValue Node(const char *id, const char *kind, CanonicalValue::Array children = {},
                                  Object parameters = {}) {
  return Obj({{"children", Arr(std::move(children))},
              {"instance_id", Text(id)},
              {"node_id", Text(kind)},
              {"parameters", Obj(std::move(parameters))}});
}

[[nodiscard]] CanonicalValue ProgramOf(const CanonicalValue &tree) {
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"blackboard", Obj({{"keys", Arr({})}, {"namespaces", Arr({})}})},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
              {"program_profile", Text("manyforge-cell-v1")},
              {"program_revision", Text(kRevision)},
              {"tree", tree}});
}

[[nodiscard]] CanonicalValue Signal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
}

/// The L2 Program document of a Program's canonical JSON.
struct Document {
  explicit Document(const CanonicalValue &program) : table("ProgramDocument", program) {}
  operator const link::ProgramDocument &() const { return *table.as<link::ProgramDocument>(); }  // NOLINT
  OwnedTable table;
};

/// The Applied Program as the engine reads it on L2 (applied_reads.hpp):
/// the selection, the Program and the binding (one input signal), typed.
struct Fixture {
  explicit Fixture(CanonicalValue program_value) : program(std::move(program_value)) {}

  void Keep(const AppliedProgram::Part part, const std::string_view table, const CanonicalValue &json) {
    const OwnedTable typed(table, json);
    applied.Keep(part, typed.bytes(), typed.as<flatbuffers::Table>());
  }
  void Read() {
    const OwnedTable document("ProgramDocument", program);
    const CanonicalValue binding = Obj(
        {{"api_version", Text("manyforge.program_binding.v1")},
         {"collision_body_bindings", Arr({})},
         {"collision_rule_bodies", Arr({})},
         {"component_bindings", Arr({})},
         {"frame_bindings", Arr({})},
         {"graph_revision", Text(kGraph)},
         {"node_environment", Obj({{"catalog_digest", Text(kEnvironment)},
                                   {"catalog_id", Text("manyforge_builtin")},
                                   {"content_version", Text("5.2.0")},
                                   {"environment_digest", Text(kEnvironment)}})},
         {"node_policies", Arr(NodePolicies(*document.as<link::ProgramDocument>()))},
         {"program_binding_id", Text(kBinding)},
         {"program_revision", Text(kRevision)},
         {"provenance", Obj({{"binding_compiler_contract_digest", Text(kEnvironment)},
                             {"resolved_output_records", Arr({})},
                             {"source_records", Arr({})}})},
         {"retained_bundle_id", Text(kBundle)},
         {"signal_bindings", Arr({Obj({{"reference", Signal()},
                                       {"target", Obj({{"component_id", Text("plc")}, {"command_target_id", Text("io")}})},
                                       {"runtime_unit_id", Text("plc.unit")},
                                       {"signal_descriptor_digest", Text(kEnvironment)},
                                       {"value_type", Text("bool")},
                                       {"direction", Text("input")},
                                       {"transition_capability", Text("captured")}})})},
         {"target_bindings", Arr({})}});
    const CanonicalValue selection = Obj(
        {{"assistant_mode", Text("optional")},
         {"assistant_projection", CanonicalValue()},
         {"baseline_program_binding_id", Text(kBinding)},
         {"deployment_revision", Text("deployment")},
         {"graph_revision", Text(kGraph)},
         {"node_environment_digest", Text(kEnvironment)},
         {"owner_identities",
          Arr({Obj({{"application_start_id", Text(kStart)}, {"role", Text("manager")}}),
               Obj({{"application_start_id", Text(kStart)}, {"role", Text("headless_projection")}})})},
         {"preparation_digest", Text("sha256:preparation")},
         {"program", Text(kRevision)},
         {"program_binding", Text(kBinding)},
         {"program_frame_facts",
          Obj({{"identities", Obj({{"graph_revision", Text(kGraph)}, {"program_binding_id", Text(kBinding)},
                                   {"program_revision", Text(kRevision)}, {"record_digest", Text(kRecord)},
                                   {"retained_bundle_id", Text(kBundle)}})}})},
         {"program_binding_id", Text(kBinding)},
         {"program_revision", Text(kRevision)},
         {"project_path", Text("/projects/cell")},
         {"retained_bundle_id", Text(kBundle)},
         {"scenario_id", Text("cell")},
         {"schema_version", Text("manyforge.applied_selection.v1")},
         {"simulation_scene", CanonicalValue()},
         {"source", Obj({{"record_digest", Text(kRecord)}, {"semantic_content_digest", Text("sha256:semantic")},
                         {"source_generation", Int(4)}, {"source_owner_id", Text("manager")}})},
         {"source_document_digest", Text(kDocument)}});
    Keep(AppliedProgram::Part::kSelection, "AppliedSelection", selection);
    Keep(AppliedProgram::Part::kProgram, "AppliedProgramArtifact",
         Obj({{"program", program}, {"program_revision", Text(kRevision)}}));
    Keep(AppliedProgram::Part::kBinding, "AppliedBindingArtifact",
         Obj({{"program_binding", binding}, {"program_binding_id", Text(kBinding)}}));
  }
  [[nodiscard]] static Object Members() {
    return {{"scenario_id", Text("cell")}, {"source_document_digest", Text(kDocument)}};
  }

  std::variant<RunStarter::Described, TypedError> Describe() {
    Read();
    starter = std::make_unique<ProgramRunStarter>(RunStarterConfig{kStart, nullptr});
    return starter->Describe(5U, TypedStart(Members()), applied, {});
  }

  CanonicalValue program;
  AppliedProgram applied;
  std::unique_ptr<ProgramRunStarter> starter;
};

class NoProgress final : public CommandProgress {
 public:
  void OnStep(std::uint64_t, std::string_view) override {}
  void OnEnded(std::uint64_t, std::optional<TypedError>) override {}
};

class EndSink final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override {}
  void OnRunEnded(RunId, const RunState state) override { ended = state; }
  std::optional<RunState> ended;
};

/// The run start's `targets` reply: the host serves `graph` of the captured
/// bundle (no target inventory).
[[nodiscard]] CanonicalValue ServedTargets(const std::string &graph = kGraph) {
  return Obj({{"identity", Obj({{"active_publication_generation", Int(1)},
                                {"application_start_id", Text(kStart)},
                                {"cell_id", Text("cell")},
                                {"control_management_mode", Text("component_lifecycle")},
                                {"graph_revision", Text(graph)},
                                {"retained_bundle_id", Text(kBundle)},
                                {"schema_version", Text("manyforge.execution_identity.v3")}})},
              {"targets", Obj({{"components", Arr({})},
                               {"schema_version", Text("manyforge.execution_targets.v5")}})}});
}

/// The cell claim's receipt at `claim_generation`.
[[nodiscard]] CanonicalValue Claim(const std::int64_t claim_generation = 3) {
  return Obj({{"accepted_at_ns", Int(1)},
              {"acquired_admission_generation", Int(1)},
              {"claim_generation", Int(claim_generation)},
              {"intent", Obj({{"claim_kind", Text("program_cycle")},
                              {"expected_admission_generation", Int(1)},
                              {"intervention_evidence", CanonicalValue()},
                              {"owner_role", Text("program_runner")},
                              {"owner_transaction_id", CanonicalValue()},
                              {"program_cycle_evidence", CanonicalValue()},
                              {"request_key", Text("0123456789abcdef0123456789abcdef")},
                              {"scope", Obj({{"configurations", Arr({})}, {"resources", Arr({})}})}})}});
}

/// The starter's admission facts: the `targets` read, the claim and the
/// host's capacities of the `cell` fact (OD-510 (6)).
void Admit(ProgramRunStarter &starter, const RunId run, const std::string &graph = kGraph) {
  const OwnedTable targets("TargetsReply", ServedTargets(graph));
  const OwnedTable claim("CellAdmissionClaim", Claim());
  const OwnedTable cell = OwnedTable::Complete("HostRuntimeCapacities", CellCapacities());
  starter.Admitted(run, *targets.as<link::TargetsReply>(), *claim.as<link::CellAdmissionClaim>(),
                   *cell.as<link::HostRuntimeCapacities>());
}

// KEEP-AS-REFERENCE DX-4268::io_wait_for_input_edge_passes_describe_and_build_and_registers_edge_watch
// A Program with io.wait_for_input passes Describe and Build, opens on Engine,
// and registers its watch with its trigger.
// OD-493: the node's parameters are the catalog's typed table; `edge` is the
// catalog's enum, whose only value is `level` (node_catalog.yaml
// io.wait_for_input.edge, node_parameters.fbs IoWaitForInputEdge), so a
// Program with `edge: "edge"` is not a Program document at all (its reader
// refuses it) and the watch is registered with `trigger: "level"`.
TEST(RunStarterEdgeWaitRef6, IoWaitForInputWithEdgePassesDescribeBuildAndRegistersEdgeWatch) {
  EXPECT_ANY_THROW(static_cast<void>(Document(ProgramOf(Node(
      "root", "sequence",
      {Node("wait", "io.wait_for_input", {},
            {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("edge")}})})))));
  Fixture fixture(ProgramOf(Node(
      "root", "sequence",
      {Node("wait", "io.wait_for_input", {},
            {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("level")}})})));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described))
      << ErrorJson(std::get<TypedError>(described));
  RunStarter::Described setup = std::get<RunStarter::Described>(std::move(described));

  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  NoProgress progress;
  EndSink sink;
  setup.owner.program_run_id = 5U;
  RunnerKeyMinter keys;
  RunOwner owner(std::move(setup.owner), requests, keys, progress, sink);
  Admit(*fixture.starter, 5U);
  auto built = fixture.starter->Build(5U, owner, keys);
  ASSERT_TRUE(std::holds_alternative<RunSetup>(built)) << ErrorJson(std::get<TypedError>(built));
  RunSetup run = std::get<RunSetup>(std::move(built));
  EXPECT_EQ(run.root.kind, NodeKind::kSequence);
  ASSERT_EQ(run.root.children.size(), 1U);
  EXPECT_EQ(run.root.children[0].kind, NodeKind::kLeaf);
  EXPECT_EQ(run.root.children[0].node_id, "io.wait_for_input");
  ASSERT_NE(owner.store(), nullptr);
  run.observer = &owner;
  run.holds = &owner;

  auto opened = engine.loop.OpenRun(std::move(run));
  ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
  owner.Attach(*std::get<::manyforge::program_engine::Run *>(opened));
  engine.Settle();

  ASSERT_EQ(engine.host.sent.size(), 1U);
  EXPECT_EQ(engine.host.sent[0].command, "register_io_watch");
  const CanonicalValue &request_value = Member(engine.host.sent[0].members, "request");
  ASSERT_TRUE(request_value.is_object());
  const Object &request = request_value.as_object();
  EXPECT_EQ(Member(request, "trigger"), Text("level"));
  EXPECT_EQ(Member(request, "signal"), Signal());
  EXPECT_EQ(Member(Member(request, "condition").as_object(), "expected_value"), Flag(true));
  EXPECT_FALSE(sink.ended.has_value());

  const std::uint64_t watch_request_id = engine.host.sent[0].request_id;
  // The host's registration is the typed IoWatchRegistration (shared.fbs):
  // its ids and the watch's scope.
  const CanonicalValue registration =
      Obj({{"catalog_generation", Text("1")},
           {"registration_id", Text("1")},
           {"scope", Obj({{"program_run_id", Int(5)},
                          {"node", Obj({{"node_instance_id", Text("wait")}, {"node_attempt_id", Int(1)}})}})}});
  Deliver(engine.loop, AcceptedOf(RequestRef{LinkId::kExecutionHost, watch_request_id}, engine.host.sent[0].arm,
                                  {{"registration", registration}, {"matched_when_armed", CanonicalValue(false)}}));
  engine.Settle();
  EXPECT_FALSE(sink.ended.has_value());

  Deliver(engine.loop, CompleteFactFrameOf(LinkId::kExecutionHost, "watch_matched",
                                           {{"request_id", IntegerValue(static_cast<std::int64_t>(watch_request_id))}},
                                           NoSampleMatch()));
  engine.Settle();

  ASSERT_TRUE(sink.ended.has_value());
  EXPECT_EQ(*sink.ended, RunState::kSucceeded);
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(engine.host.sent[1].command, "release_io_watch");
  EXPECT_EQ(Member(engine.host.sent[1].members, "registration"), registration);

  engine.Answer(engine.host.sent[1].request_id);
  engine.Settle();

  engine.loop.CloseRun(5U);
  fixture.starter->Release(5U);
  EXPECT_EQ(fixture.starter->captured(5U), nullptr);
}

}  // namespace
}  // namespace manyforge::program_engine::test
