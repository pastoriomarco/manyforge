// S2.8 Round H, batch H03: the simulator-dependency cases of the runner's
// tests/test_runtime.py (pre-triage rows 25-36). The runner's requirement
// helper (`_simulation_context_requirement`) is the engine's
// RequireSimulatorDependency (run_starter.cpp), answered per Manager graph.
// These tests drive ProgramRunStarter::Describe with a captured Manager graph
// and Program Binding, read as the engine reads them on L2 (AppliedProgram's
// typed parts); the node catalog is the build's own (OD-493). Where the engine differs from the runner's expectation,
// the runner's expectation is kept and the test is the divergence record
// (see S2.8-HANDOFF report for H03).

#include "node_action_test_support.hpp"
#include "typed_command_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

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
                                  Object parameters = {}) {
  return Obj({{"children", Arr(std::move(children))},
              {"instance_id", Text(id)},
              {"node_id", Text(kind)},
              {"parameters", Obj(std::move(parameters))}});
}

[[nodiscard]] CanonicalValue ProgramOf(const CanonicalValue &tree) {
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_profile", Text("manyforge-cell-v1")},
              {"blackboard", Obj({{"keys", Arr({})}, {"namespaces", Arr({})}})},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
              {"program_revision", Text(kRevision)},
              {"tree", tree}});
}

[[nodiscard]] CanonicalValue TargetRef(const char *component, const char *command_target = "arm") {
  return Obj({{"component_id", Text(component)}, {"command_target_id", Text(command_target)}});
}

/// A motion on a controller target (`_simulation_lane_program`).
[[nodiscard]] CanonicalValue Motion(const char *id, const char *component) {
  return Node(id, "motion.move_to_joint_target", {}, {{"target", TargetRef(component)}});
}

/// The station_io I/O nodes (`_io_station_program`), then the given motions.
[[nodiscard]] CanonicalValue IoProgram(CanonicalValue::Array motions = {}) {
  const CanonicalValue signal = Obj({{"component_id", Text("station_io")}, {"signal_name", Text("clamp")}});
  CanonicalValue::Array children{Node("io.set", "io.set_output", {}, {{"signal", signal}, {"value", Flag(true)}}),
                                 Node("io.get", "io.get_input", {}, {{"signal", signal}}),
                                 Node("io.check", "io.check_input", {}, {{"signal", signal}}),
                                 Node("io.wait", "io.wait_for_input", {}, {{"signal", signal}})};
  for (auto &motion : motions)
    children.push_back(std::move(motion));
  return ProgramOf(Node("root", "sequence", std::move(children)));
}

[[nodiscard]] CanonicalValue TargetRow(const char *component, const char *command_target) {
  return Obj({{"capability_bindings", Arr({})},
              {"target", Obj({{"command_target_id", Text(command_target)}, {"component_id", Text(component)}})}});
}

[[nodiscard]] CanonicalValue ComponentRow(const char *component) {
  return Obj({{"component_id", Text(component)},
              {"component_type_id", Text("manyforge.test.component")},
              {"model_bindings", Arr({})}});
}

[[nodiscard]] CanonicalValue StationSignalRow() {
  return Obj({{"reference", Obj({{"component_id", Text("station_io")}, {"signal_name", Text("clamp")}})},
              {"target", Obj({{"command_target_id", Text("io")}, {"component_id", Text("station_io")}})}});
}

/// The Program Binding rows Describe reads: the targets, the components and
/// the station's signal (the runner's `_simulation_lane_fixture`); its node
/// environment names the build's catalog (OD-493, run_starter.cpp Describe).
[[nodiscard]] Object Binding(const link::ProgramDocument &program) {
  return {{"graph_revision", Text(kGraph)},
          {"node_environment", Obj({{"catalog_digest", Text(kEnvironment)},
                                    {"catalog_id", Text(std::string(params::kCatalogId))},
                                    {"content_version", Text(std::string(params::kContentVersion))},
                                    {"environment_digest", Text(kEnvironment)}})},
          {"node_policies", Arr(NodePolicies(program))},
          {"program_binding_id", Text(kBinding)},
          {"program_revision", Text(kRevision)},
          {"retained_bundle_id", Text(kBundle)},
          {"signal_bindings", Arr({StationSignalRow()})},
          {"component_bindings", Arr({ComponentRow("lite6_robot"), ComponentRow("robot.other"), ComponentRow("station_io")})},
          {"frame_bindings", Arr({})},
          {"target_bindings", Arr({TargetRow("lite6_robot", "arm"), TargetRow("robot.other", "arm"),
                                   TargetRow("station_io", "io")})}};
}

