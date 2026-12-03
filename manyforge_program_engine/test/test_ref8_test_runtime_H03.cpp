// S2.8 Round H, batch H03: the simulator-dependency cases of the runner's
// tests/test_runtime.py (pre-triage rows 25-36). The runner's requirement
// helper (`_simulation_context_requirement`) is the engine's
// RequireSimulatorDependency (run_starter.cpp), answered per Manager graph.
// These tests drive ProgramRunStarter::Describe with a captured Manager graph
// and Program Binding. Where the engine differs from the runner's expectation,
// the runner's expectation is kept and the test is the divergence record
// (see S2.8-HANDOFF report for H03).

#include "node_action_test_support.hpp"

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

/// The refusal text of a simulator the runner cannot supply (runtime.py).
const std::string kUnavailable =
    "Cannot start Program: required simulator is unavailable for the applied cell or configured owner";
/// The runner's controller-profile refusal (`_simulation_lane_required`).
const std::string kNoProfile = "no unique ROS controller profile";

[[nodiscard]] CanonicalValue Requirement(const char *capability, const char *scope,
                                         const char *target_parameter = nullptr) {
  Object row{{"capability_id", Text(capability)}, {"scope", Text(scope)}};
  if (target_parameter != nullptr)
    row.emplace_back("target_parameter", Text(target_parameter));
  return Obj(std::move(row));
}

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api,
                                   CanonicalValue::Array requirements = {}) {
  Object entry{{"id", Text(id)},
               {"parameters", Arr({})},
               {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(false)},
                                  {"owner_api", Text(owner_api)}})}};
  if (!requirements.empty())
    entry.emplace_back("required_capabilities", Arr(std::move(requirements)));
  return Obj(std::move(entry));
}

/// The simulation.reset entry with the requirement a test varies.
[[nodiscard]] CanonicalValue ResetEntry(const char *owner_api, const char *capability, const char *scope,
                                        const char *target_parameter = nullptr) {
  return Entry("simulation.reset", owner_api, {Requirement(capability, scope, target_parameter)});
}

/// The node catalog the tests author (the engine reads `entries` only).
[[nodiscard]] CanonicalValue Catalog(const CanonicalValue &reset) {
  CanonicalValue::Array entries{
      Entry("sequence", "orchestration.control_flow"),
      Entry("motion.move_to_joint_target", "kernel.operation",
            {Requirement("execution.trajectory.execute", "target_binding", "target")})};
  const auto io = [](const char *id, const char *capability) {
    return Entry(id, "kernel.command_target", {Requirement(capability, "target_binding", "signal")});
  };
  entries.push_back(io("io.set_output", "io.gpio.set_output"));
  entries.push_back(io("io.get_input", "io.gpio.read_input"));
  entries.push_back(io("io.check_input", "io.gpio.read_input"));
  entries.push_back(io("io.wait_for_input", "io.gpio.read_input"));
  entries.push_back(reset);
  entries.push_back(Entry("simulation.step", "simulator.control", {Requirement("simulator.control.step", "cell_global")}));
  entries.push_back(Entry("simulation.set_entity_pose", "simulator.control",
                          {Requirement("simulator.entity_state.set", "cell_global")}));
  return Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"entries", Arr(std::move(entries))}});
}

[[nodiscard]] CanonicalValue DefaultReset() {
  return ResetEntry("simulator.control", "simulator.control.reset", "cell_global");
}

