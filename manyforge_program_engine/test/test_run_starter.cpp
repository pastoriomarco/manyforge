// S2.7 part B: the run starter. Describe's refusals in their order (format,
// rule_unknown, the simulator, each assistant bind refusal), the capture's
// exact members and node-policy digest, the grasp-lost keys and the Active
// TCP robots, Build's runnable tree, the Applied Program's stored-value
// facts. (P1's `read_runtime_controls` is in test_engine_surface.cpp.)

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_command_support.hpp"

#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <set>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;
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
                                  Object parameters = {}, Object extra = {}) {
  Object node{{"children", Arr(std::move(children))},
              {"instance_id", Text(id)},
              {"node_id", Text(kind)},
              {"parameters", Obj(std::move(parameters))}};
  for (auto &member : extra)
    node.push_back(std::move(member));
  return Obj(std::move(node));
}

[[nodiscard]] CanonicalValue Key(const char *key, const char *type, CanonicalValue::Array fields = {}) {
  Object row{{"access", Text("read_write")}, {"key", Text(key)}, {"persistence", Text("run")}, {"type", Text(type)}};
  if (!fields.empty())
    row.emplace_back("fields", Arr(std::move(fields)));
  return Obj(std::move(row));
}

[[nodiscard]] CanonicalValue Field(const char *name, const char *type) {
  return Obj({{"field", Text(name)}, {"type", Text(type)}});
}

[[nodiscard]] CanonicalValue ProgramOf(const CanonicalValue &tree, CanonicalValue::Array keys = {},
                                       const char *api_version = "manyforge.program.v5") {
  return Obj({{"api_version", Text(api_version)},
              {"blackboard", Obj({{"keys", Arr(std::move(keys))}, {"namespaces", Arr({})}})},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
              {"program_profile", Text("manyforge-cell-v1")},
              {"program_revision", Text(kRevision)},
              {"tree", tree}});
}

/// The L2 Program document of a Program's canonical JSON.
struct Document {
  explicit Document(const CanonicalValue &program) : table("ProgramDocument", program) {}
  operator const link::ProgramDocument &() const { return *table.as<link::ProgramDocument>(); }  // NOLINT
  OwnedTable table;
};

/// The Program Binding document (every list empty but `node_policies`).
[[nodiscard]] CanonicalValue BindingOf(CanonicalValue::Array node_policies, CanonicalValue::Array frame_bindings = {}) {
  return Obj({{"api_version", Text("manyforge.program_binding.v1")},
              {"collision_body_bindings", Arr({})},
              {"collision_rule_bodies", Arr({})},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr(std::move(frame_bindings))},
              {"graph_revision", Text(kGraph)},
              {"node_environment", Obj({{"catalog_digest", Text(kEnvironment)},
                                        {"catalog_id", Text("manyforge_builtin")},
                                        {"content_version", Text("5.2.0")},
                                        {"environment_digest", Text(kEnvironment)}})},
              {"node_policies", Arr(std::move(node_policies))},
              {"program_binding_id", Text(kBinding)},
              {"program_revision", Text(kRevision)},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text(kEnvironment)},
                                  {"resolved_output_records", Arr({})},
                                  {"source_records", Arr({})}})},
              {"retained_bundle_id", Text(kBundle)},
              {"signal_bindings", Arr({})},
              {"target_bindings", Arr({})}});
}

