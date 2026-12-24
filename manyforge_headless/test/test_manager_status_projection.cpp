// The Manager's `manager_status` / `manager_graph` reads (S1.10), from the
// Manager's own sections (OwnerRuntimeRoot). Ported from the manager-status
// rows of manyforge_headless_api/tests/test_app.py.

#include "manyforge_headless/applied_program_projection.hpp"
#include "manyforge_headless/operator_alarm_owner.hpp"
#include "manyforge_headless/runtime_snapshot.hpp"

#include <manyforge_link_schema/document_converter.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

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
                       const std::string &version = "manyforge.manager_source.v3",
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

// OD-497 (20) M1: the source members the run-start reads report for the
// Manager's own value are OwnerRuntimeRoot's, without copying the value.
TEST(OwnerManagerSectionSource, IsTheOwnRootsManagerSectionWithoutItsPayload) {
  const auto payload = Payload(CanonicalValue(false));
  for (const std::uint64_t generation : {1U, 2U, 9U}) {
    std::array<std::optional<OwnedSectionValue>, 3> sections;
    sections[0] = OwnedSectionValue{generation, 7, payload};
    const auto root = OwnerRuntimeRoot(generation, sections);
    const auto &expected =
        *root.find_object_member("sections")->find_object_member("manager");
    const auto source = OwnerManagerSectionSource(generation, 7, payload);
    ASSERT_EQ(source.as_object().size(), expected.as_object().size());
    for (const auto &[name, value] : expected.as_object()) {
      if (name == "payload") continue;
      ASSERT_NE(source.find_object_member(name), nullptr) << name;
      EXPECT_EQ(*source.find_object_member(name), value) << name;
    }
  }
}

TEST(ManagerStatusProjection, RefusesTheWrongSource) {
  EXPECT_EQ(Code(Root(std::nullopt)), "manager_source_unavailable");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue(true), "manyforge.manager_source.v2"))),
            "manager_source_invalid");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue(nullptr)))), "manager_source_invalid");
  EXPECT_EQ(Code(Root(Payload(CanonicalValue("true")))), "manager_source_invalid");
}

