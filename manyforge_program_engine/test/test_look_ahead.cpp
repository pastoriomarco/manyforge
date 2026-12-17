// S2.7 part B: the look-ahead walk (spec 400 §7.4.3, §7.4.4; model E8, §2.4,
// §2.11; D12, D28, D31, D38; contract §6). Inventory gaps 15 (the engine
// reads `timing`), 16 (the walk's stops, without preparation) and 23 (the
// cursor in the run status, bounded by the window); plan S2.7 "Done when":
// the same requests in the same order with look-ahead 0 and N.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Ids = std::vector<std::string>;
using EngineRun = ::manyforge::program_engine::Run;

// --- The Program fixtures (Program v5, the build's catalog: its kinds'
// timings and defaults are spec 410 §4.11's). ---

[[nodiscard]] CanonicalValue Node(const std::string &id, const std::string &kind, CanonicalValue::Array children = {},
                                  Object parameters = {}, Object extra = {}) {
  Object node{{"node_id", Text(kind)},
              {"instance_id", Text(id)},
              {"parameters", Obj(std::move(parameters))},
              {"children", Arr(std::move(children))}};
  for (auto &member : extra)
    node.push_back(std::move(member));
  return Obj(std::move(node));
}

/// A leaf with an authored `timing`.
[[nodiscard]] CanonicalValue Timed(const std::string &id, const std::string &kind, const std::string &timing) {
  return Node(id, kind, {}, {}, {{"timing", Text(timing)}});
}

[[nodiscard]] CanonicalValue Move(const std::string &id, const std::string &robot = "arm",
                                  const std::string &kind = "motion.move_to_pose", Object extra = {},
                                  Object parameters = {}) {
  parameters.emplace_back("target", Target(robot, "tcp"));
  return Node(id, kind, {}, std::move(parameters), std::move(extra));
}

[[nodiscard]] CanonicalValue Seq(const std::string &id, CanonicalValue::Array children) {
  return Node(id, "sequence", std::move(children));
}

[[nodiscard]] CanonicalValue MakeProgram(const CanonicalValue &tree, const std::int64_t look_ahead) {
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text("sha256:" + std::string(64, '0'))},
              {"program_profile", Text("manyforge-cell-v1")},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
              {"look_ahead_motions", Num(static_cast<double>(look_ahead))},
              {"tree", tree}});
}

/// The Program compiled as the run start compiles its Applied artifact (the
/// L2 ProgramDocument, here built from its canonical JSON) against the
/// build's catalog (OD-493).
[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &tree, const std::int64_t look_ahead = 5,
                                       const std::vector<std::string> &deployment_rule_keys = {},
                                       const std::shared_ptr<const ProgramValues> &values = {}) {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramDocument"), MakeProgram(tree, look_ahead)));
  const auto *document = flatbuffers::GetRoot<link::ProgramDocument>(builder.GetBufferPointer());
  auto compiled = CompileCapturedProgram(*document, CatalogParameterRules::Build(), deployment_rule_keys);
  if (const auto *refused = std::get_if<TypedError>(&compiled))
    ADD_FAILURE() << ErrorJson(*refused);
  auto capture = std::get<CapturedProgram>(std::move(compiled));
  capture.BindExpressions(*(values ? values : Program({})));
  return capture;
}

/// The one look-ahead of `motion`.
[[nodiscard]] LookAheadEntry WalkOne(const CapturedProgram &program, const std::string &motion) {
  const auto entries = WalkLookAhead(program, {motion});
  EXPECT_EQ(entries.size(), 1U);
  return entries.empty() ? LookAheadEntry{} : entries.front();
}

// --- Gap 15: the engine reads each node's effective timing. ---

TEST(LookAheadTiming, AnInFlowEffectIsWalkedPastAndABlockingOneStopsIt) {
  const auto program = Compiled(Seq("root", {Move("m1"), Timed("glue", "io.set_output", "in_flow"), Move("m2"),
                                             Node("valve", "io.set_output"), Move("m3")}));
  const auto entry = WalkOne(program, "m1");
  EXPECT_EQ(entry.window, (Ids{"m2"}));
  EXPECT_EQ(entry.stops_at, "valve");
  EXPECT_EQ(entry.reason, LookAheadStop::kBlockingNode);
  EXPECT_EQ(entry.node_kind, "io.set_output");
  EXPECT_EQ(entry.other_timings, (Ids{"in_flow"}));
  EXPECT_EQ(entry.depends_on, "");
}

