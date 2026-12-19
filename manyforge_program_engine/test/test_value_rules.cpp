// OD-470 (c), (o), (x): the Program's value rules restored from 0.3.1
// (orchestration_values.py `validate_blackboard_value`, program.py
// `validate_key_value`, `validate_pose_frame`, `_validate_captured_frame`)
// with 0.3.1's outcomes, and the Program value bounds. Each rule
// is pinned with its refusal path and problem; the outcomes per path: a node write
// `blackboard_write_failed`, an operator write the same, a persistent
// operator edit `persistent_key_value_invalid` with the frame details, a
// restored value breaking a rule dropped with the `value_invalid` notice, a
// restored value beyond the capacity loaded as it is. The
// end-to-end-style tests read a Program v5 document and the Applied
// selection's computed frame facts the way the engine does at run start and
// for a stored-value edit.

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(Array array) { return CanonicalValue(std::move(array)); }
[[nodiscard]] CanonicalValue N(const double value) { return CanonicalValue(value); }

[[nodiscard]] CanonicalValue CellFrame() { return O({{"kind", Text("cell_frame")}}); }
[[nodiscard]] CanonicalValue SceneFrame(const std::string &id) {
  return O({{"kind", Text("scene_resource")}, {"scene_resource_id", Text(id)}});
}
[[nodiscard]] CanonicalValue TargetFrame(const std::string &component, const std::string &frame) {
  return O({{"kind", Text("target_frame")},
            {"frame", O({{"component_id", Text(component)}, {"frame_id", Text(frame)}})}});
}
[[nodiscard]] CanonicalValue PoseIn(const CanonicalValue &frame) {
  return O({{"frame_ref", frame},
            {"position_m", A({N(0.1), N(0.0), N(0.2)})},
            {"orientation", O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}})}});
}

/// Facts as the Manager computes them: arm/base matches one frame,
/// arm/twice two.
[[nodiscard]] FrameFacts Facts() { return {{{"arm", "base"}, 1}, {{"arm", "twice"}, 2}}; }

[[nodiscard]] std::shared_ptr<const ProgramValues> Rules(std::vector<KeyDeclaration> keys,
                                                         std::optional<FrameFacts> facts = std::nullopt,
                                                         ValueCapacity capacity = {}) {
  ProgramValuesInput input;
  input.keys = std::move(keys);
  input.scene_resource_ids = {"bin", "table"};
  input.frame_facts = std::move(facts);
  input.capacity = capacity;
  auto compiled = ProgramValues::Compile(std::move(input));
  if (auto *refused = std::get_if<TypedError>(&compiled)) {
    ADD_FAILURE() << ErrorJson(*refused);
    std::abort();
  }
  return std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled));
}

[[nodiscard]] std::optional<ValueProblem> CheckOf(const ProgramValues &program, const std::string &key,
                                                 const CanonicalValue &value,
                                                 std::optional<FrameRefusal> *details = nullptr) {
  return program.Check(*program.Find(key), value, "blackboard key '" + key + "'", ValueProvenance::kAuthored,
                       details);
}

/// `refused` names `path` with `problem`.
void ExpectRefused(const std::optional<ValueProblem> &refused, std::string path, const ProblemKind problem) {
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->path, path);
  EXPECT_EQ(refused->problem, problem);
}

// ===========================================================================
// The rules, each with its refusal path and problem.
// ===========================================================================

TEST(ValueRules, ASceneResourceValueNamesADeclaredSceneResource) {
  const auto program = Rules({Key("part", "scene_resource")});
  EXPECT_FALSE(CheckOf(*program, "part", Text("bin")).has_value());
  ExpectRefused(CheckOf(*program, "part", Text("box")), "blackboard key 'part'", ProblemKind::unknown_reference);
  ExpectRefused(CheckOf(*program, "part", Text("Bin")), "blackboard key 'part'", ProblemKind::invalid_identifier);
  ExpectRefused(CheckOf(*program, "part", Text("")), "blackboard key 'part'", ProblemKind::empty);
}

// OD-650 (1): a value the run produced may name an object created at
// runtime; it is checked as a well-formed identifier only.
TEST(ValueRules, ARuntimeSceneResourceValueIsAWellFormedIdentifier) {
  const auto program = Rules({Key("part", "scene_resource")});
  const auto runtime = [&program](const CanonicalValue &value) {
    return program->Check(*program->Find("part"), value, "part", ValueProvenance::kRuntime);
  };
  EXPECT_FALSE(runtime(Text("bin_camera.part.3.0")).has_value());
  EXPECT_FALSE(runtime(Text("bin")).has_value());
  ExpectRefused(runtime(Text("Bin_camera.part.3.0")), "part", ProblemKind::invalid_identifier);
  ExpectRefused(runtime(Text("")), "part", ProblemKind::empty);
  ExpectRefused(runtime(CanonicalValue(true)), "part", ProblemKind::wrong_type);
  // The same id authored is refused.
  ExpectRefused(CheckOf(*program, "part", Text("bin_camera.part.3.0")), "blackboard key 'part'",
                ProblemKind::unknown_reference);
}

// OD-650 (1): Select next part writes the id of an object the perception
// created at runtime; a node's result names it, a malformed id is refused,
// and the Program's own values (initial, operator entry) still name a
// declared scene resource.
TEST(ValueRuleOutcomes, ANodeResultMayNameARuntimeObjectAndAuthoredValuesNameADeclaredOne) {
  auto store = OpenStore(Rules({Key("part", "scene_resource")}));
  auto selected = store->PrepareResultWrite({KeyWrite{"part", Text("bin_camera.part.3.0")}}, NodeOrigin("select"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(selected));
  ASSERT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(selected))));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part")), Text("bin_camera.part.3.0"));

  auto malformed = store->PrepareResultWrite({KeyWrite{"part", Text("bin camera")}}, NodeOrigin("select", 2U));
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(malformed));
  const NodeFailure &failure = std::get<NodeFailure>(malformed);
  EXPECT_EQ(failure.code(), codes::kBlackboardWriteFailed);
  EXPECT_TRUE(failure.has_reason(ErrorReason::value_refused));
  const auto *details = failure.error().details_as_blackboard();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->problem(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "part");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::invalid_identifier);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part")), Text("bin_camera.part.3.0"));

  // An operator's entry is authored.
  auto entered = store->WriteInput("part", Text("bin_camera.part.3.1"), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(entered));
  const auto *entered_details = std::get<TypedError>(entered).error().details_as_blackboard();
  ASSERT_NE(entered_details, nullptr);
  ASSERT_NE(entered_details->problem(), nullptr);
  EXPECT_EQ(entered_details->problem()->problem(), link::ProblemKind::unknown_reference);

  // An initial value is authored: the run does not open.
  auto opened = ValueStore::Open(
      Rules({Key("part", "scene_resource", KeyAccess::kReadWrite, Text("bin_camera.part.3.0"))}), RunId{7}, nullptr,
      {}, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_TRUE(std::get<TypedError>(opened).has_reason(ErrorReason::initial_value_invalid));
}

