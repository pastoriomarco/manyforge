// S2.8 Round H, batch H02: reference tests of manyforge_program_runner/tests/
// test_runtime.py (pre-triage rows 13-24). Ported: the refused native admission
// recheck, the owner-neutral availability rows, the failed start's reset gate,
// and the Program's simulator dependency (run_starter.cpp RequireSimulatorDependency).
// Runner expectations are kept; a runner expectation the engine does not meet is
// a test that fails here and is named as a divergence in the report.

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_availability.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

// --- Shared constants (Describe's identities; one Applied Program). ---

const std::string kH2Start = "3f9a00000000002a";
const std::string kH2Bundle = "sha256:" + std::string(64, 'b');
const std::string kH2Graph = "sha256:" + std::string(64, 'c');
const std::string kH2Revision = "sha256:" + std::string(64, 'd');
const std::string kH2Binding = "sha256:" + std::string(64, 'e');
const std::string kH2Environment = "sha256:" + std::string(64, 'f');
const std::string kH2Record = "sha256:" + std::string(64, '1');
const std::string kH2Document = "sha256:" + std::string(64, '2');
const std::string kH2Unavailable =
    "Cannot start Program: required simulator is unavailable for the applied cell or configured owner";

// --- Part 1: the cycle owner (native admission, failed start). ---

// The answers between a start and its claim: the applied selection, the node
// environment, the run readiness and the targets (CycleRig::StartToClaim, without
// its Post, so a second start can reuse the same answers).
void H2AnswerToClaim(CycleRig &rig) {
  rig.AnswerSelection();
  rig.AnswerManager(CycleRig::Environment());
  rig.AnswerManager({{"read", Text("run_readiness")},
                     {"value", CanonicalValue(CanonicalValue::Object{{"can_execute", CanonicalValue(true)}})}});
  rig.AnswerHost("targets", CycleRig::Targets(true));
}

// The ended row's `end` (the newest ended command; the frame is kept while
// its rows are read).
CanonicalValue::Object H2LastEnd(const CycleRig &rig) {
  const CanonicalValue::Object frame = FrameOf(rig.owner);
  const auto &ended = Member(Member(frame, "runner_commands").as_object(), "ended").as_array();
  if (ended.empty()) {
    ADD_FAILURE() << "no ended command row";
    return {};
  }
  const CanonicalValue &end = Member(ended[0].as_object(), "end");
  return end.is_object() ? end.as_object() : CanonicalValue::Object{};
}

// KEEP-AS-REFERENCE test_native_acquire_rejection_is_safe_to_recheck_without_retained_receipt,
// to OD-214 / OD-467 (1) (a start is accepted at once; its refusal is the
// ended row) and OD-411 R3 (a resent key gets its kept row back and runs
// nothing): a claim the native admission refuses (`authoring_not_ready`, a
// proven no-effect refusal) ends the start with that refusal and leaves no
// claim; the same key resent asks nothing; a new start asks the admission
// again and is refused again. (The row's end carries the typed code and
// details, no text: CommandEndDTO.)
TEST(ProgramRuntimeH02, ARefusedNativeAdmissionLeavesNoClaimAndANewStartIsRechecked) {
  CycleRig rig;
  rig.StartToClaim();
  rig.RefuseHost("cell_admission_acquire", "authoring_not_ready", {{"admission_generation", IntegerValue(1)}},
                 "native authoring admission is closed");
  EXPECT_TRUE(rig.replies.refused.empty());  // accepted at once (OD-214)
  CanonicalValue::Object end = H2LastEnd(rig);
  EXPECT_EQ(Member(end, "code"), Text("authoring_not_ready"));
  EXPECT_EQ(Member(end, "details"), CanonicalValue(CanonicalValue::Object{{"admission_generation", IntegerValue(1)}}));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_TRUE(Member(rig.owner.Frame().kernel_cycle_status, "cycle_claim_generation").is_null());

  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start");  // the same key: its kept row
  ASSERT_FALSE(rig.replies.accepted.empty());
  EXPECT_EQ(rig.replies.accepted.back().first, 2U);
  EXPECT_EQ(rig.Sent("cell_admission_acquire").size(), 1U);

  rig.Post(3U, "start_run", CycleRig::StartMembers(), "k-start-2");
  H2AnswerToClaim(rig);
  EXPECT_EQ(rig.Sent("cell_admission_acquire").size(), 2U);  // asked again, not replayed
  rig.RefuseHost("cell_admission_acquire", "authoring_not_ready", {{"admission_generation", IntegerValue(1)}},
                 "native authoring admission is closed");
  end = H2LastEnd(rig);
  EXPECT_EQ(Member(end, "code"), Text("authoring_not_ready"));
  EXPECT_EQ(Member(end, "details"), CanonicalValue(CanonicalValue::Object{{"admission_generation", IntegerValue(1)}}));
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
}

