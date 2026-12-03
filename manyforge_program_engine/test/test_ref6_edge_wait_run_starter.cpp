// S2.8 pass 6 (DX-4268 item 1): verifies that a Program containing
// `io.wait_for_input` with `edge: "edge"` passes ProgramRunStarter::Describe
// and ProgramRunStarter::Build, opens as a runnable tree on Engine, and when
// ticked registers its watch (`register_io_watch`) with `request.trigger ==
// "edge"`.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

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

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api, Object extra = {}) {
  Object entry{{"id", Text(id)},
               {"parameters", Arr({})},
               {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(false)}, {"owner_api", Text(owner_api)}})}};
  for (auto &member : extra) {
    bool replaced = false;
    for (auto &[name, value] : entry)
      if (name == member.first) {
        value = member.second;
        replaced = true;
      }
    if (!replaced)
      entry.push_back(std::move(member));
  }
  return Obj(std::move(entry));
}

[[nodiscard]] CanonicalValue Catalog() {
  return Obj(
      {{"api_version", Text("manyforge.node_catalog.v4")},
       {"entries",
        Arr({Entry("sequence", "orchestration.control_flow"),
             Entry("io.wait_for_input", "kernel.command_target",
                   {{"execution", Obj({{"awaits_result", Flag(true)},
                                       {"cancellable", Flag(true)},
                                       {"owner_api", Text("kernel.command_target")}})},
                    {"parameters",
                     Arr({Obj({{"id", Text("signal")}, {"required", Flag(true)}}),
                          Obj({{"id", Text("expected_value")},
                               {"required", Flag(true)},
                               {"schema", Obj({{"type", Text("bool")}})}}),
                          Obj({{"id", Text("edge")},
                               {"required", Flag(false)},
                               {"default", Text("level")},
                               {"schema", Obj({{"type", Text("enum")},
                                               {"values", Arr({Text("level"), Text("edge")})}})}})})}})})}});
}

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
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.1.0")}})},
              {"program_revision", Text(kRevision)},
              {"tree", tree}});
}

[[nodiscard]] CanonicalValue Signal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
}

struct Fixture {
  explicit Fixture(CanonicalValue program_value) : program(std::move(program_value)) {}

  [[nodiscard]] Object Applied() const {
    const Object binding{{"graph_revision", Text(kGraph)},
                         {"node_environment", Obj({{"catalog_digest", Text(kEnvironment)},
                                                   {"catalog_id", Text("manyforge_builtin")},
                                                   {"content_version", Text("5.1.0")},
                                                   {"environment_digest", Text(kEnvironment)}})},
                         {"node_policies", Arr(NodePolicies(program))},
                         {"program_binding_id", Text(kBinding)},
                         {"program_revision", Text(kRevision)},
                         {"retained_bundle_id", Text(kBundle)},
                         {"signal_bindings",
                          Arr({Obj({{"reference", Signal()},
                                    {"value_type", Text("bool")},
                                    {"direction", Text("input")},
                                    {"transition_capability", Text("captured")}})})},
                         {"component_bindings", Arr({})},
                         {"frame_bindings", Arr({})},
                         {"target_bindings", Arr({})}};
    return {{"assistant_mode", Text("optional")},
            {"assistant_projection", CanonicalValue()},
            {"graph_revision", Text(kGraph)},
            {"node_environment_digest", Text(kEnvironment)},
            {"owner_identities",
             Arr({Obj({{"application_start_id", Text(kStart)}, {"role", Text("manager")}}),
                  Obj({{"application_start_id", Text(kStart)}, {"role", Text("headless_projection")}})})},
            {"program", program},
            {"program_binding", Obj(binding)},
            {"program_binding_id", Text(kBinding)},
            {"program_revision", Text(kRevision)},
            {"project_path", Text("/projects/cell")},
            {"retained_bundle_id", Text(kBundle)},
            {"scenario_id", Text("cell")},
            {"source", Obj({{"record_digest", Text(kRecord)}, {"source_generation", Num(4)}})},
            {"source_document_digest", Text(kDocument)}};
  }
  [[nodiscard]] static Object Members() {
    return {{"scenario_id", Text("cell")}, {"source_document_digest", Text(kDocument)}};
  }
  [[nodiscard]] static Object Environment() {
    return {{"catalog", Catalog()}, {"catalog_id", Text("manyforge_builtin")}, {"content_version", Text("5.1.0")}};
  }

