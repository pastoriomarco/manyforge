// S2.2: node attempt inputs from one snapshot, and the composites'
// ParameterResolver (spec 400 §7; model §2.3 "Entry"). Reference:
// test_orchestration_values.py (NodeAttemptInputResolver, KEEP:
// `derived_current_read_is_in_the_attempt_snapshot_and_names_missing_key`,
// `a_dynamic_speed_above_the_program_ceiling_refuses_the_move`),
// test_value_path.py, test_repeat_retry.py (counts from a key).

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_deployment/program_value_path.hpp>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

/// OD-493: the rules are the build's own catalog; the parameters are typed.
const CatalogParameterRules &Catalog() { return CatalogParameterRules::Build(); }

/// The typed parameters of `node_id` (the catalog defaults, then `literals`),
/// as the captured Program reads them.
AttemptInputRequest Request(const std::string &node_id, std::string instance, Object literals = {}) {
  AttemptInputRequest request;
  request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  request.node_instance_id = std::move(instance);
  if (const auto problem =
          params::FromCanonicalValue(request.kind, CanonicalValue(std::move(literals)), request.parameters))
    ADD_FAILURE() << node_id << " parameters refused at `" << problem->member << "`";
  return request;
}

/// One value source of `request`, its path compiled as at capture
/// (CaptureAttemptInputs).
SourcedParameter Source(const AttemptInputRequest &request, const std::string &path, const SourceKind kind,
                        std::string reference, std::string field = {}) {
  const auto segments = deployment::parse_value_path(path);
  SourcedParameter source;
  source.path = path;
  if (auto compiled = CompileValuePath(request.kind, segments))
    source.target = std::move(*compiled);
  else
    ADD_FAILURE() << "the path " << path << " names no parameter member";
  source.parameter = ParameterIndex(request.kind, std::get<std::string>(segments.front())).value_or(0U);
  source.kind = kind;
  source.reference = std::move(reference);
  source.field = std::move(field);
  return source;
}

SourcedParameter FromKey(const AttemptInputRequest &request, const std::string &path, std::string key) {
  return Source(request, path, SourceKind::kBlackboardKey, std::move(key));
}

/// The resolved parameters as today's JSON object (present members only).
CanonicalValue Json(const params::Parameters &parameters) { return params::ToCanonicalValue(parameters); }

// The goal is a motion_pose: its orientation is required by the catalog
// (OD-493: the typed parameter carries it).
CanonicalValue Goal(const double z) {
  // A stored_pose names its frame (frame_ref is required).
  return CanonicalValue(CanonicalValue::Object{
      {"frame_ref", CanonicalValue(Object{{"kind", CanonicalValue("cell_frame")}})},
      {"position_m",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(0.1), CanonicalValue(0.2),
                                            CanonicalValue(z)})},
      {"orientation",
       CanonicalValue(Object{{"xyzw", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                                                          CanonicalValue(0.0), CanonicalValue(1.0)})}})},
  });
}

AttemptInputRequest Move() { return Request("motion.move_to_pose", "move", {{"goal", Goal(0.3)}}); }

TEST(AttemptInputs, ASourcedPathReplacesOneValueInsideTheAuthoredParameter) {
  auto store = OpenStore(Program({Key("height", "float64", KeyAccess::kReadWrite,
                                      CanonicalValue(0.7))}));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.value_sources.push_back(FromKey(request, "goal.position_m[2]", "height"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const CanonicalValue parameters = Json(std::get<AttemptInputs>(resolved).parameters);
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
      // A whole goal is a stored_pose (a motion_pose's shape; the typed goal
      // takes no other, OD-493).
      {Key("whole", "stored_pose", KeyAccess::kReadWrite, Goal(3.0)),
       Key("z", "float64", KeyAccess::kReadWrite, CanonicalValue(0.9))}));
  const CatalogParameterRules &catalog = Catalog();
  const auto z_of = [&](AttemptInputRequest request) {
    auto resolved = ResolveAttemptInputs(*store, catalog, request);
    EXPECT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
    const CanonicalValue parameters = Json(std::get<AttemptInputs>(resolved).parameters);
    return parameters.find_object_member("goal")
        ->find_object_member("position_m")
        ->as_array()[2];
  };
  // The child first, then the whole goal: the whole goal wins. Path order
  // would apply "goal" first and give 0.9.
  AttemptInputRequest child_first = Move();
  child_first.value_sources.push_back(FromKey(child_first, "goal.position_m[2]", "z"));
  child_first.value_sources.push_back(FromKey(child_first, "goal", "whole"));
  EXPECT_EQ(z_of(child_first), CanonicalValue(3.0));
  // The whole goal first, then the child: the child's value stays.
  AttemptInputRequest parent_first = Move();
  parent_first.value_sources.push_back(FromKey(parent_first, "goal", "whole"));
  parent_first.value_sources.push_back(FromKey(parent_first, "goal.position_m[2]", "z"));
  EXPECT_EQ(z_of(parent_first), CanonicalValue(0.9));
}