// KEEP-AS-REFERENCE test_lifecycle_failure_before_or_after_claim_is_honest_and_resettable
// (the failure after the claim): a start that fails after its claim is a failed
// start that needs a Reset; a repeated start is refused until that Reset, and
// claims nothing.
TEST(ProgramRuntimeH02, AStartAfterAFailedStartIsRefusedUntilItsReset) {
  CycleRig rig;
  rig.starter.build_refusal =
      TypedError::Plain("program_run_admission_failed", "query_model has no retained assistant projection");
  rig.Start();
  EXPECT_EQ(rig.owner.state(), CycleState::kTerminalAwaitingReset);
  const std::size_t acquires = rig.Sent("cell_admission_acquire").size();
  rig.Post(2U, "start_run", CycleRig::StartMembers(), "k-start-2");
  ASSERT_FALSE(rig.replies.refused.empty());
  EXPECT_EQ(rig.replies.refused.back().first, 2U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), "program_cycle_reset_required");
  EXPECT_EQ(rig.Sent("cell_admission_acquire").size(), acquires);
}

// --- Part 2: node availability (the owner-port join). ---

CanonicalValue H2AvailRow(const char *node_id) {
  return CanonicalValue(CanonicalValue::Object{
      {"node_id", Text(node_id)},
      {"engine_id", Text("program_engine")},
      {"implementation_id", Text(std::string(node_id) + "_v1")},
      {"executable_package_id", Text("manyforge_builtin")},
      {"adapter_build_qualified", CanonicalValue(true)},
      {"reason_codes", CanonicalValue(CanonicalValue::Array{Text("program_binding_unselected")})}});
}

// The Manager's typed node environment (NodeEnvironmentProjection, completed).
OwnedTable H2AvailEnvironment() {
  return OwnedTable::Complete("NodeEnvironmentProjection", CanonicalValue(CanonicalValue::Object{
          {"environment_digest", Text("sha256:env")},
          {"availability",
           CanonicalValue(CanonicalValue::Object{
               {"implementations", CanonicalValue(CanonicalValue::Array{
                                       H2AvailRow("sequence"), H2AvailRow("motion.move_to_pose"),
                                       H2AvailRow("io.wait_for_input"), H2AvailRow("assistant.query_model"),
                                       H2AvailRow("operator.request_choice")})}})}}));
}

// The projection's row for a node (the rows are in environment order).
const CanonicalValue *H2FindRow(const CanonicalValue &projection, const char *node_id) {
  const CanonicalValue *rows = projection.find_object_member("implementations");
  if (rows == nullptr || !rows->is_array())
    return nullptr;
  for (const auto &row : rows->as_array()) {
    const CanonicalValue *id = row.find_object_member("node_id");
    if (id != nullptr && *id == Text(node_id))
      return &row;
  }
  return nullptr;
}

