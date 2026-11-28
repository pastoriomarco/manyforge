// S2.7 part A: the captured Program v5 compiled for a run start (the
// Program-compile part of RunStarter::Describe): timing, inherited policies
// and groups, the Program settings, rule_unknown and the simulator check.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api, const CanonicalValue *timing) {
  CanonicalValue::Object execution{{"awaits_result", Flag(true)},
                                   {"cancellable", Flag(true)},
                                   {"owner_api", Text(owner_api)}};
  if (timing != nullptr)
    execution.emplace_back("timing", *timing);
  return Obj({{"id", Text(id)}, {"parameters", Arr({})}, {"execution", Obj(std::move(execution))}});
}

[[nodiscard]] std::shared_ptr<const CatalogParameterRules> Rules() {
  const CanonicalValue effects = Obj({{"accepted", Arr({Text("blocking"), Text("in_flow")})},
                                      {"default", Text("blocking")}});
  const CanonicalValue writes = Obj({{"accepted", Arr({Text("blocking"), Text("in_flow")})},
                                     {"default", Text("in_flow")}});
  const CanonicalValue catalog =
      Obj({{"api_version", Text("manyforge.node_catalog.v4")},
           {"entries", Arr({Entry("sequence", "orchestration.control_flow", nullptr),
                            Entry("motion.move_to_pose", "kernel.operation", nullptr),
                            Entry("io.set_output", "kernel.command_target", &effects),
                            Entry("logic.set_value", "orchestration.blackboard", &writes),
                            Entry("rules.set_active", "kernel.rules", &effects),
                            Entry("simulation.step", "simulator.control", nullptr)})}});
  auto read = CatalogParameterRules::FromCatalog(catalog);
  EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
  return std::get<std::shared_ptr<const CatalogParameterRules>>(read);
}

[[nodiscard]] CanonicalValue MakeNode(const char *id, const char *kind, CanonicalValue::Array children = {},
                                  CanonicalValue::Object extra = {}) {
  CanonicalValue::Object node{{"node_id", Text(kind)},
                              {"instance_id", Text(id)},
                              {"parameters", Obj({})},
                              {"children", Arr(std::move(children))}};
  for (auto &member : extra) {
    if (member.first == "parameters")
      node[2].second = std::move(member.second);
    else
      node.push_back(std::move(member));
  }
  return Obj(std::move(node));
}

[[nodiscard]] CanonicalValue MakeProgram(const CanonicalValue &tree, CanonicalValue::Object extra = {}) {
  CanonicalValue::Object program{
      {"api_version", Text("manyforge.program.v5")},
      {"program_revision", Text("sha256:" + std::string(64, '0'))},
      {"program_profile", Text("manyforge-cell-v1")},
      {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.1.0")}})},
      {"tree", tree}};
  for (auto &member : extra)
    program.push_back(std::move(member));
  return Obj(std::move(program));
}

[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &program) {
  auto compiled = CompileCapturedProgram(program, *Rules());
  EXPECT_TRUE(std::holds_alternative<CapturedProgram>(compiled));
  return std::get<CapturedProgram>(std::move(compiled));
}

TEST(CapturedProgram, TimingIsTheAuthoredValueOrTheKindsDefault) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("valve", "io.set_output"), MakeNode("glue", "io.set_output", {}, {{"timing", Text("in_flow")}}),
       MakeNode("count", "logic.set_value"), MakeNode("move", "motion.move_to_pose")})));
  EXPECT_EQ(program.Node("valve")->timing, "blocking");
  EXPECT_EQ(program.Node("glue")->timing, "in_flow");
  EXPECT_EQ(program.Node("count")->timing, "in_flow");
  EXPECT_EQ(program.Node("move")->timing, "");
  EXPECT_EQ(program.Node("root")->timing, "");
  // Defaults of the Program settings (spec 420 §9.2).
  EXPECT_EQ(program.look_ahead_motions, 2);
  EXPECT_DOUBLE_EQ(program.min_background_cycle_s, 0.01);
}

