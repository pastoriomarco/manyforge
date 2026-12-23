// S2.7 part A: the captured Program v5 compiled for a run start (the
// Program-compile part of RunStarter::Describe): timing, inherited policies
// and groups, the Program settings, rule_unknown and the simulator check.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

/// The build's own catalog (OD-493: the catalog is the build's, not carried).
[[nodiscard]] const CatalogParameterRules &Rules() { return CatalogParameterRules::Build(); }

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
      {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
      {"tree", tree}};
  for (auto &member : extra)
    program.push_back(std::move(member));
  return Obj(std::move(program));
}

/// The Program document as the engine reads it on L2 (ProgramDocument),
/// from its canonical JSON; owns its bytes.
class Document {
 public:
  explicit Document(const CanonicalValue &program) {
    namespace jv = link::json_view;
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramDocument"), program));
    bytes_.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
  }
  operator const link::ProgramDocument &() const {  // NOLINT(google-explicit-constructor)
    return *flatbuffers::GetRoot<link::ProgramDocument>(bytes_.data());
  }

 private:
  std::vector<std::uint8_t> bytes_;
};

[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &program) {
  auto compiled = CompileCapturedProgram(Document(program), Rules());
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

TEST(CapturedProgram, ProgramSettingsAndTheFormatAreRead) {
  const auto program = Compiled(MakeProgram(MakeNode("root", "sequence", {MakeNode("move", "motion.move_to_pose")}),
                                        {{"look_ahead_motions", Int(0)}, {"min_background_cycle_s", Num(0.5)}}));
  EXPECT_EQ(program.look_ahead_motions, 0);
  EXPECT_DOUBLE_EQ(program.min_background_cycle_s, 0.5);
  auto v4 = MakeProgram(MakeNode("root", "sequence", {MakeNode("move", "motion.move_to_pose")})).as_object();
  for (auto &[name, value] : v4)
    if (name == "api_version")
      value = Text("manyforge.program.v4");
  auto refused = CompileCapturedProgram(Document(CanonicalValue(v4)), Rules());
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kProgramFormatUnsupported);
}

TEST(CapturedProgram, PoliciesAndGroupsAreInheritedAndNodesAreInTableOrder) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("z_move", "motion.move_to_pose", {},
            {{"execution_groups", Arr({Text("arm")})},
             {"recovery_policy", Obj({{"allow_intervention", Flag(true)},
                                      {"max_retries", Int(3)},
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
  EXPECT_EQ(unknown->code(), codes::kRuleUnknown);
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
      Document(MakeProgram(MakeNode("root", "sequence",
                           {MakeNode("a_free", "logic.set_value", {}, {{"parameters", key("cell.free")}}),
                            MakeNode("b_ruled", "logic.set_value", {}, {{"parameters", key("cell.door")}}),
                            MakeNode("c_chosen", "logic.set_value", {},
                                     {{"parameters", key("cell.door")}, {"timing", Text("in_flow")}})}))),
      Rules(), {"cell.door"});
  ASSERT_TRUE(std::holds_alternative<CapturedProgram>(ruled));
  const auto &with_rules = std::get<CapturedProgram>(ruled);
  EXPECT_EQ(with_rules.Node("a_free")->timing, "in_flow");
  EXPECT_EQ(with_rules.Node("b_ruled")->timing, "blocking");
  EXPECT_EQ(with_rules.Node("c_chosen")->timing, "in_flow");
  EXPECT_EQ(with_rules.Node("b_ruled")->written_key, "cell.door");
}

TEST(CapturedProgram, AMotionCarriesItsRobotItsReadKeysAndItsContactRule) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("move", "motion.move_to_pose", {},
                {{"parameters", Obj({{"target", Obj({{"component_id", Text("lite6")}, {"command_target_id", Text("arm")}})},
                                     {"collision_rules", Arr({Obj({{"rule_id", Text("grip")}, {"contact", Obj({})}})})}})},
                 {"value_sources", Obj({{"goal.position_m[0]", Obj({{"kind", Text("blackboard_key")}, {"reference", Text("goal_x")}})},
                                        {"velocity_scale", Obj({{"kind", Text("program_parameter")}, {"reference", Text("speed")}})}})}})})));
  const auto *move = program.Node("move");
  EXPECT_EQ(move->robot_component_id, "lite6");
  EXPECT_EQ(move->robot_command_target_id, "arm");
  // The graph uses key identities, not parameter names. The current TCP
  // is an implicit input and the Program parameter has no key.
  EXPECT_EQ(move->reads.size(), 2U);
  EXPECT_TRUE(std::binary_search(move->reads.begin(), move->reads.end(), "goal_x"));
  EXPECT_TRUE(std::binary_search(move->reads.begin(), move->reads.end(), ActiveTcpKey("lite6", "arm")));
  EXPECT_EQ(move->writes, (std::vector<std::string>{NodeOutcomeKey("move")}));
}