/// The Applied selection (AppliedSelection: identities only).
[[nodiscard]] CanonicalValue SelectionOf(const std::string &assistant_mode, CanonicalValue projection) {
  return Obj({{"assistant_mode", Text(assistant_mode)},
              {"assistant_projection", std::move(projection)},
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
}

/// The Applied Program as the engine reads it on L2 (applied_reads.hpp):
/// each read's typed value, built from its canonical JSON.
class AppliedOf {
 public:
  void Keep(const AppliedProgram::Part part, const std::string_view table, const CanonicalValue &json) {
    const OwnedTable typed(table, json);
    applied_.Keep(part, typed.bytes(), typed.as<flatbuffers::Table>());
  }
  [[nodiscard]] const AppliedProgram &get() const { return applied_; }

 private:
  AppliedProgram applied_;
};

/// The Applied selection with its artifacts (applied_reads.hpp's parts).
struct Fixture {
  explicit Fixture(CanonicalValue program_value) : program(std::move(program_value)) {}

  /// The binding: the Program's own node policies unless `node_policies` is set.
  [[nodiscard]] CanonicalValue Binding() const {
    return BindingOf(node_policies.has_value() ? *node_policies : NodePolicies(Document(program)));
  }
  [[nodiscard]] AppliedProgram Applied(const bool with_program = true) const {
    AppliedOf applied;
    applied.Keep(AppliedProgram::Part::kSelection, "AppliedSelection", SelectionOf(assistant_mode, projection));
    if (with_program)
      applied.Keep(AppliedProgram::Part::kProgram, "AppliedProgramArtifact",
                   Obj({{"program", program}, {"program_revision", Text(kRevision)}}));
    applied.Keep(AppliedProgram::Part::kBinding, "AppliedBindingArtifact",
                 Obj({{"program_binding", Binding()}, {"program_binding_id", Text(kBinding)}}));
    if (frame_facts.has_value())
      applied.Keep(AppliedProgram::Part::kFrameFacts, "ProgramFrameFacts", *frame_facts);
    if (manager_graph.has_value())
      applied.Keep(AppliedProgram::Part::kManagerGraph, "ManagerGraphProjection", *manager_graph);
    return applied.get();
  }
  [[nodiscard]] static Object Members() {
    return {{"scenario_id", Text("cell")}, {"source_document_digest", Text(kDocument)}};
  }

  std::variant<RunStarter::Described, TypedError> Describe() {
    starter = std::make_unique<ProgramRunStarter>(RunStarterConfig{kStart, nullptr});
    // The starter reads the documents in place until Build (Captured::program):
    // the Applied Program lives as long as the start, as the cycle owner keeps it.
    kept = Applied();
    return starter->Describe(5U, TypedStart(Members()), kept, rule_catalog);
  }
  /// Describe's refusal (empty when it described the run).
  TypedError Refusal() {
    auto described = Describe();
    if (auto *refused = std::get_if<TypedError>(&described))
      return std::move(*refused);
    return {};
  }

  CanonicalValue program;
  std::string assistant_mode{"optional"};
  CanonicalValue projection;
  std::optional<CanonicalValue> manager_graph;
  /// F6's rule catalog (rule id -> the keys its condition reads).
  std::map<std::string, std::vector<std::string>, std::less<>> rule_catalog;
  std::optional<CanonicalValue> frame_facts;
  std::optional<CanonicalValue::Array> node_policies;
  std::unique_ptr<ProgramRunStarter> starter;
  /// The Applied Program Describe read (kept for Admitted and Build).
  AppliedProgram kept;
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
void Admit(ProgramRunStarter &starter, const RunId run, const std::string &graph = kGraph,
           const CanonicalValue &capacities = CellCapacities()) {
  const OwnedTable targets("TargetsReply", ServedTargets(graph));
  const OwnedTable claim("CellAdmissionClaim", Claim());
  const OwnedTable cell = OwnedTable::Complete("HostRuntimeCapacities", capacities);
  starter.Admitted(run, *targets.as<link::TargetsReply>(), *claim.as<link::CellAdmissionClaim>(),
                   *cell.as<link::HostRuntimeCapacities>());
}

/// A start refusal: `program_run_admission_failed` with `reason` and, when it
/// names one, the finding at the value it refused.
void ExpectAdmission(const TypedError &refused, const ErrorReason reason,
                     const std::optional<std::pair<std::string_view, ProblemKind>> problem = std::nullopt) {
  ASSERT_FALSE(refused.empty());
  EXPECT_EQ(refused.code(), codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(refused.reason(), std::optional<ErrorReason>(reason));
  const auto *details = refused.error().details_as_program_run();
  ASSERT_NE(details, nullptr);
  if (problem.has_value()) {
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), problem->first);
    EXPECT_EQ(details->problem()->problem(), problem->second);
  } else {
    EXPECT_EQ(details->problem(), nullptr);
  }
}

// --- Describe's refusals, in order. ---

// runtime.py `start_run`: the simulator requirement, then the admission
// (format, identities), then `rule_unknown` against the rule catalog (F6).
TEST(RunStarterDescribe, RefusesTheSimulatorFirstThenTheFormatThenUnknownRules) {
  const CanonicalValue tree = Node("root", "sequence",
                                   {Node("rule", "rules.set_active", {}, {{"rule_id", Text("door")}}),
                                    Node("step", "simulation.step")});
  // The simulator node needs the Manager graph: refused before the format.
  Fixture simulator(ProgramOf(tree, {}, "manyforge.program.v4"));
  ExpectAdmission(simulator.Refusal(), ErrorReason::simulation_dependency_graph_unavailable);

  const CanonicalValue rules_only = Node("root", "sequence", {Node("rule", "rules.set_active", {}, {{"rule_id", Text("door")}})});
  Fixture v4(ProgramOf(rules_only, {}, "manyforge.program.v4"));
  EXPECT_EQ(v4.Refusal().code(), codes::kProgramFormatUnsupported);

  Fixture unknown(ProgramOf(rules_only));
  EXPECT_EQ(unknown.Refusal().code(), codes::kRuleUnknown);
  // F6's catalog (`applied.rule_catalog`) names the Deployment's rules.
  Fixture known(ProgramOf(rules_only));
  known.rule_catalog = {{"door", {}}};
  EXPECT_TRUE(known.Refusal().empty());
}

// `simulator_component`: the Scenario holds a simulator component (OD-427),
// a component of the simulator's derived type.
[[nodiscard]] CanonicalValue Graph(const char *simulator, const bool simulator_component = true) {
  const auto component = [](const char *id, const char *type) {
    return Obj({{"component_type_id", Text(type)},
                {"component_type_revision", Text("1")},
                {"controllable_component_id", Text(id)},
                {"model_role_bindings", Arr({})},
                {"runtime_unit_ids", Arr({Text("ros")})}});
  };
  CanonicalValue::Array components{component("arm", "manyforge.robot.0123")};
  if (simulator_component)
    components.push_back(component("isaac_sim", "manyforge.simulator.0123"));
  return Obj({{"schema_version", Text("manyforge.manager_graph_projection.v2")},
              {"source", Obj({{"available", Flag(true)},
                              {"freshness", Text("fresh")},
                              {"known_gaps", Arr({})},
                              {"projection_generation", Int(1)},
                              {"receiver_age_ns", CanonicalValue()},
                              {"source_content_digest", Text(kRecord)},
                              {"source_generation", Int(1)},
                              {"source_owner_id", Text("manager")}})},
              {"retained_bundle_id", Text(kBundle)},
              {"graph_revision", Text(kGraph)},
              {"cell_graph",
               Obj({{"api_version", Text("manyforge.cell_graph.v1")},
                    {"cell_id", Text("cell")},
                    {"graph_revision", Text(kGraph)},
                    {"model_instances", Arr({})},
                    {"controllable_components", CanonicalValue(std::move(components))},
                    {"runtime_units",
                     Arr({Obj({{"runtime_unit_id", Text("ros")},
                               {"runtime_profile_id", Text("manyforge.ros2_control_execution_runtime")},
                               {"runtime_profile_revision", Text("1")},
                               {"dependency_runtime_unit_ids", Arr({})},
                               {"configuration", Obj({{"controller_profiles",
                                                       Arr({Obj({{"controllable_component_id", Text("arm")}})})}})}})})},
                    {"control_domains", Arr({})},
                    {"control_bindings", Arr({})},
                    {"component_attachments", Arr({})}})},
              {"component_simulator_dependencies",
               Arr({Obj({{"controllable_component_id", Text("arm")}, {"simulator", Text(simulator)}})})}});
}

TEST(RunStarterDescribe, ASimulatorNodeNeedsAnIsaacComponentOfTheAppliedCell) {
  Fixture isaac(ProgramOf(Node("root", "sequence", {Node("step", "simulation.step")})));
  isaac.manager_graph = Graph("isaac");
  EXPECT_TRUE(isaac.Refusal().empty());
  Fixture none(ProgramOf(Node("root", "sequence", {Node("step", "simulation.step")})));
  none.manager_graph = Graph("none");
  ExpectAdmission(none.Refusal(), ErrorReason::required_simulator_unavailable);
}

// OD-427: the simulator owner is the Scenario's simulator component; without
// one a simulator node is refused as by today's unconfigured runner.
TEST(RunStarterDescribe, ASimulatorNodeNeedsTheScenariosSimulatorComponent) {
  Fixture without(ProgramOf(Node("root", "sequence", {Node("step", "simulation.step")})));
  without.manager_graph = Graph("isaac", false);
  ExpectAdmission(without.Refusal(), ErrorReason::required_simulator_unavailable);
  const OwnedTable with("ManagerGraphProjection", Graph("isaac"));
  EXPECT_TRUE(ScenarioHasSimulator(with.as<link::ManagerGraphProjection>()));
  EXPECT_FALSE(ScenarioHasSimulator(nullptr));
}

// --- The assistant bind refusals (assistant_program_port.py `bind`). ---

[[nodiscard]] CanonicalValue Projection(const bool tool_call = false) {
  const CanonicalValue contract = Obj({{"default_timeout_s", Num(10)},
                                       {"max_output_tokens", Num(256)},
                                       {"supported_image_transports", Arr({})},
                                       {"supports_image_input", Flag(false)},
                                       {"supports_json_object", Flag(true)},
                                       {"supports_response_tools", Flag(false)},
                                       {"tool_call_family", Text("openai_chat_tools")}});
  const CanonicalValue response =
      tool_call ? Obj({{"response_mode", Text("tool_call")}, {"tool_description", Text("pick")}, {"tool_name", Text("pick")}})
                : Obj({{"response_mode", Text("json_object")}});
  return Obj({{"ai_models", Arr({})},
              {"api_version", Text("manyforge.retained_assistant.v3")},
              {"audit_policy", Obj({{"redact_argument_values", Flag(false)},
                                    {"store_full_prompts", Flag(false)},
                                    {"store_full_responses", Flag(false)}})},
              {"instruments", Arr({})},
              {"model_endpoint_aliases", Arr({Obj({{"external_resource_alias", Text("site")},
                                                   {"model_endpoint_alias", Text("fast")},
                                                   {"model_id", Text("m")},
                                                   {"request_contract", contract}})})},
              {"modes", Obj({})},
              {"projection_digest", Text("sha256:" + std::string(64, '3'))},
              {"prompt_templates", Arr({Obj({{"content_digest", Text("sha256:" + std::string(64, '4'))},
                                             {"prompt_template_id", Text("pick")},
                                             {"response_contract", response},
                                             {"template_text", Text("Pick the {colour} part")},
                                             {"variables", Obj({{"colour", Text("string")}})},
                                             {"version", Text("1")}})})}});
}

struct Query {
  Object parameters{{"model_endpoint_alias", Text("fast")},
                    {"output_key", Text("answer")},
                    {"prompt_template_id", Text("pick")},
                    {"template_variables", Obj({{"colour", Text("red")}})}};
  CanonicalValue::Array fields{Field("confidence", "float64"), Field("label", "string")};
  const char *output_type{"model_response"};
  CanonicalValue projection{Projection()};

  /// The port's bind, which the starter's Build makes after the claim and
  /// the capture, as the runner's bind ran at the host run's start.
  [[nodiscard]] TypedError Refusal() const {
    const CanonicalValue program =
        ProgramOf(Node("root", "sequence", {Node("ask", "assistant.query_model", {}, parameters)}),
                  {Key("answer", output_type, fields)});
    auto refused = RequireAssistantBind(Document(program), projection.is_null() ? nullptr : &projection);
    return refused.has_value() ? std::move(*refused) : TypedError{};
  }
};

TEST(RunStarterAssistantBind, AWellFormedQueryIsDescribed) {
  EXPECT_TRUE(Query{}.Refusal().empty());
}

TEST(RunStarterAssistantBind, EachRefusalKeepsThePortsCodeAndReason) {
  Query no_projection;
  no_projection.projection = CanonicalValue();
  ExpectAdmission(no_projection.Refusal(), ErrorReason::assistant_projection_missing);

  Query endpoint;
  endpoint.parameters[0].second = Text("slow");
  ExpectAdmission(endpoint.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model", ProblemKind::unknown_reference});

  Query variables;
  variables.parameters[3].second = Obj({{"shade", Text("red")}});
  ExpectAdmission(variables.Refusal(), ErrorReason::query_model_template_mismatch,
                  std::pair<std::string_view, ProblemKind>{"query_model.template_variables",
                                                           ProblemKind::mismatch});

  Query typed;
  typed.parameters[3].second = Obj({{"colour", Num(3)}});
  ExpectAdmission(typed.Refusal(), ErrorReason::query_model_template_mismatch,
                  std::pair<std::string_view, ProblemKind>{"colour", ProblemKind::wrong_type});

  Query output;
  output.output_type = "string";
  ExpectAdmission(output.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model.output_key",
                                                           ProblemKind::unknown_reference});

  Query fields;
  fields.fields = {};
  ExpectAdmission(fields.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model.output_key", ProblemKind::missing});

  Query confidence;
  confidence.fields = {Field("confidence", "string")};
  confidence.parameters.emplace_back("min_confidence", Num(0.5));
  ExpectAdmission(confidence.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model.min_confidence",
                                                           ProblemKind::invalid_value});

  Query mode;
  mode.projection = Projection(true);
  ExpectAdmission(mode.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model", ProblemKind::unsupported});

  Query image;
  image.parameters.emplace_back("scene_attachment", Text("snapshot_image"));
  ExpectAdmission(image.Refusal(), ErrorReason::query_model_invalid,
                  std::pair<std::string_view, ProblemKind>{"query_model.scene_snapshot_transport",
                                                           ProblemKind::unsupported});
  // OD-499 (62) B10: `scene_attachment: video` is not expressible (a closed
  // enum since OD-493), so its "scene attachment is invalid" case is dropped.
}

// --- The capture, the grasp-lost keys, the Active TCP robots. ---

TEST(RunStarterCapture, TheCaptureIsTheRunnersV3WithItsNodePolicyDigest) {
  Fixture fixture(ProgramOf(
      Node("root", "sequence",
           {Node("count_a", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}},
                 {{"recovery_policy", Obj({{"allow_intervention", Flag(true)}, {"max_retries", Num(2)}})}}),
            Node("count_b", "logic.set_value", {}, {{"key", Text("b")}, {"value", Flag(true)}},
                 {{"operator_stop_policy", Text("continue")}})}),
      {Key("a", "bool"), Key("b", "bool")}));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
  const auto &setup = std::get<RunStarter::Described>(described);
  const CanonicalValue capture(setup.owner.capture);
  std::set<std::string> names;
  for (const auto &[name, value] : setup.owner.capture) {
    static_cast<void>(value);
    names.insert(name);
  }
  EXPECT_EQ(names, (std::set<std::string>{"schema_version", "program_run_id", "applied_record_digest", "scenario_id",
                                          "source_document_digest", "program_revision", "program_binding_id",
                                          "retained_bundle_id", "graph_revision", "node_environment_digest",
                                          "node_policies", "node_policy_digest", "owner_identities"}));
  EXPECT_EQ(*capture.find_object_member("schema_version"), Text("manyforge.program_run_capture.v3"));
  EXPECT_EQ(*capture.find_object_member("program_run_id"), Num(5));
  EXPECT_EQ(*capture.find_object_member("applied_record_digest"), Text(kRecord));
  EXPECT_EQ(*capture.find_object_member("node_environment_digest"), Text(kEnvironment));
  // RFC 8785 of the sorted sparse policy rows, as Python's rfc8785.dumps.
  EXPECT_EQ(content_identity::canonical_json(*capture.find_object_member("node_policies")),
            R"([{"instance_id":"count_a","operator_stop_policy":"inherit","recovery_policy":{"allow_intervention":true,"max_retries":2}},)"
            R"({"instance_id":"count_b","operator_stop_policy":"continue","recovery_policy":{"allow_intervention":false,"max_retries":0}}])");
  EXPECT_EQ(*capture.find_object_member("node_policy_digest"),
            Text("sha256:e09e4f59632fddfd0232e2450adae9f12b6f345a3ec3f1fde14795a2c40863fd"));
  // Role-sorted, with this engine's `program_runner`.
  const auto &owners = capture.find_object_member("owner_identities")->as_array();
  ASSERT_EQ(owners.size(), 3U);
  EXPECT_EQ(*owners[0].find_object_member("role"), Text("headless_projection"));
  EXPECT_EQ(*owners[1].find_object_member("role"), Text("manager"));
  EXPECT_EQ(*owners[2].find_object_member("role"), Text("program_runner"));
  EXPECT_EQ(*owners[2].find_object_member("application_start_id"), Text(kStart));
  // `open_run`'s identities (the capture's; Described carries only its
  // route capacity now, the cycle owner sets the identities).
  EXPECT_EQ(*capture.find_object_member("program_binding_id"), Text(kBinding));
  EXPECT_EQ(*capture.find_object_member("graph_revision"), Text(kGraph));
  EXPECT_EQ(setup.owner.node_ids, (std::vector<std::string>{"count_a", "count_b", "root"}));
  ASSERT_NE(setup.owner.program, nullptr);
  EXPECT_EQ(NodePolicyDigest({}), "sha256:4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945");
}

TEST(RunStarterCapture, ABindingWhosePoliciesDifferIsRefused) {
  Fixture fixture(ProgramOf(Node("root", "sequence", {Node("a", "logic.set_value", {}, {{"key", Text("x")}, {"value", Flag(true)}},
                                                           {{"operator_stop_policy", Text("continue")}})}),
                            {Key("x", "bool")}));
  fixture.node_policies = CanonicalValue::Array{};
  ProgramRunStarter starter(RunStarterConfig{kStart, nullptr});
  auto described = starter.Describe(5U, TypedStart(Fixture::Members()), fixture.Applied(), fixture.rule_catalog);
  ASSERT_TRUE(std::holds_alternative<TypedError>(described));
  EXPECT_EQ(std::get<TypedError>(described).code(), codes::kProgramRunAdmissionFailed);
}

[[nodiscard]] CanonicalValue Attach(const char *id, const char *key) {
  return Node(id, "scene.attach_carried_object", {},
              {{"on_grasp_lost", Obj({{"set_key", Text(key)}})},
               {"target", Target("lite_gripper", "gripper")}});
}

// program.py `_value_source_destination`: a parameter typed by `schema_ref`
// (Add object's `pose`, `#/schema_types/stored_pose`) types its fields' formulas
// like an inline schema: `pose.position_m[0]` computes a float.
// The build's catalog types `pose` by its `stored_pose` schema (OD-493).
TEST(RunStarterCapture, AFormulaIntoAFieldOfAReferencedSchemaIsTypedByThatField) {
  const CanonicalValue place = Node(
      "place", "scene.upsert_object", {},
      {{"scene_resource_id", Text("box")},
       {"shape", Obj({{"type", Text("box")}, {"box_dimensions_m", Arr({Num(0.1), Num(0.1), Num(0.1)})}})},
       {"pose", Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
                     {"position_m", Arr({CanonicalValue(0.0), CanonicalValue(0.0), CanonicalValue(0.0)})},
                     {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})}},
      {{"value_sources", Obj({{"pose.position_m[0]", Obj({{"kind", Text("expression")},
                                                          {"expression", Text("key.offset_x")}})}})}});
  const CanonicalValue program = ProgramOf(Node("root", "sequence", {place}), {Key("offset_x", "float64")});
  auto values = ReadProgramValues(Document(program), &CatalogParameterRules::Build());
  ASSERT_TRUE(std::holds_alternative<ProgramValuesInput>(values)) << ErrorJson(std::get<TypedError>(values));
  const auto &expressions = std::get<ProgramValuesInput>(values).value_expressions;
  ASSERT_EQ(expressions.size(), 1U);
  EXPECT_EQ(expressions[0].path, "pose.position_m[0]");
  EXPECT_EQ(expressions[0].destination, expr::ValueKind::kFloat64);
}

