// The Manager's `manager_status` / `manager_graph` reads (S1.10), from the
// Manager's own sections (OwnerRuntimeRoot). Ported from the manager-status
// rows of manyforge_headless_api/tests/test_app.py.

#include "manyforge_headless/applied_program_projection.hpp"
#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"

#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <string>
#include <utility>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;

CanonicalValue Payload(CanonicalValue canonical_empty,
                       const std::string &version = "manyforge.manager_source.v2",
                       std::optional<CanonicalValue> dependencies = std::nullopt) {
  Object active{{"canonical_empty", std::move(canonical_empty)},
                {"cell_graph", CanonicalValue(Object{{"cell_id", CanonicalValue("cell-a")}})},
                {"graph_revision", CanonicalValue("graph.1")},
                {"retained_bundle_id", CanonicalValue("bundle.1")}};
  if (dependencies.has_value())
    active.emplace_back("component_simulator_dependencies", std::move(*dependencies));
  return CanonicalValue(Object{{"active", CanonicalValue(std::move(active))},
                               {"api_version", CanonicalValue(version)}});
}

CanonicalValue Root(std::optional<CanonicalValue> manager) {
  std::array<std::optional<OwnedSectionValue>, 3> sections;
  if (manager.has_value())
    sections[0] = OwnedSectionValue{2U, 7, std::move(*manager)};
  return OwnerRuntimeRoot(5U, sections);
}

std::string Code(const CanonicalValue &root) {
  try {
    static_cast<void>(ManagerStatusProjection(root));
  } catch (const OperatorAlarmError &error) {
    return error.code();
  }
  return "ok";
}

TEST(ManagerStatusProjection, CarriesThePayloadAndItsFreshSource) {
  for (const bool empty : {false, true}) {
    const auto payload = Payload(CanonicalValue(empty));
    const auto status = ManagerStatusProjection(Root(payload));
    EXPECT_EQ(*status.find_object_member("status"), payload);
    const auto &source = *status.find_object_member("source");
    EXPECT_EQ(source.find_object_member("source_generation")->as_number(), 2.0);
    EXPECT_EQ(source.find_object_member("freshness")->as_string(), "fresh");
    EXPECT_EQ(source.find_object_member("source_owner_id")->as_string(), "manager");
  }
}

TEST(ManagerStatusProjection, RefusesTheWrongSource) {
  EXPECT_EQ(Code(Root(std::nullopt)), "manager_source_unavailable");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue(true), "manyforge.manager_source.v1"))),
            "manager_source_invalid");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue(nullptr)))), "manager_source_invalid");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue("true")))), "manager_source_invalid");
}

TEST(ManagerGraphProjection, PassesSimulatorDependenciesThrough) {
  const CanonicalValue rows(CanonicalValue::Array{CanonicalValue(Object{
      {"controllable_component_id", CanonicalValue("arm.isaac")},
      {"simulator", CanonicalValue("isaac")}})});
  const auto published = ManagerGraphProjection(Root(Payload(CanonicalValue(false), "manyforge.manager_source.v2", rows)));
  EXPECT_EQ(published.find_object_member("graph_revision")->as_string(), "graph.1");
  EXPECT_EQ(*published.find_object_member("component_simulator_dependencies"), rows);
  const auto plain = ManagerGraphProjection(Root(Payload(CanonicalValue(false))));
  EXPECT_EQ(plain.find_object_member("component_simulator_dependencies"), nullptr);
  EXPECT_EQ(*plain.find_object_member("source"),
            *ManagerStatusProjection(Root(Payload(CanonicalValue(false))))
                 .find_object_member("source"));
}

// --- L2RunStartValue: the run-start reads as L2 carries them (OD-470 (y),
//     S0e B3, OD-493) -------------------------------------------------------

CanonicalValue Text(const char *value) { return CanonicalValue(value); }

TEST(L2RunStartValue, AppliedProgramDropsNodeAndSceneMetadata) {
  const CanonicalValue child(Object{{"children", CanonicalValue(CanonicalValue::Array{})},
                                    {"metadata", Text("{\"note\":1}")},
                                    {"node_id", Text("leaf")}});
  const CanonicalValue tree(Object{{"children", CanonicalValue(CanonicalValue::Array{child})},
                                   {"metadata", Text("{}")},
                                   {"node_id", Text("root")}});
  const CanonicalValue scene_row(Object{{"metadata", Text("{}")},
                                        {"scene_resource_id", Text("box")}});
  const CanonicalValue value(Object{
      {"program", CanonicalValue(Object{{"api_version", Text("manyforge.program.v5")},
                                        {"scene", CanonicalValue(CanonicalValue::Array{scene_row})},
                                        {"tree", tree}})},
      {"program_revision", Text("rev")}});
  const auto l2 = L2RunStartValue("applied_program", value, "");
  const auto &program = *l2.find_object_member("program");
  const auto &root = *program.find_object_member("tree");
  EXPECT_EQ(root.find_object_member("metadata"), nullptr);
  const auto &leaf = root.find_object_member("children")->as_array().front();
  EXPECT_EQ(leaf.find_object_member("metadata"), nullptr);
  EXPECT_EQ(leaf.find_object_member("node_id")->as_string(), "leaf");
  const auto &row = program.find_object_member("scene")->as_array().front();
  EXPECT_EQ(row.find_object_member("metadata"), nullptr);
  EXPECT_EQ(row.find_object_member("scene_resource_id")->as_string(), "box");
  EXPECT_EQ(*l2.find_object_member("program_revision"), Text("rev"));
  // The one-shot socket's answer is the value as it is.
  EXPECT_EQ(L2RunStartValue("applied_selection", value, ""), value);
}

