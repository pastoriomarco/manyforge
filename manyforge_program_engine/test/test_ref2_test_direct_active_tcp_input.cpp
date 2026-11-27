// S2.8 reference port: manyforge_behavior/tests/test_direct_active_tcp_input.py.
// A node snapshot keeps Active TCP values keyed by their exact target: two
// robots' current-TCP inputs each keep their own direct key. The Python
// resolver's snapshot is the attempt inputs of ResolveAttemptInputs here; the
// derived key is given (its derivation is the captured node's, S2.7).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// The timer kind's catalog parameter; every check passes.
class TimerCatalog final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
    return node_id == "timer" ? &parameters_ : nullptr;
  }
  std::optional<Problem> Check(std::string_view, const Object &, const ValueStore &) const override {
    return std::nullopt;
  }

 private:
  std::vector<CatalogParameter> parameters_{CatalogParameter{"duration_s", true, std::nullopt}};
};

CanonicalValue Target(const std::string &component) {
  return CanonicalValue(Object{{"component_id", Text(component)}, {"command_target_id", Text("arm")}});
}

CanonicalValue Entry(const std::string &component, const std::string &tool) {
  return CanonicalValue(Object{
      {"target", Target(component)},
      {"frame", CanonicalValue(Object{{"component_id", Text(tool)}, {"frame_id", Text("tcp")}})},
  });
}

AttemptInputRequest Timer(const std::string &derived_key) {
  AttemptInputRequest request;
  request.node_id = "timer";
  request.node_instance_id = "timer";
  request.parameters = {{"duration_s", CanonicalValue(1.0)}};
  request.derived_active_tcp_key = derived_key;
  return request;
}

// KEEP-AS-REFERENCE test_direct_active_tcp_input.py::test_two_robot_current_tcp_inputs_keep_their_direct_keys
TEST(DirectActiveTcpInput, TwoRobotCurrentTcpInputsKeepTheirDirectKeys) {
  const std::string key_a = ActiveTcpKey("robot_a", "arm");
  const std::string key_b = ActiveTcpKey("robot_b", "arm");
  auto store = OpenStore(Program({Key(key_a, "tcp_entry", KeyAccess::kRead),
                                  Key(key_b, "tcp_entry", KeyAccess::kRead)}));
  const CanonicalValue entry_a = Entry("robot_a", "tool_a");
  const CanonicalValue entry_b = Entry("robot_b", "tool_b");
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot_a", "arm", entry_a, declared)));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot_b", "arm", entry_b, declared)));

  const TimerCatalog catalog;
  auto snapshot_a = ResolveAttemptInputs(*store, catalog, Timer(key_a));
  auto snapshot_b = ResolveAttemptInputs(*store, catalog, Timer(key_b));
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(snapshot_a));
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(snapshot_b));
  const auto &blackboard_a = std::get<AttemptInputs>(snapshot_a).blackboard;
  const auto &blackboard_b = std::get<AttemptInputs>(snapshot_b).blackboard;

  EXPECT_EQ(blackboard_a.at(key_a), entry_a);
  EXPECT_EQ(blackboard_a.count(key_b), 0U);
  EXPECT_EQ(blackboard_a.at("active_tcp"), entry_a);
  EXPECT_EQ(blackboard_b.at(key_b), entry_b);
  EXPECT_EQ(blackboard_b.count(key_a), 0U);
  EXPECT_EQ(blackboard_b.at("active_tcp"), entry_b);
}

}  // namespace
}  // namespace manyforge::program_engine::test