TEST(RunStarterCapture, GraspLostKeysAreByCarrierTargetAndTheActiveTcpRobotsAreTheMovingOnes) {
  const CanonicalValue program = ProgramOf(
      Node("root", "sequence",
           {Node("move", "motion.move_to_pose", {}, {{"target", Target("robot", "arm")}}), Attach("hold", "part_lost")}),
      {Key("part_lost", "bool")});
  auto keys = GraspLostKeys(Document(program));
  ASSERT_TRUE((std::holds_alternative<std::map<std::string, std::string, std::less<>>>(keys)));
  EXPECT_EQ((std::get<std::map<std::string, std::string, std::less<>>>(keys)),
            (std::map<std::string, std::string, std::less<>>{{"lite_gripper/gripper", "part_lost"}}));
  EXPECT_EQ(ActiveTcpComponents(Document(program)), std::vector<std::string>{"robot"});
  // The moving robot's Active TCP key is declared (read-only tcp_entry).
  auto values = ReadProgramValues(Document(program), nullptr);
  ASSERT_TRUE(std::holds_alternative<ProgramValuesInput>(values));
  bool declared = false;
  for (const auto &key : std::get<ProgramValuesInput>(values).keys)
    declared = declared || (key.key == ActiveTcpKey("robot", "arm") && key.type == "tcp_entry" &&
                            key.access == KeyAccess::kRead);
  EXPECT_TRUE(declared);

  Fixture fixture(program);
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
  const auto &owner = std::get<RunStarter::Described>(described).owner;
  EXPECT_EQ(owner.grasp_lost_keys.at("lite_gripper/gripper"), "part_lost");
  EXPECT_EQ(owner.active_tcp_components, std::vector<std::string>{"robot"});
  EXPECT_FALSE(owner.mock_lane);

  const CanonicalValue conflicting = ProgramOf(
      Node("root", "sequence", {Attach("hold", "part_lost"), Attach("again", "other_lost")}),
      {Key("part_lost", "bool"), Key("other_lost", "bool")});
  auto refused = GraspLostKeys(Document(conflicting));
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kProgramCaptureResolutionFailed);
}