TEST(ValueRules, APoseFrameIsADeclaredFrame) {
  const auto program = Rules({Key("place", "stored_pose")});
  EXPECT_FALSE(CheckOf(*program, "place", PoseIn(CellFrame())).has_value());
  EXPECT_FALSE(CheckOf(*program, "place", PoseIn(SceneFrame("table"))).has_value());
  EXPECT_FALSE(CheckOf(*program, "place", PoseIn(TargetFrame("arm", "base"))).has_value());
  ExpectRefused(CheckOf(*program, "place", PoseIn(SceneFrame("shelf"))),
                "blackboard key 'place'.frame_ref.scene_resource_id", ProblemKind::unknown_reference);
  ExpectRefused(CheckOf(*program, "place", PoseIn(O({{"kind", Text("component_frame")}}))),
                "blackboard key 'place'.frame_ref.kind", ProblemKind::invalid_value);
  ExpectRefused(CheckOf(*program, "place", PoseIn(O({{"kind", Text("target_frame")}}))),
                "blackboard key 'place'.frame_ref", ProblemKind::missing);
  ExpectRefused(CheckOf(*program, "place", PoseIn(O({{"kind", Text("cell_frame")}, {"cell_id", Text("c")}}))),
                "blackboard key 'place'.frame_ref", ProblemKind::unknown_member);
  ExpectRefused(CheckOf(*program, "place", PoseIn(TargetFrame("Arm", "base"))),
                "blackboard key 'place'.frame_ref.frame.component_id", ProblemKind::invalid_identifier);
  ExpectRefused(CheckOf(*program, "place",
                        O({{"position_m", A({N(0.0), N(0.0), N(0.0)})},
                           {"orientation", O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}})}})),
                "blackboard key 'place'", ProblemKind::missing);
}

TEST(ValueRules, APoseKeysAllowedFramesBoundItsFrame) {
  KeyDeclaration place = Key("place", "stored_pose");
  place.allowed_frames = std::vector<CanonicalValue>{CellFrame(), SceneFrame("table")};
  const auto program = Rules({place});
  EXPECT_FALSE(CheckOf(*program, "place", PoseIn(SceneFrame("table"))).has_value());
  ExpectRefused(CheckOf(*program, "place", PoseIn(SceneFrame("bin"))), "blackboard key 'place'.frame_ref",
                ProblemKind::not_allowed);
}

// OD-470 (ae): the other checks of 0.3.1's `validate_key_value`, each with
// its path and problem.
TEST(ValueRules, TheTextAndListChecksOf031_OD470ae) {
  const auto program = Rules({Key("label", "string"), Key("names", "string_list")});
  EXPECT_FALSE(CheckOf(*program, "label", Text("a")).has_value());
  ExpectRefused(CheckOf(*program, "label", Text("")), "blackboard key 'label'", ProblemKind::empty);
  ExpectRefused(CheckOf(*program, "label", Text(std::string("a\0b", 3U))), "blackboard key 'label'",
                ProblemKind::too_large);
  // The bound counts characters, as Python's len: 1,000,000 two-byte
  // characters pass, one more does not.
  std::string wide;
  for (std::size_t i = 0U; i < 1000000U; ++i)
    wide += "\xc3\xa9";
  EXPECT_FALSE(CheckOf(*program, "label", Text(wide)).has_value());
  ExpectRefused(CheckOf(*program, "label", Text(wide + "x")), "blackboard key 'label'", ProblemKind::too_large);
  EXPECT_FALSE(CheckOf(*program, "names", A({Text("a"), Text("b")})).has_value());
  EXPECT_FALSE(CheckOf(*program, "names", A({})).has_value());
  ExpectRefused(CheckOf(*program, "names", A({Text("a"), Text("")})), "blackboard key 'names'[1]", ProblemKind::empty);
}

// 0.3.1 `_program_number` / `_require_safe_integer_literal` (program.py
// 258-263) on float64 values and a pose's numbers. A canonical number keeps
// no literal form, so an integral number beyond ±(2^53−1) is refused
// whatever its literal (0.3.1 accepted a float written as 1e16).
TEST(ValueRules, AnIntegerBeyondTheExactRangeIsRefused_OD470ae) {
  const auto program = Rules({Key("speed", "float64"), Key("place", "stored_pose")});
  EXPECT_FALSE(CheckOf(*program, "speed", N(9007199254740991.0)).has_value());
  EXPECT_FALSE(CheckOf(*program, "speed", N(1e300 / 1e290 + 0.5)).has_value());  // not integral
  ExpectRefused(CheckOf(*program, "speed", N(9007199254740992.0)), "blackboard key 'speed'", ProblemKind::out_of_range);
  ExpectRefused(CheckOf(*program, "place",
                        O({{"frame_ref", CellFrame()},
                           {"position_m", A({N(0.0), N(-1e16), N(0.0)})},
                           {"orientation", O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}})}})),
                "blackboard key 'place'.position_m[1]", ProblemKind::out_of_range);
}

TEST(ValueRules, ATcpEntryIsItsDirectForm_OD470ae) {
  const auto program = Rules({Key("tcp", "tcp_entry")});
  const auto entry = [](const CanonicalValue &target, const CanonicalValue &frame) {
    return O({{"target", target}, {"frame", frame}});
  };
  const CanonicalValue target = O({{"component_id", Text("tool")}, {"command_target_id", Text("gripper")}});
  const CanonicalValue frame = O({{"component_id", Text("tool")}, {"frame_id", Text("tcp")}});
  EXPECT_FALSE(CheckOf(*program, "tcp", entry(target, frame)).has_value());
  ExpectRefused(CheckOf(*program, "tcp", O({{"tcp_id", Text("gripper")}})), "blackboard key 'tcp'",
                ProblemKind::missing);
  ExpectRefused(CheckOf(*program, "tcp", O({{"target", target}, {"frame", frame}, {"x", Text("y")}})),
                "blackboard key 'tcp'", ProblemKind::unknown_member);
  ExpectRefused(CheckOf(*program, "tcp", entry(O({{"component_id", Text("tool")}, {"frame_id", Text("tcp")}}), frame)),
                "blackboard key 'tcp'.target", ProblemKind::missing);
  ExpectRefused(
      CheckOf(*program, "tcp", entry(target, O({{"component_id", Text("Tool")}, {"frame_id", Text("tcp")}}))),
      "blackboard key 'tcp'.frame.component_id", ProblemKind::invalid_identifier);
}