/// The Applied selection's identities (AppliedSelection).
[[nodiscard]] Object Selection() {
  return {{"assistant_mode", Text("optional")},
          {"assistant_projection", CanonicalValue()},
          {"graph_revision", Text(kGraph)},
          {"node_environment_digest", Text(kEnvironment)},
          {"owner_identities",
           Arr({Obj({{"application_start_id", Text(kStart)}, {"role", Text("manager")}}),
                Obj({{"application_start_id", Text(kStart)}, {"role", Text("headless_projection")}})})},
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
          {"source", Obj({{"record_digest", Text(kRecord)}, {"source_generation", Int(4)}})},
          {"source_document_digest", Text(kDocument)}};
}

[[nodiscard]] Object Members() {
  return {{"scenario_id", Text("cell")}, {"source_document_digest", Text(kDocument)}};
}

/// Describe's answer: "described" when the Program is admitted, else the
/// refusal's code and its typed failure.
struct Outcome {
  std::string code;
  TypedError failure;
};

/// Describe over the Applied Program as the engine reads it on L2: the
/// selection, the Program and Binding artifacts and, when given, the Manager
/// graph (ManagerGraphProjection). No Deployment rules.
[[nodiscard]] Outcome DescribeProgram(const CanonicalValue &program,
                                      const std::optional<CanonicalValue> &manager_graph = std::nullopt) {
  AppliedProgram applied;
  const OwnedTable selection = OwnedTable::Complete("AppliedSelection", Obj(Selection()));
  applied.Keep(AppliedProgram::Part::kSelection, selection.bytes(), selection.as<link::AppliedSelection>());
  const OwnedTable artifact =
      OwnedTable::Complete("AppliedProgramArtifact", Obj({{"program", program}, {"program_revision", Text(kRevision)}}));
  applied.Keep(AppliedProgram::Part::kProgram, artifact.bytes(), artifact.as<link::AppliedProgramArtifact>());
  const OwnedTable binding = OwnedTable::Complete(
      "AppliedBindingArtifact",
      Obj({{"program_binding", Obj(Binding(*artifact.as<link::AppliedProgramArtifact>()->program()))},
           {"program_binding_id", Text(kBinding)}}));
  applied.Keep(AppliedProgram::Part::kBinding, binding.bytes(), binding.as<link::AppliedBindingArtifact>());
  std::optional<OwnedTable> graph;
  if (manager_graph.has_value()) {
    graph.emplace(OwnedTable::Complete("ManagerGraphProjection", *manager_graph));
    applied.Keep(AppliedProgram::Part::kManagerGraph, graph->bytes(), graph->as<link::ManagerGraphProjection>());
  }
  ProgramRunStarter starter(RunStarterConfig{kStart, nullptr});
  auto described = starter.Describe(5U, TypedStart(Members()), applied, {});
  if (const auto *refused = std::get_if<TypedError>(&described))
    return Outcome{std::string(refused->code()), *refused};
  return Outcome{"described", {}};
}

/// The finding a refusal names (`program_run.problem`), null when none.
[[nodiscard]] const link::ValidationProblem *ProblemOf(const Outcome &outcome) {
  const auto *details = outcome.failure.error().details_as_program_run();
  return details != nullptr ? details->problem() : nullptr;
}

