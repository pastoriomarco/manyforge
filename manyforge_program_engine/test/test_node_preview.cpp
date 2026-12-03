// RP-11: the node-correction preview is one effect-free read
// (node_preview.hpp). Reference (kept):
// manyforge_program_runner/tests/test_node_correction_preview.py. The
// execution request it is compared with is the motion node's own submit
// (MotionAction through the test rig), built by the same payload builder.
// The run-level checks (identity, held attempt, the reply's members) are in
// test_run_starter.cpp; the path check in test_engine_surface.cpp.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_preview.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <set>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
namespace codes = core::error_codes;

const std::string kKey = "0123456789abcdef0123456789abcdef";

[[nodiscard]] CanonicalValue Parameter(const char *id, CanonicalValue schema) {
  return Obj({{"id", Text(id)}, {"schema", std::move(schema)}});
}

[[nodiscard]] CanonicalValue Open() { return Obj({{"type", Text("object")}, {"additional_properties", Flag(true)}}); }

/// The catalog's move_to_joint_target, move_to_pose and set_value, with
/// the schemas the proposals are checked against.
[[nodiscard]] CanonicalValue Catalog() {
  const CanonicalValue joint = Obj({{"type", Text("object")},
                                    {"properties", Obj({{"joint_name", Obj({{"type", Text("string")}})},
                                                        {"position_rad", Obj({{"type", Text("float")}})}})},
                                    {"required", Arr({Text("joint_name"), Text("position_rad")})}});
  const CanonicalValue capability = Arr({Obj({{"capability_id", Text("execution.trajectory.execute")},
                                              {"scope", Text("target_binding")},
                                              {"target_parameter", Text("target")}})});
  const CanonicalValue execution = Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)},
                                        {"owner_api", Text("kernel.operation")}});
  const auto common = [&](CanonicalValue::Array extra) {
    CanonicalValue::Array parameters{
        Parameter("target", Open()),
        Parameter("tcp_endpoint", Open()),
        Parameter("velocity_scale", Obj({{"type", Text("float")},
                                         {"constraints", Obj({{"min_exclusive", Num(0.0)},
                                                              {"max_inclusive", Num(1.0)}})}})),
        Parameter("planner", Obj({{"type", Text("object")},
                                  {"properties", Obj({{"planner_id", Obj({{"type", Text("string")}})}})},
                                  {"additional_properties", Flag(false)}})),
        Parameter("collision_rules", Obj({{"type", Text("array")}})),
        Parameter("target_mode", Obj({{"type", Text("enum")}, {"values", Arr({Text("absolute"), Text("relative")})}}))};
    for (auto &parameter : extra)
      parameters.push_back(std::move(parameter));
    return Arr(std::move(parameters));
  };
  return Obj(
      {{"api_version", Text("manyforge.node_catalog.v4")},
       {"entries",
        Arr({Obj({{"id", Text("motion.move_to_joint_target")},
                  {"parameters", common({Parameter("goal", Obj({{"type", Text("array")}, {"items", joint}}))})},
                  {"required_capabilities", capability},
                  {"execution", execution}}),
             Obj({{"id", Text("motion.move_to_pose")},
                  {"parameters", common({Parameter("goal", Open())})},
                  {"required_capabilities", capability},
                  {"execution", execution}}),
             Obj({{"id", Text("logic.set_value")},
                  {"parameters", Arr({Parameter("key", Obj({{"type", Text("string")}})),
                                      Parameter("value", Obj({{"type", Text("float")}}))})},
                  {"blackboard", Obj({{"reads", Arr({})},
                                      {"writes", Arr({Obj({{"key_parameter", Text("key")}})})}})},
                  {"execution", Obj({{"awaits_result", Flag(false)}, {"cancellable", Flag(false)},
                                     {"owner_api", Text("orchestration.blackboard")}})}})})}});
}

[[nodiscard]] CanonicalValue Joint(const char *name, const double position) {
  return Obj({{"joint_name", Text(name)}, {"position_rad", Num(position)}});
}

[[nodiscard]] Object JointMove() {
  return {{"target", Target()},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Arr({Joint("shoulder", -1.2), Joint("elbow", 1.0)})},
          {"velocity_scale", Num(0.5)},
          {"collision_rules", Arr({})}};
}

const CanonicalValue::Array kNewGoal{Joint("shoulder", 0.1), Joint("elbow", 0.9)};

class NodePreviewTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto read = CatalogParameterRules::FromCatalog(catalog_);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
    rules_ = std::get<std::shared_ptr<const CatalogParameterRules>>(read);
    store_ = OpenStore(Program({Key(NodeOutcomeKey("move"), "string", KeyAccess::kRead,
                                    Text(std::string(kNodeOutcomeNone))),
                                Key("speed", "float64", KeyAccess::kReadWrite, Num(0.5)),
                                Key("unset", "float64")}));
    leaf_.inputs.node_id = "motion.move_to_joint_target";
    leaf_.inputs.node_instance_id = "move";
    leaf_.inputs.parameters = JointMove();
  }
  [[nodiscard]] NodePreviewRequest Request(std::vector<ProposedInput> proposed = {}) const {
    NodePreviewRequest request;
    request.request_key = kKey;
    request.program_run_id = 7U;
    request.program_revision = "rev-1";
    request.program_binding_id = "binding-1";
    request.node_instance_id = "move";
    request.node_attempt_id = 1U;
    request.proposed = std::move(proposed);
    return request;
  }
  [[nodiscard]] std::variant<NodePreviewOutcome, TypedError> Preview(std::vector<ProposedInput> proposed = {}) {
    return PreviewNode(NodePreviewCapture{*store_, *rules_, catalog_, binding_, leaf_}, Request(std::move(proposed)));
  }
  [[nodiscard]] NodePreviewOutcome Previewed(std::vector<ProposedInput> proposed = {}) {
    auto previewed = Preview(std::move(proposed));
    EXPECT_TRUE(std::holds_alternative<NodePreviewOutcome>(previewed))
        << std::get<TypedError>(previewed).code << ": " << std::get<TypedError>(previewed).message;
    return std::holds_alternative<NodePreviewOutcome>(previewed) ? std::get<NodePreviewOutcome>(previewed)
                                                                 : NodePreviewOutcome{};
  }
  [[nodiscard]] std::string Refusal(std::vector<ProposedInput> proposed) {
    auto previewed = Preview(std::move(proposed));
    return std::holds_alternative<TypedError>(previewed) ? std::get<TypedError>(previewed).code : std::string();
  }
  [[nodiscard]] static const Object &PayloadOf(const CanonicalValue &operation) {
    return Member(Member(operation.as_object(), "participants").as_array()[0].as_object(), "payload").as_object();
  }
  [[nodiscard]] static Object Without(Object payload, const std::set<std::string> &names) {
    std::erase_if(payload, [&names](const auto &member) { return names.contains(member.first); });
    return payload;
  }
  /// The payload the node's own submit carries (its execution request).
  [[nodiscard]] Object Executed() {
    Rig rig({Key(NodeOutcomeKey("move"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))});
    auto action = rig.Make("motion.move_to_joint_target", JointMove(), "move");
    auto context = rig.Context("move");
    EXPECT_TRUE(action->Enter(context).running());
    EXPECT_EQ(context.Last().command, "submit");
    return PayloadOf(Member(context.Last().members, "operation"));
  }

  CanonicalValue catalog_{Catalog()};
  std::shared_ptr<const CatalogParameterRules> rules_;
  std::unique_ptr<ValueStore> store_;
  PermissiveBinding binding_;
  LeafCapture leaf_;
};

// test_held_run_preview_is_the_execution_request_and_has_no_effects.
TEST_F(NodePreviewTest, TheExactPreviewIsTheExecutionRequestAndHasNoEffects) {
  const auto before = store_->CurrentValues().size();
  const auto executed = Executed();
  const NodePreviewOutcome exact = Previewed();
  EXPECT_FALSE(exact.unavailable.has_value());
  EXPECT_EQ(exact.node_id, "motion.move_to_joint_target");
  EXPECT_EQ(exact.target, Target());
  ASSERT_TRUE(exact.operation.is_object());
  const Object &operation = exact.operation.as_object();
  // The captured identities, the preview's own key, no scene revision.
  EXPECT_EQ(Member(operation, "program_binding_id"), Text("binding-1"));
  EXPECT_EQ(Member(operation, "program_revision"), Text("rev-1"));
  EXPECT_EQ(Member(operation, "program_run_id"), Int(7));
  EXPECT_TRUE(Member(operation, "expected_scene_revision").is_null());
  EXPECT_EQ(Member(Member(operation, "request_context").as_object(), "request_key"), Text(kKey));
  const Object &participant = Member(operation, "participants").as_array()[0].as_object();
  EXPECT_EQ(participant.size(), 4U);  // no execution_scope
  EXPECT_TRUE(Member(participant, "action_span").is_null());
  EXPECT_EQ(Member(participant, "required_capability_id"), Text("execution.trajectory.execute"));
  const Object &payload = PayloadOf(exact.operation);
  EXPECT_EQ(Without(payload, {"move_id"}), Without(executed, {"move_id"}));
  EXPECT_EQ(Member(payload, "move_id"), Text(kKey));  // one preview, its own key
  EXPECT_EQ(Member(Member(payload, "speed_profile").as_object(), "velocity_scale"), Num(0.5));
  EXPECT_EQ(store_->CurrentValues().size(), before);  // nothing written
  EXPECT_EQ(std::get<CanonicalValue>(store_->Read(NodeOutcomeKey("move"))), Text(std::string(kNodeOutcomeNone)));
}