// --- Build: a runnable tree. ---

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

TEST(RunStarterBuild, AHostServingAnotherDeploymentRefusesAtBuild) {
  Fixture fixture(ProgramOf(Node("root", "sequence",
                                 {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}})}),
                            {Key("a", "bool")}));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
  RunStarter::Described setup = std::get<RunStarter::Described>(std::move(described));
  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  NoProgress progress;
  EndSink sink;
  setup.owner.program_run_id = 5U;
  RunnerKeyMinter keys;
  RunOwner owner(std::move(setup.owner), requests, keys, progress, sink);
  Admit(*fixture.starter, 5U, "sha256:other");
  auto built = fixture.starter->Build(5U, owner, keys);
  ASSERT_TRUE(std::holds_alternative<TypedError>(built));
  ExpectAdmission(std::get<TypedError>(built), ErrorReason::execution_owner_deployment_mismatch);
}

// OD-547: a typed error's bound is a constant (lean details, the cause by
// reference), so no run is refused for the host's capacities (its `cell`
// fact's, OD-510 (6)): a cell of realistic size (non-zero capacities, as the
// host fills them) builds.
TEST(RunStarterBuild, ACellOfRealisticCapacitiesBuilds) {
  const auto build = [](CanonicalValue capacities) {
    Fixture fixture(ProgramOf(Node("root", "sequence",
                                   {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}})}),
                              {Key("a", "bool")}));
    auto described = fixture.Describe();
    EXPECT_TRUE(std::holds_alternative<RunStarter::Described>(described));
    RunStarter::Described setup = std::get<RunStarter::Described>(std::move(described));
    Engine engine;
    LoopOwnerRequests requests(engine.loop);
    NoProgress progress;
    EndSink sink;
    setup.owner.program_run_id = 5U;
    RunnerKeyMinter keys;
    RunOwner owner(std::move(setup.owner), requests, keys, progress, sink);
    Admit(*fixture.starter, 5U, kGraph, std::move(capacities));
    auto built = fixture.starter->Build(5U, owner, keys);
    if (const auto *error = std::get_if<TypedError>(&built))
      return *error;
    return TypedError{};
  };
  // Two arms with their I/O, controller and tool targets.
  CanonicalValue cell = Obj({{"components", Int(6)},
                             {"participants", Int(2)},
                             {"participant_resources", Int(4)},
                             {"resources", Int(12)},
                             {"io_signals", Int(64)},
                             {"rules", Int(8)},
                             {"rule_read_keys", Int(16)},
                             {"rule_inputs", Int(4)},
                             {"stop_participants", Int(2)},
                             {"component_streams", Int(6)},
                             {"scene_resources", Int(32)},
                             {"component_targets", Int(12)},
                             {"program_bindings", Int(1)},
                             {"system_signals", Int(8)},
                             {"target_frames", Int(16)},
                             {"target_joints", Int(14)},
                             {"planning_capabilities", Int(4)},
                             {"control_domains", Int(2)}});
  EXPECT_TRUE(build(std::move(cell)).empty());
}