TEST(AttemptInputs, AKeyWithNoValueNamesTheInputItsPathAndItsSource) {
  auto store = OpenStore(Program({Key("height", "float64")}));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.value_sources.push_back(FromKey(request, "goal.position_m[2]", "height"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code(), codes::kNodeInputUnavailable);
  EXPECT_EQ(Member(PresentedDetails(failure), "input_problem"), Text("missing"));
  EXPECT_EQ(Member(PresentedDetails(failure), "path"), Text("goal.position_m[2]"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_kind"), Text("blackboard_key"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_reference"), Text("height"));
}

TEST(AttemptInputs, DerivedCurrentReadIsInTheAttemptSnapshotAndNamesMissingKey) {
  const std::string tcp = ActiveTcpKey("arm", "tool0");
  auto store = OpenStore(Program({Key(tcp, "tcp_entry", KeyAccess::kRead)}));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.derived_active_tcp_key = tcp;
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  EXPECT_EQ(Member(PresentedDetails(std::get<NodeFailure>(missing)), "source_reference"), Text(tcp));
  bool declared = false;
  // OD-470 (ae): the direct form {target, frame}.
  const CanonicalValue entry(CanonicalValue::Object{
      {"target", CanonicalValue(CanonicalValue::Object{{"component_id", Text("tool")},
                                                       {"command_target_id", Text("gripper")}})},
      {"frame", CanonicalValue(CanonicalValue::Object{{"component_id", Text("tool")}, {"frame_id", Text("tcp")}})}});
  const OwnedTable typed("TcpEntryReference", entry);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteActiveTcp("arm", "tool0", typed.as<link::TcpEntryReference>(), declared)));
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
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.value_sources.push_back(FromKey(request, "velocity_scale", "speed"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code(), codes::kMotionValueAboveProgramLimit);
  EXPECT_EQ(failure.reason(), std::nullopt);
  EXPECT_EQ(Member(PresentedDetails(failure), "input_problem"), Text("invalid"));
  EXPECT_EQ(Member(PresentedDetails(failure), "path"), Text("velocity_scale"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_kind"), Text("blackboard_key"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_reference"), Text("speed"));
}