// test_held_run_preview_is_the_execution_request_and_has_no_effects (the
// proposed half): a proposal replaces its value and shadows a value source.
TEST_F(NodePreviewTest, AProposalReplacesItsValueAndShadowsTheSourceAtItsPath) {
  leaf_.inputs.value_sources = {{"velocity_scale", ValueSourceSpec{"blackboard_key", "speed", {}, {}}}};
  const NodePreviewOutcome exact = Previewed();
  const NodePreviewOutcome proposed =
      Previewed({ProposedInput{"goal", Arr(kNewGoal)}, ProposedInput{"velocity_scale", Num(0.25)}});
  ASSERT_FALSE(proposed.unavailable.has_value());
  const Object &exact_payload = PayloadOf(exact.operation);
  const Object &payload = PayloadOf(proposed.operation);
  EXPECT_EQ(Member(Member(exact_payload, "speed_profile").as_object(), "velocity_scale"), Num(0.5));
  EXPECT_EQ(Member(Member(payload, "motion").as_object(), "positions_rad"), Arr({Num(0.1), Num(0.9)}));
  EXPECT_EQ(Member(Member(payload, "speed_profile").as_object(), "velocity_scale"), Num(0.25));
  EXPECT_EQ(Without(payload, {"move_id", "motion", "speed_profile"}),
            Without(exact_payload, {"move_id", "motion", "speed_profile"}));
  ASSERT_TRUE(exact.parameters_digest.has_value() && proposed.parameters_digest.has_value());
  EXPECT_NE(*exact.parameters_digest, *proposed.parameters_digest);
  EXPECT_EQ(std::get<CanonicalValue>(store_->Read("speed")), Num(0.5));
}

// test_deep_proposal_patches_the_resolved_value.
TEST_F(NodePreviewTest, ADeepProposalPatchesTheResolvedValue) {
  const NodePreviewOutcome result = Previewed({ProposedInput{"goal[0].position_rad", Num(-0.3)}});
  EXPECT_EQ(Member(Member(PayloadOf(result.operation), "motion").as_object(), "positions_rad"),
            Arr({Num(-0.3), Num(1.0)}));
}

// test_foreign_or_invalid_preview_input_is_refused_without_effect.
TEST_F(NodePreviewTest, AForeignOrInvalidProposalIsRefusedWithoutEffect) {
  const auto before = store_->CurrentValues().size();
  const std::vector<std::vector<ProposedInput>> refused{
      {ProposedInput{"target_role", Text("other_arm")}},
      {ProposedInput{"planner", Obj({{"optimize", Text("balanced")}})}},
      {ProposedInput{"speed", Num(1.0)}},
      {ProposedInput{"velocity_scale", Text("fast")}},
      {ProposedInput{"goal[9].position_rad", Num(0.1)}},
      {ProposedInput{"goal", Arr(kNewGoal)}, ProposedInput{"goal[0].position_rad", Num(0.1)}},
      // Of a collision rule only a row's clearance can be proposed.
      {ProposedInput{"collision_rules",
                     Arr({Obj({{"rule_id", Text("tip_on_objects")},
                               {"a", Arr({Obj({{"kind", Text("active_tcp_contact_bodies")}})})},
                               {"b", Arr({Obj({{"kind", Text("scene_objects")}})})},
                               {"contact", Obj({})}})})}},
      // Target, capability and binding-row parameters keep the capture.
      {ProposedInput{"target", Target("other")}},
      {ProposedInput{"tcp_endpoint", Obj({{"kind", Text("current")}})}},
      {ProposedInput{"goal[", Num(0.1)}},
  };
  for (const auto &proposals : refused)
    EXPECT_EQ(Refusal(proposals), codes::kProgramNodePreviewInputInvalid) << proposals.front().path;
  EXPECT_EQ(store_->CurrentValues().size(), before);
}

TEST_F(NodePreviewTest, OnlyAClearanceOfACollisionRuleRowMayBeProposed) {
  leaf_.inputs.parameters = JointMove();
  for (auto &[name, value] : leaf_.inputs.parameters)
    if (name == "collision_rules")
      value = Arr({Obj({{"rule_id", Text("tip")}, {"clearance_m", Num(0.01)}})});
  const NodePreviewOutcome result = Previewed({ProposedInput{"collision_rules[0].clearance_m", Num(0.02)}});
  EXPECT_FALSE(result.unavailable.has_value());
  EXPECT_EQ(Member(Member(PayloadOf(result.operation), "collision_rules").as_array()[0].as_object(), "clearance_m"),
            Num(0.02));
}

