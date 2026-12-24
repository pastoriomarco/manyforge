// S2.7: per-node execution availability (node_availability.py
// `project_node_execution_availability`, executable_node_resolver.py's
// owner ports).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/node_availability.hpp"

#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_link_schema/p1_reply_generated.h>

#include <set>
#include <string_view>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The build's own catalog (OD-493: the catalog is no longer carried on L2).
[[nodiscard]] const CatalogParameterRules &Rules() { return CatalogParameterRules::Build(); }

/// One registry row as the Manager projects it with no binding selected.
[[nodiscard]] CanonicalValue Row(const char *node_id, const bool qualified = true, const char *deferred = nullptr) {
  CanonicalValue::Array reasons{Text("program_binding_unselected")};
  if (deferred != nullptr)
    reasons.push_back(Text(deferred));
  return Obj({{"node_id", Text(node_id)}, {"engine_id", Text("program_engine")},
              {"implementation_id", Text(std::string(node_id) + "_v1")},
              {"executable_package_id", Text("manyforge_builtin")},
              {"adapter_build_qualified", Flag(qualified)}, {"authoring_available", Flag(true)},
              {"binding_available", Flag(false)}, {"execution_available", Flag(false)},
              {"implementation_identity_resolved", Flag(true)}, {"owner_health_available", Flag(true)},
              {"reason_codes", Arr(std::move(reasons))}});
}

/// The Manager's typed node environment (NodeEnvironmentProjection) with
/// these rows; owns its buffer.
class NodeEnvironment {
 public:
  explicit NodeEnvironment(CanonicalValue::Array rows) {
    namespace jv = link::json_view;
    const CanonicalValue json = Obj(
        {{"availability", Obj({{"binding_context", Text("unselected")},
                               {"execution_available", Flag(false)},
                               {"implementations", Arr(std::move(rows))},
                               {"manager_runtime_converged", Flag(true)},
                               {"portable_authoring_available", Flag(true)},
                               {"reason_codes", Arr({Text("program_binding_unselected")})}})},
         {"capability_offers", Arr({})},
         {"catalog_digest", Text(std::string(params::kCatalogDigest))},
         {"catalog_id", Text(std::string(params::kCatalogId))},
         {"content_version", Text(std::string(params::kContentVersion))},
         {"environment_digest", Text("sha256:env")},
         {"graph_revision", Text("graph-1")},
         {"package_environment", Obj({{"catalog_digest", Text(std::string(params::kCatalogDigest))},
                                      {"catalog_id", Text(std::string(params::kCatalogId))},
                                      {"content_version", Text(std::string(params::kContentVersion))},
                                      {"environment_digest", Text("sha256:env")}})},
         {"retained_bundle_id", Text("bundle-1")},
         {"schema_version", Text("manyforge.node_environment_projection.v1")},
         {"source", Obj({{"available", Flag(true)},
                         {"freshness", Text("fresh")},
                         {"known_gaps", Arr({})},
                         {"projection_generation", Int(1)},
                         {"receiver_age_ns", CanonicalValue()},
                         {"selection_projection_generation", Int(1)},
                         {"selection_source_content_digest", Text("sha256:selection")},
                         {"selection_source_generation", Int(1)},
                         {"selection_source_owner_id", Text("manager")},
                         {"source_content_digest", Text("sha256:source")},
                         {"source_generation", Int(1)},
                         {"source_owner_id", Text("manager")},
                         {"source_owner_kind", Text("manager")}})}});
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(flatbuffers::Offset<link::NodeEnvironmentProjection>(
        jv::FromJson(builder, jv::TableIndex("NodeEnvironmentProjection"), json).o));
    bytes_.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
  }
  operator const link::NodeEnvironmentProjection &() const {  // NOLINT(google-explicit-constructor)
    return *flatbuffers::GetRoot<link::NodeEnvironmentProjection>(bytes_.data());
  }

 private:
  std::vector<std::uint8_t> bytes_;
};

[[nodiscard]] NodeEnvironment Environment() {
  return NodeEnvironment({Row("sequence"), Row("motion.move_to_pose"), Row("io.wait_for_input"),
                          Row("assistant.query_model"), Row("operator.request_choice")});
}

TEST(NodeAvailability, OwnerPortsAreTheResolversTables) {
  EXPECT_EQ(NodeOwnerPort("motion.move_to_pose", "kernel.operation"), std::optional<std::string>("kernel_operations"));
  EXPECT_EQ(NodeOwnerPort("io.wait_for_input", "kernel.command_target"), std::optional<std::string>("io_watches"));
  EXPECT_EQ(NodeOwnerPort("gripper.command_position", "kernel.command_target"),
            std::optional<std::string>("kernel_operations"));
  EXPECT_EQ(NodeOwnerPort("rules.set_active", "kernel.rules"), std::optional<std::string>("io_signals"));
  EXPECT_EQ(NodeOwnerPort("operator.request_choice", "orchestration.operator"), std::nullopt);
  EXPECT_EQ(NodeOwnerPort("logic.set_value", "orchestration.blackboard"), std::nullopt);
  EXPECT_EQ(NodeOwnerPorts(Environment(), Rules()),
            (std::vector<std::string>{"assistant_requests", "io_watches", "kernel_operations"}));
}