TEST(RunStarterBuild, ATwoNodeProgramRunsToItsEnd) {
  Fixture fixture(ProgramOf(Node("root", "sequence",
                                 {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}}),
                                  Node("second", "logic.set_value", {}, {{"key", Text("b")}, {"value", Num(7)}})}),
                            {Key("a", "bool"), Key("b", "int64")}));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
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
  EXPECT_EQ(run.minimum_background_cycle, 10 * kMillisecond);
  EXPECT_EQ(run.root.kind, NodeKind::kSequence);
  ASSERT_EQ(run.root.children.size(), 2U);
  EXPECT_EQ(run.root.children[0].kind, NodeKind::kLeaf);
  ASSERT_NE(owner.store(), nullptr);
  run.observer = &owner;
  run.holds = &owner;
  auto opened = engine.loop.OpenRun(std::move(run));
  ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
  owner.Attach(*std::get<::manyforge::program_engine::Run *>(opened));
  engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(owner.store()->Read("a")), Flag(true));
  EXPECT_EQ(std::get<CanonicalValue>(owner.store()->Read("b")), Num(7));
  ASSERT_TRUE(sink.ended.has_value());
  EXPECT_EQ(*sink.ended, RunState::kSucceeded);
  engine.loop.CloseRun(5U);
  fixture.starter->Release(5U);
  EXPECT_EQ(fixture.starter->captured(5U), nullptr);
}

// The assistant bind refuses at Build, after the claim and the capture, so
// the failed start needs a Reset (runtime.py: the bind runs in
// `self._host.start_run`, then `program_run_started_then_failed`).
TEST(RunStarterBuild, TheAssistantBindRefusesAtBuildNotAtDescribe) {
  Query query;
  Fixture fixture(ProgramOf(Node("root", "sequence", {Node("ask", "assistant.query_model", {}, query.parameters)}),
                            {Key("answer", query.output_type, query.fields)}));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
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
  ASSERT_TRUE(std::holds_alternative<TypedError>(built));
  ExpectAdmission(std::get<TypedError>(built), ErrorReason::assistant_projection_missing);
}

// --- The Applied Program's stored-value facts. ---