TEST(ManagerGraphProjection, PassesSimulatorDependenciesThrough) {
  const CanonicalValue rows(CanonicalValue::Array{CanonicalValue(Object{
      {"controllable_component_id", CanonicalValue("arm.isaac")},
      {"simulator", CanonicalValue("isaac")}})});
  const auto published = ManagerGraphProjection(Root(Payload(CanonicalValue(false), "manyforge.manager_source.v3", rows)));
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

/// `value` as the Manager sends a run-start read on L2 (`{read, value}`,
/// CommandReply::Send) through the link's strict reader; its refusal's
/// account when refused.
std::string RefusedOnL2(const std::string_view read, const CanonicalValue &value) {
  link::Encoder encoder(link::catalog::kL2FrameAnswerBytes, link::catalog::kL2FrameAnswerOffsets, false);
  const CanonicalValue answer(Object{{"read", CanonicalValue(std::string(read))},
                                     {"value", L2RunStartValue(read, value, "sha256:installed")}});
  const auto frame = link::document::EncodeL2Result(encoder, 1U, "manager", read, answer);
  return frame.ok() ? std::string() : frame.refusal.path;
}

/// AppliedProgramProjection::Status without artifacts: `message` beside the
/// typed outcome, as the one-shot socket's REST readers take it.
CanonicalValue AppliedStatusValue(CanonicalValue message, CanonicalValue non_executable,
                                  CanonicalValue program) {
  return CanonicalValue(Object{
      {"deployment_revision", Text("deployment.1")},
      {"executable", CanonicalValue(false)},
      {"graph_revision", Text("graph.1")},
      {"message", std::move(message)},
      {"non_executable", std::move(non_executable)},
      {"program", std::move(program)},
      {"program_binding_id", CanonicalValue(nullptr)},
      {"program_revision", CanonicalValue(nullptr)},
      {"record_digest", Text("sha256:record")},
      {"retained_bundle_id", Text("bundle.1")},
      {"origin", CanonicalValue(Object{{"kind", Text("scenario")},
                                       {"project_path", Text("project")},
                                       {"scenario_id", Text("scenario")},
                                       {"source_document_digest", Text("sha256:document")}})},
      {"schema_version", CanonicalValue(std::string(kAppliedProgramStatusSchemaVersion))}});
}

// The empty-scene clear of a Load reads applied_status on L2: the leftover
// `message` member was refused by the strict reader, the Manager answered
// `manager_command_rejected`, and every such Load ended `scene_clear_unknown`.
// L2 carries no `message` (OD-516 (3.7)); the one-shot answer keeps it.
TEST(L2RunStartValue, AppliedStatusWithoutAProgramPassesTheStrictReader) {
  const auto value = AppliedStatusValue(Text("No Program is selected"), CanonicalValue(nullptr),
                                        CanonicalValue(nullptr));
  EXPECT_EQ(RefusedOnL2("applied_status", value), "");
  EXPECT_EQ(L2RunStartValue("applied_status", value, "").find_object_member("message"), nullptr);
  EXPECT_NE(value.find_object_member("message"), nullptr);
}

TEST(L2RunStartValue, AppliedStatusOfANonExecutableProgramPassesTheStrictReader) {
  const CanonicalValue target(Object{{"detail", Text("no gripper")},
                                     {"reason", Text("component_missing")},
                                     {"target", CanonicalValue(Object{{"command_target_id", Text("tool")},
                                                                      {"component_id", Text("gripper")}})}});
  const CanonicalValue outcome(Object{
      {"affected_execution_groups", CanonicalValue(CanonicalValue::Array{})},
      {"affected_nodes", CanonicalValue(CanonicalValue::Array{Text("grip.1")})},
      {"api_version", Text("manyforge.program-binding-outcome.v2")},
      {"graph_revision", Text("graph.1")},
      {"program_revision", Text("rev")},
      {"retained_bundle_id", Text("bundle.1")},
      {"unresolved_targets", CanonicalValue(CanonicalValue::Array{target})}});
  auto value = AppliedStatusValue(Text("The Program can't run: a target is missing"), outcome, Text("rev"));
  EXPECT_EQ(RefusedOnL2("applied_status", value), "");
}

// A read L2 carries unchanged, through the same reader.
TEST(L2RunStartValue, RunReadinessPassesTheStrictReader) {
  const CanonicalValue readiness(Object{{"blocked_reasons", CanonicalValue(CanonicalValue::Array{})},
                                        {"can_execute", CanonicalValue(true)},
                                        {"can_resume", CanonicalValue(false)},
                                        {"motion_clear", CanonicalValue(true)}});
  EXPECT_EQ(RefusedOnL2("run_readiness", readiness), "");
}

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
           CanonicalValue(Object{{"controllable_component_id", Text("arm")}})})}});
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

// RunReadiness already is l2.fbs RunReadiness (typed reasons, no `message`,
// OD-516 (3.2)): L2 carries it unchanged, the typed cause included.
TEST(L2RunStartValue, RunReadinessIsCarriedUnchanged) {
  const CanonicalValue cause(Object{{"code", Text("stopped_by_estop")},
                                    {"details", CanonicalValue(Object{})},
                                    {"producer", Text("component_manager")}});
  const CanonicalValue reason(Object{{"component_id", Text("robot")},
                                     {"cause", cause},
                                     {"code", Text("component_unhealthy")}});
  const CanonicalValue value(Object{
      {"blocked_reasons", CanonicalValue(CanonicalValue::Array{reason})},
      {"can_execute", CanonicalValue(false)},
      {"can_resume", CanonicalValue(false)},
      {"motion_clear", CanonicalValue(false)}});
  EXPECT_EQ(L2RunStartValue("run_readiness", value, ""), value);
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