TEST(LookAheadTiming, DecideAheadAndConfirmAtBlendAreWalkedPastAndStopHereStops) {
  const auto program =
      Compiled(Seq("root", {Move("m1"), Node("check", "logic.check_value"), Move("m2"),
                            Timed("ahead", "io.check_input", "decide_ahead"), Move("m3"), Node("wait", "timer")}));
  const auto entry = WalkOne(program, "m1");
  EXPECT_EQ(entry.window, (Ids{"m2", "m3"}));
  EXPECT_EQ(entry.stops_at, "wait");
  EXPECT_EQ(entry.reason, LookAheadStop::kBlockingNode);
  EXPECT_EQ(entry.node_kind, "timer");
  EXPECT_TRUE(entry.other_timings.empty());  // a Timer accepts stop_here only
  // A decision at its default `stop_here` stops it as well.
  const auto stopped = Compiled(Seq("root", {Move("m1"), Node("input", "io.check_input"), Move("m2")}));
  const auto at_input = WalkOne(stopped, "m1");
  EXPECT_EQ(at_input.stops_at, "input");
  EXPECT_EQ(at_input.other_timings, (Ids{"decide_ahead", "confirm_at_blend"}));
}

// spec 410 §4.11: a value write is `in_flow`, and `blocking` where a host
// rule reads its key (CompileCapturedProgram's deployment_rule_keys); its
// authored timing wins.
TEST(LookAheadTiming, AValueWriteARuleReadsDefaultsToBlockingAndStopsTheWalk) {
  const auto tree = Seq("root", {Move("m1"), Node("count", "logic.set_value", {}, {{"key", Text("part_count")}}),
                                 Move("m2")});
  const auto unread = WalkOne(Compiled(tree), "m1");
  EXPECT_EQ(unread.window, (Ids{"m2"}));
  EXPECT_EQ(unread.reason, LookAheadStop::kEndOfBranch);
  const auto read = WalkOne(Compiled(tree, 5, {"part_count"}), "m1");
  EXPECT_TRUE(read.window.empty());
  EXPECT_EQ(read.stops_at, "count");
  EXPECT_EQ(read.reason, LookAheadStop::kBlockingNode);
  EXPECT_EQ(read.other_timings, (Ids{"in_flow"}));
  const auto authored = Seq("root", {Move("m1"),
                                     Node("count", "logic.set_value", {}, {{"key", Text("part_count")}},
                                          {{"timing", Text("in_flow")}}),
                                     Move("m2")});
  EXPECT_EQ(WalkOne(Compiled(authored, 5, {"part_count"}), "m1").window, (Ids{"m2"}));
}

// --- Gap 16: each stop reason; the window; per robot and per branch. ---

// An automatic dependency is not a setting: no timing lets the walk pass a
// scene change (E8), and the reason is the dependency, not the timing.
TEST(LookAheadStops, ASceneChangeStopsTheWalkInEitherTiming) {
  for (const auto &scene : {Timed("add", "scene.add_object", "in_flow"), Node("add", "scene.add_object")}) {
    const auto entry = WalkOne(Compiled(Seq("root", {Move("m1"), scene, Move("m2")})), "m1");
    EXPECT_TRUE(entry.window.empty());
    EXPECT_EQ(entry.stops_at, "add");
    EXPECT_EQ(entry.reason, LookAheadStop::kLaterMotionDepends);
    EXPECT_EQ(entry.depends_on, "tool_or_scene");
    EXPECT_EQ(entry.node_kind, "");
  }
}

