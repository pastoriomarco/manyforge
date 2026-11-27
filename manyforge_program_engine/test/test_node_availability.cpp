// S2.7: per-node execution availability (node_availability.py
// `project_node_execution_availability`, executable_node_resolver.py's
// owner ports).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/node_availability.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api) {
  return Obj({{"id", Text(id)},
              {"parameters", Arr({})},
              {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)},
                                 {"owner_api", Text(owner_api)}})}});
}

[[nodiscard]] std::shared_ptr<const CatalogParameterRules> Rules() {
  auto read = CatalogParameterRules::FromCatalog(
      Obj({{"api_version", Text("manyforge.node_catalog.v4")},
           {"entries", Arr({Entry("sequence", "orchestration.control_flow"),
                            Entry("motion.move_to_pose", "kernel.operation"),
                            Entry("io.wait_for_input", "kernel.command_target"),
                            Entry("assistant.query_model", "assistant.model_request"),
                            Entry("operator.request_choice", "orchestration.operator")})}}));
  return std::get<std::shared_ptr<const CatalogParameterRules>>(read);
}

[[nodiscard]] CanonicalValue Row(const char *node_id, const bool qualified = true, const char *deferred = nullptr) {
  CanonicalValue::Array reasons{Text("program_binding_unselected")};
  if (deferred != nullptr)
    reasons.push_back(Text(deferred));
  return Obj({{"node_id", Text(node_id)}, {"engine_id", Text("program_engine")},
              {"implementation_id", Text(std::string(node_id) + "_v1")},
              {"executable_package_id", Text("manyforge_builtin")},
              {"adapter_build_qualified", Flag(qualified)}, {"reason_codes", Arr(std::move(reasons))}});
}

[[nodiscard]] Object Environment() {
  return {{"environment_digest", Text("sha256:env")},
          {"availability",
           Obj({{"implementations", Arr({Row("sequence"), Row("motion.move_to_pose"), Row("io.wait_for_input"),
                                         Row("assistant.query_model"), Row("operator.request_choice")})}})}};
}

TEST(NodeAvailability, OwnerPortsAreTheResolversTables) {
  EXPECT_EQ(NodeOwnerPort("motion.move_to_pose", "kernel.operation"), std::optional<std::string>("kernel_operations"));
  EXPECT_EQ(NodeOwnerPort("io.wait_for_input", "kernel.command_target"), std::optional<std::string>("io_watches"));
  EXPECT_EQ(NodeOwnerPort("gripper.command_position", "kernel.command_target"),
            std::optional<std::string>("kernel_operations"));
  EXPECT_EQ(NodeOwnerPort("rules.set_active", "kernel.rules"), std::optional<std::string>("io_signals"));
  EXPECT_EQ(NodeOwnerPort("operator.request_choice", "orchestration.operator"), std::nullopt);
  EXPECT_EQ(NodeOwnerPort("logic.set_value", "orchestration.blackboard"), std::nullopt);
  EXPECT_EQ(NodeOwnerPorts(Environment(), *Rules()),
            (std::vector<std::string>{"assistant_requests", "io_watches", "kernel_operations"}));
}

TEST(NodeAvailability, EachRowJoinsItsAdapterBindingAndOwnerHealth) {
  const std::map<std::string, AvailabilityFact, std::less<>> owners{
      {"assistant_requests", {false, {"program_runtime_owner_unavailable"}}},
      {"io_watches", {true, {}}},
      {"kernel_operations", {true, {}}}};
  auto projected = ProjectNodeAvailability(Environment(), *Rules(), "sha256:binding", owners,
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
  auto with_model = ProjectNodeAvailability(Environment(), *Rules(), "sha256:binding", owners,
                                            {"assistant.query_model", "sequence"});
  const Object &unavailable = std::get<CanonicalValue>(with_model).as_object();
  EXPECT_EQ(Member(unavailable, "execution_available"), Flag(false));
  EXPECT_EQ(Member(unavailable, "reason_codes"), Arr({Text("program_runtime_owner_unavailable")}));
  // The facts must name exactly the rows' ports.
  auto missing = ProjectNodeAvailability(Environment(), *Rules(), "sha256:binding", {}, {"sequence"});
  EXPECT_TRUE(std::holds_alternative<TypedError>(missing));
}

}  // namespace
}  // namespace manyforge::program_engine::test