TEST(ValueRules, AStoredPoseHasItsClosedFieldsAndAUnitQuaternion_OD470ae) {
  const auto program = Rules({Key("place", "stored_pose")});
  const auto pose = [](const CanonicalValue &position, const CanonicalValue &orientation) {
    return O({{"frame_ref", CellFrame()}, {"position_m", position}, {"orientation", orientation}});
  };
  const CanonicalValue unit = O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}});
  const CanonicalValue origin = A({N(0.0), N(0.0), N(0.0)});
  EXPECT_FALSE(CheckOf(*program, "place", pose(origin, unit)).has_value());
  EXPECT_FALSE(CheckOf(*program, "place", pose(origin, O({{"rpy_deg", A({N(0.0), N(90.0), N(0.0)})}}))).has_value());
  ExpectRefused(CheckOf(*program, "place",
                        O({{"frame_ref", CellFrame()}, {"position_m", origin}, {"orientation", unit}, {"x", N(1.0)}})),
                "blackboard key 'place'", ProblemKind::unknown_member);
  ExpectRefused(CheckOf(*program, "place", pose(A({N(0.0), N(0.0)}), unit)), "blackboard key 'place'.position_m",
                ProblemKind::cardinality);
  ExpectRefused(CheckOf(*program, "place", pose(A({N(0.0), Text("a"), N(0.0)}), unit)),
                "blackboard key 'place'.position_m[1]", ProblemKind::not_finite);
  ExpectRefused(CheckOf(*program, "place", pose(Text("a"), unit)), "blackboard key 'place'.position_m",
                ProblemKind::wrong_type);
  ExpectRefused(CheckOf(*program, "place",
                        pose(origin, O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}, {"rpy_deg", origin}}))),
                "blackboard key 'place'.orientation", ProblemKind::cardinality);
  ExpectRefused(CheckOf(*program, "place", pose(origin, O({{"xyzw", A({N(0.0), N(0.0), N(1.0)})}}))),
                "blackboard key 'place'.orientation.xyzw", ProblemKind::cardinality);
  ExpectRefused(CheckOf(*program, "place", pose(origin, O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(2.0)})}}))),
                "blackboard key 'place'.orientation.xyzw", ProblemKind::invalid_value);
}

TEST(ValueRules, ATargetFrameMatchesExactlyOneCapturedFrame) {
  const auto program = Rules({Key("place", "stored_pose")}, Facts());
  // The captured-frame refusal is typed (FrameRefusal: a component frame,
  // its component_id and frame_id, `ambiguous` for reference_ambiguous).
  std::optional<FrameRefusal> details;
  EXPECT_FALSE(CheckOf(*program, "place", PoseIn(TargetFrame("arm", "base")), &details).has_value());
  EXPECT_FALSE(details.has_value());
  ExpectRefused(CheckOf(*program, "place", PoseIn(TargetFrame("arm", "gone")), &details),
                "blackboard key 'place'.frame_ref", ProblemKind::missing);
  ASSERT_TRUE(details.has_value());
  EXPECT_EQ(details->component_id, "arm");
  EXPECT_EQ(details->frame_id, "gone");
  EXPECT_FALSE(details->ambiguous);  // frame_missing
  details.reset();
  ExpectRefused(CheckOf(*program, "place", PoseIn(TargetFrame("arm", "twice")), &details),
                "blackboard key 'place'.frame_ref", ProblemKind::ambiguous_reference);
  ASSERT_TRUE(details.has_value());
  EXPECT_TRUE(details->ambiguous);  // reference_ambiguous
  // Without captured facts only the shape.
  EXPECT_FALSE(CheckOf(*Rules({Key("place", "stored_pose")}), "place", PoseIn(TargetFrame("arm", "gone")))
                   .has_value());
}

TEST(ValueRules, PosesInsideCartesianPathsAndRecordFieldsNameDeclaredFrames) {
  KeyDeclaration grasp = Key("grasp", "grasp_result");
  grasp.fields = {{"approach", "cartesian_path"}, {"pose", "stored_pose"}};
  const auto program = Rules({Key("path", "cartesian_path"), grasp}, Facts());
  const CanonicalValue unframed = O({{"position_m", A({N(0.0), N(0.0), N(0.0)})}});
  EXPECT_FALSE(CheckOf(*program, "path", A({PoseIn(CellFrame()), unframed})).has_value());
  ExpectRefused(CheckOf(*program, "path", A({PoseIn(CellFrame()), PoseIn(SceneFrame("shelf"))})),
                "blackboard key 'path'[1].frame_ref.scene_resource_id", ProblemKind::unknown_reference);
  std::optional<FrameRefusal> details;
  ExpectRefused(CheckOf(*program, "path", A({PoseIn(TargetFrame("arm", "gone")), PoseIn(CellFrame())}), &details),
                "blackboard key 'path'[0].frame_ref", ProblemKind::missing);
  ASSERT_TRUE(details.has_value());
  EXPECT_EQ(details->frame_id, "gone");

  const auto record = [&](const CanonicalValue &pose) {
    return O({{"approach", A({PoseIn(CellFrame()), PoseIn(CellFrame())})}, {"pose", pose}});
  };
  EXPECT_FALSE(CheckOf(*program, "grasp", record(PoseIn(TargetFrame("arm", "base")))).has_value());
  ExpectRefused(CheckOf(*program, "grasp", record(unframed)), "blackboard key 'grasp'.pose", ProblemKind::missing);
  ExpectRefused(CheckOf(*program, "grasp", record(PoseIn(TargetFrame("arm", "twice")))),
                "blackboard key 'grasp'.pose.frame_ref", ProblemKind::ambiguous_reference);
}