TEST(AppliedProgramValues, TheCommittedActivationAndTheRunsOwnWriteCheck) {
  Object persistent{{"access", Text("read_write")}, {"initial", Num(0)}, {"key", Text("count")},
                    {"persistence", Text("persistent")}, {"type", Text("int64")}};
  Object fixed{{"access", Text("read")}, {"key", Text("fixed")}, {"persistence", Text("persistent")},
               {"type", Text("bool")}};
  Fixture fixture(ProgramOf(Node("root", "sequence"), {Obj(persistent), Obj(fixed)}));
  // OD-499 (62) B7: the committed frame facts are part of the activation
  // (without them the values fail closed, test_od499_b7).
  fixture.frame_facts = Obj({{"applied_record_digest", Text(kRecord)},
                             {"components", Arr({})},
                             {"frames", Arr({})},
                             {"graph_revision", Text(kGraph)},
                             {"program_binding_id", Text(kBinding)},
                             {"program_revision", Text(kRevision)},
                             {"retained_bundle_id", Text(kBundle)}});
  AppliedProgramValues source;
  auto read = source.FromApplied(fixture.Applied());
  ASSERT_TRUE(std::holds_alternative<AppliedValues>(read));
  const AppliedValues &values = std::get<AppliedValues>(read);
  EXPECT_EQ(values.activation.record_digest, kRecord);
  EXPECT_EQ(values.activation.project_path, "/projects/cell");
  EXPECT_EQ(values.activation.apply_id, 4U);
  EXPECT_EQ(values.scenario_id, "cell");
  EXPECT_EQ(values.program_revision, kRevision);
  ASSERT_NE(values.activation.program, nullptr);
  const KeyDeclaration *count = values.activation.program->Find("count");
  ASSERT_NE(count, nullptr);
  EXPECT_EQ(count->persistence, KeyPersistence::kPersistent);
  EXPECT_FALSE(values.check(*count, Num(3)).has_value());
  EXPECT_EQ(values.check(*count, Text("three"))->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_EQ(values.check(*values.activation.program->Find("fixed"), Flag(true))->code(),
            codes::kPersistentKeyValueInvalid);

  auto refused = source.FromApplied(fixture.Applied(/*with_program=*/false));
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kPersistentKeyProgramUnavailable);
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// RP-09 (production_ports.py `_initial_scene_operations`,
// `_initial_pose_and_frame`): one `add_object` per Program scene row, ids in
// order, pick objects last; a component frame is the binding's, a cell frame
// names its cell later (the preparation's view).
TEST(AppliedSceneTargets, TheInitialSceneIsTheProgramsRowsWithPickObjectsLast) {
  const auto row = [](const char *id, CanonicalValue frame, bool pick) {
    Object value{{"scene_resource_id", Text(id)},
                 {"shape", Obj({{"type", Text("box")}, {"box_dimensions_m", Arr({Num(0.1), Num(0.1), Num(0.1)})}})},
                 {"pose", Obj({{"frame_ref", std::move(frame)},
                               {"position_m", Arr({Num(0.5), Num(0.0), Num(0.1)})},
                               {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}})}};
    if (pick)
      value.emplace_back("resource_roles", Arr({Text("pick_object")}));
    return Obj(std::move(value));
  };
  const CanonicalValue cell = Obj({{"kind", Text("cell_frame")}});
  const CanonicalValue table = Obj({{"kind", Text("component_frame")},
                                    {"frame", Obj({{"component_id", Text("table")}, {"frame_id", Text("top")}})}});
  // The Applied Program read on L2: the selection, the Program with these
  // scene rows, the binding with the table's frame.
  const auto applied_with = [](CanonicalValue::Array scene) {
    Object program = ProgramOf(Node("root", "sequence")).as_object();
    program.emplace_back("scene", Arr(std::move(scene)));
    AppliedOf applied;
    applied.Keep(AppliedProgram::Part::kSelection, "AppliedSelection", SelectionOf("optional", CanonicalValue()));
    applied.Keep(AppliedProgram::Part::kProgram, "AppliedProgramArtifact",
                 Obj({{"program", Obj(std::move(program))}, {"program_revision", Text(kRevision)}}));
    applied.Keep(AppliedProgram::Part::kBinding, "AppliedBindingArtifact",
                 Obj({{"program_binding",
                       BindingOf({}, {Obj({{"compiled_frame_name", Text("table_1/top")},
                                           {"model_instance_id", Text("table_1")},
                                           {"model_revision", Text("1")},
                                           {"reference", Obj({{"component_id", Text("table")}, {"frame_id", Text("top")}})}})})},
                      {"program_binding_id", Text(kBinding)}}));
    return applied.get();
  };
  AppliedSceneTargets source;
  auto target = source.FromApplied(applied_with({row("a", table, false), row("b", cell, true), row("c", cell, false)}));
  ASSERT_TRUE(std::holds_alternative<SceneTarget>(target)) << ErrorJson(std::get<TypedError>(target));
  const auto &scene = std::get<SceneTarget>(target);
  EXPECT_EQ(scene.capture.applied_record_digest, kRecord);
  EXPECT_EQ(scene.capture.program_binding_id, kBinding);
  ASSERT_EQ(scene.operations.size(), 3U);
  std::vector<std::string> ids;
  for (const auto &operation : scene.operations)
    ids.push_back(Member(operation, "scene_resource_id").as_string());
  EXPECT_EQ(ids, (std::vector<std::string>{"a", "c", "b"}));
  EXPECT_EQ(Member(scene.operations[0], "kind"), Text("add_object"));
  EXPECT_EQ(Member(scene.operations[0], "frame_ref"),
            Obj({{"kind", Text("component_frame")}, {"controllable_component_id", Text("table")},
                 {"model_instance_id", Text("table_1")}, {"frame_role_id", Text("top")}}));
  EXPECT_EQ(Member(scene.operations[1], "frame_ref"), Obj({{"kind", Text("cell_frame")}, {"cell_id", Text("")}}));
  EXPECT_EQ(Member(Member(scene.operations[1], "pose").as_object(), "position_m"),
            Obj({{"x_m", Num(0.5)}, {"y_m", Num(0.0)}, {"z_m", Num(0.1)}}));
  // A frame the binding lacks refuses the scene.
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      source.FromApplied(applied_with({row("a", Obj({{"kind", Text("component_frame")},
                                                     {"frame", Obj({{"component_id", Text("x")},
                                                                    {"frame_id", Text("y")}})}}),
                                          false)}))));
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