// Move until signal, Probe search and a motion with an active contact rule:
// where they end is their result; the motion itself is in the window.
TEST(LookAheadStops, AMotionWhoseEndIsItsResultEndsTheWindowAtItself) {
  const auto program = Compiled(Seq("root", {Move("m1"), Move("m2"), Move("search", "arm", "motion.move_until_signal"),
                                             Move("m3")}));
  const auto entry = WalkOne(program, "m1");
  EXPECT_EQ(entry.window, (Ids{"m2", "search"}));
  EXPECT_EQ(entry.stops_at, "search");
  EXPECT_EQ(entry.reason, LookAheadStop::kLaterMotionDepends);
  EXPECT_EQ(entry.depends_on, "end_position");
  // Executing it: the walk stops at once.
  const auto executing = WalkOne(program, "search");
  EXPECT_TRUE(executing.window.empty());
  EXPECT_EQ(executing.stops_at, "search");
  EXPECT_EQ(executing.depends_on, "end_position");
  const auto contact = Compiled(Seq(
      "root", {Move("m1"),
               Move("touch", "arm", "motion.move_to_pose", {},
                    {{"collision_rules", Arr({Obj({{"rule_id", Text("fixture_contact")}, {"contact", Obj({})}})})}}),
               Move("m3")}));
  const auto at_contact = WalkOne(contact, "m1");
  EXPECT_EQ(at_contact.window, (Ids{"touch"}));
  EXPECT_EQ(at_contact.depends_on, "end_position");
}

CanonicalValue Write(const std::string &id, const std::string &key) {
  return Node(id, "logic.set_value", {}, {{"key", Text(key)}, {"value", Num(0.5)}});
}

CanonicalValue SpeedMove(const std::string &id, const std::string &key) {
  return Move(id, "arm", "motion.move_to_pose",
              {{"value_sources", Obj({{"velocity_scale", Obj({{"kind", Text("blackboard_key")},
                                                             {"reference", Text(key)}})}})}});
}

TEST(LookAheadStops, OnlyPendingWritersStopAKeyBoundMotion) {
  const Object bound{{"value_sources", Obj({{"velocity_scale", Obj({{"kind", Text("blackboard_key")},
                                                                    {"reference", Text("speed")}})}})}};
  const Object constant{
      {"value_sources", Obj({{"velocity_scale", Obj({{"kind", Text("program_parameter")},
                                                     {"reference", Text("limit")}})}})}};
  const auto entry = WalkOne(
      Compiled(Seq("root", {Move("m1"), Move("p", "arm", "motion.move_to_pose", constant),
                            Write("write", "speed"), Move("k", "arm", "motion.move_to_pose", bound),
                            Move("m3")})),
      "m1");
  EXPECT_EQ(entry.window, (Ids{"p"}));
  EXPECT_EQ(entry.stops_at, "k");
  EXPECT_EQ(entry.reason, LookAheadStop::kLaterMotionDepends);
  EXPECT_EQ(entry.depends_on, "value");
  // The executing motion's own parameters are resolved already.
  EXPECT_EQ(WalkOne(Compiled(Seq("root", {Move("k", "arm", "motion.move_to_pose", bound), Move("m2")})), "k").window,
            (Ids{"m2"}));
}

TEST(LookAheadStops, OperatorPresetsAndCompletedWritersLeaveTheMotionChainOpen) {
  const auto program = Compiled(Seq("root", {Write("z", "speed"), Move("start"),
                                             SpeedMove("b", "speed"), SpeedMove("a", "preset"),
                                             Write("later", "preset")}));
  EXPECT_EQ(WalkOne(program, "start").window, (Ids{"b", "a"}));
  EXPECT_EQ(WalkOne(program, "z").stops_at, "b");
  EXPECT_EQ(WalkOne(program, "z").depends_on, "value");
  EXPECT_EQ(program.Node("z")->writes, (Ids{"speed"}));
  EXPECT_TRUE(program.Node("z")->reads.empty());
}

TEST(LookAheadStops, PresetBoundMotionsCanUseAPoseProducedBeforeTheChain) {
  const auto bound = [](const char *key) {
    return Obj({{"kind", Text("blackboard_key")}, {"reference", Text(key)}});
  };
  const auto move = [&](const char *id) {
    return Move(id, "arm", "motion.move_to_pose",
                {{"value_sources", Obj({{"goal", bound("pose")},
                                        {"acceleration_scale", bound("accel")},
                                        {"velocity_scale", bound("speed")},
                                        {"max_tcp_linear_speed_mps", bound("limit")},
                                        {"max_translation_step_m", bound("step")}})}});
  };
  const auto program = Compiled(Seq("root", {
      Node("read", "model.get_frame_pose", {}, {{"output_key", Text("pose")}}),
      move("first"), move("second"), move("third")}));
  EXPECT_EQ(WalkOne(program, "first").window, (Ids{"second", "third"}));
  EXPECT_EQ(program.Node("read")->writes, (Ids{"pose"}));
}