// M3 (OD-650 (1)): a pose a run produced may be in the frame of an object
// created at runtime: its frame's resource need not be declared (the
// consumer resolves it against the live Scene). The frame's shape and
// identifier, the key's allowed frames and a target frame's captured facts
// are checked as before, nested poses too; an authored pose still names a
// declared resource.
TEST(ValueRules, ARuntimePoseMayBeInARuntimeObjectsFrame) {
  KeyDeclaration bounded = Key("bounded", "stored_pose");
  bounded.allowed_frames = std::vector<CanonicalValue>{CellFrame(), SceneFrame("table")};
  const auto program = Rules({Key("place", "stored_pose"), bounded, Key("path", "cartesian_path")}, Facts());
  const auto runtime = [&program](const std::string &key, const CanonicalValue &value) {
    return program->Check(*program->Find(key), value, key, ValueProvenance::kRuntime);
  };
  EXPECT_FALSE(runtime("place", PoseIn(SceneFrame("table"))).has_value());               // present
  EXPECT_FALSE(runtime("place", PoseIn(SceneFrame("bin_camera.part.3.0"))).has_value());  // absent
  ExpectRefused(runtime("bounded", PoseIn(SceneFrame("bin_camera.part.3.0"))), "bounded.frame_ref",
                ProblemKind::not_allowed);  // forbidden
  ExpectRefused(runtime("place", PoseIn(SceneFrame("Bin camera"))), "place.frame_ref.scene_resource_id",
                ProblemKind::invalid_identifier);
  ExpectRefused(runtime("place", PoseIn(TargetFrame("arm", "gone"))), "place.frame_ref", ProblemKind::missing);
  EXPECT_FALSE(runtime("path", A({PoseIn(CellFrame()), PoseIn(SceneFrame("bin_camera.part.3.0"))})).has_value());
  ExpectRefused(runtime("path", A({PoseIn(CellFrame()), PoseIn(SceneFrame("Bin camera"))})),
                "path[1].frame_ref.scene_resource_id", ProblemKind::invalid_identifier);
  // Authored: refused.
  ExpectRefused(CheckOf(*program, "place", PoseIn(SceneFrame("bin_camera.part.3.0"))),
                "blackboard key 'place'.frame_ref.scene_resource_id", ProblemKind::unknown_reference);
}

// ===========================================================================
// The outcomes per path (0.3.1).
// ===========================================================================

TEST(ValueRuleOutcomes, NodeAndOperatorWritesAreRefusedAndNothingChanges) {
  auto store = OpenStore(Rules({Key("part", "scene_resource"), Key("place", "stored_pose")}, Facts()));
  auto node = store->PrepareResultWrite({KeyWrite{"place", PoseIn(TargetFrame("arm", "gone"))}}, NodeOrigin("n1"));
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(node));
  const NodeFailure &node_failure = std::get<NodeFailure>(node);
  EXPECT_EQ(node_failure.code(), codes::kBlackboardWriteFailed);
  EXPECT_TRUE(node_failure.has_reason(ErrorReason::value_refused));
  const auto *node_details = node_failure.error().details_as_blackboard();
  ASSERT_NE(node_details, nullptr);
  ASSERT_NE(node_details->key(), nullptr);
  EXPECT_EQ(node_details->key()->string_view(), "place");
  ASSERT_NE(node_details->problem(), nullptr);
  EXPECT_EQ(node_details->problem()->path()->string_view(), "place.frame_ref");
  EXPECT_EQ(node_details->problem()->problem(), link::ProblemKind::missing);
  auto edit = store->WriteInput("part", Text("shelf"), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(edit));
  const TypedError &edit_refused = std::get<TypedError>(edit);
  EXPECT_EQ(edit_refused.code(), codes::kBlackboardWriteFailed);
  EXPECT_TRUE(edit_refused.has_reason(ErrorReason::value_refused));
  const auto *edit_details = edit_refused.error().details_as_blackboard();
  ASSERT_NE(edit_details, nullptr);
  ASSERT_NE(edit_details->key(), nullptr);
  EXPECT_EQ(edit_details->key()->string_view(), "part");
  ASSERT_NE(edit_details->problem(), nullptr);
  EXPECT_EQ(edit_details->problem()->path()->string_view(), "part");
  EXPECT_EQ(edit_details->problem()->problem(), link::ProblemKind::unknown_reference);
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(store->Read("part")));
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(store->Read("place")));
}

TEST(ValueRuleOutcomes, ARestoredValueBreakingARuleIsDroppedWithANoticeAndTheKeyStartsFromItsInitial) {
  MemoryPersistent register_values;
  auto store = OpenStore(
      Rules({Persistent("part", "scene_resource", Text("bin")), Persistent("place", "stored_pose")}, Facts()), nullptr,
      nullptr, &register_values, {{"part", Text("shelf")}, {"place", PoseIn(TargetFrame("arm", "gone"))}});
  EXPECT_EQ(register_values.dropped, (std::vector<std::pair<std::string, std::string>>{{"part", "value_invalid"},
                                                                                       {"place", "value_invalid"}}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part")), Text("bin"));
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(store->Read("place")));
}

// ===========================================================================
// The Program value bounds: the fixed text bound (OD-642) and the setting
// value_capacity's list bound (OD-470 (c), (o)).
// ===========================================================================

TEST(ValueCapacity, AWriteBeyondTheCapacityIsRefusedTypedAndNothingIsWritten) {
  ValueCapacity capacity;
  capacity.list_items = 2U;
  auto store = OpenStore(Rules({Key("label", "string"), Key("names", "string_list"), Key("path", "cartesian_path")},
                               std::nullopt, capacity));
  const std::size_t most = kProgramValueTextBytes;
  EXPECT_TRUE(
      std::holds_alternative<InputWrite>(store->WriteInput("label", Text(std::string(most, 'x')), OperatorOrigin())));
  auto long_text = store->WriteInput("label", Text(std::string(most + 1U, 'x')), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(long_text));
  const TypedError &refused = std::get<TypedError>(long_text);
  EXPECT_EQ(refused.code(), codes::kProgramValueCapacityExceeded);
  const auto count = [](const std::size_t n) { return Int(static_cast<std::int64_t>(n)); };
  EXPECT_EQ(PresentedDetails(refused), (Object{{"capacity", count(most)}, {"key", Text("label")},
                                               {"limit", Text("text_bytes")}, {"size", count(most + 1U)}}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("label")), Text(std::string(most, 'x')));

  // The texts of one list together.
  auto texts = store->WriteInput("names", A({Text(std::string(most / 2U, 'a')), Text(std::string(most / 2U + 1U, 'b'))}),
                                 OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(texts));
  EXPECT_EQ(Member(PresentedDetails(std::get<TypedError>(texts)), "size"), count(most + 1U));

  // A node's write of a longer list fails the node with the same code.
  auto node = store->PrepareResultWrite(
      {KeyWrite{"path", A({PoseIn(CellFrame()), PoseIn(CellFrame()), PoseIn(CellFrame())})}}, NodeOrigin("n1"));
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(node));
  EXPECT_EQ(std::get<NodeFailure>(node).code(), codes::kProgramValueCapacityExceeded);
  EXPECT_EQ(Member(PresentedDetails(std::get<NodeFailure>(node)), "limit"), Text("list_items"));
}