TEST(CapturedProgram, ATimingTheKindDoesNotAcceptIsRefusedTyped) {
  for (const auto &node : {MakeNode("move", "motion.move_to_pose", {}, {{"timing", Text("blocking")}}),
                           MakeNode("valve", "io.set_output", {}, {{"timing", Text("stop_here")}})}) {
    auto compiled = CompileCapturedProgram(MakeProgram(MakeNode("root", "sequence", {node})), *Rules());
    ASSERT_TRUE(std::holds_alternative<TypedError>(compiled));
    const auto &error = std::get<TypedError>(compiled);
    EXPECT_EQ(error.code, codes::kNodeTimingUnsupported);
    EXPECT_NE(error.details.end(), std::find_if(error.details.begin(), error.details.end(),
                                                [](const auto &member) { return member.first == "accepted"; }));
  }
}

TEST(CapturedProgram, ProgramSettingsAndTheFormatAreRead) {
  const auto program = Compiled(MakeProgram(MakeNode("root", "sequence", {MakeNode("move", "motion.move_to_pose")}),
                                        {{"look_ahead_motions", Num(0.0)}, {"min_background_cycle_s", Num(0.5)}}));
  EXPECT_EQ(program.look_ahead_motions, 0);
  EXPECT_DOUBLE_EQ(program.min_background_cycle_s, 0.5);
  auto v4 = MakeProgram(MakeNode("root", "sequence", {MakeNode("move", "motion.move_to_pose")})).as_object();
  for (auto &[name, value] : v4)
    if (name == "api_version")
      value = Text("manyforge.program.v4");
  auto refused = CompileCapturedProgram(CanonicalValue(v4), *Rules());
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code, codes::kProgramFormatUnsupported);
}

TEST(CapturedProgram, PoliciesAndGroupsAreInheritedAndNodesAreInTableOrder) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("z_move", "motion.move_to_pose", {},
            {{"execution_groups", Arr({Text("arm")})},
             {"recovery_policy", Obj({{"allow_intervention", Flag(true)},
                                      {"max_retries", Num(3.0)},
                                      {"intervention_stop_scope", Text("own_groups")}})}}),
       MakeNode("a_inner", "sequence", {MakeNode("b_valve", "io.set_output")},
            {{"operator_stop_policy", Text("continue")}, {"execution_groups", Arr({Text("tools")})}})})));
  // The binding's execution table is in instance-id order.
  std::vector<std::string> ids;
  for (const auto &node : program.nodes)
    ids.push_back(node.instance_id);
  EXPECT_EQ(ids, (std::vector<std::string>{"a_inner", "b_valve", "root", "z_move"}));
  // Root inherit: continue; a leaf inherit: hold; a composite follows its parent.
  EXPECT_EQ(program.Node("root")->stop_policy, StopPolicy::kContinue);
  EXPECT_EQ(program.Node("z_move")->stop_policy, StopPolicy::kHold);
  EXPECT_EQ(program.Node("z_move")->hold_scope, "z_move");
  EXPECT_EQ(program.Node("b_valve")->stop_policy, StopPolicy::kHold);
  EXPECT_EQ(program.Node("b_valve")->groups, (std::vector<std::string>{"tools"}));
  EXPECT_EQ(program.groups.at("arm"), (std::vector<std::string>{"z_move"}));

  RunOwnerSetup setup;
  FillOwnerSetup(program, setup);
  EXPECT_EQ(setup.node_ids, ids);
  ASSERT_EQ(setup.leaves.size(), 2U);
  EXPECT_EQ(setup.leaves.at("z_move").recovery_policy, RecoveryPolicy::kPauseForOperator);
  EXPECT_EQ(setup.leaves.at("z_move").intervention_stop_scope, (std::vector<std::string>{"arm"}));
  EXPECT_TRUE(setup.leaves.at("z_move").motion);
  EXPECT_EQ(setup.leaves.at("b_valve").intervention_stop_scope, (std::vector<std::string>{"all"}));
}