TEST(LookAheadStops, AParallelWriterCountsOnlyWhileItsBranchIsRunning) {
  const auto program = Compiled(Node(
      "both", "parallel",
      {Seq("left", {Move("a"), SpeedMove("b", "speed")}),
       Seq("right", {Node("wait", "timer"), Write("change", "speed")})},
      {{"success_policy", Text("all")}}));
  const auto active = WalkLookAhead(program, {"a", "wait"});
  ASSERT_EQ(active.size(), 1U);
  EXPECT_EQ(active.front().stops_at, "b");
  EXPECT_EQ(active.front().depends_on, "value");
  EXPECT_TRUE(active.front().window.empty());
  EXPECT_EQ(WalkOne(program, "a").window, (Ids{"b"}));
}

TEST(LookAheadStops, HostInterruptOperandsDoNotBlockButTheirPublishedKeysAreRetained) {
  const auto condition = Obj({{"compare", Obj({{"operand", Obj({{"key", Text("door")}})},
                                               {"op", Text("==")}, {"value", Flag(true)}})}});
  const auto program = Compiled(Seq("root", {Move("start"),
      Node("change", "logic.set_value", {}, {{"key", Text("door")}, {"value", Flag(true)}},
           {{"timing", Text("in_flow")}}),
      Move("probe", "arm", "motion.move_until_signal", {},
           {{"interrupt_condition", condition}, {"stop_pose_key", Text("contact_pose")}})}));
  EXPECT_EQ(program.node_rule_keys, (Ids{"door"}));
  const auto &writes = program.Node("probe")->writes;
  EXPECT_TRUE(std::binary_search(writes.begin(), writes.end(), "contact_pose"));
  EXPECT_TRUE(std::binary_search(writes.begin(), writes.end(), NodeOutcomeKey("probe")));
  EXPECT_EQ(writes.size(), 2U);  // Global interrupt states are asynchronous inputs.
  const auto walk = WalkOne(program, "start");
  EXPECT_EQ(walk.window, (Ids{"probe"}));
  EXPECT_EQ(walk.depends_on, "end_position");
}

TEST(LookAheadStops, NestedSceneObjectAndFieldReferencesUseTheProducingKey) {
  const auto object = Obj({{"kind", Text("scene_object")}, {"blackboard_key", Text("part")}});
  const auto rule = Obj({{"rule_id", Text("clear")}, {"a", Arr({object})}});
  const auto field = Obj({{"kind", Text("blackboard_field")}, {"reference", Text("plan")},
                          {"field", Text("goal")}});
  const auto program = Compiled(Seq("root", {Move("start"), Write("change", "part"),
      Move("next", "arm", "motion.move_to_pose", {{"value_sources", Obj({{"goal", field}})}},
           {{"collision_rules", Arr({rule})}})}));
  const auto &reads = program.Node("next")->reads;
  EXPECT_TRUE(std::binary_search(reads.begin(), reads.end(), "plan"));
  EXPECT_TRUE(std::binary_search(reads.begin(), reads.end(), "part"));
  EXPECT_EQ(WalkOne(program, "start").depends_on, "value");
}

TEST(LookAheadStops, LaterWritersInEnclosingLoopsStopTheWalk) {
  for (const auto *loop : {"repeat", "retry"}) {
    SCOPED_TRACE(loop);
    const auto program = Compiled(Node("root", loop,
        {Seq("body", {Move("first"), SpeedMove("next", "speed"), Write("change", "speed")})}));
    EXPECT_EQ(WalkOne(program, "first").depends_on, "value");
    EXPECT_EQ(WalkOne(program, "first").stops_at, "next");
  }
}