// OD-642 measurement: the largest text each key held in the run.
TEST(ValueCapacity, TheLargestTextPerKeyIsNotedAtTheWritesCapacityCheck) {
  auto store = OpenStore(Rules({Key("label", "string", KeyAccess::kReadWrite, Text("start")),
                                Key("names", "string_list"), Key("count", "int64"), Key("unused", "string")}));
  const auto sizes = [&store] {
    std::map<std::string, std::size_t> out;
    for (const auto &size : store->TextSizes())
      out.emplace(std::string(size.key), size.bytes);
    return out;
  };
  // The initial value counts; a key never written with text, and a
  // non-text key, are absent.
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 5U}}));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("label", Text(std::string(300U, 'x')), OperatorOrigin())));
  // A list: the texts together (not the item count, not the largest item).
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("names", A({Text("abc"), Text("de")}), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(7), OperatorOrigin())));
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 5U}}));
  // A smaller value keeps the maximum; a larger one raises it.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("label", Text("s"), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("names", A({Text("abcdefgh")}), OperatorOrigin())));
  // A node's write counts when it commits at its result, not when it is
  // prepared or abandoned (the value was never held).
  auto abandoned = store->PrepareResultWrite({KeyWrite{"names", A({Text(std::string(20U, 'a'))})}}, NodeOrigin("n1"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(abandoned));
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 8U}}));
  store->Abandon(std::get<PreparedWrite>(abandoned));
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 8U}}));
  auto committed = store->PrepareResultWrite({KeyWrite{"names", A({Text("ab"), Text("cd")})}}, NodeOrigin("n2"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(committed));
  EXPECT_FALSE(store->CommitAtResult(std::move(std::get<PreparedWrite>(committed))).has_value());
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 8U}}));
  committed = store->PrepareResultWrite({KeyWrite{"names", A({Text(std::string(30U, 'z'))})}}, NodeOrigin("n3"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(committed));
  EXPECT_FALSE(store->CommitAtResult(std::move(std::get<PreparedWrite>(committed))).has_value());
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 30U}}));
  // A refused write changes nothing: one beyond the bound, and an empty text
  // (a `string` key holds a non-empty text, `_program_text`, program.py).
  ASSERT_TRUE(std::holds_alternative<TypedError>(
      store->WriteInput("label", Text(std::string(kProgramValueTextBytes + 1U, 'x')), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<TypedError>(store->WriteInput("unused", Text(""), OperatorOrigin())));
  EXPECT_EQ(sizes(), (std::map<std::string, std::size_t>{{"label", 300U}, {"names", 30U}}));
}

// System-owned states are held values too (they bypass the capacity check).
TEST(ValueCapacity, SystemStateWritesCountAsHeldText) {
  const std::string rule = InterruptStateKey("door");
  const std::string group = MotionGroupStateKey("left");
  auto store = OpenStore(Rules({Key(rule, "string", KeyAccess::kRead), Key(group, "string", KeyAccess::kRead)}));
  EXPECT_TRUE(store->TextSizes().empty());
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::string("tripped"), declared)));
  const MotionGroupWrite row{"left", "running"};
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteMotionGroupStates(std::span<const MotionGroupWrite>(&row, 1U))));
  const auto held = [&store] {
    std::map<std::string, std::size_t> out;
    for (const auto &size : store->TextSizes())
      out.emplace(std::string(size.key), size.bytes);
    return out;
  };
  EXPECT_EQ(held(), (std::map<std::string, std::size_t>{{rule, 7U}, {group, 7U}}));
  // An unset state (null) holds nothing new; the maximum stays.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  EXPECT_EQ(held(), (std::map<std::string, std::size_t>{{rule, 7U}, {group, 7U}}));
}

TEST(ValueCapacity, TheLargestTextBytesIsTheUnitTheCapacityCounts) {
  EXPECT_EQ(LargestTextBytes(Text("abc")), 3U);
  EXPECT_EQ(LargestTextBytes(A({Text("ab"), Text("c")})), 3U);
  EXPECT_FALSE(LargestTextBytes(A({})).has_value());
  EXPECT_FALSE(LargestTextBytes(Int(3)).has_value());
  EXPECT_FALSE(LargestTextBytes(A({Int(1), Int(2)})).has_value());
  // A record or list of records: the largest text inside.
  EXPECT_EQ(LargestTextBytes(O({{"a", Text("xy")}, {"b", A({Text("1"), Text("23"), Text("456")})}})), 6U);
}

// OD-470 (ad), OD-642: the bounds, and a pose's fixed-size numbers are no lists.
TEST(ValueCapacity, TheDefaultsAndAPosesNumbersAreNoLists_OD470ad) {
  EXPECT_EQ(kProgramValueTextBytes, link::catalog::kProgramValueBytes);
  EXPECT_EQ(ValueCapacity{}.list_items, 4096U);
  ValueCapacity capacity;
  capacity.list_items = 1U;
  auto store = OpenStore(Rules({Key("place", "stored_pose"), Key("path", "cartesian_path")}, std::nullopt, capacity));
  EXPECT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("place", PoseIn(CellFrame()), OperatorOrigin())));
  const CanonicalValue rpy = O({{"frame_ref", CellFrame()},
                                {"position_m", A({N(0.1), N(0.0), N(0.2)})},
                                {"orientation", O({{"rpy_deg", A({N(0.0), N(0.0), N(90.0)})}})}});
  EXPECT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("place", rpy, OperatorOrigin())));
  // The path itself is a list: two poses are beyond one item.
  auto node = store->PrepareResultWrite({KeyWrite{"path", A({PoseIn(CellFrame()), PoseIn(CellFrame())})}},
                                        NodeOrigin("n1"));
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(node));
  EXPECT_EQ(Member(PresentedDetails(std::get<NodeFailure>(node)), "size"), Int(2));
}

TEST(ValueCapacity, AnInitialBeyondTheCapacityRefusesTheOpen) {
  auto opened = ValueStore::Open(
      Rules({Key("label", "string", KeyAccess::kReadWrite, Text(std::string(kProgramValueTextBytes + 1U, 'x')))},
            std::nullopt, ValueCapacity{}),
      RunId{7}, nullptr, {}, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kProgramValueCapacityExceeded);
  EXPECT_EQ(Member(PresentedDetails(std::get<TypedError>(opened)), "key"), Text("label"));
}