/// The refusal is a dependency of the wrong shape, with `problem` at `path`.
void ExpectInvalid(const Outcome &outcome, const std::string &path, const link::ProblemKind problem) {
  ASSERT_FALSE(outcome.failure.empty()) << outcome.code;
  EXPECT_EQ(outcome.failure.reason(), std::optional<ErrorReason>(ErrorReason::simulation_dependency_invalid))
      << ErrorJson(outcome.failure);
  const auto *finding = ProblemOf(outcome);
  ASSERT_NE(finding, nullptr) << outcome.code;
  EXPECT_EQ(finding->path()->string_view(), path);
  EXPECT_EQ(finding->problem(), problem);
}

/// The refusal is the dependency the Applied cell does not have current.
void ExpectNotCurrent(const Outcome &outcome, const std::string &component) {
  ASSERT_FALSE(outcome.failure.empty()) << outcome.code;
  EXPECT_EQ(outcome.failure.reason(), std::optional<ErrorReason>(ErrorReason::simulation_dependency_not_current))
      << ErrorJson(outcome.failure);
  const auto *details = outcome.failure.error().details_as_program_run();
  ASSERT_NE(details, nullptr) << outcome.code;
  ASSERT_NE(details->component_id(), nullptr) << outcome.code;
  EXPECT_EQ(details->component_id()->string_view(), component);
}

/// The refusal names no unique ROS controller profile for `component`.
void ExpectNoProfile(const Outcome &outcome, const std::string &component) {
  ExpectInvalid(outcome, component, link::ProblemKind::cardinality);
}

/// One cell's Manager graph (the runner's `_simulation_lane_fixture`):
/// lite6_robot, lite_gripper and robot.other on the ROS runtime `cell.ros`,
/// and station_io, a provider-only I/O component.
struct Cell {
  std::string arm_lane{"mock"};    // lite6_robot and lite_gripper
  std::string other_lane{"mock"};  // robot.other
  std::string arm_profile_component{"lite6_robot"};  // the component of the arm's profile row
  std::string dropped_profile;                        // a component whose profile row is removed
  bool other_simulator_row{true};                     // robot.other's component simulator row
  bool scenario_simulator{false};                     // a simulator component in the Scenario (OD-427)
  bool provider_domain{true};                         // station_io's provider control domain
  bool provider_kind{true};                           // that domain carries kind "provider"
  bool station_control_binding{false};                // station_io also owns a controller binding
  bool station_profile{false};                        // station_io has a ROS controller profile ("mock")
  std::vector<std::string> station_unit_ids{"cell.ros"};
  bool duplicate_cell_unit{false};
  CanonicalValue::Array extra_units;
  CanonicalValue::Array gripper_targets;              // robot.other's gripper rows on cell.ros
  std::string source_freshness{"fresh"};
};

[[nodiscard]] CanonicalValue SimulatorRow(const std::string &component, const std::string &lane) {
  return Obj({{"controllable_component_id", Text(component)},
              {"simulator", Text(lane == "isaac" ? "isaac" : "none")}});
}