TEST(LookAheadStops, ExpressionSourcesFollowComputedKeysToTheirStoredWriters) {
  const auto source = Obj({{"kind", Text("expression")}, {"expression", Text("key.scaled * 2")}});
  const auto values = Program({Key("raw", "float64", KeyAccess::kReadWrite, Num(0.1)),
                               Computed("base", "float64", "key.raw * 2"),
                               Computed("scaled", "float64", "key.base * 2")}, {},
                              {ValueSourceExpression{"b", "velocity_scale", "key.scaled * 2",
                                                     expr::ValueKind::kFloat64}});
  const auto program = Compiled(Seq("root", {Move("a"), Write("change", "raw"),
      Move("b", "arm", "motion.move_to_pose", {{"value_sources", Obj({{"velocity_scale", source}})}})}),
      5, {}, values);
  EXPECT_EQ(WalkOne(program, "a").depends_on, "value");
}

TEST(LookAheadStops, FollowedReadsIdentifyTheConsumingMotion) {
  for (const auto *timing : {"decide_ahead", "confirm_at_blend"}) {
    SCOPED_TRACE(timing);
    const auto values = Program({Key("ready", "bool", KeyAccess::kReadWrite, Flag(false)),
                                 Computed("speed", "float64", "key.ready ? 0.5 : 0.1")});
    const auto program = Compiled(Seq("root", {Move("a"),
        Node("read", "io.get_input", {}, {{"output_key", Text("ready")}}, {{"timing", Text(timing)}}),
        Move("unrelated"), SpeedMove("b", "speed")}), 5, {}, values);
    const auto walk = WalkOne(program, "a");
    EXPECT_EQ(walk.window, (Ids{"unrelated", "b"}));
    if (std::string_view(timing) == "confirm_at_blend") {
      ASSERT_EQ(walk.follows.size(), 1U);
      EXPECT_EQ(walk.follows.front().reader, program.Node("read")->order);
      EXPECT_EQ(walk.follows.front().motion, program.Node("b")->order);
    } else {
      EXPECT_TRUE(walk.follows.empty());
    }
  }
}

TEST(LookAheadStops, TheWalkStopsAtAParallelsEntryAndEnd) {
  const auto program = Compiled(Seq(
      "root", {Move("m1"),
               Node("both", "parallel", {Seq("left", {Move("a1"), Move("a2")}), Seq("right", {Move("b1", "arm2")})},
                    {{"success_policy", Text("all")}}),
               Move("m9")}));
  const auto entry = WalkOne(program, "m1");
  EXPECT_EQ(entry.branch, "root");
  EXPECT_TRUE(entry.window.empty());
  EXPECT_EQ(entry.stops_at, "both");
  EXPECT_EQ(entry.reason, LookAheadStop::kParallelBoundary);
  const auto inside = WalkOne(program, "a1");
  EXPECT_EQ(inside.branch, "left");
  EXPECT_EQ(inside.window, (Ids{"a2"}));
  EXPECT_EQ(inside.stops_at, "both");
  EXPECT_EQ(inside.reason, LookAheadStop::kParallelBoundary);
}

TEST(LookAheadStops, WindowZeroIsOffAndAFullWindowStopsAtTheNextMotion) {
  const auto tree = Seq("root", {Move("m1"), Move("m2"), Move("m3")});
  EXPECT_TRUE(WalkLookAhead(Compiled(tree, 0), {"m1"}).empty());
  const auto one = WalkOne(Compiled(tree, 1), "m1");
  EXPECT_EQ(one.window, (Ids{"m2"}));
  EXPECT_EQ(one.stops_at, "m3");
  EXPECT_EQ(one.reason, LookAheadStop::kWindowFull);
  const auto two = WalkOne(Compiled(tree, 2), "m1");
  EXPECT_EQ(two.window, (Ids{"m2", "m3"}));
  EXPECT_EQ(two.stops_at, "root");
  EXPECT_EQ(two.reason, LookAheadStop::kEndOfBranch);
}