// A refusal's problem path is the key's own text, whole: the finding views
// the caller's text, not a copy that ends before the encode (the open's
// `initial_value_invalid` once read "\u0000art" for `part`).
TEST(ValueRuleOutcomes, ARefusalsProblemPathIsTheKeyWhole) {
  auto opened = ValueStore::Open(Rules({Key("part", "scene_resource", KeyAccess::kReadWrite, Text("box"))}),
                                 RunId{7}, nullptr, {}, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  const TypedError &refused = std::get<TypedError>(opened);
  EXPECT_EQ(refused.code(), codes::kProgramCaptureResolutionFailed);
  EXPECT_TRUE(refused.has_reason(ErrorReason::initial_value_invalid));
  const auto *details = refused.error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->key(), nullptr);
  EXPECT_EQ(details->key()->string_view(), "part");
  ASSERT_NE(details->problem(), nullptr);
  ASSERT_NE(details->problem()->path(), nullptr);
  EXPECT_EQ(details->problem()->path()->string_view(), "part");
  EXPECT_EQ(details->problem()->problem(), link::ProblemKind::unknown_reference);

  const NodeFailure read = ReadFailureOf(ReadFailure{ReadProblem::kUndeclared, "nowhere", std::nullopt});
  const auto *read_details = read.error().details_as_blackboard();
  ASSERT_NE(read_details, nullptr);
  ASSERT_NE(read_details->problem(), nullptr);
  ASSERT_NE(read_details->problem()->path(), nullptr);
  EXPECT_EQ(read_details->problem()->path()->string_view(), "nowhere");
  EXPECT_EQ(read_details->problem()->problem(), link::ProblemKind::unknown_reference);
}

// A stored value beyond the bounds (a text stored before OD-642's fixed
// bound, a list beyond a smaller list_items) was valid under the rules it was
// recorded with: it loads as it is, nothing is dropped, and the run start
// does not refuse it. Every later write to that key is still checked.
TEST(ValueCapacity, StoredValuesBeyondTheCapacityLoadAndLaterWritesAreStillChecked) {
  ValueCapacity capacity;
  capacity.list_items = 2U;
  MemoryPersistent register_values;
  const KeyValues stored{{"label", Text(std::string(kProgramValueTextBytes + 1U, 'x'))},
                         {"names", A({Text("a"), Text("b"), Text("c")})},
                         {"small", Text("ok")}};
  auto opened = ValueStore::Open(
      Rules({Persistent("label", "string"), Persistent("names", "string_list"), Persistent("small", "string")},
            std::nullopt, capacity),
      std::nullopt, &register_values, stored, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ValueStore>>(opened));
  auto &store = std::get<std::unique_ptr<ValueStore>>(opened);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("label")),
            Text(std::string(kProgramValueTextBytes + 1U, 'x')));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("names")), A({Text("a"), Text("b"), Text("c")}));
  EXPECT_TRUE(register_values.dropped.empty());
  // A later write of an over-bound value to the same key is refused.
  auto text = store->WriteInput("label", Text(std::string(kProgramValueTextBytes + 1U, 'y')), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(text));
  EXPECT_EQ(std::get<TypedError>(text).code(), codes::kProgramValueCapacityExceeded);
  auto list = store->WriteInput("names", A({Text("a"), Text("b"), Text("c")}), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(list));
  EXPECT_EQ(std::get<TypedError>(list).code(), codes::kProgramValueCapacityExceeded);
  // A write within the bounds replaces the over-bound value.
  EXPECT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("label", Text("short"), OperatorOrigin())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("label")), Text("short"));
}

// ===========================================================================
// End to end: the Program document and the Applied selection's facts.
// ===========================================================================

const std::string kRecord = "sha256:" + std::string(64U, '1');
const std::string kRevision = "sha256:" + std::string(64U, 'd');