TEST(AttemptInputs, AnExpressionIsEvaluatedFromTheSameSnapshot) {
  auto store = OpenStore(Program(
      {Key("base", "float64", KeyAccess::kReadWrite, CanonicalValue(0.25))}, {},
      {ValueSourceExpression{"move", "goal.position_m[2]", "key.base * 2",
                             expr::ValueKind::kFloat64}}));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.value_sources.push_back(Source(request, "goal.position_m[2]", SourceKind::kExpression, "key.base * 2"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  const auto &inputs = std::get<AttemptInputs>(resolved);
  const CanonicalValue parameters = Json(inputs.parameters);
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
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Move();
  request.value_sources.push_back(Source(request, "goal.position_m[2]", SourceKind::kExpression, "key.base * 2"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code(), codes::kExpressionEvaluationFailed);
  EXPECT_EQ(Member(PresentedDetails(failure), "input_problem"), Text("missing"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_kind"), Text("expression"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_reference"), Text("key.base * 2"));
}

TEST(AttemptInputs, AFieldSourceReadsOneFieldAndAnAbsentFieldIsMissing) {
  KeyDeclaration result = Key("pick", "pick_result");
  result.fields = {KeyField{"count", "int64"}, KeyField{"ok", "bool"}};
  auto store = OpenStore(Program({result}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput(
      "pick",
      CanonicalValue(CanonicalValue::Object{{"count", Int(3)}, {"ok", CanonicalValue(true)}}),
      OperatorOrigin())));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Request("repeat", "loop");
  request.value_sources.push_back(Source(request, "num_cycles", SourceKind::kBlackboardField, "pick", "count"));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  EXPECT_EQ(Member(Json(std::get<AttemptInputs>(resolved).parameters).as_object(), "num_cycles"), Int(3));
  request.value_sources.back().field = "missing";
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  EXPECT_EQ(Member(PresentedDetails(std::get<NodeFailure>(missing)), "source_reference"),
            Text("pick.missing"));
}

AttemptInputRequest MoveWithSceneObjectKey(std::optional<std::string> field = std::nullopt) {
  Object selection{{"kind", Text("scene_object")}, {"blackboard_key", Text("picked")}};
  if (field.has_value())
    selection.emplace_back("field", Text(*field));
  auto row = Obj({{"rule_id", Text("tip")},
                  {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                  {"b", Arr({Obj(std::move(selection))})},
                  {"contact", Obj({})}});
  return Request("motion.move_to_pose", "move", {{"goal", Goal(0.3)}, {"collision_rules", Arr({row})}});
}

void ExpectSceneObjectKeyFailure(const ValueStore &store, const AttemptInputRequest &request,
                                 const char *input_problem) {
  const auto resolved = ResolveAttemptInputs(store, Catalog(), request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_EQ(failure.code(), codes::kNodeInputUnavailable);
  EXPECT_EQ(Member(PresentedDetails(failure), "input_problem"), Text(input_problem));
  EXPECT_EQ(Member(PresentedDetails(failure), "path"), Text("collision_rules[0].b[0].blackboard_key"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_kind"), Text("blackboard_key"));
  EXPECT_EQ(Member(PresentedDetails(failure), "source_reference"), Text("picked"));
}

TEST(AttemptInputs, ASceneObjectKeyWithNoValueFailsBeforeConversion) {
  auto store = OpenStore(Program({Key("picked", "string")}));
  ExpectSceneObjectKeyFailure(*store, MoveWithSceneObjectKey(), "missing");
}

TEST(AttemptInputs, ASceneObjectKeyWithAnEmptyValueFailsBeforeConversion) {
  auto store = OpenStore(Program({Computed("picked", "string", "\"\"")}));
  ExpectSceneObjectKeyFailure(*store, MoveWithSceneObjectKey(), "invalid");
}

TEST(AttemptInputs, ASceneObjectKeyWithAnEmptyOrAbsentFieldFailsBeforeConversion) {
  auto picked = Key("picked", "scene_selection_result");
  picked.fields = {KeyField{"outcome", "string"}, KeyField{"selected_object_id", "scene_resource"}};
  auto store = OpenStore(Program({picked}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput(
      "picked", Obj({{"outcome", Text("no_match")}, {"selected_object_id", Text("")}}), OperatorOrigin())));
  ExpectSceneObjectKeyFailure(*store, MoveWithSceneObjectKey("selected_object_id"), "invalid");
  ExpectSceneObjectKeyFailure(*store, MoveWithSceneObjectKey("other"), "invalid");
}

// M3 (OD-650 (1)) through the attempt: a Set value's pose resolved from a
// key a node wrote, in the frame of a runtime object, is a runtime value and
// is accepted (the consumer checks the frame live). The same pose from an
// authored source (a Program parameter) still names a declared resource.
// A literal is not checked again at the attempt (OD-493): the Program's
// Apply checks it (program_contract.cpp verify_stored_pose). Check value and
// Wait for value take only bool, int64, float64 and string keys.
TEST(AttemptInputs, ASourcedPoseInARuntimeObjectsFrameFollowsItsSource) {
  const CanonicalValue pose(Object{
      {"frame_ref", CanonicalValue(Object{{"kind", CanonicalValue("scene_resource")},
                                          {"scene_resource_id", CanonicalValue("bin_camera.part.3.0")}})},
      {"position_m", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.1), CanonicalValue(0.0), CanonicalValue(0.2)})},
      {"orientation", CanonicalValue(Object{{"xyzw", CanonicalValue(CanonicalValue::Array{
                                                          CanonicalValue(0.0), CanonicalValue(0.0), CanonicalValue(0.0),
                                                          CanonicalValue(1.0)})}})}});
  auto store = OpenStore(Program({Key("seen", "stored_pose"), Key("place", "stored_pose")},
                                 {ParameterDeclaration{"fixed", "stored_pose", pose}}));
  WriteNodeResult(*store, "seen", pose, "locate");
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest from_key = Request("logic.set_value", "copy", {{"key", CanonicalValue("place")}});
  from_key.value_sources.push_back(FromKey(from_key, "value", "seen"));
  EXPECT_TRUE(std::holds_alternative<AttemptInputs>(ResolveAttemptInputs(*store, catalog, from_key)));
  AttemptInputRequest authored = Request("logic.set_value", "copy", {{"key", CanonicalValue("place")}});
  authored.value_sources.push_back(Source(authored, "value", SourceKind::kProgramParameter, "fixed"));
  auto refused = ResolveAttemptInputs(*store, catalog, authored);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(refused));
  // The failure's input_problem is "invalid" or "missing"; its finding
  // names the kind (an undeclared scene resource).
  const CanonicalValue::Object details = PresentedDetails(std::get<NodeFailure>(refused));
  EXPECT_EQ(Member(details, "input_problem"), Text("invalid"));
  const CanonicalValue problem = Member(details, "problem");
  EXPECT_EQ(Member(problem.as_object(), "problem"), Text("unknown_reference"));
}

// The motions of a planned pick read its result as Plan pick sequence stores
// it: each pose in the base frame the plan was made in.
TEST(AttemptInputs, AMotionTakesItsGoalAndPathFromAStoredPickPlan) {
  const auto list = [](CanonicalValue::Array items) { return CanonicalValue(std::move(items)); };
  const CanonicalValue pose(Object{
      {"frame_ref",
       CanonicalValue(Object{{"kind", CanonicalValue("target_frame")},
                             {"frame", CanonicalValue(Object{{"component_id", CanonicalValue("lite6_robot")},
                                                             {"frame_id", CanonicalValue("base")}})}})},
      {"position_m", list({CanonicalValue(0.1), CanonicalValue(0.0), CanonicalValue(0.2)})},
      {"orientation", CanonicalValue(Object{{"xyzw", list({CanonicalValue(1.0), CanonicalValue(0.0),
                                                           CanonicalValue(0.0), CanonicalValue(0.0)})}})}});
  const CanonicalValue plan(Object{
      {"approach_pose", pose}, {"descend_path", list({pose, pose})}, {"pick_pose", pose},
      {"retreat_path", list({pose, pose})}, {"retreat_pose", pose},
      {"selected_object_id", CanonicalValue("part")},
      {"tool_position", CanonicalValue(Object{{"kind", CanonicalValue("linear_m")}, {"value_m", CanonicalValue(0.0)}})}});
  auto store = OpenStore(Program({Key("plan", "pick_planning_result")}));
  WriteNodeResult(*store, "plan", plan, "plan_pick");
  struct Use {
    const char *node;
    const char *parameter;
    const char *field;
    link::ProgramValueType type;
  };
  for (const Use &use : {Use{"motion.move_to_pose", "goal", "approach_pose", link::ProgramValueType::stored_pose},
                         Use{"motion.follow_cartesian_path", "path", "descend_path",
                             link::ProgramValueType::cartesian_path}}) {
    SCOPED_TRACE(use.field);
    AttemptInputRequest request = Request(use.node, "move");
    request.value_sources.push_back(
        Source(request, use.parameter, SourceKind::kBlackboardField, "plan", use.field));
    request.value_sources.back().value_type = use.type;
    const auto resolved = ResolveAttemptInputs(*store, Catalog(), request);
    if (const auto *failure = std::get_if<NodeFailure>(&resolved)) {
      const CanonicalValue::Object details = PresentedDetails(*failure);
      const CanonicalValue problem = Member(details, "problem");
      ADD_FAILURE() << Member(problem.as_object(), "path").as_string() << ": "
                    << Member(problem.as_object(), "problem").as_string();
      continue;
    }
    EXPECT_NE(Json(std::get<AttemptInputs>(resolved).parameters).find_object_member(use.parameter), nullptr);
  }
}

TEST(AttemptInputs, UnknownAndMissingParametersAndACatalogProblemAreNamed) {
  auto store = OpenStore(Program({Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(1.5))}));
  const CatalogParameterRules &catalog = Catalog();
  // OD-493: literals are typed when the Program is read; an unknown
  // parameter is refused there, naming it.
  {
    const auto kind = *params::KindOf("motion.move_to_pose");
    params::Parameters typed;
    const auto unknown =
        params::FromCanonicalValue(kind, CanonicalValue(Object{{"goal", Goal(0.3)}, {"bogus", Int(1)}}), typed);
    ASSERT_TRUE(unknown.has_value());
    EXPECT_EQ(unknown->code, params::ValueProblem::kUnknownMember);
    EXPECT_EQ(unknown->member, "bogus");
  }
  // OD-499 (60) P4: a missing required parameter is refused at Apply (C23),
  // by the Program loader (manyforge_behavior program.py "is missing
  // required catalog parameter", test_program_cutover.py
  // `missing_required_parameter`); an Applied Program always has it, so the
  // attempt does not check it again.
  // The catalog's check of a sourced value (OD-493: only sourced values are
  // checked at run time): velocity_scale must be in (0, 1].
  AttemptInputRequest sourced = Move();
  sourced.value_sources.push_back(FromKey(sourced, "velocity_scale", "speed"));
  auto refused = ResolveAttemptInputs(*store, catalog, sourced);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(refused));
  EXPECT_EQ(Member(PresentedDetails(std::get<NodeFailure>(refused)), "input_problem"), Text("invalid"));
}

TEST(CompositeParameters, ARepeatCountFromAKeyIsResolvedAtEachAttempt) {
  auto store = OpenStore(Program({Key("cycles", "int64", KeyAccess::kReadWrite, Int(2))}));
  const CatalogParameterRules &catalog = Catalog();
  AttemptInputRequest request = Request("repeat", "loop");
  request.value_sources.push_back(FromKey(request, "num_cycles", "cycles"));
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