// KEEP-AS-REFERENCE test_node_availability_marks_only_native_ports_unavailable_without_owner:
// only the rows whose owner port is absent or unhealthy go unavailable, with the
// owner's reason; the owner-neutral rows (no owner port) stay available.
// `required_node_ids` is canonical (sorted unique), as node_availability.py
// `project_node_execution_availability` requires.
TEST(ProgramRuntimeH02, OnlyTheRowsOfAnAbsentOwnerGoUnavailable) {
  // OD-493: the build's own catalog (no longer carried on L2).
  const CatalogParameterRules &rules = CatalogParameterRules::Build();
  const OwnedTable environment = H2AvailEnvironment();
  const std::map<std::string, AvailabilityFact, std::less<>> owners{
      {"assistant_requests", {true, {}}},
      {"io_watches", {true, {}}},
      {"kernel_operations", {false, {"program_runtime_owner_unavailable"}}}};
  auto projected = ProjectNodeAvailability(*environment.as<link::NodeEnvironmentProjection>(), rules, "sha256:binding", owners,
                                           {"io.wait_for_input", "operator.request_choice", "sequence"});
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(projected));
  const CanonicalValue &value = std::get<CanonicalValue>(projected);
  EXPECT_EQ(*value.find_object_member("execution_available"), CanonicalValue(true));
  const CanonicalValue *motion = H2FindRow(value, "motion.move_to_pose");
  ASSERT_NE(motion, nullptr);
  EXPECT_EQ(*motion->find_object_member("execution_available"), CanonicalValue(false));
  EXPECT_EQ(*motion->find_object_member("reason_codes"),
            CanonicalValue(CanonicalValue::Array{Text("program_runtime_owner_unavailable")}));
  for (const char *node_id : {"sequence", "operator.request_choice", "io.wait_for_input"}) {
    SCOPED_TRACE(node_id);
    const CanonicalValue *row = H2FindRow(value, node_id);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(*row->find_object_member("execution_available"), CanonicalValue(true));
  }
  // A required node whose owner is absent makes the whole Program unavailable.
  auto blocked = ProjectNodeAvailability(*environment.as<link::NodeEnvironmentProjection>(), rules, "sha256:binding", owners,
                                         {"motion.move_to_pose"});
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(blocked));
  EXPECT_EQ(*std::get<CanonicalValue>(blocked).find_object_member("execution_available"), CanonicalValue(false));
}

// --- Part 3: the Program's simulator dependency at Describe (run_starter.cpp). ---

CanonicalValue H2Node(const char *id, const char *kind, CanonicalValue::Array children = {},
                      CanonicalValue::Object parameters = {}) {
  return CanonicalValue(CanonicalValue::Object{{"children", CanonicalValue(std::move(children))},
                                               {"instance_id", Text(id)},
                                               {"node_id", Text(kind)},
                                               {"parameters", CanonicalValue(std::move(parameters))}});
}

CanonicalValue H2Program(const CanonicalValue &tree) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", Text("manyforge.program.v5")},
      {"blackboard", CanonicalValue(CanonicalValue::Object{{"keys", CanonicalValue(CanonicalValue::Array{})},
                                                           {"namespaces", CanonicalValue(CanonicalValue::Array{})}})},
      {"catalog", CanonicalValue(CanonicalValue::Object{{"api_version", Text("manyforge.node_catalog.v4")},
                                                        {"content_version", Text("5.2.0")}})},
      {"program_revision", Text(kH2Revision)},
      {"tree", tree}});
}

CanonicalValue H2Target(const std::string &component, const char *target) {
  return CanonicalValue(CanonicalValue::Object{{"component_id", Text(component)},
                                               {"command_target_id", Text(target)}});
}

// `arm`-style motion of one component's command target, under a sequence root.
CanonicalValue H2MotionProgram(const std::string &component) {
  return H2Program(H2Node("root", "sequence",
                          {H2Node("step", "motion.move_to_joint_target", {},
                                  {{"target", H2Target(component, "arm")}})}));
}

CanonicalValue H2GripperProgram(CanonicalValue::Object parameters) {
  return H2Program(H2Node("status", "gripper.check_status", {}, std::move(parameters)));
}

CanonicalValue H2SimulationProgram(const char *node_id) {
  return H2Program(H2Node("root", "sequence", {H2Node("step", node_id)}));
}

CanonicalValue H2Strings(const std::vector<std::string> &values) {
  CanonicalValue::Array items;
  for (const auto &value : values)
    items.push_back(Text(value));
  return CanonicalValue(std::move(items));
}

// One ROS-hosted runtime unit and its controller profiles; the Manager's
// component rows and simulator dependency rows are derived from the World.
struct H2Unit {
  std::string id{"cell.ros"};
  bool has_profile_id{true};
  std::vector<CanonicalValue::Object> profiles;
};