// S2.2 / R15: Build creates the run's value source and subscribes it to the
// union of the keys the Deployment's rules read (F6's catalog) that the
// Program declares; its baseline goes to the host's values element.
TEST(RunStarterBuild, TheRunsValueSourceIsSubscribedToTheRuleKeysAndSendsItsBaseline) {
  Fixture fixture(ProgramOf(Node("root", "sequence",
                                 {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}})}),
                            {Key("a", "bool")}));
  fixture.rule_catalog = {{"door", {"a"}}};
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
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
  engine.Settle();
  bool baseline = false;
  for (const auto &request : engine.host.sent)
    baseline = baseline || request.command == "publish_program_bbkeys";
  EXPECT_TRUE(baseline);
  fixture.starter->Release(5U);  // retired at Reset
  EXPECT_EQ(fixture.starter->captured(5U), nullptr);
}

// O20 (OD-411 R15): a run's baseline answered `bb_source_not_ready` stays
// pending; the host's `value_source_ready` fact naming the run sends a new
// baseline from the values then (runtime.py `_retry_pending_bbkey_sources`).
TEST(RunStarterBuild, ARunsPendingSourceSendsItsBaselineOnTheReadyFact) {
  Fixture fixture(ProgramOf(Node("root", "sequence",
                                 {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}})}),
                            {Key("a", "bool")}));
  fixture.rule_catalog = {{"door", {"a"}}};
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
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
  const auto frames = [&engine] {
    std::vector<const SentRequest *> out;
    for (const auto &request : engine.host.sent)
      if (request.command == "publish_program_bbkeys")
        out.push_back(&request);
    return out;
  };
  ASSERT_EQ(frames().size(), 1U);
  Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, frames()[0]->request_id, "bb_source_not_ready", {}));
  engine.Settle();
  ASSERT_NE(owner.store()->publisher(), nullptr);
  EXPECT_TRUE(owner.store()->publisher()->pending());
  RunSetup run = std::get<RunSetup>(std::move(built));
  run.observer = &owner;
  run.holds = &owner;
  auto opened = engine.loop.OpenRun(std::move(run));
  ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
  owner.Attach(*std::get<::manyforge::program_engine::Run *>(opened));
  engine.Settle();
  EXPECT_EQ(frames().size(), 1U);  // writes only commit while pending
  engine.PostFact("value_source_ready", {{"program_run_id", Int(5)}}, {{"program_run_id", Int(5)}});
  engine.Settle();
  const auto sent = frames();
  ASSERT_EQ(sent.size(), 2U);
  // The publication is the command's `request` member (execution_command.fbs
  // PublishProgramBbkeysCommand {attribution, request}).
  const CanonicalValue &request = Member(sent[1]->members, "request");
  ASSERT_TRUE(request.is_object());
  const CanonicalValue *kind = request.find_object_member("kind");
  ASSERT_NE(kind, nullptr);
  EXPECT_EQ(*kind, Text("baseline"));
  engine.loop.CloseRun(5U);
  fixture.starter->Release(5U);
}

// RP-11 (test_node_correction_preview.py): the capture's identities first,
// then the exact held attempt, then the preview; the reply names the
// capture. The motion half is test_node_preview.cpp.
TEST(RunStarterPreview, TheCaptureThenTheHeldAttemptAreCheckedAndTheReplyNamesTheCapture) {
  Fixture fixture(ProgramOf(Node("root", "sequence",
                                 {Node("first", "logic.set_value", {}, {{"key", Text("a")}, {"value", Flag(true)}})}),
                            {Key("a", "bool")}));
  auto described = fixture.Describe();
  ASSERT_TRUE(std::holds_alternative<RunStarter::Described>(described));
  RunStarter::Described setup = std::get<RunStarter::Described>(std::move(described));
  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  NoProgress progress;
  EndSink sink;
  setup.owner.program_run_id = 5U;
  RunnerKeyMinter keys;
  RunOwner owner(std::move(setup.owner), requests, keys, progress, sink);
  Admit(*fixture.starter, 5U);
  ASSERT_TRUE(std::holds_alternative<RunSetup>(fixture.starter->Build(5U, owner, keys)));
  const auto before = owner.store()->CurrentValues().size();
  const auto sent = engine.host.sent.size();

  NodePreviewRequest request;
  request.request_key = "0123456789abcdef0123456789abcdef";
  request.program_run_id = 5U;
  request.program_revision = kRevision;
  request.program_binding_id = kBinding;
  request.node_instance_id = "first";
  request.node_attempt_id = 1U;
  const auto code = [&](const NodePreviewRequest &named, const bool held, const RunId run = 5U) {
    auto reply = fixture.starter->PreviewNodeCorrection(run, 4U, held, named);
    return std::holds_alternative<TypedError>(reply) ? std::string(std::get<TypedError>(reply).code()) : std::string();
  };
  NodePreviewRequest other = request;
  other.program_revision = "sha256:" + std::string(64, '9');
  EXPECT_EQ(code(other, true), codes::kProgramNodePreviewIdentityStale);
  other = request;
  other.program_binding_id = "sha256:" + std::string(64, '9');
  EXPECT_EQ(code(other, true), codes::kProgramNodePreviewIdentityStale);
  EXPECT_EQ(code(request, false), codes::kProgramNodePreviewAttemptStale);
  other = request;
  other.node_instance_id = "remove_table";
  EXPECT_EQ(code(other, true), codes::kProgramNodePreviewAttemptStale);
  EXPECT_EQ(code(request, true, 6U), codes::kProgramRunNotFound);

  auto previewed = fixture.starter->PreviewNodeCorrection(5U, 4U, true, request);
  ASSERT_TRUE(std::holds_alternative<NodePreviewReply>(previewed)) << ErrorJson(std::get<TypedError>(previewed));
  const Object &reply = std::get<NodePreviewReply>(previewed).members;
  EXPECT_EQ(Member(reply, "schema_version"), Text("manyforge.program_node_correction_preview_intent.v3"));
  EXPECT_EQ(Member(reply, "request_key"), Text(request.request_key));
  EXPECT_EQ(Member(reply, "program_run_id"), Num(5));
  EXPECT_EQ(Member(reply, "run_revision"), Num(4));
  EXPECT_EQ(Member(reply, "program_revision"), Text(kRevision));
  EXPECT_EQ(Member(reply, "program_binding_id"), Text(kBinding));
  EXPECT_EQ(Member(reply, "retained_bundle_id"), Text(kBundle));
  EXPECT_EQ(Member(reply, "graph_revision"), Text(kGraph));
  EXPECT_EQ(Member(reply, "node_instance_id"), Text("first"));
  EXPECT_EQ(Member(reply, "node_attempt_id"), Num(1));
  EXPECT_EQ(Member(reply, "node_id"), Text("logic.set_value"));
  EXPECT_EQ(Member(reply, "proposed_paths"), Arr({}));
  EXPECT_TRUE(Member(reply, "parameters_digest").is_string());
  EXPECT_TRUE(Member(reply, "target").is_null());
  // The 16th member, `operation`, is typed (OD-470 (bl) 137): none is null.
  EXPECT_FALSE(std::get<NodePreviewReply>(previewed).operation.has_value());
  EXPECT_EQ(Member(Member(Member(reply, "unavailable_reason").as_object(), "error").as_object(), "code"),
            Text(std::string(codes::kNodeMotionPreviewUnsupported)));
  EXPECT_EQ(reply.size(), 15U);
  // Nothing was written, nothing was sent.
  EXPECT_EQ(owner.store()->CurrentValues().size(), before);
  EXPECT_EQ(engine.host.sent.size(), sent);
  fixture.starter->Release(5U);
}