[[nodiscard]] CanonicalValue DefaultCatalog() { return Catalog(DefaultReset()); }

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
/// the station's signal (the runner's `_simulation_lane_fixture`).
[[nodiscard]] Object Binding(const CanonicalValue &program) {
  return {{"graph_revision", Text(kGraph)},
          {"node_environment", Obj({{"catalog_digest", Text(kEnvironment)},
                                    {"catalog_id", Text("manyforge_builtin")},
                                    {"content_version", Text("5.1.0")},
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

[[nodiscard]] Object Applied(const CanonicalValue &program, const std::optional<CanonicalValue> &manager_graph) {
  Object applied{{"assistant_mode", Text("optional")},
                 {"assistant_projection", CanonicalValue()},
                 {"graph_revision", Text(kGraph)},
                 {"node_environment_digest", Text(kEnvironment)},
                 {"owner_identities",
                  Arr({Obj({{"application_start_id", Text(kStart)}, {"role", Text("manager")}}),
                       Obj({{"application_start_id", Text(kStart)}, {"role", Text("headless_projection")}})})},
                 {"program", program},
                 {"program_binding", Obj(Binding(program))},
                 {"program_binding_id", Text(kBinding)},
                 {"program_revision", Text(kRevision)},
                 {"project_path", Text("/projects/cell")},
                 {"retained_bundle_id", Text(kBundle)},
                 {"scenario_id", Text("cell")},
                 {"source", Obj({{"record_digest", Text(kRecord)}, {"source_generation", Num(4)}})},
                 {"source_document_digest", Text(kDocument)}};
  if (manager_graph.has_value())
    applied.emplace_back("manager_graph", *manager_graph);
  return applied;
}

[[nodiscard]] Object Environment(const CanonicalValue &catalog) {
  return {{"catalog", catalog}, {"catalog_id", Text("manyforge_builtin")}, {"content_version", Text("5.1.0")}};
}

[[nodiscard]] Object Members() {
  return {{"scenario_id", Text("cell")}, {"source_document_digest", Text(kDocument)}};
}

/// Describe's answer: "described" when the Program is admitted, else the
/// refusal's code and text.
struct Outcome {
  std::string code;
  std::string message;
};

[[nodiscard]] Outcome DescribeProgram(const CanonicalValue &program,
                                      const std::optional<CanonicalValue> &manager_graph = std::nullopt,
                                      const CanonicalValue &catalog = DefaultCatalog()) {
  ProgramRunStarter starter(RunStarterConfig{kStart, nullptr});
  auto described = starter.Describe(5U, Members(), Applied(program, manager_graph), Environment(catalog));
  if (const auto *refused = std::get_if<TypedError>(&described))
    return Outcome{refused->code, refused->message};
  return Outcome{"described", {}};
}

void ExpectMessage(const Outcome &outcome, const std::string &needle) {
  EXPECT_NE(outcome.message.find(needle), std::string::npos) << outcome.message;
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
      profiles.push_back(Obj({{"controllable_component_id", Text(profile)}, {"lane", Text(lane)}}));
    if (component != "robot.other" || cell.other_simulator_row)
      simulators.push_back(SimulatorRow(component, lane));
  }
  if (cell.station_profile) {
    profiles.push_back(Obj({{"controllable_component_id", Text("station_io")}, {"lane", Text("mock")}}));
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

// KEEP-AS-REFERENCE test_used_isaac_target_requires_but_cannot_supply_an_unconfigured_simulator_owner
// ENGINE DIVERGENCE: an Isaac motion target with no configured simulator owner
// is refused by the runner (required, unavailable). The engine admits it: a
// target-bound Isaac component needs no simulator component (OD-427,
// run_starter.cpp:1584-1586 discards `required`).
// DX 2026-11-27: disabled, changed by OD-427: rewrite to admitted (ledger H03).
TEST(Ref8H03SimulatorDependency, DISABLED_AUsedIsaacTargetWithoutAConfiguredSimulatorOwnerIsUnavailable) {
  Cell cell;
  cell.arm_lane = "isaac";
  const Outcome outcome = DescribeProgram(ProgramOf(Node("root", "sequence", {Motion("step.arm", "lite6_robot")})),
                                          Graph(cell));
  EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(outcome.message, kUnavailable);
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// The mock controller target beside an I/O provider, with robot.other on Isaac,
// is admitted: only the arm target is judged, and it is mock.
TEST(Ref8H03SimulatorDependency, AMixedProgramAdmitsAMockControllerTargetBesideIoProvider) {
  Cell cell;
  cell.other_lane = "isaac";
  EXPECT_EQ(DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(cell)).code, "described");
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// ENGINE DIVERGENCE: an Isaac arm target with no Scenario simulator is refused
// by the runner (required, unavailable). The engine computes `required` and
// discards it (run_starter.cpp:1586, OD-427); only simulator nodes are refused
// (run_starter.cpp:1468).
// DX 2026-11-27: disabled, changed by OD-427: rewrite to admitted (ledger H03).
TEST(Ref8H03SimulatorDependency, DISABLED_AnIsaacArmTargetWithoutAScenarioSimulatorIsUnavailable) {
  Cell cell;
  cell.arm_lane = "isaac";
  const Outcome outcome = DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(cell));
  EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(outcome.message, kUnavailable);
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// ENGINE DIVERGENCE: the same for an Isaac other_arm target (robot.other).
// DX 2026-11-27: disabled, changed by OD-427: rewrite to admitted (ledger H03).
TEST(Ref8H03SimulatorDependency, DISABLED_AnIsaacOtherArmTargetWithoutAScenarioSimulatorIsUnavailable) {
  Cell cell;
  cell.other_lane = "isaac";
  const Outcome outcome = DescribeProgram(IoProgram({Motion("step.other", "robot.other")}), Graph(cell));
  EXPECT_EQ(outcome.code, codes::kProgramRunAdmissionFailed);
  EXPECT_EQ(outcome.message, kUnavailable);
}

// KEEP-AS-REFERENCE test_mixed_motion_and_io_program_selects_only_the_controller_target
// The controller target keeps its exact unique-profile requirement: without its
// profile row a mixed program is refused with the controller-profile reason.
TEST(Ref8H03SimulatorDependency, ANoUniqueProfileRefusesAMixedControllerTarget) {
  Cell arm;
  arm.dropped_profile = "lite6_robot";
  const Outcome arm_outcome = DescribeProgram(IoProgram({Motion("step.arm", "lite6_robot")}), Graph(arm));
  EXPECT_EQ(arm_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(arm_outcome, kNoProfile);

  Cell other;
  other.dropped_profile = "robot.other";
  const Outcome other_outcome = DescribeProgram(IoProgram({Motion("step.other", "robot.other")}), Graph(other));
  EXPECT_EQ(other_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(other_outcome, kNoProfile);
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
  ExpectMessage(without, kNoProfile);

  Cell no_kind;
  no_kind.provider_kind = false;
  const Outcome kindless = DescribeProgram(IoProgram(), Graph(no_kind));
  EXPECT_EQ(kindless.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(kindless, kNoProfile);
}

// KEEP-AS-REFERENCE test_io_provider_still_passes_exact_runtime_unit_checks
// The provider exemption skips only the controller profile: its runtime unit
// must still be exactly one current unit, with a runtime profile.
TEST(Ref8H03SimulatorDependency, AnIoProviderStillPassesTheExactRuntimeUnitChecks) {
  Cell missing;
  missing.station_unit_ids = {"missing.unit"};
  const Outcome missing_outcome = DescribeProgram(IoProgram(), Graph(missing));
  EXPECT_EQ(missing_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(missing_outcome, "runtime is not current");

  Cell duplicate;
  duplicate.duplicate_cell_unit = true;
  const Outcome duplicate_outcome = DescribeProgram(IoProgram(), Graph(duplicate));
  EXPECT_EQ(duplicate_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(duplicate_outcome, "runtime is not current");

  Cell profileless;
  profileless.station_unit_ids = {"io.unit"};
  profileless.extra_units.push_back(Obj({{"runtime_unit_id", Text("io.unit")},
                                         {"runtime_profile_id", Text("")},
                                         {"configuration", Obj({})}}));
  const Outcome profileless_outcome = DescribeProgram(IoProgram(), Graph(profileless));
  EXPECT_EQ(profileless_outcome.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(profileless_outcome, "no runtime profile");
}

// KEEP-AS-REFERENCE test_mixed_provider_and_controller_component_keeps_controller_profile_check
// A component that is both a provider and a controller (it owns a controller
// binding) is not provider-only: it keeps the controller profile check.
TEST(Ref8H03SimulatorDependency, AMixedProviderAndControllerComponentKeepsItsProfileCheck) {
  Cell without_profile;
  without_profile.station_control_binding = true;
  const Outcome refused = DescribeProgram(IoProgram(), Graph(without_profile));
  EXPECT_EQ(refused.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(refused, kNoProfile);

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
  ExpectMessage(outcome, kNoProfile);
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

  const CanonicalValue no_output =
      Obj({{"controllable_component_id", Text("robot.other")}, {"command_target_id", Text("gripper")},
           {"actuation_kind", Text("pneumatic")}, {"output_mode", Text("none")}});
  const CanonicalValue io_mapped =
      Obj({{"controllable_component_id", Text("robot.other")}, {"command_target_id", Text("gripper")},
           {"actuation_kind", Text("pneumatic")}, {"output_mode", Text("commanded")},
           {"pneumatic_io", Obj({{"inputs", Obj({})}, {"outputs", Arr({})}})}});
  for (const CanonicalValue *tool : {&no_output, &io_mapped}) {
    cell.gripper_targets = {*tool};
    EXPECT_EQ(DescribeProgram(program, Graph(cell)).code, "described");
  }

  const CanonicalValue commanded =
      Obj({{"controllable_component_id", Text("robot.other")}, {"command_target_id", Text("gripper")},
           {"actuation_kind", Text("position_commanded")}, {"output_mode", Text("commanded")}});
  cell.gripper_targets = {commanded};
  const Outcome refused = DescribeProgram(program, Graph(cell));
  EXPECT_EQ(refused.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(refused, kNoProfile);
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
  ExpectMessage(refused, kNoProfile);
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
      ExpectMessage(outcome, "simulator");
    }
  }
}

// KEEP-AS-REFERENCE test_simulator_dependency_uses_exact_catalog_scope_capability_and_configured_owner
// The dependency follows the catalog entry's owner, scope and capability: a
// simulation node whose owner is not the simulator is no dependency; a
// cell-global capability the simulator does not declare is refused; a
// target-bound simulator capability is judged per target.
TEST(Ref8H03SimulatorDependency, ASimulatorDependencyUsesTheExactCatalogScopeCapabilityAndOwner) {
  const CanonicalValue program =
      ProgramOf(Node("reset", "simulation.reset", {}, {{"target", TargetRef("lite6_robot", "arm")}}));

  const Outcome not_simulator = DescribeProgram(
      program, std::nullopt,
      Catalog(ResetEntry("kernel.command_target", "simulator.control.reset", "cell_global")));
  EXPECT_EQ(not_simulator.code, "described");

  const Outcome unrelated = DescribeProgram(
      program, Graph(Cell{}),
      Catalog(ResetEntry("simulator.control", "unrelated.global.capability", "cell_global")));
  EXPECT_EQ(unrelated.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(unrelated, "capability");

  const Outcome future = DescribeProgram(
      program, Graph(Cell{}),
      Catalog(ResetEntry("simulator.control", "simulator.control.future", "cell_global")));
  EXPECT_EQ(future.code, codes::kProgramRunAdmissionFailed);
  ExpectMessage(future, "capability");

  EXPECT_EQ(DescribeProgram(program, Graph(Cell{}),
                            Catalog(ResetEntry("simulator.control", "simulator.control.reset", "target_binding",
                                               "target")))
                .code,
            "described");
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
  EXPECT_EQ(outcome.message, "Program simulation dependency has no fresh captured Manager graph");
}

}  // namespace
}  // namespace manyforge::program_engine::test