// The Manager graph and the binding of one Scenario, as rows (mutable, so each
// case breaks one row). Lanes: a component's `simulator` is `isaac` on Isaac.
struct H2World {
  std::string freshness{"fresh"};
  bool available{true};
  CanonicalValue::Array known_gaps;
  std::string bundle{kH2Bundle};
  std::string projection_revision{kH2Graph};
  std::string cell_revision{kH2Graph};
  bool simulator_component{true};
  std::vector<CanonicalValue::Object> components;
  std::vector<H2Unit> units;
  std::vector<CanonicalValue::Object> dependencies;
  std::vector<CanonicalValue::Object> targets;
  std::vector<CanonicalValue::Object> bindings;
};

CanonicalValue::Object H2ComponentRow(const std::string &name) {
  return {{"controllable_component_id", Text(name)}, {"runtime_unit_ids", H2Strings({"cell.ros"})}};
}

CanonicalValue::Object H2ProfileRow(const std::string &name) {
  return {{"controllable_component_id", Text(name)}};
}

CanonicalValue::Object H2DependencyRow(const std::string &name, const std::string &lane) {
  return {{"controllable_component_id", Text(name)}, {"simulator", Text(lane == "isaac" ? "isaac" : "none")}};
}

CanonicalValue::Object H2TargetRow(const std::string &name) {
  return {{"target", H2Target(name, "arm")}};
}

CanonicalValue::Object H2BindingRow(const std::string &name) {
  return {{"component_id", Text(name)}};
}

// A cell with `lite6_robot` on `lite6_lane` and `robot.other` on `other_lane`.
H2World H2Cell(const std::string &lite6_lane, const std::string &other_lane, const bool simulator = true) {
  H2World world;
  world.simulator_component = simulator;
  world.components = {H2ComponentRow("lite6_robot"), H2ComponentRow("robot.other")};
  H2Unit unit;
  unit.profiles = {H2ProfileRow("lite6_robot"), H2ProfileRow("robot.other")};
  world.units = {unit};
  world.dependencies = {H2DependencyRow("lite6_robot", lite6_lane), H2DependencyRow("robot.other", other_lane)};
  world.targets = {H2TargetRow("lite6_robot"), H2TargetRow("robot.other")};
  world.bindings = {H2BindingRow("lite6_robot"), H2BindingRow("robot.other")};
  return world;
}

void H2Set(CanonicalValue::Object &row, const char *name, CanonicalValue value) {
  for (auto &[key, slot] : row)
    if (key == name) {
      slot = std::move(value);
      return;
    }
  row.emplace_back(name, std::move(value));
}

CanonicalValue H2UnitValue(const H2Unit &unit) {
  CanonicalValue::Array profiles;
  for (const auto &profile : unit.profiles)
    profiles.push_back(CanonicalValue(profile));
  CanonicalValue::Object row{{"runtime_unit_id", Text(unit.id)}};
  if (unit.has_profile_id)
    row.emplace_back("runtime_profile_id", Text("manyforge.ros2_control_execution_runtime"));
  row.emplace_back("configuration",
                   CanonicalValue(CanonicalValue::Object{{"controller_profiles", CanonicalValue(std::move(profiles))}}));
  return CanonicalValue(std::move(row));
}