  std::variant<RunStarter::Described, TypedError> Describe() {
    starter = std::make_unique<ProgramRunStarter>(RunStarterConfig{kStart, nullptr});
    return starter->Describe(5U, Members(), Applied(), Environment());
  }

  CanonicalValue program;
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

[[nodiscard]] Object ServedTargets() {
  return {{"identity", Obj({{"graph_revision", Text(kGraph)}, {"retained_bundle_id", Text(kBundle)}})}};
}

// KEEP-AS-REFERENCE DX-4268::io_wait_for_input_edge_passes_describe_and_build_and_registers_edge_watch
// A Program with io.wait_for_input(edge: "edge") passes Describe and Build,
// opens on Engine, and registers its watch with request.trigger == "edge".
TEST(RunStarterEdgeWaitRef6, IoWaitForInputWithEdgePassesDescribeBuildAndRegistersEdgeWatch) {
  Fixture fixture(ProgramOf(Node(
      "root", "sequence",
      {Node("wait", "io.wait_for_input", {},
            {{"signal", Signal()}, {"expected_value", Flag(true)}, {"edge", Text("edge")}})})));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described))
      << std::get<TypedError>(described).message;
  RunStarter::Described setup = std::get<RunStarter::Described>(std::move(described));

  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  NoProgress progress;
  EndSink sink;
  setup.owner.program_run_id = 5U;
  RunOwner owner(std::move(setup.owner), requests, progress, sink);
  fixture.starter->Admitted(5U, ServedTargets(), {{"claim_generation", Num(3)}});
  RunnerKeyMinter keys;
  auto built = fixture.starter->Build(5U, owner, keys);
  ASSERT_TRUE(std::holds_alternative<RunSetup>(built)) << std::get<TypedError>(built).message;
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
  EXPECT_EQ(Member(request, "trigger"), Text("edge"));
  EXPECT_EQ(Member(request, "signal"), Signal());
  EXPECT_EQ(Member(Member(request, "condition").as_object(), "expected_value"), Flag(true));
  EXPECT_FALSE(sink.ended.has_value());

  const std::uint64_t watch_request_id = engine.host.sent[0].request_id;
  el::Accepted accepted;
  accepted.seq = ++engine.seq;
  accepted.request_id = watch_request_id;
  accepted.value = {{"registration", Text("token-1")}};
  engine.inbox.PostFrame(LinkId::kExecutionHost, accepted);
  engine.Settle();
  EXPECT_FALSE(sink.ended.has_value());

  engine.PostFact(std::string(el::kFactWatchMatched),
                  {{"request_id", IntegerValue(static_cast<std::int64_t>(watch_request_id))}}, {});
  engine.Settle();

  ASSERT_TRUE(sink.ended.has_value());
  EXPECT_EQ(*sink.ended, RunState::kSucceeded);
  ASSERT_EQ(engine.host.sent.size(), 2U);
  EXPECT_EQ(engine.host.sent[1].command, "release_io_watch");
  EXPECT_EQ(Member(engine.host.sent[1].members, "registration"), Text("token-1"));

  engine.Answer(engine.host.sent[1].request_id);
  engine.Settle();

  engine.loop.CloseRun(5U);
  fixture.starter->Release(5U);
  EXPECT_EQ(fixture.starter->captured(5U), nullptr);
}

}  // namespace
}  // namespace manyforge::program_engine::test