// OD-470 (x): at run start the Applied frame facts are read as 0.3.1's
// ProgramFrameFacts.from_capture; malformed facts refuse the start
// `program_applied_selection_invalid`.
TEST(RunStarterDescribe, MalformedFrameFactsRefuseTheStart_OD470x) {
  const CanonicalValue tree = Node("root", "sequence");
  const auto facts = [](CanonicalValue::Array frames) {
    return Obj({{"applied_record_digest", Text(kRecord)},
                {"components", Arr({Text("arm")})},
                {"frames", Arr(std::move(frames))},
                {"graph_revision", Text(kGraph)},
                {"program_binding_id", Text(kBinding)},
                {"program_revision", Text(kRevision)},
                {"retained_bundle_id", Text(kBundle)}});
  };
  const auto row = [](const char *component, const double count) {
    return Obj({{"match_count", Num(count)},
                {"reference", Obj({{"component_id", Text(component)}, {"frame_id", Text("base")}})}});
  };
  Fixture valid(ProgramOf(tree));
  valid.frame_facts = facts({row("arm", 1.0)});
  EXPECT_TRUE(valid.Refusal().empty());
  Fixture unlisted(ProgramOf(tree));
  unlisted.frame_facts = facts({row("tool", 1.0)});
  const TypedError malformed = unlisted.Refusal();
  ASSERT_FALSE(malformed.empty());
  EXPECT_EQ(malformed.code(), codes::kProgramAppliedSelectionInvalid);
  const auto *finding = malformed.error().details_as_validation_problem();
  ASSERT_NE(finding, nullptr);
  ASSERT_NE(finding->problem(), nullptr);
  EXPECT_EQ(finding->problem()->path()->string_view(), "program_frame_facts");
  EXPECT_EQ(finding->problem()->problem(), ProblemKind::invalid_value);
  Fixture three(ProgramOf(tree));
  three.frame_facts = facts({row("arm", 3.0)});
  EXPECT_EQ(three.Refusal().code(), codes::kProgramAppliedSelectionInvalid);
}

// OD-470 (be): a catalog requirement with `when {parameter, equals}` applies
// only while the node's effective parameter equals the value (as
// cycle_owner.cpp and node_preview.cpp read it). The catalog is the build's
// (OD-493): a test can no longer author its own entry, so the cases use the
// build's conditional requirements: `gripper.check_status`'s
// `tool.gripper.feedback` (every `expected_state` names one) and the
// moves' `planning.motion.cartesian_path` (`motion_type: linear` only).
[[nodiscard]] CanonicalValue ConditionalProgram(const char *kind, Object parameters) {
  return ProgramOf(Node("root", "sequence", {Node("n1", kind, {}, std::move(parameters))}));
}

TEST(RunStarterSimulatorDependency, AConditionalRequirementAppliesWhenItsConditionHolds_OD470be) {
  // The target-bound requirement holds (expected_state `idle`): its target
  // is checked against the graph's component simulator rows, which do not
  // name it.
  // OD-499 (62) B10: the Binding binds `ghost/gripper` (one target row, one
  // component row), so the requirement reaches the graph's component rows,
  // which do not name `ghost` (before: an empty Binding, refused earlier).
  const Document program(ConditionalProgram(
      "gripper.check_status", {{"target", Target("ghost", "gripper")}, {"expected_state", Text("idle")}}));
  const OwnedTable graph("ManagerGraphProjection", Graph("none"));
  Object bound = BindingOf({}).as_object();
  for (auto &[name, value] : bound) {
    if (name == "target_bindings")
      value = Arr({Obj({{"target", Target("ghost", "gripper")}})});
    else if (name == "component_bindings")
      value = Arr({Obj({{"component_id", Text("ghost")}})});
  }
  const OwnedTable binding = OwnedTable::Complete("ProgramBindingDocument", Obj(std::move(bound)));
  const auto refused = RequireSimulatorDependency(program, *binding.as<link::ProgramBindingDocument>(),
                                                  graph.as<link::ManagerGraphProjection>(), kBundle, kGraph);
  ASSERT_TRUE(refused.has_value());
  ExpectAdmission(*refused, ErrorReason::simulation_dependency_not_current);
  const auto *details = refused->error().details_as_program_run();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->component_id(), nullptr);
  EXPECT_EQ(details->component_id()->string_view(), "ghost");
}

TEST(RunStarterSimulatorDependency, AConditionalRequirementDoesNotApplyWhenItsConditionDoesNotHold_OD470be) {
  // No requirement holds without a graph: nothing is checked.
  const OwnedTable binding("ProgramBindingDocument", BindingOf({}));
  for (const char *motion_type : {"joint", "linear"}) {
    SCOPED_TRACE(motion_type);
    const Document program(ConditionalProgram(
        "motion.move_to_pose", {{"target", Target("arm", "tcp")}, {"motion_type", Text(motion_type)}}));
    EXPECT_FALSE(RequireSimulatorDependency(program, *binding.as<link::ProgramBindingDocument>(), nullptr, kBundle,
                                            kGraph)
                     .has_value());
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