CanonicalValue H2GraphValue(const H2World &world) {
  CanonicalValue::Array components;
  for (const auto &row : world.components)
    components.push_back(CanonicalValue(row));
  if (world.simulator_component)
    components.push_back(CanonicalValue(CanonicalValue::Object{{"component_type_id", Text("manyforge.simulator.0123")},
                                                               {"controllable_component_id", Text("isaac_sim")},
                                                               {"runtime_unit_ids", H2Strings({"cell.ros"})}}));
  CanonicalValue::Array units;
  for (const auto &unit : world.units)
    units.push_back(H2UnitValue(unit));
  CanonicalValue::Array dependencies;
  for (const auto &row : world.dependencies)
    dependencies.push_back(CanonicalValue(row));
  return CanonicalValue(CanonicalValue::Object{
      {"schema_version", Text("manyforge.manager_graph_projection.v2")},
      {"source", CanonicalValue(CanonicalValue::Object{{"available", CanonicalValue(world.available)},
                                                       {"freshness", Text(world.freshness)},
                                                       {"known_gaps", CanonicalValue(world.known_gaps)}})},
      {"retained_bundle_id", Text(world.bundle)},
      {"graph_revision", Text(world.projection_revision)},
      {"cell_graph",
       CanonicalValue(CanonicalValue::Object{
           {"graph_revision", Text(world.cell_revision)},
           {"controllable_components", CanonicalValue(std::move(components))},
           {"runtime_units", CanonicalValue(std::move(units))},
           {"control_domains", CanonicalValue(CanonicalValue::Array{})},
           {"control_bindings", CanonicalValue(CanonicalValue::Array{})}})},
      {"component_simulator_dependencies", CanonicalValue(std::move(dependencies))}});
}

CanonicalValue H2BindingValue(const H2World &world, const CanonicalValue &program) {
  CanonicalValue::Array targets;
  for (const auto &row : world.targets)
    targets.push_back(CanonicalValue(row));
  CanonicalValue::Array bindings;
  for (const auto &row : world.bindings)
    bindings.push_back(CanonicalValue(row));
  return CanonicalValue(CanonicalValue::Object{
      {"graph_revision", Text(kH2Graph)},
      {"node_environment",
       CanonicalValue(CanonicalValue::Object{{"catalog_id", Text(std::string(params::kCatalogId))},
                                             {"content_version", Text(std::string(params::kContentVersion))},
                                             {"catalog_digest", Text(kH2Environment)},
                                             {"environment_digest", Text(kH2Environment)}})},
      {"node_policies", CanonicalValue(NodePolicies(*OwnedTable::Complete("ProgramDocument", program).as<link::ProgramDocument>()))},
      {"program_binding_id", Text(kH2Binding)},
      {"program_revision", Text(kH2Revision)},
      {"retained_bundle_id", Text(kH2Bundle)},
      {"signal_bindings", CanonicalValue(CanonicalValue::Array{})},
      {"component_bindings", CanonicalValue(std::move(bindings))},
      {"frame_bindings", CanonicalValue(CanonicalValue::Array{})},
      {"target_bindings", CanonicalValue(std::move(targets))}});
}

// The Applied selection (AppliedSelection: identities only, S1.10b).
CanonicalValue H2Selection() {
  return CanonicalValue(CanonicalValue::Object{
      {"assistant_mode", Text("optional")},
      {"assistant_projection", CanonicalValue()},
      {"baseline_program_binding_id", Text(kH2Binding)},
      {"graph_revision", Text(kH2Graph)},
      {"node_environment_digest", Text(kH2Environment)},
      {"owner_identities",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(CanonicalValue::Object{{"application_start_id", Text(kH2Start)}, {"role", Text("manager")}}),
           CanonicalValue(CanonicalValue::Object{{"application_start_id", Text(kH2Start)},
                                                 {"role", Text("headless_projection")}})})},
      {"program", Text(kH2Revision)},
      {"program_binding", Text(kH2Binding)},
      {"program_binding_id", Text(kH2Binding)},
      {"program_revision", Text(kH2Revision)},
      {"project_path", Text("/projects/cell")},
      {"retained_bundle_id", Text(kH2Bundle)},
      {"scenario_id", Text("cell")},
      {"schema_version", Text("manyforge.applied_selection.v1")},
      {"simulation_scene", CanonicalValue()},
      {"source", CanonicalValue(CanonicalValue::Object{{"record_digest", Text(kH2Record)},
                                                       {"source_generation", IntegerValue(4)}})},
      {"source_document_digest", Text(kH2Document)}});
}

struct H2Outcome {
  bool described{false};
  std::string code;
  std::string message;
};