// One look-ahead per robot and per branch (model §2.4, §2.11; D3: two for one
// robot when two branches command it); another robot's motion is not counted.
TEST(LookAheadStops, OneLookAheadPerRobotAndPerBranch) {
  const auto program = Compiled(
      Node("root", "parallel",
           {Seq("left", {Move("a1"), Move("x1", "arm2"), Move("a2")}), Seq("right", {Move("b1", "arm2"), Move("b2", "arm2")}),
            Seq("third", {Move("c1"), Move("c2")})},
           {{"success_policy", Text("all")}}),
      1);
  const auto entries = WalkLookAhead(program, {"b1", "c1", "a1"});
  // Each robot with a motion ahead in a branch has its own entry there.
  ASSERT_EQ(entries.size(), 4U);
  EXPECT_EQ(entries[0].component_id, "arm");
  EXPECT_EQ(entries[0].branch, "left");
  EXPECT_EQ(entries[0].window, (Ids{"a2"}));  // x1 is arm2's
  EXPECT_EQ(entries[0].reason, LookAheadStop::kParallelBoundary);
  EXPECT_EQ(entries[1].component_id, "arm");
  EXPECT_EQ(entries[1].branch, "third");
  EXPECT_EQ(entries[1].window, (Ids{"c2"}));
  EXPECT_EQ(entries[2].component_id, "arm2");
  EXPECT_EQ(entries[2].branch, "left");
  EXPECT_EQ(entries[2].window, (Ids{"x1"}));  // a1 and a2 are arm's
  EXPECT_EQ(entries[2].reason, LookAheadStop::kParallelBoundary);
  EXPECT_EQ(entries[3].component_id, "arm2");
  EXPECT_EQ(entries[3].branch, "right");
  EXPECT_EQ(entries[3].window, (Ids{"b2"}));
  for (const auto &entry : entries)
    EXPECT_LE(entry.window.size(), 1U);  // bounded by the window
}

// Model §2.4 (reading B): the walk starts at the executing node, whatever its
// kind, with one entry per robot with a motion ahead in the branch; an
// executing blocking node stops each entry at itself (D31 a), and an
// executing in-flow node is walked past.
TEST(LookAheadStops, TheWalkStartsAtTheExecutingNodeWhateverItsKind) {
  const auto program = Compiled(Seq("root", {Move("m1"), Node("valve", "io.set_output"), Move("m2"),
                                             Move("n1", "arm2"), Timed("glue", "io.set_output", "in_flow"),
                                             Move("m3"), Move("n2", "arm2")}));
  const auto blocked = WalkLookAhead(program, {"valve"});
  ASSERT_EQ(blocked.size(), 2U);
  for (const auto &entry : blocked) {
    EXPECT_EQ(entry.stops_at, "valve");
    EXPECT_EQ(entry.reason, LookAheadStop::kBlockingNode);
    EXPECT_EQ(entry.node_kind, "io.set_output");
    EXPECT_TRUE(entry.window.empty());
  }
  EXPECT_EQ(blocked[0].component_id, "arm");
  EXPECT_EQ(blocked[1].component_id, "arm2");
  const auto flowing = WalkLookAhead(program, {"glue"});
  ASSERT_EQ(flowing.size(), 2U);
  EXPECT_EQ(flowing[0].window, (Ids{"m3"}));
  EXPECT_EQ(flowing[1].window, (Ids{"n2"}));
  EXPECT_EQ(flowing[0].stops_at, "root");
  EXPECT_EQ(flowing[0].reason, LookAheadStop::kEndOfBranch);
  // A branch with no motion ahead has no entry.
  EXPECT_TRUE(WalkLookAhead(Compiled(Seq("root", {Move("m1"), Node("valve", "io.set_output")})), {"valve"}).empty());
}

// The path taken when what runs succeeds: a Fallback's alternative is not
// walked; a loop body's end stops the walk (`end_of_branch` at the loop).
TEST(LookAheadStops, AFallbacksAlternativeIsSkippedAndALoopBodysEndStopsTheWalk) {
  const auto fallback = Compiled(Seq("root", {Node("try", "fallback", {Move("m1"), Move("alt")}), Move("m2")}));
  const auto past = WalkOne(fallback, "m1");
  EXPECT_EQ(past.window, (Ids{"m2"}));
  EXPECT_EQ(past.stops_at, "root");
  const auto loop = Compiled(Seq(
      "root", {Node("cycle", "repeat", {Seq("body", {Move("m1"), Move("m2")})}, {{"num_cycles", Num(3.0)}}), Move("m3")}));
  const auto body = WalkOne(loop, "m1");
  EXPECT_EQ(body.window, (Ids{"m2"}));
  EXPECT_EQ(body.stops_at, "cycle");
  EXPECT_EQ(body.reason, LookAheadStop::kEndOfBranch);
}

// --- Gap 23: the member shapes (contract §6). ---

