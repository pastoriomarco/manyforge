// S2.2: node attempt inputs from one snapshot, and the composites'
// ParameterResolver (spec 400 §7; model §2.3 "Entry"). Reference:
// test_orchestration_values.py (NodeAttemptInputResolver, KEEP:
// `derived_current_read_is_in_the_attempt_snapshot_and_names_missing_key`,
// `a_dynamic_speed_above_the_program_ceiling_refuses_the_move`),
// test_value_path.py, test_repeat_retry.py (counts from a key).

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

/// A catalog with one node kind per test; its checks pass unless told.
class FakeCatalog final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
    const auto found = kinds.find(std::string(node_id));
    return found == kinds.end() ? nullptr : &found->second;
  }
  std::optional<Problem> Check(std::string_view, const CanonicalValue::Object &,
                               const ValueStore &) const override {
    return problem;
  }
  std::map<std::string, std::vector<CatalogParameter>> kinds;
  std::optional<Problem> problem;
};

FakeCatalog MotionCatalog() {
  FakeCatalog catalog;
  catalog.kinds["motion.move_to_pose"] = {
      CatalogParameter{"goal", true, std::nullopt},
      CatalogParameter{"velocity_scale", false, CanonicalValue(1.0)},
      CatalogParameter{"target_key", false, std::nullopt},
  };
  catalog.kinds["repeat"] = {CatalogParameter{"num_cycles", true, std::nullopt}};
  return catalog;
}

CanonicalValue Goal(const double z) {
  return CanonicalValue(CanonicalValue::Object{
      {"position_m",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(0.1), CanonicalValue(0.2),
                                            CanonicalValue(z)})},
  });
}

AttemptInputRequest Move() {
  AttemptInputRequest request;
  request.node_id = "motion.move_to_pose";
  request.node_instance_id = "move";
  request.parameters = {{"goal", Goal(0.3)}};
  return request;
}

ValueSourceSpec FromKey(std::string key) {
  return ValueSourceSpec{"blackboard_key", std::move(key), std::nullopt, std::nullopt};
}