// Describe of one Program against one World (a new start reads its Manager graph
// afresh, so `with_graph` false is the Applied Scenario with no graph read).
H2Outcome H2Describe(const CanonicalValue &program, const H2World &world, const bool with_graph = true) {
  // The Applied Program as the engine reads it on L2 (applied_reads.hpp):
  // the selection, the two artifacts and the Manager graph, typed. The
  // catalog is the build's own (OD-493): the test's catalog is gone.
  const OwnedTable selection = OwnedTable::Complete("AppliedSelection", H2Selection());
  const OwnedTable artifact = OwnedTable::Complete("AppliedProgramArtifact",
                         CanonicalValue(CanonicalValue::Object{{"program", program},
                                                               {"program_revision", Text(kH2Revision)}}));
  const OwnedTable binding = OwnedTable::Complete("AppliedBindingArtifact",
                        CanonicalValue(CanonicalValue::Object{{"program_binding", H2BindingValue(world, program)},
                                                              {"program_binding_id", Text(kH2Binding)}}));
  std::optional<OwnedTable> graph;
  AppliedProgram applied;
  applied.Keep(AppliedProgram::Part::kSelection, selection.bytes(), selection.as<flatbuffers::Table>());
  applied.Keep(AppliedProgram::Part::kProgram, artifact.bytes(), artifact.as<flatbuffers::Table>());
  applied.Keep(AppliedProgram::Part::kBinding, binding.bytes(), binding.as<flatbuffers::Table>());
  if (with_graph) {
    graph.emplace(OwnedTable::Complete("ManagerGraphProjection", H2GraphValue(world)));
    applied.Keep(AppliedProgram::Part::kManagerGraph, graph->bytes(), graph->as<flatbuffers::Table>());
  }
  ProgramRunStarter starter{RunStarterConfig{kH2Start, nullptr}};
  const CanonicalValue::Object members{{"scenario_id", Text("cell")}, {"source_document_digest", Text(kH2Document)}};
  auto described = starter.Describe(5U, TypedStart(members), applied, {});
  if (const auto *refused = std::get_if<TypedError>(&described))
    return H2Outcome{false, std::string(refused->code()), std::string(refused->message())};
  return H2Outcome{true, "", ""};
}

// KEEP-AS-REFERENCE test_actual_cell_global_simulator_capability_has_typed_cell_eligibility:
// a cell-global simulator node starts only when an Isaac component of the applied
// cell can serve it and the Scenario has its simulator component; otherwise it is
// refused as unavailable.
TEST(ProgramRuntimeH02, ASimulatorNodeNeedsAnIsaacComponentOfTheAppliedCell) {
  const std::vector<std::pair<std::string, std::string>> lanes{
      {"mock", "mock"}, {"isaac", "isaac"}, {"mock", "isaac"}, {"real", "real"}, {"real", "mock"}, {"real", "isaac"}};
  const std::vector<bool> eligible{false, true, true, false, false, true};
  const std::vector<const char *> nodes{"simulation.reset", "simulation.set_state", "simulation.step",
                                        "simulation.set_entity_pose"};
  for (std::size_t i = 0; i < lanes.size(); ++i)
    for (const char *node_id : nodes) {
      SCOPED_TRACE(std::string(node_id) + " lanes " + lanes[i].first + "/" + lanes[i].second);
      const H2World world = H2Cell(lanes[i].first, lanes[i].second);
      const H2Outcome outcome = H2Describe(H2SimulationProgram(node_id), world);
      if (eligible[i]) {
        EXPECT_TRUE(outcome.described) << outcome.message;
      } else {
        EXPECT_FALSE(outcome.described);
        EXPECT_EQ(outcome.code, "program_run_admission_failed");
        EXPECT_EQ(outcome.message, kH2Unavailable);
      }
    }
}

// KEEP-AS-REFERENCE test_simulation_dependency_follows_only_actual_used_target_components
// (the unused Isaac target): a declared Isaac component that the Program does not
// use is no simulator dependency, so the start is not refused for it.
TEST(ProgramRuntimeH02, AnUnusedIsaacTargetIsNoSimulatorDependency) {
  const H2Outcome outcome = H2Describe(H2MotionProgram("lite6_robot"), H2Cell("mock", "isaac"));
  EXPECT_TRUE(outcome.described) << outcome.code << ": " << outcome.message;
}