// Q4 (model §2.5): the keys a confirmed decision reads are published to the
// host as rule keys are; their writers publish (an arm effect in a gap) and
// keep their timing; a decision taken ahead adds no key.
TEST(CapturedProgram, TheKeysAConfirmedDecisionReadsArePublishedWithoutMakingTheirWritersBlocking) {
  const auto program = Compiled(MakeProgram(MakeNode(
      "root", "sequence",
      {MakeNode("write", "logic.set_value", {}, {{"parameters", Obj({{"key", Text("cell.count")}, {"value", Num(1.0)}})}}),
       MakeNode("other", "logic.set_value", {}, {{"parameters", Obj({{"key", Text("cell.free")}, {"value", Num(1.0)}})}}),
       MakeNode("check", "logic.check_value", {},
                {{"parameters", Obj({{"key", Text("cell.count")}, {"operator", Text("==")}, {"value", Num(1.0)}})}}),
       MakeNode("ahead", "logic.check_value", {},
                {{"parameters", Obj({{"key", Text("cell.free")}, {"operator", Text("==")}, {"value", Num(1.0)}})},
                 {"timing", Text("decide_ahead")}})})));
  EXPECT_EQ(program.confirm_keys, (std::vector<std::string>{"cell.count"}));
  EXPECT_TRUE(program.node_rule_keys.empty());
  EXPECT_TRUE(program.Node("write")->publishes);
  EXPECT_EQ(program.Node("write")->timing, "in_flow");
  EXPECT_FALSE(program.Node("other")->publishes);
}

/// A `logic.set_value` writing `key` from the key `from`.
[[nodiscard]] CanonicalValue Copy(const char *id, const char *key, const char *from,
                                  std::optional<const char *> timing = std::nullopt) {
  CanonicalValue::Object extra{
      {"parameters", Obj({{"key", Text(key)}})},
      {"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")}, {"reference", Text(from)}})}})}};
  if (timing)
    extra.emplace_back("timing", Text(*timing));
  return MakeNode(id, "logic.set_value", {}, std::move(extra));
}

/// The Program's `blackboard`: each (key, type), run-only, read-write.
[[nodiscard]] CanonicalValue::Object Blackboard(const std::vector<std::pair<const char *, const char *>> &keys) {
  CanonicalValue::Array rows;
  for (const auto &[key, type] : keys)
    rows.push_back(Obj({{"key", Text(key)}, {"type", Text(type)}, {"access", Text("read_write")},
                        {"persistence", Text("run")}}));
  return {{"blackboard", Obj({{"namespaces", Arr({})}, {"keys", Arr(std::move(rows))}})}};
}

// O1 (OD-650 (4a) round 2): a value write that can run in a blend gap
// publishes the keys it reads for its guard follow, but not one of a type
// no value source carries (a pose: its guard has no host comparison and the
// gap stays unarmable instead). An undeclared key stays, for the store's
// `unknown_reference`. The run's source then subscribes.
TEST(CapturedProgram, AValueWritesGuardKeysAreTheScalarOnes) {
  const auto document = MakeProgram(
      MakeNode("root", "sequence",
               {MakeNode("m1", "motion.move_to_pose"), Copy("copy", "b", "a"), Copy("count", "m", "n"),
                Copy("lost", "m", "ghost"), MakeNode("m2", "motion.move_to_pose")}),
      Blackboard({{"a", "stored_pose"}, {"b", "stored_pose"}, {"m", "int64"}, {"n", "int64"}}));
  const auto program = Compiled(document);
  EXPECT_TRUE(program.Node("copy")->guard_keys.empty());
  EXPECT_EQ(program.Node("count")->guard_keys, (std::vector<std::string>{"n"}));
  EXPECT_EQ(program.confirm_keys, (std::vector<std::string>{"ghost", "n"}));
  EXPECT_EQ(program.Node("copy")->timing, "in_flow");  // its timing and reads as they were
  EXPECT_EQ(program.Node("copy")->reads, (std::vector<std::string>{"a"}));

  // The run's store: the undeclared key is still its refusal (before O1
  // the pose `a` was, `unsupported`); with it declared the run subscribes.
  const auto values = Program({Key("a", "stored_pose"), Key("b", "stored_pose"), Key("m", "int64"),
                               Key("n", "int64")});
  RecordingFrames frames;
  auto store = OpenStore(values, nullptr, &frames);
  ValuePublisher publisher(RunScope(), 1U, nullptr);
  const auto refused = store->Subscribe(PublishedKeys(program, {}, *values), publisher);
  ASSERT_TRUE(refused.has_value());
  EXPECT_TRUE(refused->has_reason(ErrorReason::not_publishable));
  ASSERT_NE(refused->error().details_as_program_node(), nullptr);
  EXPECT_EQ(refused->error().details_as_program_node()->key()->string_view(), "ghost");
  const auto declared = Program({Key("a", "stored_pose"), Key("b", "stored_pose"), Key("ghost", "int64"),
                                 Key("m", "int64"), Key("n", "int64")});
  auto run_store = OpenStore(declared, nullptr, &frames);
  ValuePublisher run_publisher(RunScope(), 2U, nullptr);
  EXPECT_FALSE(run_store->Subscribe(PublishedKeys(program, {}, *declared), run_publisher).has_value());
}