TEST(CapturedProgram, AnUnknownRuleRefusesTheStartAndSimulatorNodesAreKnown) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("gate", "rules.set_active", {}, {{"parameters", Obj({{"rule_id", Text("curtain")}})}}),
       MakeNode("step", "simulation.step")})));
  EXPECT_EQ(program.activated_rules, (std::vector<std::string>{"curtain"}));
  const auto unknown = RequireKnownRules(program, {"door"});
  ASSERT_TRUE(unknown.has_value());
  EXPECT_EQ(unknown->code, codes::kRuleUnknown);
  EXPECT_FALSE(RequireKnownRules(program, {"curtain", "door"}).has_value());
  EXPECT_TRUE(program.simulator_nodes);
}

}  // namespace
}  // namespace manyforge::program_engine::test

namespace manyforge::program_engine::test {
namespace {

TEST(CapturedProgram, AValueWriteARuleReadsIsBlockingUnlessItsAuthorChose) {
  const auto key = [](const char *name) { return Obj({{"key", Text(name)}, {"value", Flag(true)}}); };
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("a_free", "logic.set_value", {}, {{"parameters", key("cell.free")}}),
       MakeNode("b_ruled", "logic.set_value", {}, {{"parameters", key("cell.door")}}),
       MakeNode("c_chosen", "logic.set_value", {}, {{"parameters", key("cell.door")}, {"timing", Text("in_flow")}})})));
  // Without the Deployment's rule keys every value write is in flow.
  EXPECT_EQ(program.Node("b_ruled")->timing, "in_flow");
  auto ruled = CompileCapturedProgram(
      MakeProgram(MakeNode("root", "sequence",
                           {MakeNode("a_free", "logic.set_value", {}, {{"parameters", key("cell.free")}}),
                            MakeNode("b_ruled", "logic.set_value", {}, {{"parameters", key("cell.door")}}),
                            MakeNode("c_chosen", "logic.set_value", {},
                                     {{"parameters", key("cell.door")}, {"timing", Text("in_flow")}})})),
      *Rules(), {"cell.door"});
  ASSERT_TRUE(std::holds_alternative<CapturedProgram>(ruled));
  const auto &with_rules = std::get<CapturedProgram>(ruled);
  EXPECT_EQ(with_rules.Node("a_free")->timing, "in_flow");
  EXPECT_EQ(with_rules.Node("b_ruled")->timing, "blocking");
  EXPECT_EQ(with_rules.Node("c_chosen")->timing, "in_flow");
  EXPECT_EQ(with_rules.Node("b_ruled")->written_key, "cell.door");
}

TEST(CapturedProgram, AMotionCarriesItsRobotItsKeyBoundParametersAndItsContactRule) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("move", "motion.move_to_pose", {},
                {{"parameters", Obj({{"target", Obj({{"component_id", Text("lite6")}, {"command_target_id", Text("arm")}})},
                                     {"collision_rules", Arr({Obj({{"rule_id", Text("grip")}, {"contact", Obj({})}})})}})},
                 {"value_sources", Obj({{"goal.position_m[0]", Obj({{"kind", Text("blackboard_key")}})},
                                        {"velocity_scale", Obj({{"kind", Text("program_parameter")}})}})}})})));
  const auto *move = program.Node("move");
  EXPECT_EQ(move->robot_component_id, "lite6");
  EXPECT_EQ(move->robot_command_target_id, "arm");
  // A Program parameter has no writer during a run; a key has.
  EXPECT_EQ(move->key_bound_parameters, (std::vector<std::string>{"goal"}));
  EXPECT_TRUE(move->active_contact_rule);
}

}  // namespace
}  // namespace manyforge::program_engine::test