// KEEP-AS-REFERENCE test_simulation_dependency_follows_only_actual_used_target_components
// (the used Isaac target, no simulator owner), to OD-427: a component that runs on
// Isaac needs no simulator component in the Scenario, so a Program using it is
// admitted without one (run_starter.cpp RequireSimulatorDependency).
TEST(ProgramRuntimeH02, AUsedIsaacTargetNeedsNoSimulatorComponent) {
  const H2Outcome outcome = H2Describe(H2MotionProgram("robot.other"), H2Cell("mock", "isaac", false));
  EXPECT_TRUE(outcome.described) << outcome.code << ": " << outcome.message;
}

// KEEP-AS-REFERENCE test_simulation_dependency_refuses_inexact_source_or_used_component_join:
// a Program's simulator dependency whose Manager graph or used component join is
// not exact is refused with its cause, whatever the lane.
TEST(ProgramRuntimeH02, AnInexactSimulatorJoinIsRefusedWithItsCause) {
  const std::string no_fresh = "Program simulation dependency has no fresh captured Manager graph";
  const std::string crosses = "Program simulation dependency crosses its component binding";
  const std::string not_current = "Program simulation dependency component is not current";
  const std::string runtime_not_current = "Program simulation dependency runtime is not current";
  const std::string unique_profile = "Program simulation dependency has no unique ROS controller profile";
  const std::string ambiguous_target = "Program simulation dependency has ambiguous target binding";
  const std::string bad_ownership = "Program simulation dependency has invalid runtime ownership";
  const std::string no_profile = "Program simulation dependency has no runtime profile";
  const std::string no_captured = "Program simulation dependency has no captured retained graph";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"stale", no_fresh},
      {"unavailable", no_fresh},
      {"gap", no_fresh},
      {"bundle", no_fresh},
      {"graph", no_fresh},
      {"nested_graph", no_captured},
      {"duplicate_profile", unique_profile},
      {"foreign_profile", unique_profile},
      {"missing_bound_component", crosses},
      {"duplicate_component", crosses},
      {"duplicate_target", ambiguous_target},
      {"duplicate_graph_component", not_current},
      {"foreign_graph_component", not_current},
      {"duplicate_runtime", runtime_not_current},
      {"foreign_runtime", runtime_not_current},
      {"missing_runtime_profile", no_profile},
      {"duplicate_runtime_owner", bad_ownership}};
  for (const auto &[defect, message] : cases) {
    SCOPED_TRACE(defect);
    H2World world = H2Cell("mock", "isaac");
    if (defect == "stale") {
      world.freshness = "stale";
    } else if (defect == "unavailable") {
      world.available = false;
    } else if (defect == "gap") {
      world.known_gaps = {Text("missing_runtime")};
    } else if (defect == "bundle") {
      world.bundle = "sha256:" + std::string(64, '9');
    } else if (defect == "graph") {
      world.projection_revision = "sha256:" + std::string(64, '8');
    } else if (defect == "nested_graph") {
      world.cell_revision = "sha256:" + std::string(64, '8');
    } else if (defect == "duplicate_profile") {
      const CanonicalValue::Object copy = world.units[0].profiles[0];
      world.units[0].profiles.push_back(copy);
    } else if (defect == "foreign_profile") {
      H2Set(world.units[0].profiles[0], "controllable_component_id", Text("foreign.component"));
    } else if (defect == "missing_bound_component") {
      world.bindings.erase(world.bindings.begin());
    } else if (defect == "duplicate_component") {
      const CanonicalValue::Object copy = world.bindings[0];
      world.bindings.push_back(copy);
    } else if (defect == "duplicate_target") {
      const CanonicalValue::Object copy = world.targets[0];
      world.targets.push_back(copy);
    } else if (defect == "duplicate_graph_component") {
      const CanonicalValue::Object copy = world.components[0];
      world.components.push_back(copy);
    } else if (defect == "foreign_graph_component") {
      H2Set(world.components[0], "controllable_component_id", Text("foreign.component"));
    } else if (defect == "duplicate_runtime") {
      const H2Unit copy = world.units[0];
      world.units.push_back(copy);
    } else if (defect == "foreign_runtime") {
      world.units[0].id = "foreign.runtime";
    } else if (defect == "missing_runtime_profile") {
      world.units[0].has_profile_id = false;
    } else if (defect == "duplicate_runtime_owner") {
      H2Set(world.components[0], "runtime_unit_ids", H2Strings({"cell.ros", "cell.ros"}));
    }
    const H2Outcome outcome = H2Describe(H2MotionProgram("lite6_robot"), world);
    EXPECT_FALSE(outcome.described);
    EXPECT_EQ(outcome.code, "program_run_admission_failed");
    EXPECT_EQ(outcome.message, message);
  }
}

