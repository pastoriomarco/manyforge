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

}  // namespace
}  // namespace manyforge::headless