[[nodiscard]] CanonicalValue ProgramDocument(Object extra = {}) {
  Object program{
      {"api_version", Text("manyforge.program.v5")},
      {"blackboard",
       O({{"keys", A({O({{"access", Text("read_write")},
                          {"allowed_frames", A({TargetFrame("arm", "base"), TargetFrame("arm", "gone")})},
                          {"key", Text("place")},
                          {"persistence", Text("persistent")},
                          {"type", Text("stored_pose")}}),
                       O({{"access", Text("read_write")},
                          {"key", Text("part")},
                          {"persistence", Text("persistent")},
                          {"type", Text("scene_resource")}})})},
          {"namespaces", A({})}})},
      {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
      {"program_profile", Text("manyforge-cell-v1")},
      {"program_revision", Text(kRevision)},
      // A scene row carries its shape and initial pose (l2.fbs ProgramSceneResource).
      {"scene", A({O({{"scene_resource_id", Text("bin")},
                      {"shape", O({{"type", Text("sphere")}, {"sphere_radius_m", N(0.05)}})},
                      {"pose", O({{"frame_ref", O({{"kind", Text("cell_frame")}})},
                                  {"position_m", A({N(0.0), N(0.0), N(0.0)})},
                                  {"orientation", O({{"xyzw", A({N(0.0), N(0.0), N(0.0), N(1.0)})}})}})}})})},
      {"tree", O({{"children", A({})},
                  {"instance_id", Text("root")},
                  {"node_id", Text("sequence")},
                  {"parameters", O({})}})}};
  for (auto &member : extra)
    program.push_back(std::move(member));
  return O(std::move(program));
}

[[nodiscard]] CanonicalValue ComputedFacts() {
  return O({{"applied_record_digest", Text(kRecord)},
            {"components", A({Text("arm")})},
            {"frames", A({O({{"match_count", Int(1)},
                             {"reference", O({{"component_id", Text("arm")}, {"frame_id", Text("base")}})}})})},
            {"graph_revision", Text("sha256:" + std::string(64U, 'e'))},
            {"program_binding_id", Text("sha256:" + std::string(64U, 'b'))},
            {"program_revision", Text(kRevision)},
            {"retained_bundle_id", Text("sha256:" + std::string(64U, 'c'))}});
}

/// The L2 Program document (as the Manager sends it) of its canonical JSON.
struct Document {
  explicit Document(const CanonicalValue &program) : table("ProgramDocument", program) {}
  operator const link::ProgramDocument &() const { return *table.as<link::ProgramDocument>(); }  // NOLINT
  OwnedTable table;
};

/// The Applied selection of the facts' identities (AppliedSelection).
[[nodiscard]] CanonicalValue Selection() {
  const CanonicalValue graph = Text("sha256:" + std::string(64U, 'e'));
  const CanonicalValue binding = Text("sha256:" + std::string(64U, 'b'));
  const CanonicalValue bundle = Text("sha256:" + std::string(64U, 'c'));
  return O({{"assistant_mode", Text("optional")},
            {"assistant_projection", CanonicalValue()},
            {"baseline_program_binding_id", binding},
            {"deployment_revision", Text("deployment")},
            {"graph_revision", graph},
            {"node_environment_digest", Text("sha256:environment")},
            {"owner_identities", A({})},
            {"preparation_digest", Text("sha256:preparation")},
            {"program", Text(kRevision)},
            {"program_binding", binding},
            {"program_frame_facts",
             O({{"identities", O({{"graph_revision", graph}, {"program_binding_id", binding},
                                  {"program_revision", Text(kRevision)}, {"record_digest", Text(kRecord)},
                                  {"retained_bundle_id", bundle}})}})},
            {"program_binding_id", binding},
            {"program_revision", Text(kRevision)},
            {"retained_bundle_id", bundle},
            {"source_document_digest", Text("sha256:doc")},
            {"scenario_id", Text("cell")},
            {"project_path", Text("/projects/cell")},
            {"schema_version", Text("manyforge.applied_selection.v1")},
            {"simulation_scene", CanonicalValue()},
            {"source", O({{"record_digest", Text(kRecord)}, {"semantic_content_digest", Text("sha256:semantic")},
                          {"source_generation", Int(4)}, {"source_owner_id", Text("manager")}})}});
}

/// The Applied Program as the engine reads it on L2: the selection, the
/// Program artifact and the frame facts (each read's typed value).
[[nodiscard]] AppliedProgram Applied(const CanonicalValue &program, const CanonicalValue &facts) {
  AppliedProgram applied;
  const OwnedTable selection("AppliedSelection", Selection());
  applied.Keep(AppliedProgram::Part::kSelection, selection.bytes(), selection.as<link::AppliedSelection>());
  const OwnedTable artifact("AppliedProgramArtifact",
                            O({{"program", program}, {"program_revision", Text(kRevision)}}));
  applied.Keep(AppliedProgram::Part::kProgram, artifact.bytes(), artifact.as<link::AppliedProgramArtifact>());
  const OwnedTable frame_facts("ProgramFrameFacts", facts);
  applied.Keep(AppliedProgram::Part::kFrameFacts, frame_facts.bytes(), frame_facts.as<link::ProgramFrameFacts>());
  return applied;
}

// The operator's edit of a persistent stored_pose with a target_frame is
// checked against the facts the Manager computed: a frame of the applied
// model is accepted (0.4.1 refused every one frame_missing), an absent one
// refused with 0.3.1's details, the allowed_frames and scene rules hold.
TEST(ValueRulesEndToEnd, AStoredValueEditUsesTheAppliedFrameFacts) {
  AppliedProgramValues source;
  auto loaded = source.FromApplied(Applied(ProgramDocument(), ComputedFacts()));
  ASSERT_TRUE(std::holds_alternative<AppliedValues>(loaded)) << ErrorJson(std::get<TypedError>(loaded));
  const AppliedValues &values = std::get<AppliedValues>(loaded);
  const KeyDeclaration &place = *values.activation.program->Find("place");
  const KeyDeclaration &part = *values.activation.program->Find("part");

  EXPECT_FALSE(values.check(place, PoseIn(TargetFrame("arm", "base"))).has_value());
  const auto missing = values.check(place, PoseIn(TargetFrame("arm", "gone")));
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(missing->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_TRUE(missing->has_reason(ErrorReason::frame_missing));
  const auto *missing_details = missing->error().details_as_persistent_key();
  ASSERT_NE(missing_details, nullptr);
  ASSERT_NE(missing_details->component_id(), nullptr);
  EXPECT_EQ(missing_details->component_id()->string_view(), "arm");
  ASSERT_NE(missing_details->reference_id(), nullptr);
  EXPECT_EQ(missing_details->reference_id()->string_view(), "gone");
  EXPECT_EQ(missing_details->reference_type(),
            link::ErrorDetailsPersistentKeyReferenceType::component_frame);
  ASSERT_NE(missing_details->problem(), nullptr);
  EXPECT_EQ(missing_details->problem()->path()->string_view(), "blackboard key 'place'.frame_ref");
  EXPECT_EQ(missing_details->problem()->problem(), link::ProblemKind::missing);
  const auto outside = values.check(place, PoseIn(CellFrame()));
  ASSERT_TRUE(outside.has_value());
  EXPECT_EQ(outside->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_FALSE(outside->reason().has_value());
  const auto *outside_details = outside->error().details_as_persistent_key();
  ASSERT_NE(outside_details, nullptr);
  ASSERT_NE(outside_details->problem(), nullptr);
  EXPECT_EQ(outside_details->problem()->path()->string_view(), "blackboard key 'place'.frame_ref");
  EXPECT_EQ(outside_details->problem()->problem(), link::ProblemKind::not_allowed);
  const auto undeclared = values.check(part, Text("shelf"));
  ASSERT_TRUE(undeclared.has_value());
  EXPECT_EQ(undeclared->code(), codes::kPersistentKeyValueInvalid);
  EXPECT_FALSE(undeclared->reason().has_value());
  const auto *undeclared_details = undeclared->error().details_as_persistent_key();
  ASSERT_NE(undeclared_details, nullptr);
  ASSERT_NE(undeclared_details->problem(), nullptr);
  EXPECT_EQ(undeclared_details->problem()->path()->string_view(), "blackboard key 'part'");
  EXPECT_EQ(undeclared_details->problem()->problem(), link::ProblemKind::unknown_reference);

  // Facts without their rows, or of another Apply, are not used. Behaviour
  // row (S9): facts without their required members cannot be carried by the
  // typed L2 ProgramFrameFacts; they are refused where they enter (the
  // schema), not by the engine.
  EXPECT_THROW(static_cast<void>(Applied(ProgramDocument(),
                                         O({{"applied_record_digest", Text(kRecord)}, {"components", A({})}}))),
               link::json_view::ViewError);
}

/// ComputedFacts with `name` replaced by `value` (or removed when null and
/// `remove`).
[[nodiscard]] CanonicalValue FactsWith(const std::string &name, CanonicalValue value, const bool remove = false) {
  Object facts = ComputedFacts().as_object();
  std::erase_if(facts, [&](const auto &member) { return member.first == name; });
  if (!remove)
    facts.emplace_back(name, std::move(value));
  return O(std::move(facts));
}

[[nodiscard]] CanonicalValue Row(const std::string &component, const std::string &frame, CanonicalValue count) {
  return O({{"match_count", std::move(count)},
            {"reference", O({{"component_id", Text(component)}, {"frame_id", Text(frame)}})}});
}

// OD-470 (x): the Applied frame facts are read exactly as 0.3.1's
// ProgramFrameFacts.from_capture reads them; any other form is refused (the
// stored-value path: `persistent_key_activation_unavailable`).
TEST(ValueRulesEndToEnd, MalformedFrameFactsAreRefusedAsIn031_OD470x) {
  AppliedProgramValues source;
  // Behaviour row (S9): a form the typed L2 ProgramFrameFacts cannot carry
  // (a member missing or one it does not have) is refused where it enters
  // (the schema), not by the engine.
  const auto uncarried = [](const CanonicalValue &facts) {
    EXPECT_THROW(static_cast<void>(Applied(ProgramDocument(), facts)), link::json_view::ViewError);
  };
  const auto refused = [&source](const CanonicalValue &facts, const link::ProblemKind problem) {
    auto loaded = source.FromApplied(Applied(ProgramDocument(), facts));
    ASSERT_TRUE(std::holds_alternative<TypedError>(loaded)) << link::EnumNameProblemKind(problem);
    const TypedError &refusal = std::get<TypedError>(loaded);
    EXPECT_EQ(refusal.code(), codes::kPersistentKeyActivationUnavailable) << link::EnumNameProblemKind(problem);
    EXPECT_TRUE(refusal.has_reason(ErrorReason::activation_refused)) << link::EnumNameProblemKind(problem);
    const auto *details = refusal.error().details_as_persistent_key();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), "program_frame_facts");
    EXPECT_EQ(details->problem()->problem(), problem);
  };
  uncarried(FactsWith("extra", Text("x")));                       // not closed
  uncarried(FactsWith("graph_revision", CanonicalValue(), true));  // a member missing
  refused(FactsWith("program_binding_id", Text("sha256:" + std::string(64U, '9'))), link::ProblemKind::mismatch);
  refused(FactsWith("components", A({Text("b"), Text("a")})), link::ProblemKind::invalid_value);  // not sorted
  refused(FactsWith("components", A({Text("arm"), Text("arm")})), link::ProblemKind::invalid_value);
  refused(FactsWith("components", A({Text("")})), link::ProblemKind::invalid_value);
  refused(FactsWith("frames", A({Row("tool", "base", Int(1))})), link::ProblemKind::invalid_value);  // component not listed
  refused(FactsWith("frames", A({Row("arm", "base", Int(3))})), link::ProblemKind::invalid_value);   // count not 1 or 2
  refused(FactsWith("frames", A({Row("arm", "base", Int(0))})), link::ProblemKind::invalid_value);
  refused(FactsWith("frames", A({Row("arm", "tool", Int(1)), Row("arm", "base", Int(1))})),
          link::ProblemKind::invalid_value);  // not sorted
  refused(FactsWith("frames", A({Row("arm", "base", Int(1)), Row("arm", "base", Int(2))})),
          link::ProblemKind::invalid_value);  // twice
  uncarried(FactsWith("frames", A({O({{"match_count", Int(1)},
                                      {"reference", O({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
                                      {"x", Int(1)}})})));
  uncarried(FactsWith("frames", A({O({{"match_count", Int(1)},
                                      {"reference", O({{"component_id", Text("arm")}, {"frame_id", Text("base")},
                                                       {"x", Int(1)}})}})})));
  // Two matches is a valid fact (ambiguous references are refused per value).
  auto two = source.FromApplied(Applied(ProgramDocument(), FactsWith("frames", A({Row("arm", "base", Int(2))}))));
  EXPECT_TRUE(std::holds_alternative<AppliedValues>(two));
}

// The run's values from the same documents: restored values breaking a rule
// are dropped with the notice, the valid one is loaded, writes are checked
// against the facts.
TEST(ValueRulesEndToEnd, TheRunsStoreChecksLoadsAndWritesAgainstTheAppliedFacts) {
  const Document document(ProgramDocument());
  auto input = ReadProgramValues(document, nullptr);
  ASSERT_TRUE(std::holds_alternative<ProgramValuesInput>(input)) << ErrorJson(std::get<TypedError>(input));
  auto &values = std::get<ProgramValuesInput>(input);
  EXPECT_EQ(values.scene_resource_ids, (std::set<std::string, std::less<>>{"bin"}));
  values.frame_facts = FrameFacts{{{"arm", "base"}, 1}};
  auto compiled = ProgramValues::Compile(std::move(values));
  ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const ProgramValues>>(compiled));
  MemoryPersistent register_values;
  auto store = OpenStore(std::get<std::shared_ptr<const ProgramValues>>(std::move(compiled)), nullptr, nullptr,
                         &register_values, {{"part", Text("bin")}, {"place", PoseIn(TargetFrame("arm", "gone"))}});
  EXPECT_EQ(register_values.dropped, (std::vector<std::pair<std::string, std::string>>{{"place", "value_invalid"}}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part")), Text("bin"));
  EXPECT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("place", PoseIn(TargetFrame("arm", "base")), OperatorOrigin())));
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      store->WriteInput("place", PoseIn(TargetFrame("arm", "gone")), OperatorOrigin())));
}

TEST(ValueRulesEndToEnd, TheValueCapacitySettingIsReadAndRangeChecked) {
  const auto read = [](CanonicalValue setting) {
    return ReadProgramValues(Document(ProgramDocument({{"value_capacity", std::move(setting)}})), nullptr);
  };
  auto set = read(O({{"list_items", Int(8)}}));
  ASSERT_TRUE(std::holds_alternative<ProgramValuesInput>(set));
  EXPECT_EQ(std::get<ProgramValuesInput>(set).capacity.list_items, 8U);
  auto defaults = ReadProgramValues(Document(ProgramDocument()), nullptr);
  EXPECT_EQ(std::get<ProgramValuesInput>(defaults).capacity.list_items, 4096U);
  // Behaviour row (S9): a setting the typed L2 ValueCapacitySetting cannot
  // carry (a fraction, a member it does not have, not an object) is refused
  // where it enters (the schema), not by the engine. OD-642: the obsolete
  // `text_bytes` is such a member (text has one fixed bound).
  for (const auto &setting :
       {O({{"list_items", N(2.5)}}), O({{"bytes", Int(64)}}), O({{"text_bytes", Int(65536)}}), Int(64)})
    EXPECT_THROW(static_cast<void>(Document(ProgramDocument({{"value_capacity", setting}}))),
                 link::json_view::ViewError);
  for (const auto &[setting, path] : std::vector<std::pair<CanonicalValue, std::string>>{
           {O({{"list_items", Int(0)}}), "program.value_capacity.list_items"},
           {O({{"list_items", Int(65537)}}), "program.value_capacity.list_items"}}) {
    auto refused = read(setting);
    ASSERT_TRUE(std::holds_alternative<TypedError>(refused)) << path;
    EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kProgramCaptureResolutionFailed);
    // The setting's typed problem (the code's program_node arm).
    const auto details = PresentedDetails(std::get<TypedError>(refused));
    EXPECT_EQ(Member(Member(details, "problem").as_object(), "path"), Text(path));
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