// A `confirm_at_blend` check on a field of a structured key (a model answer)
// publishes no key: the store would refuse the run's source for its type.
TEST(CapturedProgram, ADecisionOnAStructuredKeyPublishesNothing) {
  const auto check = [](const char *id, CanonicalValue::Object source) {
    return MakeNode(id, "logic.check_condition", {},
                    {{"timing", Text("confirm_at_blend")},
                     {"value_sources", Obj({{"condition", Obj(std::move(source))}})}});
  };
  const auto document = MakeProgram(
      MakeNode("root", "sequence",
               {check("field", {{"kind", Text("blackboard_field")}, {"reference", Text("answer")},
                                {"field", Text("left")}}),
                check("flag", {{"kind", Text("blackboard_key")}, {"reference", Text("ready")}})}),
      Blackboard({{"answer", "stored_pose"}, {"ready", "bool"}}));
  const auto program = Compiled(document);
  EXPECT_EQ(program.Node("field")->reads, (std::vector<std::string>{"answer"}));
  EXPECT_EQ(program.decision_keys, (std::vector<std::string>{"ready"}));
  EXPECT_EQ(program.confirm_keys, (std::vector<std::string>{"ready"}));

  const auto values = Program({Key("answer", "stored_pose"), Key("ready", "bool")});
  RecordingFrames frames;
  auto store = OpenStore(values, nullptr, &frames);
  ValuePublisher publisher(RunScope(), 1U, nullptr);
  EXPECT_FALSE(store->Subscribe(PublishedKeys(program, {}, *values), publisher).has_value());
}

// O2 (OD-650 (4a) round 2): one derivation for a fresh, a prepared and a
// between-runs capture. A default value write a Deployment rule reads runs
// blocking: it no longer guards what it reads; an explicit `in_flow` one
// keeps its timing and its guard, and its write is published (`publishes`,
// an arm effect in a gap). The prepared capture is never altered.
TEST(CapturedProgram, ThePreparedCaptureWithTheDeploymentsRuleKeysIsTheFreshOne) {
  const auto document = MakeProgram(MakeNode(
      "root", "sequence", {Copy("default", "y", "x"), Copy("explicit", "z", "w", "in_flow")}));
  const std::vector<std::string> rule_keys{"y", "z"};
  auto fresh = CompileCapturedProgram(Document(document), Rules(), rule_keys);
  ASSERT_TRUE(std::holds_alternative<CapturedProgram>(fresh));
  const CapturedProgram &with_rules = std::get<CapturedProgram>(fresh);
  const auto prepared = std::make_shared<const CapturedProgram>(Compiled(document));
  EXPECT_EQ(prepared->confirm_keys, (std::vector<std::string>{"w", "x"}));

  const auto adjusted = WithDeploymentRuleKeys(prepared, rule_keys);
  ASSERT_NE(adjusted, prepared);
  EXPECT_EQ(prepared->Node("default")->timing, "in_flow");
  EXPECT_FALSE(prepared->Node("explicit")->publishes);
  EXPECT_EQ(with_rules.confirm_keys, (std::vector<std::string>{"w"}));
  EXPECT_EQ(adjusted->confirm_keys, with_rules.confirm_keys);
  for (const char *node : {"default", "explicit"}) {
    EXPECT_EQ(adjusted->Node(node)->timing, with_rules.Node(node)->timing) << node;
    EXPECT_EQ(adjusted->Node(node)->publishes, with_rules.Node(node)->publishes) << node;
  }
  EXPECT_EQ(with_rules.Node("default")->timing, "blocking");
  EXPECT_EQ(with_rules.Node("explicit")->timing, "in_flow");
  EXPECT_TRUE(with_rules.Node("explicit")->publishes);
  const auto values = Program({Key("w", "int64"), Key("x", "int64"), Key("y", "int64"), Key("z", "int64")});
  EXPECT_EQ(PublishedKeys(*adjusted, rule_keys, *values), PublishedKeys(with_rules, rule_keys, *values));
  EXPECT_EQ(PublishedKeys(with_rules, rule_keys, *values),
            (std::set<std::string, std::less<>>{"w", "y", "z"}));
  // Nothing to change: the capture itself.
  EXPECT_EQ(WithDeploymentRuleKeys(prepared, {}), prepared);
  EXPECT_EQ(WithDeploymentRuleKeys(prepared, {"other"}), prepared);
  EXPECT_EQ(WithDeploymentRuleKeys(adjusted, rule_keys), adjusted);
}

}  // namespace
}  // namespace manyforge::program_engine::test