[[nodiscard]] CanonicalValue Graph(const Cell &cell) {
  const std::vector<std::pair<std::string, std::string>> members{
      {"lite6_robot", cell.arm_lane}, {"lite_gripper", cell.arm_lane}, {"robot.other", cell.other_lane}};
  CanonicalValue::Array profiles;
  CanonicalValue::Array simulators;
  for (const auto &[component, lane] : members) {
    const std::string profile = component == "lite6_robot" ? cell.arm_profile_component : component;
    if (component != cell.dropped_profile)
      profiles.push_back(Obj({{"controllable_component_id", Text(profile)}}));
    if (component != "robot.other" || cell.other_simulator_row)
      simulators.push_back(SimulatorRow(component, lane));
  }
  if (cell.station_profile) {
    profiles.push_back(Obj({{"controllable_component_id", Text("station_io")}}));
    simulators.push_back(SimulatorRow("station_io", "mock"));
  }

  CanonicalValue::Array station_units;
  for (const auto &unit : cell.station_unit_ids)
    station_units.push_back(Text(unit));
  CanonicalValue::Array components{
      Obj({{"controllable_component_id", Text("lite6_robot")}, {"runtime_unit_ids", Arr({Text("cell.ros")})}}),
      Obj({{"controllable_component_id", Text("lite_gripper")}, {"runtime_unit_ids", Arr({Text("cell.ros")})}}),
      Obj({{"controllable_component_id", Text("robot.other")}, {"runtime_unit_ids", Arr({Text("cell.ros")})}}),
      Obj({{"controllable_component_id", Text("station_io")}, {"runtime_unit_ids", Arr(std::move(station_units))}})};
  if (cell.scenario_simulator)
    components.push_back(Obj({{"component_type_id", Text("manyforge.simulator.0123")},
                              {"controllable_component_id", Text("isaac_sim")},
                              {"runtime_unit_ids", Arr({Text("cell.ros")})}}));

  CanonicalValue::Array domains;
  if (cell.provider_domain) {
    Object domain{{"control_domain_id", Text("io.provider.station")},
                  {"runtime_unit_ids", Arr({Text("cell.ros")})},
                  {"provider", Obj({{"controllable_component_id", Text("station_io")},
                                    {"provider_runtime_unit_id", Text("cell.ros")}})}};
    if (cell.provider_kind)
      domain.emplace_back("kind", Text("provider"));
    domains.push_back(Obj(std::move(domain)));
  }

  CanonicalValue::Array bindings;
  if (cell.station_control_binding)
    bindings.push_back(Obj({{"control_binding_id", Text("station_io.controller")},
                            {"controllable_component_id", Text("station_io")}}));

  CanonicalValue::Array units{Obj({{"runtime_unit_id", Text("cell.ros")},
                                   {"runtime_profile_id", Text("manyforge.ros2_control_execution_runtime")},
                                   {"configuration", Obj({{"controller_profiles", Arr(std::move(profiles))},
                                                          {"gripper_target_configurations",
                                                           Arr(CanonicalValue::Array(cell.gripper_targets))}})}})};
  if (cell.duplicate_cell_unit) {
    const CanonicalValue copy = units.front();
    units.push_back(copy);
  }
  for (const auto &unit : cell.extra_units)
    units.push_back(unit);

  return Obj({{"schema_version", Text("manyforge.manager_graph_projection.v2")},
              {"source", Obj({{"available", Flag(true)},
                              {"freshness", Text(cell.source_freshness)},
                              {"known_gaps", Arr({})},
                              {"source_owner_id", Text("manager.test")}})},
              {"retained_bundle_id", Text(kBundle)},
              {"graph_revision", Text(kGraph)},
              {"cell_graph", Obj({{"graph_revision", Text(kGraph)},
                                  {"controllable_components", Arr(std::move(components))},
                                  {"control_domains", Arr(std::move(domains))},
                                  {"control_bindings", Arr(std::move(bindings))},
                                  {"runtime_units", Arr(std::move(units))}})},
              {"component_simulator_dependencies", Arr(std::move(simulators))}});
}

// --- The I/O provider and the controller profile (test_runtime.py 5869-5980). ---

// KEEP-AS-REFERENCE test_io_provider_target_needs_no_ros_controller_profile
// An I/O provider target (station_io, provider-only) needs no ROS controller
// profile and no simulator: its program is admitted on mock and Isaac lanes.
TEST(Ref8H03SimulatorDependency, AnIoProviderTargetNeedsNoControllerProfile) {
  for (const char *lane : {"mock", "isaac"}) {
    Cell cell;
    cell.arm_lane = lane;
    cell.other_lane = lane;
    EXPECT_EQ(DescribeProgram(IoProgram(), Graph(cell)).code, "described") << lane;
  }
}