TEST(NodeAvailability, EachRowJoinsItsAdapterBindingAndOwnerHealth) {
  const std::map<std::string, AvailabilityFact, std::less<>> owners{
      {"assistant_requests", {false, {"program_runtime_owner_unavailable"}}},
      {"io_watches", {true, {}}},
      {"kernel_operations", {true, {}}}};
  auto projected = ProjectNodeAvailability(Environment(), Rules(), "sha256:binding", owners,
                                           {"motion.move_to_pose", "sequence"});
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(projected));
  const Object &value = std::get<CanonicalValue>(projected).as_object();
  EXPECT_EQ(Member(value, "schema_version"), Text("manyforge.node_execution_availability.v2"));
  EXPECT_EQ(Member(value, "execution_available"), Flag(true));
  EXPECT_EQ(Member(value, "reason_codes"), Arr({}));
  const auto &rows = Member(value, "implementations").as_array();
  ASSERT_EQ(rows.size(), 5U);
  EXPECT_EQ(Member(rows[0].as_object(), "node_id"), Text("assistant.query_model"));  // row order
  EXPECT_EQ(Member(rows[0].as_object(), "execution_available"), Flag(false));
  EXPECT_EQ(Member(rows[0].as_object(), "reason_codes"), Arr({Text("program_runtime_owner_unavailable")}));
  EXPECT_TRUE(Member(rows[3].as_object(), "owner_port_name").is_null());  // operator.request_choice
  // A required node whose owner is unavailable makes the whole unavailable.
  auto with_model = ProjectNodeAvailability(Environment(), Rules(), "sha256:binding", owners,
                                            {"assistant.query_model", "sequence"});
  const Object &unavailable = std::get<CanonicalValue>(with_model).as_object();
  EXPECT_EQ(Member(unavailable, "execution_available"), Flag(false));
  EXPECT_EQ(Member(unavailable, "reason_codes"), Arr({Text("program_runtime_owner_unavailable")}));
  // The facts must name exactly the rows' ports.
  auto missing = ProjectNodeAvailability(Environment(), Rules(), "sha256:binding", {}, {"sequence"});
  EXPECT_TRUE(std::holds_alternative<TypedError>(missing));
}

// Spec 410 §4.12 (OD-459): the perception nodes use the execution host's
// port `perception_parts`; it is available when the host serves the Applied
// Program (run_starter.cpp NodeAvailability), unavailable otherwise.
TEST(NodeAvailability, ThePerceptionNodesUseTheHostsPerceptionPort) {
  for (const char *node : {"perception.observe_parts", "perception.select_next_part", "perception.mark_part_failed"}) {
    EXPECT_EQ(NodeOwnerPort(node, "perception.part_list"), std::optional<std::string>("perception_parts")) << node;
  }
  const NodeEnvironment environment(
      {Row("sequence"), Row("perception.observe_parts"), Row("perception.select_next_part")});
  EXPECT_EQ(NodeOwnerPorts(environment, Rules()), (std::vector<std::string>{"perception_parts"}));
  const std::map<std::string, AvailabilityFact, std::less<>> down{
      {"perception_parts", {false, {"program_execution_owner_unavailable"}}}};
  auto projected = ProjectNodeAvailability(environment, Rules(), "sha256:binding", down,
                                           {"perception.observe_parts", "sequence"});
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(projected));
  const Object &value = std::get<CanonicalValue>(projected).as_object();
  EXPECT_EQ(Member(value, "execution_available"), Flag(false));
  EXPECT_EQ(Member(value, "reason_codes"), Arr({Text("program_execution_owner_unavailable")}));
  const auto &rows = Member(value, "implementations").as_array();
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(Member(rows[0].as_object(), "node_id"), Text("perception.observe_parts"));
  EXPECT_EQ(Member(rows[0].as_object(), "owner_port_name"), Text("perception_parts"));
}

// The P1 answer carries each row's port as a P1NodeOwnerPort: every port a
// node of the build catalog is served by must have a value there, or the
// whole node_availability answer is refused program_runner_response_invalid
// (the live defect of 2026-12-18: data_exchange and perception_parts).
TEST(NodeAvailability, EveryCatalogOwnerPortHasAP1Value) {
  std::set<std::string, std::less<>> names;
  for (const char *const *name = link::EnumNamesP1NodeOwnerPort(); *name != nullptr; ++name)
    names.insert(*name);
  std::size_t served = 0U;
  for (const auto &entry : Member(deployment::build_node_catalog().as_object(), "entries").as_array()) {
    const std::string &id = Member(entry.as_object(), "id").as_string();
    const auto kind = params::KindOf(id);
    ASSERT_TRUE(kind.has_value()) << id;
    const NodeKindExecution *execution = Rules().Execution(*kind);
    ASSERT_NE(execution, nullptr) << id;
    if (const auto port = NodeOwnerPort(id, execution->owner_api)) {
      ++served;
      EXPECT_TRUE(names.contains(*port)) << id << " is served by " << *port << ", which P1NodeOwnerPort lacks";
    }
  }
  EXPECT_GT(served, 0U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