TEST(LookAheadCursor, TheEntriesHaveTheRunStatusV7Shape) {
  const auto program = Compiled(Seq("root", {Move("m1"), Node("valve", "io.set_output"), Move("m2"),
                                             Timed("add", "scene.add_object", "in_flow")}));
  const auto array = LookAheadArray(WalkLookAhead(program, {"m1"}));
  ASSERT_EQ(array.size(), 1U);
  EXPECT_EQ(array[0], Obj({{"robot", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("tcp")}})},
                           {"branch", Text("root")},
                           {"stops_at", Text("valve")},
                           {"reason", Obj({{"code", Text("blocking_node")},
                                           {"node_kind", Text("io.set_output")},
                                           {"other_timings", Arr({Text("in_flow")})},
                                           {"depends_on", CanonicalValue()}})}}));
  const auto scene = LookAheadArray(WalkLookAhead(program, {"m2"}));
  ASSERT_EQ(scene.size(), 1U);
  EXPECT_EQ(Member(scene[0].as_object(), "reason"), Obj({{"code", Text("later_motion_depends")},
                                                         {"node_kind", CanonicalValue()},
                                                         {"other_timings", CanonicalValue()},
                                                         {"depends_on", Text("tool_or_scene")}}));
}

// --- The run owner: the cursor in the run status, and nothing sent. ---

[[nodiscard]] Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] KeyDeclaration Outcome(const std::string &id) {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] NodeSpec MotionLeaf(const std::string &id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = "motion.move_to_pose";
  node.kind = NodeKind::kLeaf;
  return node;
}

class NoProgress final : public CommandProgress {
 public:
  void OnStep(std::uint64_t, std::string_view) override {}
  void OnEnded(std::uint64_t, std::optional<TypedError>) override {}
};

class StateSink final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override { ++changes; }
  void OnRunEnded(RunId, const RunState state) override { ended = state; }
  std::size_t changes{0U};
  std::optional<RunState> ended;
};

const Ids kMotions{"m1", "m2", "m3"};

TEST(LookAheadCursor, AWriterBranchRemainsActiveWhilePacingAndRetiresAtItsEnd) {
  auto program = std::make_shared<CapturedProgram>(Compiled(Node("both", "parallel",
      {Seq("left", {Move("start"), SpeedMove("next", "speed")}),
       Node("right", "repeat", {Write("change", "speed")}, {{"num_cycles", Num(2.0)}})},
      {{"success_policy", Text("all")}})));
  Rig rig({Outcome("start"), Outcome("next"), Key("speed", "float64", KeyAccess::kReadWrite, Num(0.5))});
  Engine engine;
  LoopOwnerRequests requests(engine.loop);
  NoProgress progress;
  StateSink sink;
  RunOwnerSetup setup;
  setup.program_run_id = 7U;
  FillOwnerSetup(*program, setup);
  setup.program = program;
  setup.store = rig.store.get();
  RunOwner owner(std::move(setup), requests, rig.keys, progress, sink);
  owner.ReserveRows(rig.services.capacities);
  engine.leaves.scripts["start"] = Waits(LeafScript::Kind::kWaitCommand);
  auto &run = engine.Open(7U, Parallel("both", "all",
      {Sequence("left", {Leaf("start"), Leaf("next")}), Repeat("right", 2, Leaf("change"))}), &owner);
  owner.Attach(run);
  engine.Settle();
  const auto cursor = [&]() { return Member(owner.StatusObject(), "look_ahead"); };
  const auto pacing = cursor();
  ASSERT_EQ(pacing.as_array().size(), 1U);
  EXPECT_EQ(Member(pacing.as_array()[0].as_object(), "stops_at"), Text("next"));
  engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle);
  const auto retired = cursor();
  ASSERT_EQ(retired.as_array().size(), 1U);
  EXPECT_EQ(Member(retired.as_array()[0].as_object(), "stops_at"), Text("both"));
}