// KEEP-AS-REFERENCE test_used_isaac_target_requires_but_cannot_supply_an_unconfigured_simulator_owner,
// to OD-427: an Isaac motion target with no simulator component in the
// Scenario is admitted (a target-bound Isaac component needs none;
// run_starter.cpp RequireSimulatorDependency).
TEST(Ref8H03SimulatorDependency, AUsedIsaacTargetWithoutAScenarioSimulatorIsAdmitted) {
  Cell cell;
  cell.arm_lane = "isaac";
  EXPECT_EQ(DescribeProgram(ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot")})), Graph(cell))
                .code,
            "described");
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// The mock controller target beside an I/O provider, with robot.other on Isaac,
// is admitted: only the arm target is judged, and it is mock.
TEST(Ref8H03SimulatorDependency, AMixedProgramAdmitsAMockControllerTargetBesideIoProvider) {
  Cell cell;
  cell.other_lane = "isaac";
  EXPECT_EQ(DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(cell)).code, "described");
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target,
// to OD-427: an Isaac arm target beside an I/O provider, with no Scenario
// simulator, is admitted; only simulator nodes need the simulator.
TEST(Ref8H03SimulatorDependency, AnIsaacArmTargetWithoutAScenarioSimulatorIsAdmitted) {
  Cell cell;
  cell.arm_lane = "isaac";
  EXPECT_EQ(DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(cell)).code, "described");
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target,
// to OD-427: the same for an Isaac other_arm target (robot.other).
TEST(Ref8H03SimulatorDependency, AnIsaacOtherArmTargetWithoutAScenarioSimulatorIsAdmitted) {
  Cell cell;
  cell.other_lane = "isaac";
  EXPECT_EQ(DescribeProgram(IoProgram({Motion("step.other", "robot.other")}), Graph(cell)).code, "described");
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// The controller target keeps its exact unique-profile requirement: without its
// profile row a mixed program is refused with the controller-profile reason.
TEST(Ref8H03SimulatorDependency, ANoUniqueProfileRefusesAMixedControllerTarget) {
  Cell arm;
  arm.dropped_profile = "lite6_robot";
  const Outcome arm_outcome = DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(arm));
  EXPECT_EQ(arm_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(arm_outcome, "lite6_robot");

  Cell other;
  other.dropped_profile = "robot.other";
  const Outcome other_outcome = DescribeProgram(IoProgram({Motion("step.other", "robot.other")}), Graph(other));
  EXPECT_EQ(other_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(other_outcome, "robot.other");
}

// KEEP-AS-REFERENCE test_io_exemption_follows_provider_domain_kind_not_role_or_node_name
// The exemption follows the provider control domain and its kind, not the
// node or the component's name: without a provider domain, or with a domain
// that carries no kind, station_io needs a controller profile it does not have.
TEST(Ref8H03SimulatorDependency, AnIoComponentWithoutAProviderDomainKindNeedsAControllerProfile) {
  Cell no_domain;
  no_domain.provider_domain = false;
  const Outcome without = DescribeProgram(IoProgram(), Graph(no_domain));
  EXPECT_EQ(without.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(without, "station_io");

  Cell no_kind;
  no_kind.provider_kind = false;
  const Outcome kindless = DescribeProgram(IoProgram(), Graph(no_kind));
  EXPECT_EQ(kindless.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(kindless, "station_io");
}

// KEEP-AS-REFERENCE test_io_provider_still_passes_exact_runtime_unit_checks
// The provider exemption skips only the controller profile: its runtime unit
// must still be exactly one current unit, with a runtime profile.
TEST(Ref8H03SimulatorDependency, AnIoProviderStillPassesTheExactRuntimeUnitChecks) {
  Cell missing;
  missing.station_unit_ids = {"missing.unit"};
  const Outcome missing_outcome = DescribeProgram(IoProgram(), Graph(missing));
  EXPECT_EQ(missing_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectNotCurrent(missing_outcome, "station_io");

  Cell duplicate;
  duplicate.duplicate_cell_unit = true;
  const Outcome duplicate_outcome = DescribeProgram(IoProgram(), Graph(duplicate));
  EXPECT_EQ(duplicate_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectNotCurrent(duplicate_outcome, "station_io");

  Cell profileless;
  profileless.station_unit_ids = {"io.unit"};
  profileless.extra_units.push_back(Obj({{"runtime_unit_id", Text("io.unit")},
                                         {"runtime_profile_id", Text("")},
                                         {"configuration", Obj({})}}));
  const Outcome profileless_outcome = DescribeProgram(IoProgram(), Graph(profileless));
  EXPECT_EQ(profileless_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectInvalid(profileless_outcome, "station_io", link::ProblemKind::missing);
}

// KEEP-AS-REFERENCE test_mixed_provider_and_controller_component_keeps_controller_profile_check
// A component that is both a provider and a controller (it owns a controller
// binding) is not provider-only: it keeps the controller profile check.
TEST(Ref8H03SimulatorDependency, AMixedProviderAndControllerComponentKeepsItsProfileCheck) {
  Cell without_profile;
  without_profile.station_control_binding = true;
  const Outcome refused = DescribeProgram(IoProgram(), Graph(without_profile));
  EXPECT_EQ(refused.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(refused, "station_io");

  Cell with_profile;
  with_profile.station_control_binding = true;
  with_profile.station_profile = true;
  EXPECT_EQ(DescribeProgram(IoProgram(), Graph(with_profile)).code, "described");
}

// KEEP-AS-REFERENCE test_motion_target_without_profile_still_refused_with_controller_profile_reason
// A motion target whose profile row names another component is refused with
// the controller-profile reason.
TEST(Ref8H03SimulatorDependency, AMotionTargetWithoutItsProfileIsRefusedWithTheProfileReason) {
  Cell cell;
  cell.arm_profile_component = "foreign.component";
  const Outcome outcome = DescribeProgram(ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot")})),
                                          Graph(cell));
  EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(outcome, "lite6_robot");
}

// KEEP-AS-REFERENCE test_simulation_dependency_skips_a_lane_free_pneumatic_tool
// A lane-free pneumatic tool (no-output, or I/O-mapped) on robot.other has no
// controller profile and no simulator row, and is skipped; a commanded tool
// still needs its controller profile.
TEST(Ref8H03SimulatorDependency, ALaneFreePneumaticToolNeedsNoControllerProfile) {
  Cell cell;
  cell.dropped_profile = "robot.other";
  cell.other_simulator_row = false;
  const CanonicalValue program = ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot"),
                                                                       Motion("step.other", "robot.other")}));

  // L2's gripper target row (L2GripperTargetConfiguration): the I/O mapping
  // is read as `pneumatic_io_present`.
  const CanonicalValue no_output =
      Obj({{"controllable_component_id", Text("robot.other")}, {"actuation_kind", Text("pneumatic")},
           {"output_mode", Text("none")}, {"pneumatic_io_present", Flag(false)}});
  const CanonicalValue io_mapped =
      Obj({{"controllable_component_id", Text("robot.other")}, {"actuation_kind", Text("pneumatic")},
           {"output_mode", Text("commanded")}, {"pneumatic_io_present", Flag(true)}});
  for (const CanonicalValue *tool : {&no_output, &io_mapped}) {
    cell.gripper_targets = {*tool};
    EXPECT_EQ(DescribeProgram(program, Graph(cell)).code, "described");
  }

  const CanonicalValue commanded =
      Obj({{"controllable_component_id", Text("robot.other")}, {"actuation_kind", Text("position_commanded")},
           {"output_mode", Text("commanded")}, {"pneumatic_io_present", Flag(false)}});
  cell.gripper_targets = {commanded};
  const Outcome refused = DescribeProgram(program, Graph(cell));
  EXPECT_EQ(refused.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(refused, "robot.other");
}

// KEEP-AS-REFERENCE test_run_start_admits_io_only_program_past_simulation_dependency
// Partial port (the Describe half): an I/O-only program and a real-lane motion
// pass the simulator dependency; a motion without its profile is refused with
// the controller-profile reason. The Applied admission reach is Build-time and
// is not asserted here.
TEST(Ref8H03SimulatorDependency, AnIoOnlyOrRealMotionProgramPassesTheSimulatorDependency) {
  EXPECT_EQ(DescribeProgram(IoProgram(), Graph(Cell{})).code, "described");

  Cell real;
  real.arm_lane = "real";
  real.other_lane = "real";
  EXPECT_EQ(DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot"), Motion("step.other", "robot.other")}),
                            Graph(real))
                .code,
            "described");

  Cell profileless;
  profileless.dropped_profile = "lite6_robot";
  const Outcome refused = DescribeProgram(ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot")})),
                                          Graph(profileless));
  EXPECT_EQ(refused.code, codes::kProgramRunAdmissionFailed);
  ExpectNoProfile(refused, "lite6_robot");
}

// KEEP-AS-REFERENCE test_mock_simulator_node_start_is_refused_before_claim_capture_or_host_start
// A simulator node on a mock cell (no Scenario simulator) is refused at
// Describe, before any claim, with the simulator reason; a motion beside it
// does not change that. (The step variant is also covered by
// RunStarterDescribe.ASimulatorNodeNeedsAnIsaacComponentOfTheAppliedCell.)
TEST(Ref8H03SimulatorDependency, AMockSimulatorNodeIsRefusedAtDescribe) {
  for (const char *node : {"simulation.reset", "simulation.set_entity_pose"}) {
    for (const bool with_target : {false, true}) {
      const CanonicalValue simulator = Node("simulation", node);
      const CanonicalValue tree = with_target
                                      ? Node("root", "sequence", {Motion("step.arm", "lite6_robot"), simulator})
                                      : simulator;
      const Outcome outcome = DescribeProgram(ProgramOf(tree), Graph(Cell{}));
      EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed) << node << " target " << with_target;
      EXPECT_EQ(outcome.failure.reason(), std::optional<ErrorReason>(ErrorReason::required_simulator_unavailable))
          << ErrorJson(outcome.failure);
    }
  }
}

// KEEP-AS-REFERENCE test_simulator_dependency_uses_exact_catalog_scope_capability_and_configured_owner
// The build catalog's scenario (OD-493: simulation.reset, owner
// simulator.control, cell_global simulator.control.reset): the node is a
// simulator dependency, judged against the applied cell and the configured
// simulator owner. OD-505 (73) R3: the reference's variants moved with their
// expectations. A cell-global capability the simulator does not declare (or
// an unregistered one) is refused where the catalog is built
// (manyforge_behavior/tests/test_od505_simulator_capabilities.py); another
// owner's node is no dependency and a target-bound requirement is judged per
// target (test_od505_catalog_sim.cpp, over synthetic entries).
TEST(Ref8H03SimulatorDependency, ASimulatorDependencyUsesTheExactCatalogScopeCapabilityAndOwner) {
  const CanonicalValue program = ProgramOf(Node("reset", "simulation.reset"));

  // Without the captured Manager graph a simulator node cannot be judged.
  const Outcome no_graph = DescribeProgram(program, std::nullopt);
  EXPECT_EQ(no_graph.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(no_graph.failure.reason(),
            std::optional<ErrorReason>(ErrorReason::simulation_dependency_graph_unavailable));

  // A mock cell with no Scenario simulator cannot supply it.
  const Outcome mock = DescribeProgram(program, Graph(Cell{}));
  EXPECT_EQ(mock.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(mock.failure.reason(), std::optional<ErrorReason>(ErrorReason::required_simulator_unavailable));

  // An Isaac cell with the Scenario's simulator component supplies it.
  Cell isaac;
  isaac.arm_lane = "isaac";
  isaac.other_lane = "isaac";
  isaac.scenario_simulator = true;
  const Outcome supplied = DescribeProgram(program, Graph(isaac));
  EXPECT_EQ(supplied.code, "described");
}

// KEEP-AS-REFERENCE test_context_bind_rechecks_current_source_and_unbinds_raw_owner
// Partial port: a stale captured Manager source refuses a target-bound
// simulator dependency. The runner rechecks at bind; the engine checks the
// captured source at Describe (run_starter.cpp:1357). The unbind half is not
// ported: the engine has no per-run bind port to unbind (its facts are pushed).
TEST(Ref8H03SimulatorDependency, AStaleManagerSourceRefusesATargetBoundSimulatorDependency) {
  Cell cell;
  cell.arm_lane = "isaac";
  cell.other_lane = "mock";
  cell.source_freshness = "stale";
  const Outcome outcome = DescribeProgram(ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot")})),
                                          Graph(cell));
  EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(outcome.failure.reason(),
            std::optional<ErrorReason>(ErrorReason::simulation_dependency_graph_unavailable));
}

}  // namespace
}  // namespace manyforge::program_engine::test
