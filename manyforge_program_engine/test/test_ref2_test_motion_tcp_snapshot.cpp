// S2.8 reference port: manyforge_behavior/tests/test_motion_tcp_snapshot.py.
// A motion's direct TCP references (an entry or a default of a target) reach
// the native selection unchanged; a malformed reference is refused by the
// typed parameter reader (OD-493); the captured references are checked by
// the production binding (ProgramBindingView, run_starter.cpp).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <memory>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

[[nodiscard]] CanonicalValue::Object MoveParameters(const CanonicalValue &tcp_endpoint) {
  return {{"target", Target("robot.1", "arm.command")},
          {"base_frame", Obj({{"component_id", Text("robot.1")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", tcp_endpoint},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_frozen_direct_tcp_references_reach_native_selection
TEST(MotionTcpSnapshot, FrozenDirectTcpReferencesReachNativeSelection) {
  const CanonicalValue entry =
      Obj({{"kind", Text("entry")},
           {"target", Target("robot.1", "arm.command")},
           {"frame", FrameOf("tool.1", "tcp")}});
  const CanonicalValue default_of_target =
      Obj({{"kind", Text("default_of_target")}, {"target", Target("tool.1", "gripper.command")}});
  for (const CanonicalValue &selector : {entry, default_of_target}) {
    Rig rig({OutcomeKey()});
    auto action = rig.Make("motion.move_to_pose", MoveParameters(selector));
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const auto &operation = Member(context.Last().members, "operation").as_object();
    const auto &payload =
        Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
    EXPECT_EQ(Member(payload, "tcp_endpoint"), selector);
  }
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_unbound_or_ambiguous_captured_references_are_refused
// (the captured frame reference is checked against the Program Binding's
// frame bindings: absent, ambiguous, or exactly one).
TEST(MotionTcpSnapshot, UnboundOrAmbiguousCapturedReferencesAreRefused) {
  const CanonicalValue identity = FrameOf("tool.1", "tcp");
  const params::FrameReference frame{"tool.1", "tcp"};
  const std::string digest = "sha256:" + std::string(64U, '0');
  // The typed binding (l2.fbs ProgramBindingDocument) from its JSON, every
  // required member spelled out; the builder owns the bytes.
  std::vector<std::unique_ptr<flatbuffers::FlatBufferBuilder>> documents;
  const auto binding_with = [&](CanonicalValue::Array frame_rows) -> const link::ProgramBindingDocument & {
    const CanonicalValue json =
        Obj({{"api_version", Text("manyforge.program_binding.v4")},
             {"program_revision", Text(digest)},
             {"program_binding_id", Text(digest)},
             {"retained_bundle_id", Text(digest)},
             {"graph_revision", Text(digest)},
             {"node_environment", Obj({{"catalog_digest", Text(digest)}, {"catalog_id", Text("catalog")},
                                       {"content_version", Text("1")}, {"environment_digest", Text(digest)}})},
             {"node_policies", Arr({})},
             {"provenance", Obj({{"binding_compiler_contract_digest", Text(digest)},
                                 {"resolved_output_records", Arr({})}, {"source_records", Arr({})}})},
             {"component_bindings", Arr({})},
             {"frame_bindings", Arr(std::move(frame_rows))},
             {"collision_body_bindings", Arr({})},
             {"collision_rule_bodies", Arr({})},
             {"signal_bindings", Arr({})},
             {"target_bindings", Arr({})}});
    auto &builder = *documents.emplace_back(std::make_unique<flatbuffers::FlatBufferBuilder>());
    builder.Finish(flatbuffers::Offset<link::ProgramBindingDocument>(
        link::json_view::FromJson(builder, link::json_view::TableIndex("ProgramBindingDocument"), json).o));
    return *flatbuffers::GetRoot<link::ProgramBindingDocument>(builder.GetBufferPointer());
  };
  const auto row = Obj({{"reference", identity}, {"compiled_frame_name", Text("tool_tcp")},
                        {"model_instance_id", Text("model")}, {"model_revision", Text("revision")}});
  auto absent = ProgramBindingView::Read(binding_with({}), nullptr, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(absent));
  const auto missing = std::get<std::unique_ptr<ProgramBindingView>>(absent)->RequireCapturedFrame(frame, "frame");
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(missing->code(), "owner_request_failed");
  EXPECT_EQ(missing->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *missing_details = missing->error().details_as_owner_state();
  ASSERT_NE(missing_details, nullptr);
  const auto *missing_problem = missing_details->problem();
  ASSERT_NE(missing_problem, nullptr);
  EXPECT_EQ(missing_problem->path()->string_view(), "frame");
  EXPECT_EQ(missing_problem->problem(), link::ProblemKind::missing);

  auto twice = ProgramBindingView::Read(binding_with({row, row}), nullptr, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(twice));
  const auto ambiguous = std::get<std::unique_ptr<ProgramBindingView>>(twice)->RequireCapturedFrame(frame, "frame");
  ASSERT_TRUE(ambiguous.has_value());
  EXPECT_EQ(ambiguous->code(), "owner_request_failed");
  EXPECT_EQ(ambiguous->reason(), std::optional<ErrorReason>(ErrorReason::binding_invalid));
  const auto *ambiguous_details = ambiguous->error().details_as_owner_state();
  ASSERT_NE(ambiguous_details, nullptr);
  const auto *ambiguous_problem = ambiguous_details->problem();
  ASSERT_NE(ambiguous_problem, nullptr);
  EXPECT_EQ(ambiguous_problem->path()->string_view(), "frame");
  EXPECT_EQ(ambiguous_problem->problem(), link::ProblemKind::ambiguous_reference);

  auto once = ProgramBindingView::Read(binding_with({row}), nullptr, 0U);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ProgramBindingView>>(once));
  EXPECT_FALSE(std::get<std::unique_ptr<ProgramBindingView>>(once)->RequireCapturedFrame(frame, "frame").has_value());
}

// KEEP-AS-REFERENCE test_motion_tcp_snapshot.py::test_frozen_malformed_direct_tcp_references_are_rejected
// OD-493: a node's parameters are typed by the catalog's generated schema
// (node_parameters.fbs TcpSelector: TcpEntrySelector {target, frame},
// DefaultTcpOfTarget {target}, each a closed table), so a malformed direct
// reference is refused where the Program is read (params::FromCanonicalValue,
// the captured Program's reader), before any node exists; no Start is sent.
// The refusal moved from the node to the reader (S9 R4: pending the
// maintainer's acceptance under C7 / OD-487).
TEST(MotionTcpSnapshot, FrozenMalformedDirectTcpReferencesAreRejected) {
  const CanonicalValue target = Target("robot.1", "arm.command");
  struct Row {
    CanonicalValue selector;
    params::ValueProblem code;
    std::string_view member;
  };
  const std::vector<Row> rows{
      {Obj({{"kind", Text("entry")}, {"target", target}, {"frame", Obj({{"component_id", Text("tool.1")}})}}),
       params::ValueProblem::kMissingMember, "frame_id"},
      {Obj({{"kind", Text("entry")},
            {"target", Obj({{"component_id", Text("robot.1")}, {"command_target_id", Text("arm.command")},
                            {"extra", Text("bad")}})},
            {"frame", FrameOf("tool.1", "tcp")}}),
       // OD-499 (60) P5: the problem names the unknown member itself.
       params::ValueProblem::kUnknownMember, "extra"},
      {Obj({{"kind", Text("default_of_target")}, {"target", Obj({{"component_id", Text("tool.1")}})}}),
       params::ValueProblem::kMissingMember, "command_target_id"},
  };
  for (const Row &row : rows) {
    SCOPED_TRACE(row.member);
    params::Parameters typed;
    const auto problem = params::FromCanonicalValue(*params::KindOf("motion.move_to_pose"),
                                                    Obj(MoveParameters(row.selector)), typed);
    ASSERT_TRUE(problem.has_value());
    EXPECT_EQ(problem->code, row.code);
    EXPECT_EQ(problem->member, row.member);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