// A sourced input that cannot be resolved now is the reply's unavailable
// reason (`input_failure_reason`), not a refusal.
TEST_F(NodePreviewTest, AnUnresolvableSourcedInputMakesThePreviewUnavailable) {
  leaf_.inputs.value_sources = {{"velocity_scale", ValueSourceSpec{"blackboard_key", "unset", {}, {}}}};
  const NodePreviewOutcome result = Previewed();
  ASSERT_TRUE(result.unavailable.has_value());
  EXPECT_EQ(result.unavailable->first, codes::kNodeInputUnavailable);
  EXPECT_TRUE(result.node_id.empty());
  EXPECT_TRUE(result.operation.is_null());
  // Proposing the sourced value shadows the source: the preview is made.
  EXPECT_FALSE(Previewed({ProposedInput{"velocity_scale", Num(0.3)}}).unavailable.has_value());
}

// production_ports.py `motion_preview_intent`: what the native preview
// cannot evaluate exactly is unavailable, never approximated.
TEST_F(NodePreviewTest, ANonMotionNodeARelativeTargetAndAGoalFrameAreUnavailable) {
  leaf_.inputs.node_id = "motion.move_to_pose";
  // A relative goal stated in the base frame (no frame of its own).
  const CanonicalValue in_base = Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.0)})},
                                      {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
  leaf_.inputs.parameters = {{"target", Target()},
                             {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                             {"goal", in_base},
                             {"target_mode", Text("relative")}};
  auto result = Previewed();
  ASSERT_TRUE(result.unavailable.has_value());
  EXPECT_EQ(result.unavailable->first, "relative_motion_preview_unsupported");
  EXPECT_EQ(result.node_id, "motion.move_to_pose");  // the inputs resolved
  EXPECT_TRUE(result.operation.is_null());
  // An absolute goal in another frame (the cell's).
  leaf_.inputs.parameters = {{"target", Target()},
                             {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
                             {"goal", Pose()},
                             {"target_mode", Text("absolute")}};
  result = Previewed();
  ASSERT_TRUE(result.unavailable.has_value());
  EXPECT_EQ(result.unavailable->first, "goal_frame_motion_preview_unsupported");
  leaf_.inputs.node_id = "logic.set_value";
  leaf_.inputs.parameters = {{"key", Text("speed")}, {"value", Num(0.7)}};
  result = Previewed();
  ASSERT_TRUE(result.unavailable.has_value());
  EXPECT_EQ(result.unavailable->first, codes::kNodeMotionPreviewUnsupported);
  // The key parameter keeps the captured meaning.
  EXPECT_EQ(Refusal({ProposedInput{"key", Text("other")}}), codes::kProgramNodePreviewInputInvalid);
}

TEST(NodePreviewRequest, TheBodyIsTheRequestModelsShape) {
  const std::string digest = "sha256:" + std::string(64U, 'a');
  Object body{{"schema_version", Text(std::string(kNodePreviewRequestSchema))},
              {"request_key", Text(kKey)},
              {"program_run_id", Int(3)},
              {"program_revision", Text(digest)},
              {"program_binding_id", Text(digest)},
              {"node_instance_id", Text("move")},
              {"node_attempt_id", Int(2)},
              {"proposed_inputs", Arr({Obj({{"path", Text("goal")}, {"value", Num(1.0)}})})}};
  const auto request = DecodeNodePreviewRequest(3U, body);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->node_attempt_id, 2U);
  ASSERT_EQ(request->proposed.size(), 1U);
  EXPECT_EQ(request->proposed[0].path, "goal");
  // A repeated path, an unknown member or another schema: malformed.
  Object repeated = body;
  repeated.back().second = Arr({Obj({{"path", Text("goal")}, {"value", Num(1.0)}}),
                                Obj({{"path", Text("goal")}, {"value", Num(2.0)}})});
  EXPECT_FALSE(DecodeNodePreviewRequest(3U, repeated).has_value());
  Object extra = body;
  extra.emplace_back("source_label", Text("operator_ui"));
  EXPECT_FALSE(DecodeNodePreviewRequest(3U, extra).has_value());
  Object other = body;
  other.front().second = Text("manyforge.program_node_correction_preview_request.v1");
  EXPECT_FALSE(DecodeNodePreviewRequest(3U, other).has_value());
}

}  // namespace
}  // namespace manyforge::program_engine::test