/// A real run of three motions of one robot in a Sequence, its captured
/// Program with `look_ahead_motions` = `look_ahead`, and a fake link.
struct SequenceRig {
  explicit SequenceRig(const std::int64_t look_ahead)
      : rig({Outcome("m1"), Outcome("m2"), Outcome("m3")}), requests(engine.loop) {
    auto program = std::make_shared<CapturedProgram>(
        Compiled(Seq("root", {Move("m1"), Move("m2"), Move("m3")}), look_ahead));
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    FillOwnerSetup(*program, setup);
    setup.program = std::move(program);
    setup.store = rig.store.get();
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.evidence = owner.get();
    for (const auto &id : kMotions)
      rig.Register("motion.move_to_pose", MoveParameters(), id);
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = Sequence("root", {MotionLeaf("m1"), MotionLeaf("m2"), MotionLeaf("m3")});
    run_setup.leaves = rig.factory.get();
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    owner->Attach(*std::get<EngineRun *>(opened));
    engine.Settle();
  }

  [[nodiscard]] std::uint64_t Submit(const std::string &node) const {
    std::uint64_t id = 0U;
    for (const auto &request : engine.host.sent)
      if (request.command == "submit" && request.node.has_value() && request.node->node_instance_id == node)
        id = request.request_id;
    return id;
  }

  void Succeed(const std::string &node) {
    Deliver(engine.loop,
            CompleteResultFrame(LinkId::kExecutionHost, Submit(node), "target_submit", {{"outcome", Text("succeeded")}}));
    engine.Settle();
  }

  [[nodiscard]] CanonicalValue LookAhead() const { return Member(owner->StatusObject(), "look_ahead"); }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  NoProgress progress;
  StateSink sink;
  std::unique_ptr<RunOwner> owner;
};

/// Two requests as their link carries them, member for member.
[[nodiscard]] bool SameRequest(const SentRequest &a, const SentRequest &b) {
  return a.link == b.link && a.request_id == b.request_id && a.program_run_id == b.program_run_id &&
         a.node == b.node && a.arm == b.arm && a.element == b.element && a.command == b.command &&
         a.members == b.members && a.facts_follow_result == b.facts_follow_result;
}

[[nodiscard]] CanonicalValue Cursor(const std::string &stops_at, const std::string &code) {
  return Arr({Obj({{"robot", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("tcp")}})},
                   {"branch", Text("root")},
                   {"stops_at", Text(stops_at)},
                   {"reason", Obj({{"code", Text(code)},
                                   {"node_kind", CanonicalValue()},
                                   {"other_timings", CanonicalValue()},
                                   {"depends_on", CanonicalValue()}})}})});
}

TEST(LookAheadCursor, TheRunStatusCarriesTheCursorAndNoMarks) {
  SequenceRig rig(1);
  ASSERT_NE(rig.Submit("m1"), 0U);
  EXPECT_EQ(rig.LookAhead(), Cursor("m3", "window_full"));
  // Nothing is prepared before phase 4 (spec 400 §7.4.4): no marks.
  EXPECT_EQ(Member(rig.owner->StatusObject(), "motion_marks"), CanonicalValue(Object{}));
  const std::size_t changes = rig.sink.changes;
  rig.Succeed("m1");
  EXPECT_GT(rig.sink.changes, changes);  // published like node statuses
  EXPECT_EQ(rig.LookAhead(), Cursor("root", "end_of_branch"));
  rig.Succeed("m2");
  rig.Succeed("m3");
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(rig.LookAhead(), CanonicalValue(CanonicalValue::Array{}));
}

TEST(LookAheadCursor, WindowZeroPublishesNoCursor) {
  SequenceRig rig(0);
  ASSERT_NE(rig.Submit("m1"), 0U);
  EXPECT_EQ(rig.LookAhead(), CanonicalValue(CanonicalValue::Array{}));
}

// Plan S2.7 "Done when" and E8's test: the walk sends nothing and changes
// nothing the tree does; the same requests in the same order with look-ahead
// 0 and 2.
TEST(LookAheadCursor, TheSameRequestsInTheSameOrderWithLookAheadZeroAndTwo) {
  SequenceRig off(0);
  SequenceRig on(2);
  for (const auto &id : kMotions) {
    off.Succeed(id);
    on.Succeed(id);
  }
  EXPECT_EQ(off.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(on.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(on.engine.host.sent.size(), off.engine.host.sent.size());
  EXPECT_TRUE(std::ranges::equal(on.engine.host.sent, off.engine.host.sent, SameRequest));
}

}  // namespace
}  // namespace manyforge::program_engine::test