TEST(L2RunStartValue, ManagerGraphReducesTheRosUnitConfiguration) {
  const CanonicalValue gripper(Object{
      {"actuation_kind", Text("pneumatic")},
      {"command_target_id", Text("tool")},
      {"controllable_component_id", Text("gripper")},
      {"output_mode", Text("commanded")},
      {"pneumatic_io", CanonicalValue(Object{{"outputs", CanonicalValue(CanonicalValue::Array{})}})}});
  const CanonicalValue unwired(Object{
      {"actuation_kind", Text("position_commanded")},
      {"controllable_component_id", Text("hand")},
      {"output_mode", Text("commanded")},
      {"pneumatic_io", CanonicalValue(nullptr)}});
  const CanonicalValue ros(Object{
      {"configuration",
       CanonicalValue(Object{
           {"controller_profiles",
            CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                {"controllable_component_id", Text("arm")}, {"lane", Text("mock")}})})},
           {"execution_tick_hz", CanonicalValue(100.0)},
           {"gripper_target_configurations", CanonicalValue(CanonicalValue::Array{gripper, unwired})}})},
      {"runtime_profile_id", Text("manyforge.ros2_control_execution_runtime")},
      {"runtime_unit_id", Text("robot_cell.ros2_control_execution")}});
  const CanonicalValue other(Object{{"configuration", CanonicalValue(Object{{"x", Text("y")}})},
                                    {"runtime_profile_id", Text("manyforge.other_runtime")},
                                    {"runtime_unit_id", Text("other")}});
  const CanonicalValue value(Object{
      {"cell_graph", CanonicalValue(Object{{"cell_id", Text("cell-a")},
                                           {"runtime_units", CanonicalValue(CanonicalValue::Array{ros, other})}})},
      {"graph_revision", Text("graph.1")}});
  const auto l2 = L2RunStartValue("manager_graph", value, "");
  const auto &graph = *l2.find_object_member("cell_graph");
  EXPECT_EQ(*graph.find_object_member("cell_id"), Text("cell-a"));
  const auto &units = graph.find_object_member("runtime_units")->as_array();
  ASSERT_EQ(units.size(), 2U);
  const CanonicalValue expected(Object{
      {"controller_profiles",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(Object{{"controllable_component_id", Text("arm")}})})},
      {"gripper_target_configurations",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(Object{{"actuation_kind", Text("pneumatic")},
                                 {"controllable_component_id", Text("gripper")},
                                 {"output_mode", Text("commanded")},
                                 {"pneumatic_io_present", CanonicalValue(true)}}),
           CanonicalValue(Object{{"actuation_kind", Text("position_commanded")},
                                 {"controllable_component_id", Text("hand")},
                                 {"output_mode", Text("commanded")},
                                 {"pneumatic_io_present", CanonicalValue(false)}})})}});
  EXPECT_EQ(*units[0].find_object_member("configuration"), expected);
  // Another profile's unit carries no configuration on L2.
  EXPECT_EQ(units[1].find_object_member("configuration"), nullptr);
  EXPECT_EQ(*units[1].find_object_member("runtime_unit_id"), Text("other"));
}

TEST(L2RunStartValue, ManagerStatusKeepsTheFourActiveMembers) {
  const auto status = ManagerStatusProjection(Root(Payload(CanonicalValue(false))));
  const auto l2 = L2RunStartValue("manager_status", status, "");
  EXPECT_EQ(*l2.find_object_member("source"), *status.find_object_member("source"));
  EXPECT_EQ(*l2.find_object_member("schema_version"), *status.find_object_member("schema_version"));
  const CanonicalValue expected(Object{
      {"active", CanonicalValue(Object{{"canonical_empty", CanonicalValue(false)},
                                       {"graph_revision", Text("graph.1")},
                                       {"retained_bundle_id", Text("bundle.1")}})}});
  EXPECT_EQ(*l2.find_object_member("status"), expected);
}

TEST(L2RunStartValue, NodeEnvironmentCarriesNoCatalogOrManifest) {
  const CanonicalValue value(Object{{"catalog", CanonicalValue(Object{})},
                                    {"catalog_digest", Text("d")},
                                    {"catalog_id", Text("c")},
                                    {"manifest", CanonicalValue(Object{})},
                                    {"retained_bundle_id", Text("b")}});
  const auto l2 = L2RunStartValue("node_environment", value, "sha256:installed");
  EXPECT_EQ(l2.find_object_member("catalog"), nullptr);
  EXPECT_EQ(l2.find_object_member("manifest"), nullptr);
  EXPECT_EQ(*l2.find_object_member("catalog_digest"), Text("d"));
  EXPECT_EQ(*l2.find_object_member("catalog_id"), Text("c"));
  EXPECT_EQ(*l2.find_object_member("retained_bundle_id"), Text("b"));
}

// The engine's palette check reads the installed environment on L2
// (cycle_owner.cpp NodeAvailabilityStale): without it every start failed
// `program_node_availability_stale`. Members stay in canonical order.
TEST(L2RunStartValue, NodeEnvironmentCarriesTheInstalledEnvironmentDigest) {
  const CanonicalValue value(Object{{"catalog_digest", Text("d")},
                                    {"environment_digest", Text("sha256:active")},
                                    {"retained_bundle_id", Text("b")}});
  const auto l2 = L2RunStartValue("node_environment", value, "sha256:installed");
  const CanonicalValue expected(Object{{"catalog_digest", Text("d")},
                                       {"environment_digest", Text("sha256:active")},
                                       {"installed_environment_digest", Text("sha256:installed")},
                                       {"retained_bundle_id", Text("b")}});
  EXPECT_EQ(l2, expected);
}

}  // namespace
}  // namespace manyforge::headless