TEST(AttemptInputs, ASourcedPathReplacesOneValueInsideTheAuthoredParameter) {
  auto store = OpenStore(Program({Key("height", "float64", KeyAccess::kReadWrite,
                                      CanonicalValue(0.7))}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.value_sources.emplace_back("goal.position_m[2]", FromKey("height"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const CanonicalValue parameters(std::get<AttemptInputs>(resolved).parameters);
  const auto &position =
      parameters.find_object_member("goal")->find_object_member("position_m")->as_array();
  EXPECT_EQ(position[2], CanonicalValue(0.7));
  EXPECT_EQ(*parameters.find_object_member("velocity_scale"), CanonicalValue(1.0));
}

// Value sources apply in authored order, as the runner's
// `value_sources.items()`: a later overlapping source replaces what an
// earlier one wrote (coordinator, S2.2 point 11 a).
TEST(AttemptInputs, OverlappingSourcesApplyInAuthoredOrder) {
  auto store = OpenStore(Program(
      {Key("whole", "coordinate_position", KeyAccess::kReadWrite, Goal(3.0)),
       Key("z", "float64", KeyAccess::kReadWrite, CanonicalValue(0.9))}));
  const FakeCatalog catalog = MotionCatalog();
  const auto z_of = [&](AttemptInputRequest request) {
    auto resolved = ResolveAttemptInputs(*store, catalog, request);
    EXPECT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
    const CanonicalValue parameters(std::get<AttemptInputs>(resolved).parameters);
    return parameters.find_object_member("goal")
        ->find_object_member("position_m")
        ->as_array()[2];
  };
  // The child first, then the whole goal: the whole goal wins. Path order
  // would apply "goal" first and give 0.9.
  AttemptInputRequest child_first = Move();
  child_first.value_sources.emplace_back("goal.position_m[2]", FromKey("z"));
  child_first.value_sources.emplace_back("goal", FromKey("whole"));
  EXPECT_EQ(z_of(child_first), CanonicalValue(3.0));
  // The whole goal first, then the child: the child's value stays.
  AttemptInputRequest parent_first = Move();
  parent_first.value_sources.emplace_back("goal", FromKey("whole"));
  parent_first.value_sources.emplace_back("goal.position_m[2]", FromKey("z"));
  EXPECT_EQ(z_of(parent_first), CanonicalValue(0.9));
}

TEST(AttemptInputs, AKeyWithNoValueNamesTheInputItsPathAndItsSource) {
  auto store = OpenStore(Program({Key("height", "float64")}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.value_sources.emplace_back("goal.position_m[2]", FromKey("height"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code, codes::kNodeInputUnavailable);
  EXPECT_EQ(Member(failure.details, "input_problem"), Text("missing"));
  EXPECT_EQ(Member(failure.details, "path"), Text("goal.position_m[2]"));
  EXPECT_EQ(Member(failure.details, "source_kind"), Text("blackboard_key"));
  EXPECT_EQ(Member(failure.details, "source_reference"), Text("height"));
  EXPECT_EQ(failure.message,
            "missing input goal.position_m[2] from blackboard_key 'height': "
            "blackboard key 'height' has no value");
}

TEST(AttemptInputs, DerivedCurrentReadIsInTheAttemptSnapshotAndNamesMissingKey) {
  const std::string tcp = ActiveTcpKey("arm", "tool0");
  auto store = OpenStore(Program({Key(tcp, "tcp_entry", KeyAccess::kRead)}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.derived_active_tcp_key = tcp;
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  EXPECT_EQ(Member(std::get<NodeFailure>(missing).details, "source_reference"), Text(tcp));
  bool declared = false;
  const CanonicalValue entry(CanonicalValue::Object{{"tcp_id", Text("gripper")}});
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteActiveTcp("arm", "tool0", entry, declared)));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const auto &blackboard = std::get<AttemptInputs>(resolved).blackboard;
  EXPECT_EQ(blackboard.at(tcp), entry);
  EXPECT_EQ(blackboard.at("active_tcp"), entry);
}

TEST(AttemptInputs, ADynamicSpeedAboveTheProgramCeilingRefusesTheMove) {
  auto store = OpenStore(Program(
      {Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.8))},
      {ParameterDeclaration{"velocity_scale", "float64", CanonicalValue(0.5)}}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.value_sources.emplace_back("velocity_scale", FromKey("speed"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code, codes::kMotionValueAboveProgramLimit);
  EXPECT_NE(failure.message.find("velocity_scale=0.8 exceeds Program velocity_scale=0.5"),
            std::string::npos)
      << failure.message;
}

TEST(AttemptInputs, AnExpressionIsEvaluatedFromTheSameSnapshot) {
  auto store = OpenStore(Program(
      {Key("base", "float64", KeyAccess::kReadWrite, CanonicalValue(0.25))}, {},
      {ValueSourceExpression{"move", "goal.position_m[2]", "key.base * 2",
                             expr::ValueKind::kFloat64}}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.value_sources.emplace_back(
      "goal.position_m[2]",
      ValueSourceSpec{"expression", std::nullopt, std::nullopt, "key.base * 2"});
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const auto &inputs = std::get<AttemptInputs>(resolved);
  const CanonicalValue parameters(inputs.parameters);
  EXPECT_EQ(parameters.find_object_member("goal")->find_object_member("position_m")
                ->as_array()[2],
            CanonicalValue(0.5));
  EXPECT_EQ(inputs.origins.at("goal.position_m[2]").first, "expression");
}

TEST(AttemptInputs, AnExpressionReadingAnEmptyKeyFailsNamingTheExpression) {
  auto store = OpenStore(Program(
      {Key("base", "float64")}, {},
      {ValueSourceExpression{"move", "goal.position_m[2]", "key.base * 2",
                             expr::ValueKind::kFloat64}}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.value_sources.emplace_back(
      "goal.position_m[2]",
      ValueSourceSpec{"expression", std::nullopt, std::nullopt, "key.base * 2"});
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code, codes::kExpressionEvaluationFailed);
  EXPECT_EQ(Member(failure.details, "input_problem"), Text("missing"));
  EXPECT_EQ(Member(failure.details, "source_kind"), Text("expression"));
  EXPECT_EQ(Member(failure.details, "source_reference"), Text("key.base * 2"));
}

TEST(AttemptInputs, AFieldSourceReadsOneFieldAndAnAbsentFieldIsMissing) {
  KeyDeclaration result = Key("pick", "pick_result");
  result.fields = {KeyField{"count", "int64"}, KeyField{"ok", "bool"}};
  auto store = OpenStore(Program({result}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput(
      "pick",
      CanonicalValue(CanonicalValue::Object{{"count", Int(3)}, {"ok", CanonicalValue(true)}}),
      OperatorOrigin())));
  FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request;
  request.node_id = "repeat";
  request.node_instance_id = "loop";
  request.value_sources.emplace_back("num_cycles", ValueSourceSpec{"blackboard_field", std::string("pick"), std::string("count"),
                      std::nullopt});
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  EXPECT_EQ(Member(std::get<AttemptInputs>(resolved).parameters, "num_cycles"), Int(3));
  request.value_sources.back().second.field = "missing";
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  EXPECT_EQ(Member(std::get<NodeFailure>(missing).details, "source_reference"),
            Text("pick.missing"));
}

TEST(AttemptInputs, UnknownAndMissingParametersAndACatalogProblemAreNamed) {
  auto store = OpenStore(Program({}));
  FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request = Move();
  request.parameters.emplace_back("bogus", Int(1));
  auto unknown = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(unknown));
  EXPECT_EQ(Member(std::get<NodeFailure>(unknown).details, "path"), Text("bogus"));
  AttemptInputRequest empty = Move();
  empty.parameters.clear();
  auto missing = ResolveAttemptInputs(*store, catalog, empty);
  EXPECT_EQ(Member(std::get<NodeFailure>(missing).details, "input_problem"), Text("missing"));
  catalog.problem = NodeParameterRules::Problem{
      "goal", "node[motion.move_to_pose].parameters.goal: bad", {}};
  auto refused = ResolveAttemptInputs(*store, catalog, Move());
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(refused));
  EXPECT_EQ(Member(std::get<NodeFailure>(refused).details, "input_problem"), Text("invalid"));
}

TEST(CompositeParameters, ARepeatCountFromAKeyIsResolvedAtEachAttempt) {
  auto store = OpenStore(Program({Key("cycles", "int64", KeyAccess::kReadWrite, Int(2))}));
  const FakeCatalog catalog = MotionCatalog();
  AttemptInputRequest request;
  request.node_id = "repeat";
  request.node_instance_id = "loop";
  request.value_sources.emplace_back("num_cycles", FromKey("cycles"));
  StoreParameterResolver resolver(*store, catalog, {{"loop", request}});
  NodeSpec loop;
  loop.node_instance_id = "loop";
  loop.kind = NodeKind::kRepeat;
  auto first = resolver.Resolve(loop, "num_cycles");
  ASSERT_TRUE(std::holds_alternative<ResolvedParameter>(first));
  EXPECT_EQ(std::get<ResolvedParameter>(first).value, Int(2));
  EXPECT_EQ(std::get<ResolvedParameter>(first).source_kind, "blackboard_key");
  EXPECT_EQ(std::get<ResolvedParameter>(first).source_reference, "cycles");
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("cycles", Int(5), OperatorOrigin())));
  EXPECT_EQ(std::get<ResolvedParameter>(resolver.Resolve(loop, "num_cycles")).value, Int(5));
}

}  // namespace
}  // namespace manyforge::program_engine::test