// KEEP-AS-REFERENCE test_simulation_dependency_respects_conditional_and_defaulted_target_requirements:
// a target requirement that is conditional on a parameter holds only while its
// condition does. OD-493: the catalog is the build's own; its
// `gripper.check_status` declares the target requirement for every
// `expected_state` (idle, moving, reached, failed), so no value turns the
// condition off and the reference's "condition off: no Manager graph read"
// half and its test-catalog default target (`robot.other`) have no build
// counterpart: an `idle` check now needs the graph like `moving`.
// OD-427: an Isaac target needs no simulator component.
TEST(ProgramRuntimeH02, AConditionalTargetIsADependencyOnlyWhileItsConditionHolds) {
  // Expected state `idle` with no Manager graph read: a target-bound
  // dependency is then not checked (run_starter.cpp RequireSimulatorDependency),
  // so it is admitted; without its required target it is refused.
  const H2Outcome idle = H2Describe(H2GripperProgram({{"expected_state", Text("idle")},
                                                      {"target", H2Target("lite6_robot", "arm")}}),
                                    H2Cell("mock", "isaac"), /*with_graph=*/false);
  EXPECT_TRUE(idle.described) << idle.code << ": " << idle.message;
  const H2Outcome no_target = H2Describe(H2GripperProgram({{"expected_state", Text("idle")}}),
                                         H2Cell("mock", "isaac"), /*with_graph=*/false);
  EXPECT_FALSE(no_target.described);
  EXPECT_EQ(no_target.message, "Program simulation dependency has no exact reference");
  // Idle and moving, on a Mock target: no simulator dependency.
  for (const char *state : {"idle", "moving"}) {
    SCOPED_TRACE(state);
    const H2Outcome mock = H2Describe(
        H2GripperProgram({{"expected_state", Text(state)}, {"target", H2Target("lite6_robot", "arm")}}),
        H2Cell("mock", "isaac"));
    EXPECT_TRUE(mock.described) << mock.code << ": " << mock.message;
  }
  // An Isaac target (robot.other) while moving is a dependency; it needs no
  // simulator component (OD-427), so it is admitted without one.
  const H2Outcome isaac = H2Describe(
      H2GripperProgram({{"expected_state", Text("moving")}, {"target", H2Target("robot.other", "arm")}}),
      H2Cell("mock", "isaac", false));
  EXPECT_TRUE(isaac.described) << isaac.code << ": " << isaac.message;
}

// KEEP-AS-REFERENCE test_one_runtime_rechecks_used_lane_after_each_current_graph_change
// (adapted to the simulator node: the engine keeps no runtime state, each start
// answers from the Manager graph current then): each graph change is rechecked.
TEST(ProgramRuntimeH02, EachStartRechecksTheSimulatorAgainstTheCurrentGraph) {
  const CanonicalValue program = H2SimulationProgram("simulation.step");
  const H2Outcome mock = H2Describe(program, H2Cell("mock", "mock"));
  EXPECT_FALSE(mock.described);
  EXPECT_EQ(mock.message, kH2Unavailable);
  const H2Outcome isaac = H2Describe(program, H2Cell("mock", "isaac"));
  EXPECT_TRUE(isaac.described) << isaac.code << ": " << isaac.message;
  const H2Outcome removed = H2Describe(program, H2Cell("mock", "isaac", false));
  EXPECT_FALSE(removed.described);
  EXPECT_EQ(removed.message, kH2Unavailable);
}

}  // namespace
}  // namespace manyforge::program_engine::test
