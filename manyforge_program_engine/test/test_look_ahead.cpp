// S2.7 part B: the look-ahead walk (spec 400 §7.4.3, §7.4.4; model E8, §2.4,
// §2.11; D12, D28, D31, D38; contract §6). Inventory gaps 15 (the engine
// reads `timing`), 16 (the walk's stops, without preparation) and 23 (the
// cursor in the run status, bounded by the window); plan S2.7 "Done when":
// the same requests in the same order with look-ahead 0 and N.

#include "engine_test_support.hpp"
#include "execution_host_support.hpp"
#include "history_capture_support.hpp"
#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

#include <manyforge_link_schema/l1_values_encode.generated.hpp>

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <vector>

// H1 (OD-470 (g)): allocation counting for the route reactions (the global
// operator new is replaced in this binary; counted only while
// `g_counting`, test_owner_reaction.cpp's scheme).
namespace {
std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;
}  // namespace

[[gnu::noinline]] void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
[[gnu::noinline]] void *operator new[](const std::size_t size) { return operator new(size); }
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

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
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.3.0")}})},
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

TEST(LookAheadTiming, OnlyTheNextMotionWithGapLeavesBetweenCanBlend) {
  const auto direct = WalkOne(
      Compiled(Seq("root", {Move("m1"), Seq("next", {Move("m2"), Move("m3")})})), "m1");
  EXPECT_TRUE(direct.immediate_blend_successor);
  EXPECT_EQ(direct.window.front(), "m2");

  const auto flowing = WalkOne(
      Compiled(Seq("root", {Move("m1"), Timed("glue", "io.set_output", "in_flow"), Move("m2")})), "m1");
  EXPECT_EQ(flowing.window, (Ids{"m2"}));
  // S5.1 (model §2.5): an in_flow node between is the blend's gap.
  EXPECT_TRUE(flowing.immediate_blend_successor);
  EXPECT_EQ(flowing.gap, (Ids{"glue"}));

  const auto blocking = WalkOne(
      Compiled(Seq("root", {Move("m1"), Node("valve", "io.set_output"), Move("m2")})), "m1");
  EXPECT_TRUE(blocking.window.empty());
  EXPECT_FALSE(blocking.immediate_blend_successor);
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

// Move until signal and Probe search: where they end is their result; the
// motion itself is in the window.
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
}

// OD-659: a Move until signal with a zone whose end without a trip continues
// to the next node blends into it (a trip stops the robot before the next
// move starts); a Move until signal is blended into, with the same or
// another signal. Its end stays its result when an end without a trip fails
// the node (or a value source chooses) or when it writes a stop pose; a
// Probe search never blends.
TEST(LookAheadStops, AMoveUntilSignalWithAZoneBlendsWhenItsEndWithoutATripContinues) {
  const auto until = [](const std::string &id, Object parameters, Object extra = {}) {
    return Move(id, "arm", "motion.move_until_signal", std::move(extra), std::move(parameters));
  };
  const auto chain = [&](CanonicalValue first) {
    return Compiled(Seq("root", {std::move(first), until("second", {}), Move("m3")}));
  };
  const auto blends = chain(until("first", {{"blend_zone_m", Num(0.01)}}));
  const auto from = WalkOne(blends, "first");
  EXPECT_EQ(from.window, (Ids{"second"}));
  EXPECT_TRUE(from.immediate_blend_successor);
  EXPECT_EQ(from.stops_at, "second");
  EXPECT_EQ(from.depends_on, "end_position");
  const auto authored = chain(until("first", {{"blend_zone_m", Num(0.01)}, {"on_no_signal", Text("success")}}));
  EXPECT_TRUE(WalkOne(authored, "first").immediate_blend_successor);
  for (const auto &program : {
           chain(until("first", {})),
           chain(until("first", {{"blend_zone_m", Num(0.01)}, {"on_no_signal", Text("failure")}})),
           chain(until("first", {{"blend_zone_m", Num(0.01)}, {"stop_pose_key", Text("touched")}})),
           chain(until("first", {{"blend_zone_m", Num(0.01)}},
                       {{"value_sources", Obj({{"on_no_signal", Obj({{"kind", Text("blackboard_key")},
                                                                    {"reference", Text("route")}})}})}})),
       }) {
    const auto stopped = WalkOne(program, "first");
    EXPECT_TRUE(stopped.window.empty());
    EXPECT_EQ(stopped.stops_at, "first");
    EXPECT_EQ(stopped.depends_on, "end_position");
  }
  const auto probe = Compiled(Seq("root", {Move("m1"), Move("search", "arm", "motion.probe_search")}));
  const auto into_probe = WalkOne(probe, "m1");
  EXPECT_EQ(into_probe.window, (Ids{"search"}));
  EXPECT_FALSE(into_probe.immediate_blend_successor);
}

// OD-658: a contact collision rule does not make a motion's end its result.
// Blended, the next move's rules take over at the hand-over, so a move with
// a contact rule is a blend successor and a blend source like any other.
TEST(LookAheadStops, AMotionWithAContactRuleIsABlendSourceAndSuccessor) {
  const Object contact{{"collision_rules",
                        Arr({Obj({{"rule_id", Text("fixture_contact")}, {"contact", Obj({})}})})}};
  const auto program = Compiled(Seq(
      "root", {Move("m1"), Move("touch", "arm", "motion.move_to_pose", {}, contact), Move("m3")}));
  const auto into = WalkOne(program, "m1");
  EXPECT_EQ(into.window, (Ids{"touch", "m3"}));
  EXPECT_TRUE(into.immediate_blend_successor);
  const auto from = WalkOne(program, "touch");
  EXPECT_EQ(from.window, (Ids{"m3"}));
  EXPECT_TRUE(from.immediate_blend_successor);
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
      // The read is a gap node between a and unrelated: confirmed for that
      // arm's confirm item (model §2.5 "What is armed"), and for b, whose
      // speed it feeds.
      ASSERT_EQ(walk.follows.size(), 2U);
      EXPECT_EQ(walk.follows[0].reader, program.Node("read")->order);
      EXPECT_EQ(walk.follows[0].motion, program.Node("unrelated")->order);
      EXPECT_EQ(walk.follows[1].reader, program.Node("read")->order);
      EXPECT_EQ(walk.follows[1].motion, program.Node("b")->order);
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
  void OnRunEnded(const RunId run, const RunState state) override {
    ended = state;
    ++ended_count;
    if (history == nullptr || owner == nullptr)
      return;
    // The run's History end, through CycleOwner::OnRunEnded's own write
    // (RecordRunFinished over the final status; OD-638 fix2).
    RecordRunFinished(*history, *owner, owner->StatusObject(), run, state);
  }
  std::size_t changes{0U};
  std::optional<RunState> ended;
  std::size_t ended_count{0U};
  // Set by a test that reads the run's History end.
  const RunOwner *owner{nullptr};
  HistoryRecorder *history{nullptr};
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

/// S5: the leaves between `m1` and `m2` (the blend gap, model §2.5), each
/// authored and registered with the same parameters, and the keys they use.
struct GapSetup {
  struct Leaf {
    std::string id;
    std::string kind;
    Object parameters;
    std::optional<std::string> timing;
    /// Authored members beside `timing` (e.g. `value_sources`), and the
    /// capture's value sources for them.
    Object extra{};
    std::vector<SourcedParameter> sources{};
  };
  std::vector<Leaf> leaves;
  std::vector<KeyDeclaration> keys;
  /// OD-626: Fallback[Sequence[m1, gap, m2], m3] instead of the Sequence.
  bool fallback{false};
  /// Parallel[Sequence[m1, m2], Sequence[gap, m3]]: m3 competes with m1.
  bool parallel{false};
  /// Leaves after m3 (the Sequence only): a longer tree, same reactions.
  std::vector<Leaf> tail{};
  /// The `triggers` of a motion (m1, m2, m3).
  std::map<std::string, CanonicalValue> triggers{};
  bool retry_m1{false};
};

[[nodiscard]] std::vector<KeyDeclaration> SequenceKeys(const GapSetup *gap) {
  std::vector<KeyDeclaration> keys{Outcome("m1"), Outcome("m2"), Outcome("m3"),
                                   Key("speed", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5))};
  if (gap != nullptr)
    keys.insert(keys.end(), gap->keys.begin(), gap->keys.end());
  return keys;
}

/// A real run of three motions of one robot in a Sequence, its captured
/// Program with `look_ahead_motions` = `look_ahead`, and a fake link; with
/// `gap`, its leaves run between `m1` and `m2`.
/// The engine's fault latch as the run owner sees it (OD-638: the internal
/// error it latches).
struct RecordingLatch final : public PublicationFaultLatch {
  std::optional<std::string> LatchPublicationFault(const TypedError &) override { return std::string("publication"); }
  bool ClearPublicationFault(std::string_view) override { return true; }
  void LatchInternalError(const TypedError &fault) override { internal.push_back(fault); }
  std::vector<TypedError> internal;
};

struct SequenceRig {
  explicit SequenceRig(const std::int64_t look_ahead, const bool preparation = false,
                       const std::optional<double> zone = std::nullopt,
                       const bool alternate = false, HistoryRecorder *history = nullptr,
                       ValuePublisher *outcome_publisher = nullptr, const GapSetup *gap = nullptr,
                       const bool recheck_goal = false)
      : rig(SequenceKeys(gap)),
        requests(engine.loop) {
    if (outcome_publisher != nullptr) {
      EXPECT_FALSE(rig.store->Subscribe({NodeOutcomeKey("m1")}, *outcome_publisher).has_value());
      std::vector<PublicationFrame> next;
      EXPECT_EQ(outcome_publisher->OnResult(rig.frames.frames.at(0), Accepted(), next),
                FrameOutcome::kAccepted);
    }
    CanonicalValue::Array sequence{Move("m1")};
    std::vector<NodeSpec> leaves{MotionLeaf("m1")};
    if (gap != nullptr)
      for (const auto &leaf : gap->leaves) {
        Object extra = leaf.extra;
        if (leaf.timing)
          extra.emplace_back("timing", Text(*leaf.timing));
        sequence.push_back(Node(leaf.id, leaf.kind, {}, leaf.parameters, std::move(extra)));
        NodeSpec spec;
        spec.node_instance_id = leaf.id;
        spec.node_id = leaf.kind;
        spec.kind = NodeKind::kLeaf;
        leaves.push_back(std::move(spec));
      }
    sequence.push_back(Move("m2"));
    leaves.push_back(MotionLeaf("m2"));
    const bool fallback = gap != nullptr && gap->fallback;
    const bool parallel = gap != nullptr && gap->parallel;
    if (!fallback) {
      sequence.push_back(Move("m3"));
      leaves.push_back(MotionLeaf("m3"));
      for (const auto &leaf : gap != nullptr ? gap->tail : std::vector<GapSetup::Leaf>{}) {
        Object extra = leaf.extra;
        if (leaf.timing)
          extra.emplace_back("timing", Text(*leaf.timing));
        sequence.push_back(Node(leaf.id, leaf.kind, {}, leaf.parameters, std::move(extra)));
        NodeSpec spec;
        spec.node_instance_id = leaf.id;
        spec.node_id = leaf.kind;
        spec.kind = NodeKind::kLeaf;
        leaves.push_back(std::move(spec));
      }
    }
    auto program = std::make_shared<CapturedProgram>(
        Compiled(alternate ? Node("root", "fallback", {
            Seq("first", {Node("invert", "inverter", {Move("m1")}), Move("m2")}), Move("m3")})
          : fallback ? Node("root", "fallback", {Seq("first", std::move(sequence)), Move("m3")})
          : parallel ? Node("root", "parallel", {Seq("left", {Move("m1"), Move("m2")}),
                                                 Seq("right", {Node(gap->leaves[0].id, gap->leaves[0].kind, {},
                                                                    gap->leaves[0].parameters), Move("m3")})},
                            {{"success_policy", Text("all")}})
          : Seq("root", std::move(sequence)), look_ahead));
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    FillOwnerSetup(*program, setup);
    setup.program = std::move(program);
    setup.store = rig.store.get();
    setup.history = history;
    setup.fault_latch = &latch;
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.evidence = owner.get();
    for (const auto &id : kMotions) {
      auto parameters = MoveParameters();
      if (zone)
        parameters.emplace_back("blend_zone_m", CanonicalValue(id == "m1" ? *zone : 0.015));
      if (recheck_goal && id == "m1")
        parameters.emplace_back("blend_recheck_goal", CanonicalValue(true));
      if (gap != nullptr && gap->retry_m1 && id == "m1") {
        parameters.emplace_back("automatic_retries", Num(1.0));
        parameters.emplace_back("automatic_retry_delay_s", Num(0.0));
      }
      if (gap != nullptr && gap->triggers.contains(id))
        parameters.emplace_back("triggers", gap->triggers.at(id));
      std::vector<SourcedParameter> sources;
      if (id == "m2") {
        constexpr auto kind = link::NodeParameters::motion_move_to_pose;
        SourcedParameter speed;
        speed.path = "velocity_scale";
        speed.target = CompileValuePath(kind, deployment::parse_value_path(speed.path)).value();
        speed.parameter = ParameterIndex(kind, speed.path).value();
        speed.kind = SourceKind::kBlackboardKey;
        speed.reference = "speed";
        speed.value_type = link::ProgramValueType::float64;
        sources.push_back(std::move(speed));
      }
      rig.Register("motion.move_to_pose", std::move(parameters), id, std::move(sources));
    }
    if (gap != nullptr) {
      for (const auto &leaf : gap->leaves)
        rig.Register(leaf.kind, leaf.parameters, leaf.id, leaf.sources);
      for (const auto &leaf : gap->tail)
        rig.Register(leaf.kind, leaf.parameters, leaf.id, leaf.sources);
    }
    if (preparation) owner->SetPreparationFactory(*rig.factory);
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = alternate
        ? Fallback("root", {Sequence("first", {Inverter("invert", MotionLeaf("m1")), MotionLeaf("m2")}),
                            MotionLeaf("m3")})
        : fallback ? Fallback("root", {Sequence("first", std::move(leaves)), MotionLeaf("m3")})
        : parallel ? Parallel("root", "all", {Sequence("left", {leaves[0], leaves[2]}),
                                              Sequence("right", {leaves[1], leaves[3]})})
        : Sequence("root", std::move(leaves));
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

  void PublishScene(const std::uint64_t revision) {
    Deliver(engine.loop, CompleteFactFrameOf(
        LinkId::kManager, "scene_revision", {},
        {{"projection_revision", Obj({
            {"graph_revision", Text("graph")},
            {"retained_bundle_id", Text("bundle")},
            {"scene_revision", Obj({
                {"content_hash", Text("sha256:scene")},
                {"revision_id", Int(revision)},
                {"scene_id", Text("scene")}})}})},
         {"scene_revision_id", Int(revision)}}));
    engine.Settle();
  }

  void AcceptFirst() {
    Deliver(engine.loop, CompleteAcceptedFrame(
        RequestRef{LinkId::kExecutionHost, Submit("m1")}, "target_submit"));
    engine.Settle();
  }

  void FirstAssessment(const std::string_view state = "executing",
                       const std::uint64_t revision = 2U) {
    Assessment(Submit("m1"), state, revision);
  }

  void Assessment(const std::uint64_t request, const std::string_view state = "executing",
                  const std::uint64_t revision = 2U) {
    Deliver(engine.loop, CompleteFactOf(
        RequestRef{LinkId::kExecutionHost, request}, "operation_assessment",
        test_fixtures::L1FixtureValue(
            "operation_assessment_pending",
            {{"operation", Obj({{"operation_id", Int(request)}, {"operation_revision", Int(revision)},
                                {"program_run_id", Int(7)}, {"state", Text(std::string(state))},
                                {"stop_event_id", CanonicalValue()}, {"participants", Arr({})}})},
             {"operation_id", Int(request)}, {"resident", CanonicalValue(true)},
             {"recovery_assessment", CanonicalValue()}, {"recovery_participants", Arr({})}})));
    engine.Settle();
  }

  [[nodiscard]] std::vector<const SentRequest *> Requests(const std::string_view command) const {
    std::vector<const SentRequest *> result;
    for (const auto &request : engine.host.sent)
      if (request.command == command) result.push_back(&request);
    return result;
  }

  // Every request sent so far, in order, then the node statuses: what a
  // failing assertion prints, so a run names what was (not) sent.
  [[nodiscard]] std::string Sent() const {
    std::string text = "sent:";
    for (const auto &request : engine.host.sent) {
      text += ' ' + request.command + '#' + std::to_string(request.request_id);
      if (request.node) text += '(' + request.node->node_instance_id + ')';
    }
    text += "; statuses:";
    if (owner)
      for (const auto &[node, status] : owner->NodeStatuses())
        text += ' ' + node + '=' + status;
    return text;
  }

  void Ready(const std::uint64_t preparation, const bool joined = false,
             const std::optional<link::P2BlendReasonCode> miss = std::nullopt,
             const std::optional<link::ErrorDetailsPlanningFailureJoinFailure> failure = std::nullopt,
             std::optional<CanonicalValue> error = std::nullopt) {
    Object result{{"preparation_id", Int(preparation)}, {"status", Text("ready")},
                  {"joined_path_ready", CanonicalValue(joined)}};
    if (error) result.emplace_back("error", std::move(*error));
    if (miss) result.emplace_back("join_miss", Text(std::string(link::EnumNameP2BlendReasonCode(*miss))));
    if (failure) result.emplace_back("join_failure",
        Text(std::string(link::EnumNameErrorDetailsPlanningFailureJoinFailure(*failure))));
    Deliver(engine.loop, CompleteResultFrame(
        LinkId::kExecutionHost, preparation, "target_prepare", std::move(result)));
    engine.Settle();
  }

  /// `stopping`: node 0 still stopping (else settled, at `revision`).
  void StopScope(const std::string_view frozen, const bool stopping = true, const std::int64_t revision = 2) {
    Deliver(engine.loop, CompleteFactFrameOf(
        LinkId::kExecutionHost, "run_scope", {{"program_run_id", Int(7)}},
        test_fixtures::L1FixtureValue(
            "run_scope_settled",
            {{"scope", Obj({{"hold_revision", Int(revision)}, {"held_node_indices", Arr({Int(0)})},
                            {"stopping_node_indices", stopping ? Arr({Int(0)}) : Arr({})},
                            {"ready_node_indices", Arr({})},
                            {"program_held_nodes", Arr({})}, {"stopped_by", CanonicalValue()},
                            {"frozen", Text(std::string(frozen))}})},
             {"program_run_hold", Obj({{"hold_revision", Int(revision)},
                                       {"frozen", Text(std::string(frozen))}})}})));
    engine.Settle();
  }

  void Discarded(const std::uint64_t request) {
    Deliver(engine.loop, CompleteResultFrame(
        LinkId::kExecutionHost, request, "target_discard_preparation", {}));
    engine.Settle();
  }

  void AcceptArm(const std::uint64_t request) {
    Deliver(engine.loop, CompleteAcceptedFrame(RequestRef{LinkId::kExecutionHost, request},
        "target_arm", {{"operation_id", Int(request)}}));
    engine.Settle();
  }

  void EndMotion(const std::uint64_t request, const std::string_view row,
                 const std::string &outcome = "succeeded", const bool commit = false) {
    Object result{{"outcome", Text(outcome)}};
    if (outcome == "succeeded") result.emplace_back("ended_by", Text(commit ? "commit" : "target"));
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request, row, std::move(result)));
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
  RecordingLatch latch;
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

TEST(MotionPreparation, ZeroDisablesPrepareAndTwoStillSelectsOneImmediateMotion) {
  SequenceRig off(0, true);
  off.PublishScene(1);
  off.AcceptFirst();
  off.FirstAssessment();
  EXPECT_TRUE(off.Requests("prepare").empty());

  SequenceRig on(2, true);
  on.PublishScene(1);
  on.AcceptFirst();
  EXPECT_TRUE(on.Requests("prepare").empty());
  on.FirstAssessment("dispatching", 1U);
  EXPECT_TRUE(on.Requests("prepare").empty());
  on.FirstAssessment();
  on.FirstAssessment("executing", 3U);
  const auto prepares = on.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  const auto id = prepares.front()->request_id;
  EXPECT_EQ(Member(prepares.front()->members, "after"), Int(on.Submit("m1")));
  EXPECT_EQ(on.Submit("m2"), 0U);
  on.Ready(id);
  const auto marks = Member(on.owner->StatusObject(), "motion_marks");
  ASSERT_EQ(marks.as_object().size(), 1U);
  EXPECT_TRUE(Member(Member(marks.as_object(), "m2").as_object(), "prepared").as_bool());
  on.Succeed("m1");
  const auto submits = on.Requests("submit");
  ASSERT_EQ(submits.size(), 2U);
  EXPECT_EQ(Member(submits.back()->members, "preparation_id"), Int(id));
  EXPECT_TRUE(on.Requests("discard_preparation").empty());
}

TEST(MotionPreparation, PrepareUsesTheZoneOfThePrecedingStart) {
  constexpr double zone = 0.04;
  SequenceRig off(0, true, zone);
  const auto exact = off.Requests("submit");
  ASSERT_EQ(exact.size(), 1U);
  EXPECT_EQ(link::schema_json::FindMember(exact.front()->members, "blend_zone_m"), nullptr);

  SequenceRig on(2, true, zone);
  const auto starts = on.Requests("submit");
  ASSERT_EQ(starts.size(), 1U);
  EXPECT_EQ(Member(starts.front()->members, "blend_zone_m"), CanonicalValue(zone));
  on.PublishScene(1);
  on.AcceptFirst();
  on.FirstAssessment();
  const auto prepares = on.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  const auto &blend = Member(prepares.front()->members, "blend").as_object();
  EXPECT_EQ(Member(blend, "blend_zone_m"), CanonicalValue(zone));
}

TEST(MotionPreparation, AnUnfinishedPreparationIsDiscardedBeforeFreshStart) {
  SequenceRig rig(2, true);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  const auto id = prepares.front()->request_id;

  rig.Succeed("m1");
  const auto discards = rig.Requests("discard_preparation");
  ASSERT_EQ(discards.size(), 1U);
  EXPECT_EQ(Member(discards.front()->members, "preparation_id"), Int(id));
  ASSERT_NE(rig.Submit("m2"), 0U);
  EXPECT_LT(discards.front()->request_id, rig.Submit("m2"));
  rig.Ready(id);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "motion_marks"), CanonicalValue(Object{}));
}

TEST(MotionPreparation, ChangedResolvedInputDiscardsAndPreparesAgain) {
  SequenceRig rig(2, true);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("speed", CanonicalValue(0.7), OperatorOrigin())));
  rig.FirstAssessment("executing", 3);
  ASSERT_EQ(rig.Requests("discard_preparation").size(), 1U);
  rig.Discarded(rig.Requests("discard_preparation").front()->request_id);
  EXPECT_EQ(rig.Requests("prepare").size(), 2U);
}

TEST(MotionPreparation, ScopedStopDiscardsReadyPreparation) {
  SequenceRig rig(2, true);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id);
  rig.StopScope("none");
  EXPECT_EQ(rig.Requests("discard_preparation").size(), 1U);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "motion_marks"), CanonicalValue(Object{}));
}

TEST(MotionPreparation, AlternateBranchDiscardsPreparationBeforeStartingTheOtherMotion) {
  SequenceRig rig(2, true, std::nullopt, true);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id);
  rig.Succeed("m1");
  ASSERT_EQ(rig.Requests("discard_preparation").size(), 1U);
  EXPECT_EQ(rig.Submit("m2"), 0U);
  ASSERT_NE(rig.Submit("m3"), 0U);
  EXPECT_LT(rig.Requests("discard_preparation").front()->request_id, rig.Submit("m3"));
}

/// OD-652: a motion mark's last blend result, and its reason when not joined.
[[nodiscard]] const Object &LastBlend(const Object &marks, const char *node) {
  return Member(Member(marks, node).as_object(), "last_blend").as_object();
}
[[nodiscard]] const Object &LastBlendReason(const Object &marks, const char *node) {
  const auto &last = LastBlend(marks, node);
  EXPECT_EQ(Member(last, "joined"), CanonicalValue(false));
  return Member(last, "reason").as_object();
}

TEST(MotionBlend, CommitAttachesReservedAttemptAndChainsOnItsArmRequest) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto b = rig.Requests("arm").front()->request_id;
  ASSERT_TRUE(rig.Requests("arm").front()->node);
  EXPECT_EQ(rig.Requests("arm").front()->node->node_instance_id, "m2");
  const auto attempt_b = rig.Requests("arm").front()->node->node_attempt_id;
  rig.AcceptArm(b);
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, b}, "blend_status",
      test_fixtures::L1FixtureValue("blend_status_ready")));
  rig.engine.Settle();
  EXPECT_NE(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  const auto premature = CompleteResultFrame(
      LinkId::kExecutionHost, b, "target_arm", {{"outcome", Text("succeeded")}});
  const auto breach = rig.engine.loop.Admit(premature.frame());
  ASSERT_TRUE(breach);
  EXPECT_EQ(breach->problem, link::ProblemKind::not_allowed);

  rig.EndMotion(rig.Submit("m1"), "target_submit", "succeeded", true);
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  {
    // OD-652: the commit is A's last blend result: joined, B prepared, no miss.
    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    const auto &joined = LastBlend(marks, "m1");
    EXPECT_EQ(Member(joined, "joined"), CanonicalValue(true));
    EXPECT_TRUE(Member(joined, "reason").is_null());
    EXPECT_EQ(Member(joined, "prepared"), CanonicalValue(true));
    EXPECT_EQ(Member(joined, "misses"), Int(0));
  }
  rig.Assessment(b);
  ASSERT_EQ(rig.Requests("prepare").size(), 2U);
  EXPECT_EQ(Member(rig.Requests("prepare").back()->members, "after"), Int(b));
  rig.Ready(rig.Requests("prepare").back()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 2U);
  const auto c = rig.Requests("arm").back()->request_id;
  ASSERT_TRUE(rig.Requests("arm").back()->node);
  EXPECT_EQ(rig.Requests("arm").back()->node->node_instance_id, "m3");
  EXPECT_GT(rig.Requests("arm").back()->node->node_attempt_id, attempt_b);
  rig.AcceptArm(c);
  rig.EndMotion(b, "target_arm", "succeeded", true);
  rig.EndMotion(c, "target_arm");
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(rig.Requests("submit").size(), 1U);
}

TEST(MotionBlend, ExactEndReportsATimingMissOnlyWhenPreparationIsUnready) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto pending = rig.Requests("prepare").front()->request_id;
  EXPECT_TRUE(rig.Requests("arm").empty());

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("not_prepared_in_time"));
  EXPECT_EQ(Member(last, "node_instance_id"), Text("m1"));
  // OD-652: B really was not prepared at A's end; the first miss.
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "prepared"), CanonicalValue(false));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
  ASSERT_NE(rig.Submit("m2"), 0U);
  EXPECT_EQ(link::schema_json::FindMember(rig.Requests("submit").back()->members, "preparation_id"), nullptr);
  rig.Ready(pending, true);
  EXPECT_TRUE(rig.Requests("arm").empty());
}

// B's preparation never started before A's exact end: the miss says so,
// never `not_prepared_in_time` (which needs a started preparation). Here no
// scene revision was known, or A was never seen executing.
TEST(MotionBlend, ExactEndBeforeBsPreparationStartedIsPreparationNotStarted) {
  for (const bool scene : {false, true}) {
    SCOPED_TRACE(scene);
    SequenceRig rig(2, true, 0.04);
    if (scene) rig.PublishScene(1);
    rig.AcceptFirst();
    if (!scene) rig.FirstAssessment();
    EXPECT_TRUE(rig.Requests("prepare").empty());
    rig.EndMotion(rig.Submit("m1"), "target_submit");
    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    ASSERT_EQ(marks.size(), 1U);
    EXPECT_EQ(Member(LastBlendReason(marks, "m1"), "code"), Text("preparation_not_started"));
    EXPECT_EQ(Member(LastBlend(marks, "m1"), "prepared"), CanonicalValue(false));
    EXPECT_NE(rig.Submit("m2"), 0U);
  }
}

TEST(MotionBlend, PublishedOutcomeReportsWhyAnEligibleBlendEndsExactly) {
  for (const int look_ahead : {0, 2}) {
    SCOPED_TRACE(look_ahead);
    history_test::HistoryCapture captured;
    FakeClock clock;
    RecordingLog log;
    HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                            log, "0123456789abcdef");
    RecordingFaults faults;
    ValuePublisher publisher(RunScope(), 1U, &faults);
    SequenceRig rig(look_ahead, true, 0.04, false, &history, &publisher);
    const auto starts = rig.Requests("submit");
    ASSERT_EQ(starts.size(), 1U);
    EXPECT_EQ(link::schema_json::FindMember(starts.front()->members, "blend_zone_m"), nullptr);
    rig.PublishScene(1);
    rig.AcceptFirst();
    rig.FirstAssessment();
    EXPECT_TRUE(rig.Requests("arm").empty());

    rig.EndMotion(rig.Submit("m1"), "target_submit");
    EXPECT_EQ(rig.Submit("m2"), 0U);
    EXPECT_EQ(rig.Requests("publish_program_bbkeys").size(), 1U);

    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    const CanonicalValue *miss = nullptr;
    for (const auto &event : captured.events)
      if (Member(event.as_object(), "event") == Text("blend_not_possible")) {
        ASSERT_EQ(miss, nullptr);
        miss = &event;
      }
    if (look_ahead == 0) {
      // No look-ahead: the zone cannot take effect, and says so (no node).
      ASSERT_EQ(marks.size(), 1U);
      const auto &last = LastBlendReason(marks, "m1");
      EXPECT_EQ(Member(last, "code"), Text("look_ahead_stopped"));
      EXPECT_EQ(Member(last, "node_instance_id"), Text("m1"));
      ASSERT_NE(miss, nullptr);
      EXPECT_EQ(Member(Member(miss->as_object(), "facts").as_object(), "reason"), Text("look_ahead_stopped"));
      continue;
    }
    ASSERT_EQ(marks.size(), 1U);
    const auto &last = LastBlendReason(marks, "m1");
    EXPECT_EQ(Member(last, "code"), Text("tree_not_there_yet"));
    ASSERT_NE(miss, nullptr);
    const auto &facts = Member(miss->as_object(), "facts").as_object();
    EXPECT_EQ(Member(facts, "node_instance_id"), Text("m1"));
    EXPECT_EQ(Member(facts, "reason"), Text("tree_not_there_yet"));
  }
}

/// The History `blend_not_possible` records captured so far.
[[nodiscard]] std::vector<const CanonicalValue *> BlendMisses(const history_test::HistoryCapture &captured) {
  std::vector<const CanonicalValue *> misses;
  for (const auto &event : captured.events)
    if (Member(event.as_object(), "event") == Text("blend_not_possible")) misses.push_back(&event);
  return misses;
}

// OD-652: B ready standalone without a joined path and without a named check
// is still a miss (no silent exact end); B starts from its preparation.
TEST(MotionBlend, NoJoinedPathLeavesTheStandalonePreparationForBAndRecordsTheMiss) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepared = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepared, false);
  EXPECT_TRUE(rig.Requests("arm").empty());

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto starts = rig.Requests("submit");
  ASSERT_EQ(starts.size(), 2U);
  EXPECT_EQ(Member(starts.back()->members, "preparation_id"), Int(prepared));
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  EXPECT_EQ(Member(LastBlendReason(marks, "m1"), "code"), Text("joined_path_unavailable"));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "prepared"), CanonicalValue(true));
  const auto misses = BlendMisses(captured);
  ASSERT_EQ(misses.size(), 1U);
  EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"),
            Text("joined_path_unavailable"));
  // No join: A's attempt row names no `blend_joined_into`.
  const auto a = std::find_if(captured.attempts.begin(), captured.attempts.end(), [](const CanonicalValue &row) {
    return row.find_object_member("node_instance_id") != nullptr && *row.find_object_member("node_instance_id") == Text("m1");
  });
  ASSERT_NE(a, captured.attempts.end());
  EXPECT_EQ(a->find_object_member("blend_joined_into"), nullptr);
}

// A joined blend is recorded on A's own attempt row: `blend_joined_into`
// names B (no record of its own, OD-652).
TEST(MotionBlend, AJoinedBlendNamesBOnAsAttemptRow) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto b = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(b);
  rig.EndMotion(rig.Submit("m1"), "target_submit", "succeeded", true);
  EXPECT_EQ(Member(LastBlend(Member(rig.owner->StatusObject(), "motion_marks").as_object(), "m1"), "joined"),
            CanonicalValue(true));
  const auto a = std::find_if(captured.attempts.begin(), captured.attempts.end(), [](const CanonicalValue &row) {
    return row.find_object_member("node_instance_id") != nullptr && *row.find_object_member("node_instance_id") == Text("m1");
  });
  ASSERT_NE(a, captured.attempts.end());
  ASSERT_NE(a->find_object_member("blend_joined_into"), nullptr);
  EXPECT_EQ(*a->find_object_member("blend_joined_into"), Text("m2"));
  EXPECT_TRUE(BlendMisses(captured).empty());
}

// OD-671: A's blend_recheck_goal rides with its Start and with B's
// preparation (the zone's path), where the Kernel resolves B's goal again
// just before the blend is sent; absent, neither carries it.
TEST(MotionBlend, ABlendGoalRecheckReachesTheStartAndThePreparation) {
  for (const bool recheck : {false, true}) {
    SCOPED_TRACE(recheck);
    SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, nullptr, recheck);
    rig.PublishScene(1);
    rig.AcceptFirst();
    rig.FirstAssessment();
    const auto submits = rig.Requests("submit");
    ASSERT_FALSE(submits.empty());
    const auto *start = link::schema_json::FindMember(submits.front()->members, "blend_recheck_goal");
    if (recheck) {
      ASSERT_NE(start, nullptr);
      EXPECT_EQ(*start, CanonicalValue(true));
    } else {
      EXPECT_EQ(start, nullptr);
    }
    ASSERT_EQ(rig.Requests("prepare").size(), 1U);
    const auto &blend = Member(rig.Requests("prepare").front()->members, "blend").as_object();
    const auto *carried = link::schema_json::FindMember(blend, "blend_recheck_goal");
    EXPECT_EQ(carried != nullptr && *carried == CanonicalValue(true), recheck);
  }
}

// OD-670: a Scene change withdraws no preparation, before or after it is
// ready and armed; the blend proceeds and the runtime collision check
// follows the latest Scene.
TEST(MotionBlend, ASceneChangeKeepsThePreparedAndArmedBlend) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepare = rig.Requests("prepare").front()->request_id;
  rig.PublishScene(2);
  rig.FirstAssessment("executing", 3);
  rig.Ready(prepare, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto b = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(b);
  rig.PublishScene(3);
  rig.FirstAssessment("executing", 4);
  EXPECT_TRUE(rig.Requests("discard_preparation").empty());
  EXPECT_TRUE(rig.Requests("disarm").empty());
  EXPECT_EQ(rig.Requests("prepare").size(), 1U);
  rig.EndMotion(rig.Submit("m1"), "target_submit", "succeeded", true);
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "joined"), CanonicalValue(true));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(0));
  EXPECT_TRUE(BlendMisses(captured).empty());
}

TEST(MotionBlend, CollisionMissKeepsTheStandalonePreparationForB) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepared = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepared, false, link::P2BlendReasonCode::joined_path_in_collision);
  EXPECT_TRUE(rig.Requests("arm").empty());

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto starts = rig.Requests("submit");
  ASSERT_EQ(starts.size(), 2U);
  EXPECT_EQ(Member(starts.back()->members, "preparation_id"), Int(prepared));
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("joined_path_in_collision"));
}

TEST(MotionBlend, UnavailableJoinKeepsBAndRecordsTheValidatorsCheckForA) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepared = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepared, false, link::P2BlendReasonCode::joined_path_unavailable,
            link::ErrorDetailsPlanningFailureJoinFailure::limit);
  EXPECT_TRUE(rig.Requests("arm").empty());

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto starts = rig.Requests("submit");
  ASSERT_EQ(starts.size(), 2U);
  EXPECT_EQ(Member(starts.back()->members, "preparation_id"), Int(prepared));

  const CanonicalValue *miss = nullptr;
  for (const auto &event : captured.events)
    if (Member(event.as_object(), "event") == Text("blend_not_possible")) {
      ASSERT_EQ(miss, nullptr);
      miss = &event;
    }
  ASSERT_NE(miss, nullptr);
  const auto &facts = Member(miss->as_object(), "facts").as_object();
  EXPECT_EQ(Member(facts, "node_instance_id"), Text("m1"));
  EXPECT_EQ(Member(facts, "reason"), Text("joined_path_unavailable"));
  EXPECT_EQ(Member(facts, "join_failure"), Text("limit"));
}

// The join's typed refusal reaches A's mark and its History record: the
// refusal behind it as the original refusal, and the failing check (where,
// which, measured, allowed).
TEST(MotionBlend, UnavailableJoinCarriesItsFailingCheckToTheMarkAndHistory) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepared = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepared, false, link::P2BlendReasonCode::joined_path_unavailable,
            link::ErrorDetailsPlanningFailureJoinFailure::limit,
            Obj({{"code", Text("planning_failed")},
                 {"reason", Text("native_moving_connector_unqualified")},
                 {"producer", Text("kernel")},
                 {"details", Obj({{"join_failure", Text("limit")}, {"join_part", Text("approach")},
                                  {"join_check", Text("tcp_linear_speed")},
                                  {"join_measured", CanonicalValue(0.29)},
                                  {"join_allowed", CanonicalValue(0.196)}})},
                 {"cause", Obj({{"code", Text("validation_limits_violation")},
                                {"reason", Text("tcp_linear_speed_limit_exceeded")},
                                {"producer", Text("candidate_worker")}})}}));
  rig.EndMotion(rig.Submit("m1"), "target_submit");

  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  const auto &last = LastBlend(marks, "m1");
  EXPECT_EQ(Member(last, "error_reason"), Text("tcp_linear_speed_limit_exceeded"));
  const auto &error = Member(last, "error").as_object();
  EXPECT_EQ(Member(error, "code"), Text("planning_failed"));
  EXPECT_EQ(Member(Member(error, "details").as_object(), "join_check"), Text("tcp_linear_speed"));

  const CanonicalValue *miss = nullptr;
  for (const auto &event : captured.events)
    if (Member(event.as_object(), "event") == Text("blend_not_possible")) miss = &event;
  ASSERT_NE(miss, nullptr);
  const auto &facts = Member(miss->as_object(), "facts").as_object();
  EXPECT_EQ(Member(facts, "join_failure"), Text("limit"));
  EXPECT_EQ(Member(facts, "join_part"), Text("approach"));
  EXPECT_EQ(Member(facts, "join_check"), Text("tcp_linear_speed"));
  EXPECT_EQ(Member(facts, "join_measured"), CanonicalValue(0.29));
  EXPECT_EQ(Member(facts, "join_allowed"), CanonicalValue(0.196));
  EXPECT_EQ(Member(facts, "error_reason"), Text("tcp_linear_speed_limit_exceeded"));
}

// A joined path in collision names what collided: the refusal whole, on A's
// mark and in its History record.
TEST(MotionBlend, ACollidingJoinKeepsItsErrorForTheMarkAndHistory) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, false, link::P2BlendReasonCode::joined_path_in_collision,
            std::nullopt, Obj({{"code", Text("validation_collision")}, {"details", Obj({})}, {"producer", Text("kernel")}}));
  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  EXPECT_EQ(Member(Member(LastBlend(marks, "m1"), "error").as_object(), "code"), Text("validation_collision"));
  const auto misses = BlendMisses(captured);
  ASSERT_EQ(misses.size(), 1U);
  EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"),
            Text("joined_path_in_collision"));
  EXPECT_EQ(Member(Member(misses.front()->as_object(), "error").as_object(), "code"), Text("validation_collision"));
}

// B could not be planned: A's exact end says so with the planner's error, not
// that B was late.
TEST(MotionBlend, AFailedPreparationIsTheMissesReasonWithItsError) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepare = rig.Requests("prepare").front()->request_id;
  Deliver(rig.engine.loop, CompleteResultFrame(
      LinkId::kExecutionHost, prepare, "target_prepare",
      Object{{"preparation_id", Int(prepare)}, {"status", Text("failed")}, {"joined_path_ready", CanonicalValue(false)},
             {"error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}})}}));
  rig.engine.Settle();
  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  EXPECT_EQ(Member(LastBlendReason(marks, "m1"), "code"), Text("preparation_failed"));
  const auto misses = BlendMisses(captured);
  ASSERT_EQ(misses.size(), 1U);
  EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"), Text("preparation_failed"));
  EXPECT_EQ(Member(Member(misses.front()->as_object(), "error").as_object(), "code"), Text("planning_failed"));
}

TEST(MotionBlend, F10DisarmsOnceAndNotStartedLeavesAnOrdinaryStart) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto prepare = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepare, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto arm = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(arm);
  // B's resolved input changes: B is withdrawn (one Disarm however often
  // the owner looks again).
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("speed", CanonicalValue(0.7), OperatorOrigin())));
  for (std::uint64_t revision = 3U; revision != 5U; ++revision)
    rig.FirstAssessment("executing", revision);
  ASSERT_EQ(rig.Requests("disarm").size(), 1U);
  EXPECT_EQ(Member(rig.Requests("disarm").front()->members, "request_id"), Int(arm));
  rig.EndMotion(arm, "target_arm", "not_started");
  rig.EndMotion(rig.Submit("m1"), "target_submit");
  EXPECT_NE(rig.Submit("m2"), 0U);
  EXPECT_EQ(rig.Requests("arm").size(), 1U);
  // OD-652: the host answers a withdrawn arm with no miss; the run owner
  // records why it withdrew B (no silent exact end).
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  EXPECT_EQ(Member(LastBlendReason(marks, "m1"), "code"), Text("motion_changed_before_send"));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
}

TEST(MotionBlend, MissMarksAAndLeavesBForTheNormalTreeStart) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto arm = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(arm);
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, arm}, "blend_not_possible",
      test_fixtures::L1FixtureValue("blend_not_possible_speed_changed")));
  rig.engine.Settle();
  rig.EndMotion(arm, "target_arm", "not_started");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("speed_changed_before_commit"));
  // OD-652: B was armed, so prepared; the miss is one History record.
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "prepared"), CanonicalValue(true));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
  // No typed refusal behind this class: none is invented.
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "error_reason"), CanonicalValue());
  std::size_t recorded = 0U;
  for (const auto &event : captured.events)
    if (Member(event.as_object(), "event") == Text("blend_not_possible")) {
      ++recorded;
      const auto &facts = Member(event.as_object(), "facts").as_object();
      EXPECT_EQ(Member(facts, "node_instance_id"), Text("m1"));
      EXPECT_EQ(Member(facts, "reason"), Text("speed_changed_before_commit"));
      // The reason names A itself: no second node; no typed refusal.
      const auto &stored = Member(event.as_object(), "facts");
      EXPECT_EQ(stored.find_object_member("reason_node_instance_id"), nullptr);
      EXPECT_EQ(stored.find_object_member("error_reason"), nullptr);
    }
  EXPECT_EQ(recorded, 1U);
  EXPECT_EQ(rig.Submit("m2"), 0U);

  rig.Succeed("m1");
  EXPECT_NE(rig.Submit("m2"), 0U);
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
}

// OD-652 (SX-3598 1, 2): an F13 naming the confirm item that missed at B's
// send keeps A as the mark's and the record's owner, the item as the node the
// reason names, and the original typed refusal beside the class.
TEST(MotionBlend, MissNamingAConfirmItemKeepsItsNodeAndTypedRefusal) {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                          log, "0123456789abcdef");
  SequenceRig rig(2, true, 0.04, false, &history);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto arm = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(arm);
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, arm}, "blend_not_possible",
      test_fixtures::L1FixtureValue("blend_not_possible_speed_changed",
                                    {{"reason", Text("value_changed_too_late")},
                                     {"node_instance_id", Text("gate")},
                                     {"error_reason", Text("confirm_value_changed")}})));
  rig.engine.Settle();
  rig.EndMotion(arm, "target_arm", "not_started");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("value_changed_too_late"));
  EXPECT_EQ(Member(last, "node_instance_id"), Text("gate"));
  EXPECT_EQ(Member(LastBlend(marks, "m1"), "error_reason"), Text("confirm_value_changed"));
  std::size_t recorded = 0U;
  for (const auto &event : captured.events)
    if (Member(event.as_object(), "event") == Text("blend_not_possible")) {
      ++recorded;
      const auto &facts = Member(event.as_object(), "facts").as_object();
      EXPECT_EQ(Member(facts, "node_instance_id"), Text("m1"));
      EXPECT_EQ(Member(facts, "reason"), Text("value_changed_too_late"));
      EXPECT_EQ(Member(facts, "reason_node_instance_id"), Text("gate"));
      EXPECT_EQ(Member(facts, "error_reason"), Text("confirm_value_changed"));
    }
  EXPECT_EQ(recorded, 1U);
}

TEST(MotionBlend, ControllerRejectionKeepsTheExactPreparationForB) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  const auto preparation = rig.Requests("prepare").front()->request_id;
  rig.Ready(preparation, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto arm = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(arm);
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, arm}, "blend_not_possible",
      test_fixtures::L1FixtureValue("blend_not_possible_controller_rejected")));
  rig.engine.Settle();
  rig.EndMotion(arm, "target_arm", "not_started");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  EXPECT_EQ(rig.Requests("arm").size(), 1U);
  EXPECT_TRUE(rig.Requests("discard_preparation").empty());

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto submits = rig.Requests("submit");
  ASSERT_EQ(submits.size(), 2U);
  EXPECT_EQ(Member(submits.back()->members, "preparation_id"), Int(preparation));
}

TEST(MotionBlend, RefusedArmReportsATimingMissWhenAReachesItsTarget) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  Deliver(rig.engine.loop, RefusalFrame(
      LinkId::kExecutionHost, rig.Requests("arm").front()->request_id,
      "execution_rejected", {}, link::ErrorReason::participant_engine_busy));
  rig.engine.Settle();
  EXPECT_EQ(Member(rig.owner->StatusObject(), "motion_marks"), CanonicalValue(Object{}));

  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  ASSERT_EQ(marks.size(), 1U);
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("not_prepared_in_time"));
  EXPECT_NE(rig.Submit("m2"), 0U);
}

/// B prepared after A (`m1`) started and its arm sent, not yet admitted.
void SendArm(SequenceRig &rig, std::uint64_t &prepare, std::uint64_t &arm) {
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  prepare = rig.Requests("prepare").front()->request_id;
  rig.Ready(prepare, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  arm = rig.Requests("arm").front()->request_id;
}

void DeliverHostMiss(SequenceRig &rig, const std::uint64_t arm) {
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, arm}, "blend_not_possible",
      test_fixtures::L1FixtureValue("blend_not_possible_speed_changed")));
  rig.engine.Settle();
}

// OD-652 (SX review): an admitted arm's miss is the host's (F13) whichever
// of A's exact end and the F13 arrives first: one blend, one record.
TEST(MotionBlend, AnAdmittedArmsMissIsRecordedOnceInEitherOrder) {
  for (const bool host_first : {false, true}) {
    SCOPED_TRACE(host_first);
    history_test::HistoryCapture captured;
    FakeClock clock;
    RecordingLog log;
    HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                            log, "0123456789abcdef");
    SequenceRig rig(2, true, 0.04, false, &history);
    std::uint64_t prepare{};
    std::uint64_t arm{};
    ASSERT_NO_FATAL_FAILURE(SendArm(rig, prepare, arm));
    rig.AcceptArm(arm);
    if (host_first) DeliverHostMiss(rig, arm);
    rig.EndMotion(rig.Submit("m1"), "target_submit");
    if (!host_first) {
      // A's exact end while the arm is admitted: the host answers it.
      EXPECT_TRUE(BlendMisses(captured).empty());
      DeliverHostMiss(rig, arm);
    }
    rig.EndMotion(arm, "target_arm", "not_started");
    const auto misses = BlendMisses(captured);
    ASSERT_EQ(misses.size(), 1U);
    EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"),
              Text("speed_changed_before_commit"));
    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
  }
}

// OD-652 (SX review): a Disarm sent is no proof it beat the host's miss. A's
// exact end while the arm is being disarmed records nothing; the arm's answer
// settles it: the host's F13 if it came first, else the run owner's reason.
TEST(MotionBlend, ADisarmedArmsMissIsRecordedOnceItsAnswerSettlesIt) {
  for (const bool host_missed : {false, true}) {
    SCOPED_TRACE(host_missed);
    history_test::HistoryCapture captured;
    FakeClock clock;
    RecordingLog log;
    HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                            log, "0123456789abcdef");
    SequenceRig rig(2, true, 0.04, false, &history);
    std::uint64_t prepare{};
    std::uint64_t arm{};
    ASSERT_NO_FATAL_FAILURE(SendArm(rig, prepare, arm));
    rig.AcceptArm(arm);
    ASSERT_TRUE(std::holds_alternative<InputWrite>(
        rig.rig.store->WriteInput("speed", CanonicalValue(0.7), OperatorOrigin())));
    rig.FirstAssessment("executing", 3);
    ASSERT_EQ(rig.Requests("disarm").size(), 1U);
    rig.EndMotion(rig.Submit("m1"), "target_submit");
    EXPECT_TRUE(BlendMisses(captured).empty());
    if (host_missed) DeliverHostMiss(rig, arm);
    rig.EndMotion(arm, "target_arm", "not_started");
    const auto misses = BlendMisses(captured);
    ASSERT_EQ(misses.size(), 1U);
    EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"),
              Text(host_missed ? "speed_changed_before_commit" : "motion_changed_before_send"));
    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
    EXPECT_NE(rig.Submit("m2"), 0U);
  }
}

// OD-652 (SX-3598 2): B was prepared and armed; a pending admission is no
// evidence of a preparation timeout. An arm not yet admitted at A's exact end
// may still be (SX review): its answer settles it. Admitted, the miss is the
// host's (F13); refused, B's send window passed. One record either way.
TEST(MotionBlend, ExactEndBeforeArmAdmissionIsSettledByTheArmsAnswer) {
  for (const bool admitted : {false, true}) {
    SCOPED_TRACE(admitted);
    history_test::HistoryCapture captured;
    FakeClock clock;
    RecordingLog log;
    HistoryRecorder history(captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; },
                            log, "0123456789abcdef");
    SequenceRig rig(2, true, 0.04, false, &history);
    std::uint64_t prepare{};
    std::uint64_t arm{};
    ASSERT_NO_FATAL_FAILURE(SendArm(rig, prepare, arm));

    rig.EndMotion(rig.Submit("m1"), "target_submit");
    EXPECT_NE(rig.Submit("m2"), 0U);
    // No miss yet (A's mark may already show B's blend status).
    EXPECT_TRUE(BlendMisses(captured).empty());
    if (admitted) {
      rig.AcceptArm(arm);
      DeliverHostMiss(rig, arm);
      rig.EndMotion(arm, "target_arm", "not_started");
    } else {
      Deliver(rig.engine.loop, RefusalFrame(
          LinkId::kExecutionHost, arm, "execution_rejected", {}, link::ErrorReason::participant_engine_busy));
      rig.engine.Settle();
    }
    const auto misses = BlendMisses(captured);
    ASSERT_EQ(misses.size(), 1U);
    EXPECT_EQ(Member(Member(misses.front()->as_object(), "facts").as_object(), "reason"),
              Text(admitted ? "speed_changed_before_commit" : "send_window_missed"));
    const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
    EXPECT_EQ(Member(LastBlend(marks, "m1"), "prepared"), CanonicalValue(true));
    EXPECT_EQ(Member(LastBlend(marks, "m1"), "misses"), Int(1));
  }
}

TEST(MotionBlend, CommitThatBeatsDisarmDuringHaltAttachesBWithoutAnotherStart) {
  SequenceRig rig(2, true, 0.04);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_EQ(rig.Requests("arm").size(), 1U);
  const auto arm = rig.Requests("arm").front()->request_id;
  rig.AcceptArm(arm);
  rig.StopScope("halt");
  ASSERT_EQ(rig.Requests("disarm").size(), 1U);

  rig.EndMotion(rig.Submit("m1"), "target_submit", "succeeded", true);
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  rig.Assessment(arm);
  rig.EndMotion(arm, "target_arm");
  ASSERT_NE(rig.owner->RequestRowsOf("m2"), nullptr);
  EXPECT_EQ(rig.owner->RequestRowsOf("m2")->result_type, link::L1Result::target_arm);
  EXPECT_EQ(rig.Requests("submit").size(), 1U);
}

class PreparationInvalidation : public ::testing::TestWithParam<bool> {};

TEST_P(PreparationInvalidation, AnInvalidatedPreparationCannotMarkOrChangeStart) {
  const bool ready_before_invalidation = GetParam();
  SequenceRig rig(2, true);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  const auto id = prepares.front()->request_id;
  if (ready_before_invalidation) rig.Ready(id);
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, id}, "preparation_discarded",
      {{"reason", Text(ready_before_invalidation ? "stopped" : "executing_motion_failed")}}));
  rig.engine.Settle();
  if (!ready_before_invalidation) rig.Ready(id);
  EXPECT_EQ(Member(rig.owner->StatusObject(), "motion_marks"), CanonicalValue(Object{}));
  rig.Succeed("m1");
  const auto submits = rig.Requests("submit");
  ASSERT_EQ(submits.size(), 2U);
  EXPECT_EQ(link::schema_json::FindMember(submits.back()->members, "preparation_id"), nullptr);
}

INSTANTIATE_TEST_SUITE_P(BeforeAndAfterReply, PreparationInvalidation, ::testing::Bool());

// --- S5.1/S5.2: the blend gap and the values decided ahead (model §2.4,
// §2.5; D24, D35, D39). ---

TEST(BlendGap, TheGapHoldsEveryPassableLeafBetweenAAndBInTreeOrder) {
  const auto program = Compiled(Seq("root", {Move("m1"), Timed("glue", "io.set_output", "in_flow"),
                                             Seq("inner", {Node("check", "logic.check_value"),
                                                           Timed("ahead", "io.check_input", "decide_ahead")}),
                                             Move("m2")}));
  const auto entry = WalkOne(program, "m1");
  EXPECT_TRUE(entry.immediate_blend_successor);
  EXPECT_EQ(entry.gap, (Ids{"glue", "check", "ahead"}));
  EXPECT_FALSE(entry.gap_not_there_yet.has_value());
  // A confirm-at-blend decision of the gap is confirmed for B (OD-651);
  // the decided-ahead one is not.
  const LookAheadEntry::Follow confirmed{program.Node("check")->order, program.Node("m2")->order};
  EXPECT_NE(std::find(entry.follows.begin(), entry.follows.end(), confirmed), entry.follows.end());
  const LookAheadEntry::Follow ahead{program.Node("ahead")->order, program.Node("m2")->order};
  EXPECT_EQ(std::find(entry.follows.begin(), entry.follows.end(), ahead), entry.follows.end());
}

TEST(BlendGap, TheNextMotionThroughAnyCompositeCanBlendButNotPastAnAssumedInverter) {
  const auto direct = WalkOne(Compiled(Seq("root", {Move("m1"), Move("m2")})), "m1");
  EXPECT_TRUE(direct.immediate_blend_successor);
  EXPECT_TRUE(direct.gap.empty());
  // OD-626: the phase-4 Sequence-only walk is lifted: B as a Fallback's first
  // child is the next motion the tree reaches.
  const auto fallback = WalkOne(
      Compiled(Seq("root", {Move("m1"), Timed("glue", "io.set_output", "in_flow"),
                            Node("try", "fallback", {Move("m2"), Move("alt")})})),
      "m1");
  EXPECT_TRUE(fallback.immediate_blend_successor);
  EXPECT_EQ(fallback.window.front(), "m2");
  EXPECT_EQ(fallback.gap, (Ids{"glue"}));
  // An Inverter over a success only assumed: the walk goes on after it, but
  // the tree's own route there is not known, so nothing after it blends.
  const auto inverted = WalkOne(
      Compiled(Seq("root", {Move("m1"), Node("not", "inverter", {Node("check", "logic.check_value")}), Move("m2")})),
      "m1");
  EXPECT_EQ(inverted.window.front(), "m2");
  EXPECT_FALSE(inverted.immediate_blend_successor);
  EXPECT_TRUE(inverted.gap.empty());
}

/// A value write in the gap whose input can still change before A's commit:
/// it copies A's own outcome key (A writes it at its result; D38).
[[nodiscard]] CanonicalValue Relay(const std::string &id, const std::string &key) {
  return Node(id, "logic.set_value", {}, {{"key", Text(key)}},
              {{"timing", Text("in_flow")},
               {"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")},
                                                     {"reference", Text(NodeOutcomeKey("m1"))}})}})}});
}

TEST(BlendGap, AConfirmItemReadingAGapWriteIsNotThereYetUnlessThatWriteIsComputed) {
  // OD-631: the write's value is computed at the arm, so the check's inputs
  // are fixed: it is evaluated at the arm and runs engine-local at the
  // commit (not followed; nothing is left to confirm at B's send).
  const auto program = Compiled(Seq("root", {Move("m1"), Write("write", "count"),
                                             Node("check", "logic.check_value", {},
                                                  {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(0.5)}}),
                                             Move("m2")}));
  const auto entry = WalkOne(program, "m1");
  ASSERT_TRUE(entry.immediate_blend_successor);
  EXPECT_EQ(entry.gap, (Ids{"write", "check"}));
  EXPECT_FALSE(entry.gap_not_there_yet.has_value());
  EXPECT_EQ(entry.gap_computed, (std::vector<std::size_t>{0U}));
  EXPECT_EQ(entry.gap_evaluated, (std::vector<std::size_t>{1U}));
  const LookAheadEntry::Follow check{program.Node("check")->order, program.Node("m2")->order};
  EXPECT_EQ(std::find(entry.follows.begin(), entry.follows.end(), check), entry.follows.end());
  // A write whose input can still change: the check is not there yet.
  const auto relayed = WalkOne(
      Compiled(Seq("root", {Move("m1"), Relay("relay", "count"),
                            Node("check", "logic.check_value", {},
                                 {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(0.5)}}),
                            Move("m2")})),
      "m1");
  ASSERT_TRUE(relayed.immediate_blend_successor);
  ASSERT_TRUE(relayed.gap_not_there_yet.has_value());
  EXPECT_EQ(relayed.gap[*relayed.gap_not_there_yet], "check");
  EXPECT_TRUE(relayed.gap_evaluated.empty());
}

// Q5 (model §2.5, §2.10 "logic and value writes run at once"): an
// engine-local node runs on A's commit result in tree order and sees the
// gap's earlier writes; only a confirm item or an effect is fixed at the arm.
TEST(BlendGap, OnlyAConfirmItemOrAnEffectReadingAGapWriteIsNotThereYet) {
  const Object sourced{{"timing", Text("in_flow")},
                       {"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")},
                                                             {"reference", Text("count")}})}})}};
  const auto local = WalkOne(
      Compiled(Seq("root", {Move("m1"), Write("write", "count"),
                            Node("copy", "logic.set_value", {}, {{"key", Text("copy")}}, sourced), Move("m2")})),
      "m1");
  ASSERT_TRUE(local.immediate_blend_successor);
  EXPECT_EQ(local.gap, (Ids{"write", "copy"}));
  EXPECT_FALSE(local.gap_not_there_yet.has_value());
  // An effect reading a key a gap writer whose input can still change
  // writes.
  const auto effect = WalkOne(
      Compiled(Seq("root", {Move("m1"), Relay("relay", "count"),
                            Node("out", "io.set_output", {}, {}, sourced), Move("m2")})),
      "m1");
  ASSERT_TRUE(effect.immediate_blend_successor);
  ASSERT_TRUE(effect.gap_not_there_yet.has_value());
  EXPECT_EQ(effect.gap[*effect.gap_not_there_yet], "out");
  EXPECT_TRUE(effect.gap_computed.empty());
}

// --- OD-631 (Q5 part 2): a gap writer whose inputs cannot change before the
// commit is computed at the arm; the effects reading it are armed with it. ---

[[nodiscard]] CanonicalValue Counted(const std::string &id) {
  const auto source = Obj({{"kind", Text("expression")}, {"expression", Text("key.count + 1")}});
  return Node(id, "logic.set_value", {}, {{"key", Text("count")}},
              {{"timing", Text("in_flow")}, {"value_sources", Obj({{"value", source}})}});
}

[[nodiscard]] CanonicalValue Lamp(const std::string &id) {
  return Node(id, "io.set_output", {}, {},
              {{"timing", Text("in_flow")},
               {"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")}, {"reference", Text("count")}})}})}});
}

[[nodiscard]] std::shared_ptr<const ProgramValues> CountValues(const std::string &writer) {
  return Program({Key("count", "float64", KeyAccess::kReadWrite, Num(0.0))}, {},
                 {ValueSourceExpression{writer, "value", "key.count + 1", expr::ValueKind::kFloat64}});
}

TEST(BlendGap, AWriterWhoseInputsCannotChangeBeforeTheCommitIsComputedAtTheArm) {
  // Sequence[MoveA blend, SetValue count = count + 1, SetOutput lamp = count, MoveB]
  const auto program = Compiled(Seq("root", {Move("m1"), Counted("inc"), Lamp("lamp"), Move("m2")}), 5, {},
                                CountValues("inc"));
  const auto entry = WalkOne(program, "m1");
  ASSERT_TRUE(entry.immediate_blend_successor);
  EXPECT_EQ(entry.gap, (Ids{"inc", "lamp"}));
  EXPECT_FALSE(entry.gap_not_there_yet.has_value());
  EXPECT_EQ(entry.gap_computed, (std::vector<std::size_t>{0U}));
  // A literal write is computed too; one nothing reads is not.
  const auto literal = WalkOne(Compiled(Seq("root", {Move("m1"), Write("write", "count"), Lamp("lamp"),
                                                     Write("unread", "other"), Move("m2")})),
                               "m1");
  EXPECT_FALSE(literal.gap_not_there_yet.has_value());
  EXPECT_EQ(literal.gap_computed, (std::vector<std::size_t>{0U}));
}

// OD-650 round 3 (item 5): a gap writer computed at the arm whose inputs are
// read only through its expression, one of them a computed key (its stored
// input `raw` too). The arm guards every such key (D32); each is a key the
// run's value source publishes.
TEST(BlendGap, EveryKeyAComputedWritersExpressionReadsIsPublishedForItsGuard) {
  const auto source = Obj({{"kind", Text("expression")}, {"expression", Text("key.count + key.step + key.speed")}});
  const auto values = Program({Key("count", "float64", KeyAccess::kReadWrite, Num(0.0)),
                               Key("step", "float64", KeyAccess::kReadWrite, Num(1.0)),
                               Key("raw", "float64", KeyAccess::kReadWrite, Num(0.1)),
                               Computed("speed", "float64", "key.raw * 2")}, {},
                              {ValueSourceExpression{"inc", "value", "key.count + key.step + key.speed",
                                                     expr::ValueKind::kFloat64}});
  const auto program = Compiled(
      Seq("root", {Move("m1"),
                   Node("inc", "logic.set_value", {}, {{"key", Text("count")}},
                        {{"timing", Text("in_flow")}, {"value_sources", Obj({{"value", source}})}}),
                   Lamp("lamp"), Move("m2")}),
      5, {}, values);
  const auto entry = WalkOne(program, "m1");
  ASSERT_TRUE(entry.immediate_blend_successor);
  ASSERT_FALSE(entry.gap_not_there_yet.has_value());
  EXPECT_EQ(entry.gap_computed, (std::vector<std::size_t>{0U}));
  std::set<std::string> guarded;
  for (const auto &guard : entry.gap_guards)
    guarded.insert(guard.key);
  EXPECT_EQ(guarded, (std::set<std::string>{"count", "raw", "speed", "step"}));
  const auto published = PublishedKeys(program, {}, *values);
  for (const auto &key : guarded)
    EXPECT_TRUE(published.contains(key)) << key;
}

// OD-651 round 2: an arm is bounded by its run's largest gap and guards
// (`armed_items`, RunOwner::ArmedItems), not by the run's node count. One
// computed writer reading twelve keys guards each of them: more arm items
// than the run has nodes. A commit result confirming every item at that
// bound fits the motion's rows reserved at the bound.
TEST(BlendGap, AGuardHeavyGapIsArmedAtItsOwnBoundNotTheRunsNodeCount) {
  constexpr std::size_t kKeys = 12U;
  std::vector<KeyDeclaration> keys;
  std::string expression;
  for (std::size_t i = 0U; i < kKeys; ++i) {
    const std::string key = "k" + std::to_string(i);
    keys.push_back(Key(key, "float64", KeyAccess::kReadWrite, Num(0.0)));
    expression += (i == 0U ? "key." : " + key.") + key;
  }
  keys.push_back(Key("count", "float64", KeyAccess::kReadWrite, Num(0.0)));
  const auto source = Obj({{"kind", Text("expression")}, {"expression", Text(expression)}});
  const auto values = Program(std::move(keys), {},
                              {ValueSourceExpression{"sum", "value", expression, expr::ValueKind::kFloat64}});
  const auto program = Compiled(
      Seq("root", {Move("m1"),
                   Node("sum", "logic.set_value", {}, {{"key", Text("count")}},
                        {{"timing", Text("in_flow")}, {"value_sources", Obj({{"value", source}})}}),
                   Lamp("lamp"), Move("m2")}),
      5, {}, values);
  const auto entry = WalkOne(program, "m1");
  ASSERT_TRUE(entry.immediate_blend_successor);
  ASSERT_FALSE(entry.gap_not_there_yet.has_value());
  ASSERT_EQ(entry.gap_guards.size(), kKeys);
  const std::size_t items = entry.gap.size() + entry.gap_guards.size();
  EXPECT_GT(items, program.nodes.size());

  // The commit result at the bound: every item confirmed.
  link::catalog::RuntimeCapacities c{};
  c.program_value_list_items = 16U;
  const std::string node_id(8U, 'n');
  std::vector<link::NodeAddressIn> nodes(items);
  std::vector<link::ConfirmationEvidenceIn> confirmed(items);
  for (std::size_t i = 0U; i < items; ++i) {
    nodes[i].node_attempt_id = i + 1U;
    nodes[i].node_instance_id = node_id;
    confirmed[i].node = &nodes[i];
    confirmed[i].result = true;
    confirmed[i].sample_at_ns = 1U;
  }
  link::SubmitResultIn in;
  in.ended_by = link::MotionEndedBy::commit;
  in.outcome = link::MotionOutcome::succeeded;
  in.confirmed = link::Seq<link::ConfirmationEvidenceIn>{confirmed.data(), confirmed.size()};
  link::Encoder encoder(64U * 1024U, 1024U, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
  ASSERT_FALSE(bytes.empty());
  const auto &result = *flatbuffers::GetRoot<link::SubmitResult>(bytes.data());
  RequestRows rows;
  rows.Reserve(c, {.armed = items});
  EXPECT_TRUE(rows.submit_result.SetCopy(result));
  ASSERT_NE(rows.submit_result.get(), nullptr);
  EXPECT_EQ(rows.submit_result.get()->confirmed()->size(), items);
}

TEST(BlendGap, AWriterReadingAKeyThatCanStillChangeBeforeTheCommitIsNotThereYet) {
  // The writer reads a key another gap node changes, and that node's value
  // is not computed (its own input can still change).
  const auto read_first = Compiled(
      Seq("root", {Move("m1"), Relay("relay", "count"), Counted("inc"), Lamp("lamp"), Move("m2")}),
      5, {}, CountValues("inc"));
  const auto gap_read = WalkOne(read_first, "m1");
  ASSERT_TRUE(gap_read.immediate_blend_successor);
  ASSERT_TRUE(gap_read.gap_not_there_yet.has_value());
  EXPECT_EQ(gap_read.gap[*gap_read.gap_not_there_yet], "lamp");
  // A writer in a concurrent Parallel branch can still write the key (D38).
  const auto concurrent = Compiled(
      Seq("root", {Node("both", "parallel",
                        {Seq("left", {Move("m1"), Counted("inc"), Lamp("lamp"), Move("m2")}),
                         Seq("right", {Write("other", "count")})},
                        {{"success_policy", Text("all")}})}),
      5, {}, CountValues("inc"));
  const auto parallel = WalkOne(concurrent, "m1");
  ASSERT_TRUE(parallel.immediate_blend_successor);
  ASSERT_TRUE(parallel.gap_not_there_yet.has_value());
  EXPECT_EQ(parallel.gap[*parallel.gap_not_there_yet], "lamp");
  EXPECT_TRUE(parallel.gap_computed.empty());
  // A confirm item reading the computed count is evaluated at the arm.
  const auto confirm = WalkOne(
      Compiled(Seq("root", {Move("m1"), Counted("inc"),
                            Node("check", "logic.check_value", {},
                                 {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(1.0)}}),
                            Move("m2")}),
               5, {}, CountValues("inc")),
      "m1");
  EXPECT_FALSE(confirm.gap_not_there_yet.has_value());
  EXPECT_EQ(confirm.gap_evaluated, (std::vector<std::size_t>{1U}));
  // A value taken ahead is fixed (D24): a write and an effect reading it
  // are computed with it.
  const auto ahead = WalkOne(
      Compiled(Seq("root", {Move("m1"),
                            Node("read", "io.get_input", {}, {{"output_key", Text("count")}},
                                 {{"timing", Text("decide_ahead")}}),
                            Counted("inc"), Lamp("lamp"), Move("m2")}),
               5, {}, CountValues("inc")),
      "m1");
  EXPECT_FALSE(ahead.gap_not_there_yet.has_value());
  EXPECT_EQ(ahead.gap_computed, (std::vector<std::size_t>{0U, 1U}));
}

// --- OD-626: the look-ahead follows the route a value known ahead gives. ---

/// A route that knows the outcomes in `outcomes` and the Retry answer `again`.
[[nodiscard]] LookAheadRoute Known(std::map<std::string, bool> outcomes, std::optional<bool> again = std::nullopt) {
  LookAheadRoute route;
  route.outcome = [outcomes = std::move(outcomes)](const CapturedNode &node) -> std::optional<bool> {
    const auto found = outcomes.find(node.instance_id);
    return found != outcomes.end() ? std::optional<bool>(found->second) : std::nullopt;
  };
  route.retry_reenters = [again](const CapturedNode &) { return again; };
  return route;
}

/// The one look-ahead of `motion` on `route`.
[[nodiscard]] LookAheadEntry RouteOne(const CapturedProgram &program, const std::string &motion,
                                      const LookAheadRoute &route) {
  const auto entries = LookAheadOfLeaf(program, motion, &route);
  EXPECT_EQ(entries.size(), 1U);
  return entries.empty() ? LookAheadEntry{} : entries.front();
}

// p5-e2-TRIAGE C1's xArm 6 pick cell: the sensor reads "no part", so the
// motion above the part blends into the move to the next tray.
TEST(LookAheadRoute, ADecisionTakenAheadSendsTheWalkDownTheRouteItsValueGives) {
  const auto program = Compiled(Node(
      "cell", "fallback",
      {Seq("pick", {Move("above", "arm", "motion.move_to_pose", {}, {{"blend_zone_m", Num(0.02)}}),
                    Timed("part_present", "io.check_input", "decide_ahead"), Move("down")}),
       Move("next_tray")}));
  // Nothing known yet: the route assumed is the part's.
  const auto assumed = RouteOne(program, "above", Known({}));
  ASSERT_TRUE(assumed.immediate_blend_successor);
  EXPECT_EQ(assumed.window.front(), "down");
  EXPECT_EQ(assumed.gap, (Ids{"part_present"}));
  EXPECT_EQ(DecideAheadOfLeaf(program, "above"), (Ids{"part_present"}));
  // H1: every route is walked once (run open); at run time one is selected
  // by the check's answer: not known, passes, fails.
  const RoutedLookAhead routed = RoutedLookAheadOfLeaf(program, "above", 64U);
  ASSERT_EQ(routed.questions.size(), 1U);
  ASSERT_EQ(routed.root, 0);
  EXPECT_EQ(routed.questions[0].node->instance_id, "part_present");
  const auto variant = [&](const std::size_t answer) -> const RoutedLookAhead::Variant & {
    return routed.variants.at(static_cast<std::size_t>(-(routed.questions[0].next[answer] + 1)));
  };
  EXPECT_EQ(variant(0U).entries, (std::vector<LookAheadEntry>{assumed}));
  EXPECT_EQ(variant(1U).entries, (std::vector<LookAheadEntry>{assumed}));
  ASSERT_EQ(variant(2U).entries.size(), 1U);
  EXPECT_EQ(variant(2U).entries.front().window.front(), "next_tray");
  EXPECT_FALSE(variant(2U).truncated);
  // Past the bound of variants the route is not looked at: nothing blends.
  const RoutedLookAhead bounded = RoutedLookAheadOfLeaf(program, "above", 1U);
  ASSERT_EQ(bounded.variants.size(), 1U);
  EXPECT_TRUE(bounded.variants.front().truncated);
  EXPECT_FALSE(bounded.variants.front().entries.front().immediate_blend_successor);
  // "No part": the Sequence fails, the Fallback goes on with the next tray.
  const auto no_part = RouteOne(program, "above", Known({{"part_present", false}}));
  ASSERT_TRUE(no_part.immediate_blend_successor);
  EXPECT_EQ(no_part.window.front(), "next_tray");
  EXPECT_EQ(no_part.gap, (Ids{"part_present"}));
  EXPECT_FALSE(no_part.gap_not_there_yet.has_value());
  // "Part": the walk is the assumed one.
  EXPECT_EQ(RouteOne(program, "above", Known({{"part_present", true}})), assumed);
}

TEST(LookAheadRoute, AnInverterTurnsAKnownOutcomeAndARetryNeedsItsTriesKnown) {
  const auto inverted = Compiled(Node(
      "cell", "fallback",
      {Seq("pick", {Move("m1"), Node("not", "inverter", {Timed("busy", "io.check_input", "decide_ahead")}),
                    Move("m2")}),
       Move("alt")}));
  const auto free = RouteOne(inverted, "m1", Known({{"busy", false}}));
  ASSERT_TRUE(free.immediate_blend_successor);
  EXPECT_EQ(free.window.front(), "m2");
  EXPECT_EQ(free.gap, (Ids{"busy"}));
  const auto busy = RouteOne(inverted, "m1", Known({{"busy", true}}));
  ASSERT_TRUE(busy.immediate_blend_successor);
  EXPECT_EQ(busy.window.front(), "alt");

  const auto retried = Compiled(Seq(
      "root", {Node("again", "retry",
                    {Seq("body", {Move("m0"), Move("m1"), Timed("seated", "io.check_input", "decide_ahead")})},
                    {{"num_attempts", Num(3.0)}}),
               Move("m9")}));
  // Whether a try is left is not known: the walk stops at the Retry.
  const auto unknown = RouteOne(retried, "m1", Known({{"seated", false}}));
  EXPECT_TRUE(unknown.window.empty());
  EXPECT_EQ(unknown.stops_at, "again");
  EXPECT_EQ(unknown.reason, LookAheadStop::kEndOfBranch);
  // A try is left: the child is entered again, its first motion next.
  const auto again = RouteOne(retried, "m1", Known({{"seated", false}}, true));
  ASSERT_TRUE(again.immediate_blend_successor);
  EXPECT_EQ(again.window, (Ids{"m0"}));
  EXPECT_EQ(again.gap, (Ids{"seated"}));
  EXPECT_EQ(again.stops_at, "m1");  // not the executing leaf's next attempt
  // No try left: the Retry fails, and so does the branch.
  const auto spent = RouteOne(retried, "m1", Known({{"seated", false}}, false));
  EXPECT_TRUE(spent.window.empty());
  EXPECT_FALSE(spent.immediate_blend_successor);
  // Success: past the Retry, as without a route.
  EXPECT_EQ(RouteOne(retried, "m1", Known({{"seated", true}})).window, (Ids{"m9"}));
}

// M4, L1: a decision known to fail whose node the tree holds for the
// operator (recovery_policy allow_intervention): nothing after it runs
// before the operator acts, so the walk stops there, naming its kind.
TEST(LookAheadRoute, AKnownFailureHeldForTheOperatorStopsTheWalkAtItsNode) {
  const auto program = Compiled(Node(
      "cell", "fallback",
      {Seq("pick", {Move("m1", "arm", "motion.move_to_pose", {}, {{"blend_zone_m", Num(0.02)}}),
                    Node("D", "io.check_input", {}, {},
                         {{"timing", Text("decide_ahead")},
                          {"recovery_policy", Obj({{"allow_intervention", CanonicalValue(true)}, {"max_retries", Int(0)}})}}),
                    Move("m2")}),
       Move("m3")}));
  const auto held = RouteOne(program, "m1", Known({{"D", false}}));
  EXPECT_FALSE(held.immediate_blend_successor);
  EXPECT_TRUE(held.window.empty());
  EXPECT_EQ(held.stops_at, "D");
  EXPECT_EQ(held.reason, LookAheadStop::kBlockingNode);
  EXPECT_EQ(held.node_kind, "io.check_input");
  EXPECT_FALSE(held.other_timings.empty());
  EXPECT_EQ(std::find(held.other_timings.begin(), held.other_timings.end(), "decide_ahead"), held.other_timings.end());
  // Known to pass: on to m2.
  const auto passed = RouteOne(program, "m1", Known({{"D", true}}));
  ASSERT_FALSE(passed.window.empty());
  EXPECT_EQ(passed.window.front(), "m2");
}

TEST(DecideAhead, TheValuesAreTakenWhenTheMotionBeforeThemStarts) {
  const auto program = Compiled(Seq("root", {Move("m1"), Timed("first", "io.check_input", "decide_ahead"),
                                             Timed("glue", "io.set_output", "in_flow"),
                                             Node("second", "io.get_input", {}, {{"output_key", Text("seen")}}, {{"timing", Text("decide_ahead")}}), Move("m2"),
                                             Timed("later", "io.check_input", "decide_ahead")}));
  EXPECT_EQ(DecideAheadOfLeaf(program, "m1"), (Ids{"first", "second"}));
  EXPECT_EQ(DecideAheadOfLeaf(program, "m2"), (Ids{"later"}));
  // A blocking node keeps them out of reach until it has run.
  const auto blocked = Compiled(Seq("root", {Move("m1"), Node("valve", "io.set_output"),
                                             Timed("after", "io.check_input", "decide_ahead"), Move("m2")}));
  EXPECT_TRUE(DecideAheadOfLeaf(blocked, "m1").empty());
  EXPECT_EQ(DecideAheadOfLeaf(blocked, "valve"), (Ids{"after"}));
  // No look-ahead: each is evaluated at its entry.
  const auto off = Compiled(Seq("root", {Move("m1"), Timed("first", "io.check_input", "decide_ahead"), Move("m2")}), 0);
  EXPECT_TRUE(DecideAheadOfLeaf(off, "m1").empty());
}

// --- P5-E1: the gap through a real run (model §2.5, §2.10; D14, D33, D35,
// D39; E4, E12; contract §3.2, §3.4). ---

/// History of a rig, in its stored forms.
struct RigHistory {
  history_test::HistoryCapture captured;
  FakeClock clock;
  RecordingLog log;
  HistoryRecorder history{captured, clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, log,
                          "0123456789abcdef"};

  [[nodiscard]] std::vector<std::string> Outcomes(const std::string &node) const {
    std::vector<std::string> outcomes;
    for (const auto &attempt : captured.attempts) {
      const CanonicalValue *id = attempt.find_object_member("node_instance_id");
      const CanonicalValue *outcome = attempt.find_object_member("outcome");
      if (id != nullptr && *id == Text(node) && outcome != nullptr && outcome->is_string())
        outcomes.push_back(outcome->as_string());
    }
    return outcomes;
  }

  [[nodiscard]] const CanonicalValue *Attempt(const std::string &node) const {
    const CanonicalValue *found = nullptr;
    for (const auto &attempt : captured.attempts)
      if (const CanonicalValue *id = attempt.find_object_member("node_instance_id"); id != nullptr && *id == Text(node))
        found = &attempt;
    return found;
  }
};

[[nodiscard]] Object Plc(const char *signal) {
  return {{"component_id", Text("plc")}, {"signal_name", Text(signal)}};
}

/// Gap 19: an `in_flow` output between m1 and m2.
[[nodiscard]] GapSetup EffectGap() {
  GapSetup gap;
  gap.leaves.push_back({"glue", "io.set_output", {{"signal", Obj(Plc("out1"))}, {"value", CanonicalValue(true)}},
                        "in_flow"});
  return gap;
}

/// A confirm-at-blend decision on `count` between m1 and m2; with `writer`,
/// a node before it writes `count` (model §2.5: not there before the commit).
[[nodiscard]] GapSetup DecisionGap(const bool writer) {
  GapSetup gap;
  gap.keys.push_back(Key("count", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5)));
  if (!writer) {
    gap.leaves.push_back({"check", "logic.check_value",
                          {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(0.5)}}, std::nullopt});
    return gap;
  }
  // The writer copies m1's outcome key, which m1 writes at its result: its
  // value cannot be computed at the arm (OD-631).
  gap.keys.push_back(Key("label", "string", KeyAccess::kReadWrite, Text("none")));
  const auto kind = params::KindOf("logic.set_value").value();
  SourcedParameter value;
  value.path = "value";
  value.target = CompileValuePath(kind, deployment::parse_value_path(value.path)).value();
  value.parameter = ParameterIndex(kind, value.path).value();
  value.kind = SourceKind::kBlackboardKey;
  value.reference = NodeOutcomeKey("m1");
  value.value_type = link::ProgramValueType::string_;
  gap.leaves.push_back({"write", "logic.set_value", {{"key", Text("label")}}, "in_flow",
                        {{"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")},
                                                               {"reference", Text(NodeOutcomeKey("m1"))}})}})}},
                        {std::move(value)}});
  gap.leaves.push_back({"check", "logic.check_value",
                        {{"key", Text("label")}, {"operator", Text("==")}, {"value", Text("completed")}}, std::nullopt});
  return gap;
}

/// m1 running and m2 armed after it (B prepared joined, the arm admitted).
[[nodiscard]] std::optional<SentRequest> ArmAfterM1(SequenceRig &rig) {
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  EXPECT_EQ(prepares.size(), 1U);
  if (prepares.size() != 1U)
    return std::nullopt;
  rig.Ready(prepares.front()->request_id, true);
  const auto arms = rig.Requests("arm");
  EXPECT_EQ(arms.size(), 1U);
  if (arms.size() != 1U)
    return std::nullopt;
  SentRequest arm = *arms.front();
  rig.AcceptArm(arm.request_id);
  return arm;
}

/// The effect the arm carries for `node` (contract §3.4 `effects[]`).
struct ArmedEffect {
  std::uint64_t request_id{};
  CanonicalValue node;  // its NodeAddress
};

[[nodiscard]] std::optional<ArmedEffect> EffectOf(const SentRequest &arm, const std::string &node) {
  const CanonicalValue *effects = link::schema_json::FindMember(arm.members, "effects");
  if (effects == nullptr || !effects->is_array())
    return std::nullopt;
  for (const auto &effect : effects->as_array()) {
    const auto &address = Member(effect.as_object(), "node");
    if (Member(address.as_object(), "node_instance_id") == Text(node))
      return ArmedEffect{static_cast<std::uint64_t>(Member(effect.as_object(), "request_id").as_number()), address};
  }
  return std::nullopt;
}

/// A's commit result (`ended_by` commit) listing the effects sent with B.
[[nodiscard]] HeldEvent CommitResult(const std::uint64_t request, const std::string_view row,
                                     const std::vector<ArmedEffect> &sent) {
  Object result{{"outcome", Text("succeeded")}, {"ended_by", Text("commit")}};
  if (!sent.empty()) {
    CanonicalValue::Array effects;
    for (const ArmedEffect &effect : sent)
      effects.push_back(Obj({{"request_id", Int(static_cast<std::int64_t>(effect.request_id))}, {"node", effect.node}}));
    result.emplace_back("sent", Arr(std::move(effects)));
  }
  return CompleteResultFrame(LinkId::kExecutionHost, request, row, std::move(result));
}

/// The gap effect's own answer (the io write's result).
void EffectAnswer(SequenceRig &rig, const std::uint64_t request, const bool succeeded) {
  Object result{{"outcome", Text(succeeded ? "succeeded" : "failed")}};
  if (!succeeded)
    result.emplace_back("error", Obj({{"code", Text("io_device_write_failed")}, {"details", Obj({})}}));
  Deliver(rig.engine.loop,
          CompleteResultFrame(LinkId::kExecutionHost, request, "io_set_io_output", {{"result", Obj(std::move(result))}}));
  rig.engine.Settle();
}

[[nodiscard]] std::string StoredOutcome(const SequenceRig &rig, const std::string &node) {
  return std::get<CanonicalValue>(rig.rig.store->Read(NodeOutcomeKey(node))).as_string();
}

/// B (request `arm`) ended by its parent (a Program Stop, the run's end):
/// the host's answers as test_e12_stop_outcome_table.cpp
/// AProgramStopRecordsNoOperatorHold gives them. B's cancel answers
/// `cancelling`; B's last F4 is the Kernel's settled stop (real sample
/// `operation_assessment_settled`, `ordinary_operator_stop`, close eligible);
/// then its `interrupted` result. An ended motion waits, resident, for that
/// F4 (node_actions.cpp FinishInterruption), then closes its operation; the
/// close is accepted (real sample `close_operation_accepted`).
void EndBForItsParent(SequenceRig &rig, const std::uint64_t arm, const std::uint64_t prior_close = 0U) {
  std::vector<SentRequest> cancels;  // B's (copied: answers append sends)
  for (const auto *cancel : rig.Requests("cancel"))
    if (Member(cancel->members, "target_request_id") == Int(static_cast<std::int64_t>(arm)))
      cancels.push_back(*cancel);
  // Ending B, an opened motion, sends its cancel (ActionBase::OnEnd).
  ASSERT_FALSE(cancels.empty());
  for (const SentRequest &cancel : cancels)
    Deliver(rig.engine.loop,
            CompleteResultFrame(cancel.link, cancel.request_id, cancel.arm, {{"outcome", Text("cancelling")}}));
  rig.engine.Settle();
  const auto operation = Int(static_cast<std::int64_t>(arm));
  Deliver(rig.engine.loop, CompleteFactOf(RequestRef{LinkId::kExecutionHost, arm}, "operation_assessment",
                                          test_fixtures::L1FixtureValue(
                                              "operation_assessment_settled",
                                              {{"operation_id", operation},
                                               {"operation", Obj({{"operation_id", operation}})}})));
  rig.engine.Settle();
  rig.EndMotion(arm, "target_arm", "interrupted");
  std::vector<SentRequest> closes;
  for (const auto *close : rig.Requests("close_operation"))
    if (close->request_id != prior_close) closes.push_back(*close);
  EXPECT_EQ(closes.size(), 1U);  // B's close (its operation is closable)
  for (const SentRequest &close : closes)
    Deliver(rig.engine.loop, CompleteResultFrame(close.link, close.request_id, close.arm,
                                                 test_fixtures::L1FixtureValue("close_operation_accepted")));
  rig.engine.Settle();
}

// Gap 19 end to end (D35) and gap 14 (D14): the `in_flow` output is armed
// with B, its request id the engine's; at A's commit the tree passes it as
// sent (no second write), A is succeeded with its `node_outcome`, B runs;
// the write's answer completes the output's record.
TEST(GapRun, AnInFlowOutputIsArmedPassedAsSentAndRecordedOnItsAnswer) {
  RigHistory recorded;
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(arm->node);
  EXPECT_EQ(arm->node->node_instance_id, "m2");
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());
  EXPECT_NE(effect->request_id, arm->request_id);
  // Before the commit nothing of the gap has started (E4).
  EXPECT_TRUE(rig.Requests("set_io_output").empty());
  EXPECT_TRUE(recorded.Outcomes("glue").empty());
  EXPECT_EQ(StoredOutcome(rig, "m1"), std::string(kNodeOutcomeNone));

  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(StoredOutcome(rig, "m1"), "completed");  // gap 14: completed at the commit
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  EXPECT_TRUE(rig.Requests("set_io_output").empty());  // passed as sent, not written again
  EXPECT_TRUE(recorded.Outcomes("glue").empty());      // its record waits for the answer

  EffectAnswer(rig, effect->request_id, true);
  EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"succeeded"});
  const CanonicalValue *glue = recorded.Attempt("glue");
  ASSERT_NE(glue, nullptr);
  EXPECT_EQ(*glue->find_object_member("node_attempt_id"), Member(effect->node.as_object(), "node_attempt_id"));
}

// A motion of another branch arrives while m1's blend into m2 is armed. The
// Kernel compares priorities: refused, the newcomer changes nothing and m1
// still blends; accepted, it takes the robot and the blend is withdrawn.
TEST(MotionBlend, ACompetingMotionWithdrawsTheBlendOnlyOnceAccepted) {
  for (const bool accepted : {false, true}) {
    SCOPED_TRACE(accepted);
    GapSetup gap = EffectGap();
    gap.leaves.front().timing.reset();
    gap.parallel = true;
    SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
    const auto arm = ArmAfterM1(rig);
    ASSERT_TRUE(arm.has_value()) << rig.Sent();
    const auto writes = rig.Requests("set_io_output");
    ASSERT_EQ(writes.size(), 1U) << rig.Sent();
    EffectAnswer(rig, writes.front()->request_id, true);
    const auto newcomer = rig.Submit("m3");
    ASSERT_NE(newcomer, 0U) << rig.Sent();
    EXPECT_TRUE(rig.Requests("disarm").empty()) << rig.Sent();
    EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << rig.Sent();
    if (accepted) {
      Deliver(rig.engine.loop, CompleteAcceptedFrame(RequestRef{LinkId::kExecutionHost, newcomer}, "target_submit"));
      rig.engine.Settle();
      EXPECT_EQ(rig.Requests("disarm").size(), 1U) << rig.Sent();
      continue;
    }
    Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, newcomer, "refused_by_priority"));
    rig.engine.Settle();
    EXPECT_TRUE(rig.Requests("disarm").empty()) << rig.Sent();
    EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << rig.Sent();
  }
}

// Q9 (E12, contract §3.4): A's commit result must list every armed effect
// as sent; one that does not breaks the peer's contract.
TEST(GapRun, ACommitResultThatOmitsAnArmedEffectBreaksTheLink) {
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());
  const auto omitted = CommitResult(rig.Submit("m1"), "target_submit", {});
  const auto breach = rig.engine.loop.Admit(omitted.frame());
  ASSERT_TRUE(breach);
  EXPECT_EQ(breach->problem, link::ProblemKind::not_allowed);
  EXPECT_EQ(breach->path, "result.submit.sent");
  const auto listed = CommitResult(rig.Submit("m1"), "target_submit", {*effect});
  EXPECT_FALSE(rig.engine.loop.Admit(listed.frame()));
}

// §2.10 exception 2 (D26, D33, R5): the gap output's write fails after the
// commit while B runs. Its failed answer, then F16 (B stopped), then B's
// result: B is recorded `stopped_by_earlier_failure` caused by the output,
// which fails in its place; the Sequence fails and m3 never starts.
TEST(GapRun, AGapEffectsLateFailureStopsBAndFailsTheEffectInItsPlace) {
  RigHistory recorded;
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());
  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  ASSERT_EQ(rig.owner->NodeStatuses().at("m2"), "running");

  EffectAnswer(rig, effect->request_id, false);
  Deliver(rig.engine.loop, CompleteFactFrameOf(
      LinkId::kExecutionHost, "late_failure",
      {{"request_id", Int(static_cast<std::int64_t>(effect->request_id))}, {"index", CanonicalValue()}},
      {{"error", Obj({{"code", Text("io_device_write_failed")}, {"details", Obj({})}, {"producer", Text("kernel")}})},
       {"stopped_request_id", Int(static_cast<std::int64_t>(arm->request_id))}}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");  // nothing fails before B's stopped result

  Deliver(rig.engine.loop, CompleteResultFrame(
      LinkId::kExecutionHost, arm->request_id, "target_arm",
      {{"outcome", Text("stopped_by_earlier_failure")}, {"caused_by", effect->node}}));
  rig.engine.Settle();
  EXPECT_EQ(recorded.Outcomes("m2"), std::vector<std::string>{"stopped_by_earlier_failure"});
  const CanonicalValue *stopped = recorded.Attempt("m2");
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(*stopped->find_object_member("caused_by")->find_object_member("node_instance_id"), Text("glue"));
  EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"failed"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "stopped");
  EXPECT_EQ(rig.owner->NodeStatuses().at("glue"), "failed");
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
  EXPECT_EQ(rig.Submit("m3"), 0U);
}

/// m1 running and m2 armed with the gap's output, both on the real host.
/// Its Kernel numbers them 1 and 2. Returns the output's request.
[[nodiscard]] std::uint64_t ArmOnRealHost(SequenceRig &rig, RealHost &host) {
  rig.PublishScene(1);
  EXPECT_TRUE(host.Until([&] {
    const auto arms = rig.Requests("arm");
    return !arms.empty() && host.Position("accepted " + std::to_string(arms.front()->request_id)) >= 0;
  })) << rig.Sent();
  const auto arms = rig.Requests("arm");
  if (arms.empty())
    return 0U;
  const auto effect = EffectOf(*arms.front(), "glue");
  EXPECT_TRUE(effect.has_value());
  EXPECT_TRUE(host.kernel.Writes().empty());
  return effect ? effect->request_id : 0U;
}

// The gap's output with the host's real element tables: written once, at the
// controller's acceptance of m2; m1's result, which names it, reaches the
// engine before the output's own answer; the run goes on to its end.
TEST(GapRun, TheRealHostWritesTheGapsOutputWhenTheBlendIsAccepted) {
  RigHistory recorded;
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  const auto output = ArmOnRealHost(rig, host);
  ASSERT_NE(output, 0U) << rig.Sent();

  host.kernel.AnswerBlend(1U, true);
  ASSERT_TRUE(host.Until([&] { return !recorded.Outcomes("glue").empty(); })) << rig.Sent();
  EXPECT_EQ(host.kernel.Writes(), Ids{"plc/out1"});
  EXPECT_EQ(recorded.Outcomes("m1"), Ids{"succeeded"});
  EXPECT_EQ(recorded.Outcomes("glue"), Ids{"succeeded"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_GE(host.Position("result " + std::to_string(rig.Submit("m1"))), 0);
  EXPECT_LT(host.Position("result " + std::to_string(rig.Submit("m1"))),
            host.Position("result " + std::to_string(output)));

  // m2 blends into m3 in turn, with no gap.
  const auto armed = [&] {
    const auto arms = rig.Requests("arm");
    return arms.size() == 2U && host.Position("accepted " + std::to_string(arms.back()->request_id)) >= 0;
  };
  ASSERT_TRUE(host.Until(armed)) << rig.Sent();
  host.kernel.AnswerBlend(2U, true);
  ASSERT_TRUE(host.Until([&] { return rig.owner->NodeStatuses().at("m3") == "running"; })) << rig.Sent();
  host.kernel.End(3U, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(host.Until([&] { return rig.owner->state() == RunState::kSucceeded; })) << rig.Sent();
  EXPECT_EQ(host.kernel.Writes().size(), 1U);
  EXPECT_TRUE(rig.Requests("set_io_output").empty());
  EXPECT_TRUE(host.kernel.Stops().empty());
}

// The output fails while m2 runs: the host stops m2 once, and the engine
// records the output as failed and m2 as stopped by it.
TEST(GapRun, TheRealHostStopsTheNextMotionWhenTheGapsOutputFails) {
  RigHistory recorded;
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  host.kernel.output_error = core::MakeError("io_device_write_failed");
  const auto output = ArmOnRealHost(rig, host);
  ASSERT_NE(output, 0U) << rig.Sent();
  const auto arm = rig.Requests("arm").front()->request_id;

  host.kernel.AnswerBlend(1U, true);
  ASSERT_TRUE(host.Until([&] { return rig.owner->state() == RunState::kFailed; })) << rig.Sent();
  EXPECT_EQ(host.kernel.Stops(), std::vector<std::uint64_t>{2U});
  EXPECT_EQ(host.kernel.Closes(), std::vector<std::uint64_t>{2U});
  EXPECT_EQ(recorded.Outcomes("m1"), Ids{"succeeded"});
  EXPECT_EQ(recorded.Outcomes("glue"), Ids{"failed"});
  EXPECT_EQ(recorded.Outcomes("m2"), Ids{"stopped_by_earlier_failure"});
  const CanonicalValue *stopped = recorded.Attempt("m2");
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(*stopped->find_object_member("caused_by")->find_object_member("node_instance_id"), Text("glue"));
  EXPECT_EQ(rig.Submit("m3"), 0U);
  const auto answered = host.Position("result " + std::to_string(output));
  const auto late = host.Position("late_failure");
  EXPECT_LT(host.Position("result " + std::to_string(rig.Submit("m1"))), answered);
  EXPECT_LT(answered, late);
  EXPECT_LT(late, host.Position("result " + std::to_string(arm)));
}

// The failed output fails the Sequence and the Fallback goes on with m3 on the
// same robot: m2's stopped operation was closed before, so m3 is accepted.
TEST(GapRun, TheRealHostTakesTheFallbacksMotionAfterTheGapsOutputFailed) {
  RigHistory recorded;
  GapSetup gap = EffectGap();
  gap.fallback = true;
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  host.kernel.output_error = core::MakeError("io_device_write_failed");
  ASSERT_NE(ArmOnRealHost(rig, host), 0U) << rig.Sent();

  host.kernel.AnswerBlend(1U, true);
  ASSERT_TRUE(host.Until([&] {
    const auto next = rig.Submit("m3");
    return next != 0U && host.Position("accepted " + std::to_string(next)) >= 0;
  })) << rig.Sent();
  EXPECT_EQ(host.kernel.Stops(), std::vector<std::uint64_t>{2U});
  EXPECT_EQ(host.kernel.Closes(), std::vector<std::uint64_t>{2U});
  EXPECT_EQ(recorded.Outcomes("glue"), Ids{"failed"});
  EXPECT_EQ(recorded.Outcomes("m2"), Ids{"stopped_by_earlier_failure"});
  EXPECT_EQ(rig.owner->state(), RunState::kRunning);
  host.kernel.End(3U, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(host.Until([&] { return rig.owner->state() == RunState::kSucceeded; })) << rig.Sent();
}

// The controller rejects m2: nothing of the gap was written. m1 ends at its
// target, then the tree writes the output and starts m2 as ordinary steps.
TEST(GapRun, TheRealHostWritesNothingOfTheGapWhenTheBlendIsRejected) {
  RigHistory recorded;
  const GapSetup gap = EffectGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  const auto output = ArmOnRealHost(rig, host);
  ASSERT_NE(output, 0U) << rig.Sent();
  const auto arm = rig.Requests("arm").front()->request_id;

  host.kernel.AnswerBlend(1U, false);
  ASSERT_TRUE(host.Until([&] { return host.Position("result " + std::to_string(arm)) >= 0; })) << rig.Sent();
  EXPECT_TRUE(host.kernel.Writes().empty());
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "running");
  host.kernel.End(1U, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(host.Until([&] { return rig.Submit("m2") != 0U; })) << rig.Sent();
  EXPECT_EQ(rig.Requests("set_io_output").size(), 1U);
  EXPECT_EQ(host.kernel.Writes(), Ids{"plc/out1"});
  EXPECT_EQ(host.Position("result " + std::to_string(output)), -1);
  EXPECT_EQ(recorded.Outcomes("glue"), Ids{"succeeded"});
}

/// A trigger that sets `signal` at `distance_m` from the start or the end.
[[nodiscard]] CanonicalValue TriggerOf(const char *signal, const char *from, const double distance_m) {
  return Obj({{"signal", Obj(Plc(signal))}, {"value", CanonicalValue(true)},
              {"point", Obj({{"from", Text(from)}, {"distance_m", Num(distance_m)}})}});
}

// A trigger fired before m1's collision Stop. Its failure arrives during
// the automatic retry, before that same attempt commits the blend. The
// sent gap and m2 must be accounted for before the Fallback takes m3.
TEST(GapRun, ADeferredTriggerFailureEndsTheCommittedSuccessorOfTheRetry) {
  RigHistory recorded;
  GapSetup gap = EffectGap();
  gap.fallback = true;
  gap.retry_m1 = true;
  gap.triggers.emplace("m1", Arr({TriggerOf("early", "start", 0.1)}));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto first = rig.Submit("m1");
  const auto id = Int(static_cast<std::int64_t>(first));
  const auto operation = Obj({{"operation_id", id}, {"operation_revision", Int(4)},
                              {"state", Text("stopped")}, {"stop_event_id", Int(2)}});
  rig.AcceptFirst();
  Deliver(rig.engine.loop, CompleteFactOf(
      RequestRef{LinkId::kExecutionHost, first}, "operation_assessment",
      {{"operation_id", id}, {"resident", CanonicalValue(true)}, {"operation", operation},
       {"recovery_assessment", Obj({{"recovery_class", Text("runtime_collision")},
                                    {"execution_state", Text("Stopped")}, {"status", Text("retry_ready")},
                                    {"stop_event_id", Int(2)}, {"eligible_close", CanonicalValue(true)},
                                    {"assessment_revision", Int(6)}, {"control_command_epoch", Int(3)},
                                    {"execution_id", Int(19)},
                                    {"retry_eligibility", Obj({{"eligible", CanonicalValue(true)},
                                                                {"cause", Text("collision_stop_nominal")},
                                                                {"effect", Text("effect_observed")}})}})}}));
  rig.engine.Settle();
  Deliver(rig.engine.loop, CompleteResultFrame(
      LinkId::kExecutionHost, first, "target_submit",
      {{"outcome", Text("interrupted")}, {"operation", operation}, {"resident", CanonicalValue(true)},
       {"triggers", Arr({Obj({{"index", Int(0)}, {"fired", CanonicalValue(true)}})})}}));
  rig.engine.Settle();
  ASSERT_EQ(rig.Requests("close_operation").size(), 1U) << rig.Sent();
  const auto close = *rig.Requests("close_operation").front();
  Deliver(rig.engine.loop, CompleteResultFrame(close.link, close.request_id, close.arm,
                                               test_fixtures::L1FixtureValue("close_operation_accepted")));
  rig.engine.Settle();
  const auto attention = rig.Requests("check_program_node_motion_attention");
  ASSERT_EQ(attention.size(), 1U) << rig.Sent();
  rig.engine.Answer(attention.front()->request_id);
  rig.engine.Settle();
  ASSERT_EQ(rig.Requests("submit").size(), 2U) << rig.Sent();
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value()) << rig.Sent();
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());

  const Object subject{{"request_id", id}, {"index", Int(0)}};
  const auto error = Obj({{"code", Text("motion_trigger_write_failed")}, {"details", Obj({})},
                          {"producer", Text("kernel")}});
  Deliver(rig.engine.loop, CompleteFactFrameOf(LinkId::kExecutionHost, "trigger_result", subject,
                                              {{"outcome", Text("failed")}, {"error", error}}));
  Deliver(rig.engine.loop, CompleteFactFrameOf(LinkId::kExecutionHost, "late_failure", subject,
                                              {{"error", error}, {"stopped_request_id", Int(0)}}));
  rig.engine.Settle();
  EXPECT_TRUE(rig.Requests("cancel").empty());
  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "failed");
  EXPECT_EQ(rig.Submit("m3"), 0U);
  EffectAnswer(rig, effect->request_id, true);
  ASSERT_EQ(rig.Requests("cancel").size(), 1U) << rig.Sent();
  EndBForItsParent(rig, arm->request_id, close.request_id);
  EXPECT_EQ(recorded.Outcomes("m1"), std::vector<std::string>{"succeeded"});
  EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"succeeded"});
  EXPECT_EQ(recorded.Outcomes("m2"), std::vector<std::string>{"interrupted"});
  ASSERT_NE(rig.Submit("m3"), 0U) << rig.Sent();
  rig.Succeed("m3");
  EXPECT_EQ(rig.sink.ended, std::optional<RunState>(RunState::kSucceeded));
  EXPECT_EQ(rig.sink.ended_count, 1U);
}

// The triggers of two blended motions and the output between them, with the
// host's real element tables: on the device in the order m1's last trigger,
// the gap's output, the trigger the blend cut off m2, each once.
TEST(GapRun, TheRealHostKeepsTheOrderOfTheOutputsAroundABlend) {
  using Used = core::ExecutionTriggerPointUsed;
  RigHistory recorded;
  GapSetup gap = EffectGap();
  gap.triggers.emplace("m1", Arr({TriggerOf("last", "end", 0.0)}));
  gap.triggers.emplace("m2", Arr({TriggerOf("cut", "start", 0.01), TriggerOf("later", "start", 0.3)}));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  ASSERT_NE(ArmOnRealHost(rig, host), 0U) << rig.Sent();
  const auto first = host.kernel.EffectsOf(1U);
  const auto second = host.kernel.EffectsOf(2U);
  ASSERT_TRUE(first && second);
  ASSERT_EQ(first->ResolveTriggers({{0.0, 1.0}, {0.0, 0.5}, std::nullopt}).count, 1U);
  // m2's own path starts at 0.8 s of the joined one, which meets it at 1 s.
  const auto joined = second->ResolveTriggers({{0.8, 1.8}, {0.0, 0.5}, 1.0});
  ASSERT_EQ(joined.count, 2U);
  EXPECT_EQ(joined.points[0].used, Used::kAtCommit);
  EXPECT_NEAR(joined.points[1].path_s, 1.4, 1e-9);

  host.kernel.AnswerBlend(1U, true, [&] {
    first->OnTriggerDue({0U, Used::kAtCommit, 700, false});
    first->OnMotionEnded(0.8);
    second->OnTriggerDue({0U, Used::kAtCommit, 700, false});
  });
  ASSERT_TRUE(host.Until([&] { return !recorded.Outcomes("glue").empty() && host.kernel.Writes().size() == 3U; }))
      << rig.Sent();
  EXPECT_EQ(host.kernel.Writes(), (Ids{"plc/last", "plc/out1", "plc/cut"}));
  const CanonicalValue *attempt = recorded.Attempt("m1");
  ASSERT_NE(attempt, nullptr);
  const auto &triggers = attempt->find_object_member("triggers")->as_array();
  ASSERT_EQ(triggers.size(), 1U);
  EXPECT_EQ(*triggers[0].find_object_member("point_used"), Text("at_commit"));

  // m2 goes on to its other trigger and hands over to m3.
  second->OnTriggerDue({1U, Used::kPoint, 900, false});
  ASSERT_TRUE(host.Until([&] {
    const auto arms = rig.Requests("arm");
    return arms.size() == 2U && host.Position("accepted " + std::to_string(arms.back()->request_id)) >= 0;
  })) << rig.Sent();
  host.kernel.AnswerBlend(2U, true, [&] { second->OnMotionEnded(1.7); });
  ASSERT_TRUE(host.Until([&] { return rig.owner->NodeStatuses().at("m3") == "running"; })) << rig.Sent();
  host.kernel.End(3U, core::OperationStateKind::kCompleted);
  ASSERT_TRUE(host.Until([&] { return rig.owner->state() == RunState::kSucceeded; })) << rig.Sent();
  EXPECT_EQ(host.kernel.Writes(), (Ids{"plc/last", "plc/out1", "plc/cut", "plc/later"}));
  EXPECT_TRUE(host.kernel.Stops().empty());
}

// m1's last trigger fires at the acceptance of m2 and its write fails: the
// host stops m2, the one of the blended motions that runs, and m1 fails.
TEST(GapRun, TheRealHostStopsTheNextMotionWhenATriggerOfTheFirstFails) {
  using Used = core::ExecutionTriggerPointUsed;
  RigHistory recorded;
  GapSetup gap;
  gap.triggers.emplace("m1", Arr({TriggerOf("last", "end", 0.0)}));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  RealHost host(rig.engine, 7U);
  host.kernel.output_error = core::MakeError("io_device_write_failed");
  rig.PublishScene(1);
  ASSERT_TRUE(host.Until([&] {
    const auto arms = rig.Requests("arm");
    return !arms.empty() && host.Position("accepted " + std::to_string(arms.front()->request_id)) >= 0;
  })) << rig.Sent();
  const auto arm = rig.Requests("arm").front()->request_id;
  const auto first = host.kernel.EffectsOf(1U);
  ASSERT_TRUE(first);
  ASSERT_EQ(first->ResolveTriggers({{0.0, 1.0}, {0.0, 0.5}, std::nullopt}).count, 1U);

  host.kernel.AnswerBlend(1U, true, [&] {
    first->OnTriggerDue({0U, Used::kAtCommit, 700, false});
    first->OnMotionEnded(0.8);
  });
  ASSERT_TRUE(host.Until([&] { return rig.owner->state() == RunState::kFailed; })) << rig.Sent();
  EXPECT_EQ(host.kernel.Writes(), Ids{"plc/last"});
  EXPECT_EQ(host.kernel.Stops(), std::vector<std::uint64_t>{2U});
  EXPECT_EQ(recorded.Outcomes("m1"), Ids{"succeeded"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "failed");
  EXPECT_EQ(recorded.Outcomes("m2"), Ids{"stopped_by_earlier_failure"});
  const CanonicalValue *stopped = recorded.Attempt("m2");
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(*stopped->find_object_member("caused_by")->find_object_member("node_instance_id"), Text("m1"));
  EXPECT_EQ(rig.Submit("m3"), 0U);
  EXPECT_LT(host.Position("result " + std::to_string(rig.Submit("m1"))), host.Position("late_failure"));
  EXPECT_LT(host.Position("late_failure"), host.Position("result " + std::to_string(arm)));
}

// The seeded harness's commit invariant (E4, E12; OD-621 (3)), over every
// arrival order of what follows the arm: B's blend status before or after
// the commit, and the write's answer before B's end, between B's and m3's,
// or after m3's. Before the commit nothing of the gap has started; after
// it the output was sent once (with the commit), it is recorded once, every
// motion is recorded once, and the run ends only with the last answer.
TEST(GapRun, EveryArrivalOrderAroundACommitKeepsTheGapWhole) {
  for (const bool status_first : {false, true})
    for (const int answer_at : {0, 1, 2}) {
      SCOPED_TRACE(status_first);
      SCOPED_TRACE(answer_at);
      RigHistory recorded;
      const GapSetup gap = EffectGap();
      SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
      const auto arm = ArmAfterM1(rig);
      ASSERT_TRUE(arm.has_value());
      const auto effect = EffectOf(*arm, "glue");
      ASSERT_TRUE(effect.has_value());
      const auto blend_status = [&] {
        Deliver(rig.engine.loop, CompleteFactOf(RequestRef{LinkId::kExecutionHost, arm->request_id}, "blend_status",
                                                test_fixtures::L1FixtureValue("blend_status_ready")));
        rig.engine.Settle();
      };
      if (status_first)
        blend_status();
      EXPECT_TRUE(recorded.Outcomes("glue").empty());
      EXPECT_NE(rig.owner->NodeStatuses().at("glue"), "succeeded");
      Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
      rig.engine.Settle();
      if (!status_first)
        blend_status();
      rig.Assessment(arm->request_id);
      bool answered = false;
      const auto answer = [&] {
        EXPECT_NE(rig.owner->state(), RunState::kSucceeded);
        EffectAnswer(rig, effect->request_id, true);
        answered = true;
      };
      if (answer_at == 0)
        answer();
      rig.EndMotion(arm->request_id, "target_arm");
      if (answer_at == 1)
        answer();
      ASSERT_NE(rig.Submit("m3"), 0U);
      rig.Succeed("m3");
      if (answer_at == 2)
        answer();
      ASSERT_TRUE(answered);
      EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
      EXPECT_TRUE(rig.Requests("set_io_output").empty());
      EXPECT_EQ(rig.Requests("submit").size(), 2U);  // m1 and m3; m2 is the arm
      EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"succeeded"});
      for (const char *motion : {"m1", "m2", "m3"})
        EXPECT_EQ(recorded.Outcomes(motion), std::vector<std::string>{"succeeded"}) << motion;
    }
}

// Q8 (model §2.5): a gap node reading what an earlier gap node writes is
// not there before the commit: nothing is armed, and when A ends exactly
// its blend miss `tree_not_there_yet` names that node.
TEST(GapRun, AGapNodeNotThereYetIsTheMissAndItsNodeIsNamed) {
  const GapSetup gap = DecisionGap(true);
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U);
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  EXPECT_TRUE(rig.Requests("arm").empty());
  rig.EndMotion(rig.Submit("m1"), "target_submit");
  const auto marks = Member(rig.owner->StatusObject(), "motion_marks").as_object();
  const auto &last = LastBlendReason(marks, "m1");
  EXPECT_EQ(Member(last, "code"), Text("tree_not_there_yet"));
  EXPECT_EQ(Member(last, "node_instance_id"), Text("check"));
}

/// The node a `prepare` names: Prepare opens no node attempt, so its frame
/// names none (l1_values.fbs PrepareMembers.node_instance_id).
[[nodiscard]] std::string PreparedNode(const SentRequest &prepare) {
  return Member(prepare.members, "node_instance_id").as_string();
}

/// The host's observation of the input read `request` (its query echoed).
[[nodiscard]] Object ReadObserved(const SentRequest &request, const CanonicalValue &value) {
  Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", value}, {"quality", Text("fresh")}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

// Q4 (model §2.4, §2.5; contract §3.4), OD-651: a confirm-at-blend
// decision on a Program value is read by nothing at B's preparation (the
// run's store revision is the re-prepare signal); the arm's confirm item
// carries its source inline (the key's comparison), and A's commit result
// carries what the element compared at B's send; the tree passes the
// decision with it.
TEST(GapRun, AProgramValueDecisionIsConfirmedWithItsSourceInline) {
  RigHistory recorded;
  const GapSetup gap = DecisionGap(false);
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  EXPECT_TRUE(rig.Requests("query_target").empty());
  EXPECT_TRUE(rig.Requests("discard_preparation").empty());

  const CanonicalValue *confirm = link::schema_json::FindMember(arm->members, "confirm");
  ASSERT_NE(confirm, nullptr);
  ASSERT_EQ(confirm->as_array().size(), 1U);
  const auto &item = confirm->as_array().front().as_object();
  EXPECT_EQ(link::schema_json::FindMember(item, "follow_request_id"), nullptr);
  const auto &source = Member(item, "source").as_object();
  EXPECT_EQ(Member(source, "source"), Text("key"));
  EXPECT_EQ(Member(source, "key"), Text("count"));
  EXPECT_EQ(Member(Member(source, "condition").as_object(), "operator"), Text("=="));
  const CanonicalValue address = Member(item, "node");
  EXPECT_EQ(Member(address.as_object(), "node_instance_id"), Text("check"));

  Object result{{"outcome", Text("succeeded")}, {"ended_by", Text("commit")},
                {"confirmed", Arr({Obj({{"node", address},
                                        {"result", CanonicalValue(true)},
                                        {"sample_at_ns", Int(3)}})})}};
  Deliver(rig.engine.loop, CompleteResultFrame(LinkId::kExecutionHost, rig.Submit("m1"), "target_submit",
                                               std::move(result)));
  rig.engine.Settle();
  // logic.check_value is counted in History (OD-455): no attempt record.
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
}

// Q1 (D39), OD-651: a confirm-at-blend input read feeding B is read once at
// B's preparation, with the node's own read under an attempt reserved for
// it (O4); B is not armed before it answered; the arm's confirm item names
// that attempt, carries the input's level as its source and expects the
// value read. Nothing is read again.
TEST(GapRun, AConfirmedInputReadIsReadOnceAtBsPreparationAndArmedWithThatValue) {
  GapSetup gap;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.leaves.push_back({"read", "io.get_input",
                        {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}})},
                         {"output_key", Text("seen")}},
                        "confirm_at_blend"});
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U) << rig.Sent();
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U) << rig.Sent();
  ASSERT_TRUE(reads.front()->node) << rig.Sent();
  EXPECT_EQ(reads.front()->node->node_instance_id, "read") << rig.Sent();
  const SentRequest read = *reads.front();
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  EXPECT_TRUE(rig.Requests("arm").empty()) << rig.Sent();  // the read has not answered
  Deliver(rig.engine.loop, CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(false))));
  rig.engine.Settle();
  ASSERT_EQ(rig.Requests("arm").size(), 1U) << rig.Sent();
  const CanonicalValue *confirm = link::schema_json::FindMember(rig.Requests("arm").front()->members, "confirm");
  ASSERT_NE(confirm, nullptr) << rig.Sent();
  ASSERT_EQ(confirm->as_array().size(), 1U) << rig.Sent();
  const auto &item = confirm->as_array().front().as_object();
  const auto &node = Member(item, "node").as_object();
  EXPECT_EQ(Member(node, "node_instance_id"), Text("read")) << rig.Sent();
  EXPECT_EQ(Member(node, "node_attempt_id"), Int(static_cast<std::int64_t>(read.node->node_attempt_id))) << rig.Sent();
  const auto &source = Member(item, "source").as_object();
  EXPECT_EQ(Member(source, "source"), Text("io")) << rig.Sent();
  EXPECT_EQ(Member(Member(source, "signal").as_object(), "signal_name"), Text("di1")) << rig.Sent();
  const auto &expected = Member(item, "expected").as_object();
  EXPECT_EQ(Member(expected, "kind"), Text("decision")) << rig.Sent();
  EXPECT_EQ(Member(expected, "result"), CanonicalValue(false)) << rig.Sent();
  EXPECT_EQ(rig.Requests("query_target").size(), 1U) << rig.Sent();  // read once
  EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << rig.Sent();
}

/// A confirm-at-blend `io.get_input` between m1 and m2, writing `seen`.
[[nodiscard]] GapSetup ConfirmReadGap() {
  GapSetup gap;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.leaves.push_back({"read", "io.get_input",
                        {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}})},
                         {"output_key", Text("seen")}},
                        "confirm_at_blend"});
  return gap;
}

// OD-651 round 2 (O4): A ends exactly while B's confirm read is in flight.
// The tree enters the reader with the attempt the read was sent under, the
// leaf takes that read over (nothing is sent again), and its result and
// record are that attempt's.
TEST(GapRun, AConfirmReadInFlightWhenTheTreeEntersItsNodeKeepsItsAttempt) {
  RigHistory recorded;
  const GapSetup gap = ConfirmReadGap();
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U);
  ASSERT_TRUE(reads.front()->node);
  const SentRequest read = *reads.front();
  rig.Succeed("m1");  // no arm: the read has not answered
  EXPECT_TRUE(rig.Requests("arm").empty());
  EXPECT_EQ(rig.Requests("query_target").size(), 1U);  // taken over, not sent again
  Deliver(rig.engine.loop, CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(true))));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("read"), "succeeded");
  const CanonicalValue *attempt = recorded.Attempt("read");
  ASSERT_NE(attempt, nullptr);
  EXPECT_EQ(*attempt->find_object_member("node_attempt_id"),
            Int(static_cast<std::int64_t>(read.node->node_attempt_id)));
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("seen")), CanonicalValue(true));
  EXPECT_EQ(rig.Requests("query_target").size(), 1U);
}

// OD-651 round 2 (M3): a preparation discarded while its confirm read is in
// flight ends that read; the new preparation reads again under a new
// attempt, and the old read's answer neither arms B nor gives the new
// preparation its value.
TEST(GapRun, ADiscardedConfirmReadCannotSatisfyTheNextPreparation) {
  const GapSetup gap = ConfirmReadGap();
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  ASSERT_EQ(rig.Requests("prepare").size(), 1U) << rig.Sent();
  ASSERT_EQ(rig.Requests("query_target").size(), 1U) << rig.Sent();
  const SentRequest old_read = *rig.Requests("query_target").front();
  rig.Ready(rig.Requests("prepare").front()->request_id, true);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("speed", CanonicalValue(0.7), OperatorOrigin()))) << rig.Sent();
  rig.FirstAssessment("executing", 3);
  ASSERT_EQ(rig.Requests("discard_preparation").size(), 1U) << rig.Sent();
  rig.Discarded(rig.Requests("discard_preparation").front()->request_id);
  ASSERT_EQ(rig.Requests("prepare").size(), 2U) << rig.Sent();
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 2U) << rig.Sent();
  const SentRequest new_read = *reads.back();
  ASSERT_TRUE(old_read.node && new_read.node) << rig.Sent();
  EXPECT_NE(new_read.request_id, old_read.request_id) << rig.Sent();
  EXPECT_NE(new_read.node->node_attempt_id, old_read.node->node_attempt_id) << rig.Sent();
  rig.Ready(rig.Requests("prepare").back()->request_id, true);
  Deliver(rig.engine.loop,
          CompleteResultFrame(old_read.link, old_read.request_id, old_read.arm, ReadObserved(old_read, CanonicalValue(true))));
  rig.engine.Settle();
  EXPECT_TRUE(rig.Requests("arm").empty()) << rig.Sent();  // the old answer satisfies nothing
  Deliver(rig.engine.loop,
          CompleteResultFrame(new_read.link, new_read.request_id, new_read.arm, ReadObserved(new_read, CanonicalValue(false))));
  rig.engine.Settle();
  ASSERT_EQ(rig.Requests("arm").size(), 1U) << rig.Sent();
  const CanonicalValue *confirm = link::schema_json::FindMember(rig.Requests("arm").front()->members, "confirm");
  ASSERT_NE(confirm, nullptr) << rig.Sent();
  ASSERT_EQ(confirm->as_array().size(), 1U) << rig.Sent();
  const auto &item = confirm->as_array().front().as_object();
  EXPECT_EQ(Member(Member(item, "node").as_object(), "node_attempt_id"),
            Int(static_cast<std::int64_t>(new_read.node->node_attempt_id))) << rig.Sent();
  EXPECT_EQ(Member(Member(item, "expected").as_object(), "result"), CanonicalValue(false)) << rig.Sent();
}

// D24, O4 (model §2.4 "Decide ahead, exactly"): when m1 starts, the
// decide-ahead read after it is sent under an attempt reserved for its
// node; the tree enters the node with that attempt, sends nothing again
// and records the value taken ahead (its key written then, E3).
TEST(GapRun, AValueTakenAheadIsReadUnderTheAttemptTheTreeEntersWith) {
  RigHistory recorded;
  GapSetup gap;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.leaves.push_back({"ahead", "io.get_input",
                        {{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}})},
                         {"output_key", Text("seen")}},
                        "decide_ahead"});
  SequenceRig rig(2, true, std::nullopt, false, &recorded.history, nullptr, &gap);
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U);
  ASSERT_TRUE(reads.front()->node);
  EXPECT_EQ(reads.front()->node->node_instance_id, "ahead");
  const SentRequest read = *reads.front();
  Deliver(rig.engine.loop, CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(true))));
  rig.engine.Settle();
  rig.Succeed("m1");
  EXPECT_EQ(rig.Requests("query_target").size(), 1U);  // not read again
  const CanonicalValue *ahead = recorded.Attempt("ahead");
  ASSERT_NE(ahead, nullptr);
  EXPECT_EQ(*ahead->find_object_member("node_attempt_id"),
            Int(static_cast<std::int64_t>(read.node->node_attempt_id)));
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("seen")), CanonicalValue(true));
}

// OD-626, p5-e2-TRIAGE C1's xArm 6 pick cell:
// Fallback[Sequence[MoveAbovePart (zone 20 mm), CheckInput part_present
// (decide ahead), MoveDownToPick], MoveToNextTray]. The sensor reads "no
// part": the look-ahead follows the route that value gives, so the motion
// above the part blends into the move to the next tray; the check is passed
// at the commit and recorded with its value (false), and its Sequence fails.
TEST(GapRun, TheMotionAboveThePartBlendsIntoTheNextTrayWhenTheSensorReadsNoPart) {
  RigHistory recorded;
  GapSetup gap;
  gap.fallback = true;
  gap.leaves.push_back({"part_present", "io.check_input",
                        {{"signal", Obj(Plc("di1"))}, {"expected_value", CanonicalValue(true)}}, "decide_ahead"});
  SequenceRig rig(2, true, 0.02, false, &recorded.history, nullptr, &gap);
  // m1 starts: the decision after it is taken ahead (its read sent).
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U);
  ASSERT_TRUE(reads.front()->node);
  EXPECT_EQ(reads.front()->node->node_instance_id, "part_present");
  const SentRequest read = *reads.front();
  Deliver(rig.engine.loop,
          CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(false))));
  rig.engine.Settle();

  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(arm->node);
  EXPECT_EQ(arm->node->node_instance_id, "m3");  // the next tray, not the move down
  for (const auto *prepare : rig.Requests("prepare"))
    EXPECT_NE(PreparedNode(*prepare), "m2");

  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(recorded.Outcomes("part_present"), std::vector<std::string>{"failed"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("m3"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  EXPECT_EQ(rig.Submit("m3"), 0U);                         // sent with the arm
  EXPECT_EQ(rig.Requests("query_target").size(), 1U);      // not read again
}

/// The arm's effect for `node` without its request id and node address:
/// what the element sends.
[[nodiscard]] Object EffectBody(const SentRequest &arm, const std::string &node) {
  const CanonicalValue *effects = link::schema_json::FindMember(arm.members, "effects");
  if (effects == nullptr || !effects->is_array())
    return {};
  for (const auto &effect : effects->as_array()) {
    const auto &address = Member(effect.as_object(), "node");
    if (Member(address.as_object(), "node_instance_id") != Text(node))
      continue;
    Object body;
    for (const auto &[name, member] : effect.as_object())
      if (name != "request_id" && name != "node")
        body.emplace_back(name, member);
    return body;
  }
  return {};
}

/// Sequence[m1, (write lamp_on = true), SetOutput out1 = lamp_on or
/// `literal`, m2, m3].
[[nodiscard]] GapSetup LampGap(const std::optional<bool> literal) {
  GapSetup gap;
  gap.keys.push_back(Key("lamp_on", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  if (literal.has_value()) {
    gap.leaves.push_back({"lamp", "io.set_output", {{"signal", Obj(Plc("out1"))}, {"value", CanonicalValue(*literal)}},
                          "in_flow"});
    return gap;
  }
  gap.leaves.push_back({"write", "logic.set_value", {{"key", Text("lamp_on")}, {"value", CanonicalValue(true)}},
                        "in_flow"});
  const auto kind = params::KindOf("io.set_output").value();
  SourcedParameter value;
  value.path = "value";
  value.target = CompileValuePath(kind, deployment::parse_value_path(value.path)).value();
  value.parameter = ParameterIndex(kind, value.path).value();
  value.kind = SourceKind::kBlackboardKey;
  value.reference = "lamp_on";
  value.value_type = link::ProgramValueType::bool_;
  gap.leaves.push_back({"lamp", "io.set_output", {{"signal", Obj(Plc("out1"))}}, "in_flow",
                        {{"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")},
                                                               {"reference", Text("lamp_on")}})}})}},
                        {std::move(value)}});
  return gap;
}

// OD-631: a gap writer whose inputs cannot change before the commit (here a
// literal) does not block the arm: its value is computed at the arm and the
// effect reading it is armed with that value (the store still holds false).
TEST(GapRun, AnEffectReadingAComputedGapWriteIsArmedWithItsValue) {
  const GapSetup gap = LampGap(std::nullopt);
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(arm->node);
  EXPECT_EQ(arm->node->node_instance_id, "m2");
  ASSERT_TRUE(EffectOf(*arm, "lamp").has_value());
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("lamp_on")), CanonicalValue(false));

  const GapSetup lit_true = LampGap(true);
  SequenceRig on(2, true, 0.04, false, nullptr, nullptr, &lit_true);
  const auto armed_on = ArmAfterM1(on);
  ASSERT_TRUE(armed_on.has_value());
  const GapSetup lit_false = LampGap(false);
  SequenceRig off(2, true, 0.04, false, nullptr, nullptr, &lit_false);
  const auto armed_off = ArmAfterM1(off);
  ASSERT_TRUE(armed_off.has_value());
  EXPECT_EQ(EffectBody(*arm, "lamp"), EffectBody(*armed_on, "lamp"));
  EXPECT_NE(EffectBody(*arm, "lamp"), EffectBody(*armed_off, "lamp"));

  // At the commit the tree passes the write (written then) and the output
  // as sent.
  const auto effect = EffectOf(*arm, "lamp");
  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("lamp_on")), CanonicalValue(true));
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  EXPECT_TRUE(rig.Requests("set_io_output").empty());
}

// OD-626 with a read taken ahead: its answer routes the walk by its value.
// Fallback[Sequence[m1, GetInput seen (decide ahead), CheckValue seen ==
// true (confirm at blend), m2], m3]: the input reads false, so the check
// fails on that value and m1 blends into m3. OD-631: the check reads the
// value taken ahead, so it is evaluated at the arm (nothing to confirm) and
// runs at the commit on the value then written.
TEST(GapRun, AReadTakenAheadRoutesTheWalkByItsValue) {
  RigHistory recorded;
  GapSetup gap;
  gap.fallback = true;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(true)));
  gap.leaves.push_back({"read", "io.get_input", {{"signal", Obj(Plc("di1"))}, {"output_key", Text("seen")}},
                        "decide_ahead"});
  gap.leaves.push_back({"check", "logic.check_value",
                        {{"key", Text("seen")}, {"operator", Text("==")}, {"value", CanonicalValue(true)}},
                        "confirm_at_blend"});
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U);
  const SentRequest read = *reads.front();
  Deliver(rig.engine.loop,
          CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(false))));
  rig.engine.Settle();
  // Judged, not written (E3).
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("seen")), CanonicalValue(true));

  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(arm->node);
  EXPECT_EQ(arm->node->node_instance_id, "m3");
  EXPECT_EQ(link::schema_json::FindMember(arm->members, "confirm"), nullptr);  // nothing to confirm

  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {}));
  rig.engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("seen")), CanonicalValue(false));
  EXPECT_EQ(recorded.Outcomes("read"), std::vector<std::string>{"succeeded"});
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "failed");  // counted in History (OD-455)
  EXPECT_EQ(rig.owner->NodeStatuses().at("m3"), "running");
  EXPECT_EQ(rig.Submit("m2"), 0U);
  EXPECT_EQ(rig.Requests("query_target").size(), 1U);
}

// OD-673: a Check value completes in the step it started; its first attempt
// in the run is recorded in full, success and failure alike (nothing before
// it to repeat), and nothing is counted for it.
TEST(GapRun, ACheckValuesFirstAttemptIsRecordedOnSuccessAndFailure) {
  for (const bool holds : {true, false}) {
    SCOPED_TRACE(holds ? "succeeded" : "failed");
    RigHistory recorded;
    GapSetup gap;
    gap.fallback = true;  // a failed check ends the Sequence: m3 runs
    gap.keys.push_back(Key("count", "float64", KeyAccess::kReadWrite, CanonicalValue(0.5)));
    gap.leaves.push_back({"check", "logic.check_value",
                          {{"key", Text("count")}, {"operator", Text("==")}, {"value", Num(holds ? 0.5 : 0.7)}},
                          std::nullopt});
    SequenceRig rig(0, false, std::nullopt, false, &recorded.history, nullptr, &gap);
    rig.Succeed("m1");
    EXPECT_EQ(rig.owner->NodeStatuses().at("check"), holds ? "succeeded" : "failed");
    EXPECT_NE(rig.Submit(holds ? "m2" : "m3"), 0U);
    EXPECT_EQ(recorded.Outcomes("m1"), std::vector<std::string>{"succeeded"});
    EXPECT_EQ(recorded.Outcomes("check"), std::vector<std::string>{holds ? "succeeded" : "failed"});
    recorded.history.ForgetRun(7U);  // the run's end writes the counts since the last write
    for (const auto &record : recorded.captured.records) {
      const CanonicalValue *schema = record.find_object_member("schema_version");
      if (schema == nullptr || *schema != Text(std::string(kProgramNodeCountsSchema)))
        continue;
      for (const auto &node : record.find_object_member("nodes")->as_array())
        EXPECT_NE(*node.find_object_member("node_instance_id"), Text("check"));
    }
  }
}

// OD-626 without polling the store: a confirm-at-blend check's value that
// changed after its route was walked is found at
// the arm; nothing is armed, the walk is done again and B is prepared on
// the route the value now gives.
TEST(GapRun, AValueChangedSinceTheWalkIsFoundAtTheArmAndTheWalkDoneAgain) {
  GapSetup gap = DecisionGap(false);
  gap.fallback = true;
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  EXPECT_EQ(PreparedNode(*prepares.front()), "m2");  // count == 0.5
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.rig.store->WriteInput("count", CanonicalValue(0.7), OperatorOrigin())));
  rig.engine.Settle();
  rig.Ready(prepares.front()->request_id, true);
  EXPECT_TRUE(rig.Requests("arm").empty());
  const auto discards = rig.Requests("discard_preparation");
  ASSERT_EQ(discards.size(), 1U);
  rig.Discarded(discards.front()->request_id);
  const auto again = rig.Requests("prepare");
  ASSERT_GE(again.size(), 2U);
  EXPECT_EQ(PreparedNode(*again.back()), "m3");
}

// OD-626 on a value change: a value written while A runs (an operator's
// write) makes the routes due at the next preparation pass, before any arm.
// A write that flips a confirm-at-blend check discards B's preparation and
// B is prepared on the route the value now gives, and joins there.
TEST(GapRun, AWriteThatFlipsAConfirmCheckSelectsTheRouteAgainBeforeTheArm) {
  GapSetup gap = DecisionGap(false);
  gap.fallback = true;
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U) << rig.Sent();
  EXPECT_EQ(PreparedNode(*prepares.front()), "m2") << rig.Sent();  // count == 0.5
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("count", CanonicalValue(0.7), OperatorOrigin())));
  rig.FirstAssessment("executing", 3);  // the next pass
  const auto discards = rig.Requests("discard_preparation");
  ASSERT_EQ(discards.size(), 1U) << rig.Sent();
  rig.Discarded(discards.front()->request_id);
  rig.Ready(prepares.front()->request_id);  // the discarded preparation's own result
  rig.FirstAssessment("executing", 4);
  const auto again = rig.Requests("prepare");
  ASSERT_EQ(again.size(), 2U) << rig.Sent();
  EXPECT_EQ(PreparedNode(*again.back()), "m3") << rig.Sent();
  rig.Ready(again.back()->request_id, true);
  const auto arms = rig.Requests("arm");
  ASSERT_EQ(arms.size(), 1U) << rig.Sent();
  ASSERT_TRUE(arms.front()->node);
  EXPECT_EQ(arms.front()->node->node_instance_id, "m3");
}

// A write that leaves the route as it is keeps B's preparation (M2: the
// same B on the same route; nothing discarded) and B joins as prepared.
TEST(GapRun, AWriteThatKeepsTheRouteKeepsBsPreparation) {
  GapSetup gap = DecisionGap(false);
  gap.fallback = true;
  gap.keys.push_back(Key("other", "float64", KeyAccess::kReadWrite, CanonicalValue(0.0)));
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U) << rig.Sent();
  EXPECT_EQ(PreparedNode(*prepares.front()), "m2") << rig.Sent();
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("other", CanonicalValue(1.0), OperatorOrigin())));
  rig.FirstAssessment("executing", 3);
  EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << rig.Sent();
  EXPECT_EQ(rig.Requests("prepare").size(), 1U) << rig.Sent();
  rig.Ready(prepares.front()->request_id, true);
  const auto arms = rig.Requests("arm");
  ASSERT_EQ(arms.size(), 1U) << rig.Sent();
  ASSERT_TRUE(arms.front()->node);
  EXPECT_EQ(arms.front()->node->node_instance_id, "m2");
}

// D24: a value taken ahead stays as taken. A write to the key its node
// writes does not move the route the taken value gave: the check fed by
// it still passes on the taken value, and B stays prepared.
TEST(GapRun, AWriteToAKeyAValueTakenAheadWritesDoesNotSelectTheRouteAgain) {
  GapSetup gap;
  gap.fallback = true;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(true)));
  gap.leaves.push_back({"read", "io.get_input", {{"signal", Obj(Plc("di1"))}, {"output_key", Text("seen")}},
                        "decide_ahead"});
  gap.leaves.push_back({"check", "logic.check_value",
                        {{"key", Text("seen")}, {"operator", Text("==")}, {"value", CanonicalValue(true)}},
                        "confirm_at_blend"});
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 1U) << rig.Sent();
  const SentRequest read = *reads.front();
  Deliver(rig.engine.loop,
          CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(true))));
  rig.engine.Settle();
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U) << rig.Sent();
  EXPECT_EQ(PreparedNode(*prepares.front()), "m2") << rig.Sent();  // the taken value: true
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      rig.rig.store->WriteInput("seen", CanonicalValue(false), OperatorOrigin())));
  rig.FirstAssessment("executing", 3);
  EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << rig.Sent();
  EXPECT_EQ(rig.Requests("prepare").size(), 1U) << rig.Sent();
  EXPECT_EQ(rig.Requests("query_target").size(), 1U) << rig.Sent();  // not taken again
}

// A commit that races a Halt: the tree passes the committed gap in tree
// order (its engine-local write written, its effect passed as sent) and
// attaches B, before the Halt freezes what comes next.
TEST(GapRun, ACommitRacingAHaltKeepsTheGapsBookkeeping) {
  RigHistory recorded;
  GapSetup gap = EffectGap();
  gap.keys.push_back(Key("flag", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  GapSetup::Leaf write{"write", "logic.set_value", {{"key", Text("flag")}, {"value", CanonicalValue(true)}}, "in_flow"};
  gap.leaves.insert(gap.leaves.begin(), std::move(write));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());
  rig.StopScope("halt");
  ASSERT_EQ(rig.Requests("disarm").size(), 1U);

  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("write"), "succeeded");
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("flag")), CanonicalValue(true));
  EXPECT_TRUE(rig.Requests("set_io_output").empty());  // passed as sent
  EffectAnswer(rig, effect->request_id, true);
  EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"succeeded"});
  EXPECT_EQ(rig.Submit("m2"), 0U);
  rig.Assessment(arm->request_id);
  rig.EndMotion(arm->request_id, "target_arm");
  ASSERT_NE(rig.owner->RequestRowsOf("m2"), nullptr);
  EXPECT_EQ(rig.owner->RequestRowsOf("m2")->result_type, link::L1Result::target_arm);
  EXPECT_EQ(rig.Requests("submit").size(), 1U);
}

// The raced-Stop branch of Run::Arrive (OD-638 fix2): a Program Stop ends
// the run while A's commit is on its way; the commit result still passes
// the committed gap (the write, the effect) and enters B before the branch
// is ended. The run ends stopped by the operator once B's answer, the
// effect's answer and the Stop's outcome are in.
TEST(GapRun, ACommitRacingAProgramStopKeepsTheGapsBookkeeping) {
  RigHistory recorded;
  GapSetup gap = EffectGap();
  gap.keys.push_back(Key("flag", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  GapSetup::Leaf write{"write", "logic.set_value", {{"key", Text("flag")}, {"value", CanonicalValue(true)}}, "in_flow"};
  gap.leaves.insert(gap.leaves.begin(), std::move(write));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  rig.sink.owner = rig.owner.get();
  rig.sink.history = &recorded.history;
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  const auto effect = EffectOf(*arm, "glue");
  ASSERT_TRUE(effect.has_value());
  rig.StopScope("program_end");
  ASSERT_EQ(rig.owner->state(), RunState::kStopping);

  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {*effect}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("write"), "succeeded");
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("flag")), CanonicalValue(true));
  EXPECT_TRUE(rig.Requests("set_io_output").empty());  // passed as sent
  EXPECT_EQ(rig.Submit("m2"), 0U);  // B was sent with the arm: never again
  EXPECT_EQ(rig.Requests("arm").size(), 1U);
  EXPECT_EQ(rig.sink.ended_count, 0U);
  // fix3: the effect's answer comes last, so the end's answers gate alone
  // holds the run after B's result and the Stop's settled outcome.
  EndBForItsParent(rig, arm->request_id);  // B's result, its settled F4 and its close
  EXPECT_EQ(rig.sink.ended_count, 0U);
  rig.StopScope("program_end", false, 3);  // the Stop settles: no node stopping
  EXPECT_EQ(rig.sink.ended_count, 0U);
  EXPECT_FALSE(RunStateTerminal(rig.owner->state()));
  EffectAnswer(rig, effect->request_id, true);
  EXPECT_EQ(recorded.Outcomes("glue"), std::vector<std::string>{"succeeded"});
  EXPECT_EQ(rig.owner->state(), RunState::kStopped);
  EXPECT_EQ(rig.sink.ended_count, 1U);
  const auto b = recorded.Outcomes("m2");
  ASSERT_EQ(b.size(), 1U);
  EXPECT_NE(b.front(), "succeeded");
  EXPECT_TRUE(recorded.Outcomes("m3").empty());
  EXPECT_TRUE(rig.latch.internal.empty());
  std::size_t finished = 0U;
  for (const auto &event : recorded.captured.events)
    if (const CanonicalValue *name = event.find_object_member("event");
        name != nullptr && *name == Text("program_run_finished")) {
      ++finished;
      EXPECT_EQ(Member(event.as_object(), "outcome"), Text("stopped"));
      EXPECT_EQ(Member(Member(event.as_object(), "facts").as_object(), "stopped_by"), Text("operator"));
    }
  EXPECT_EQ(finished, 1U);
}

// --- P5-E1 fix6 (p5-fix45-REVIEW): routes selected, not walked; guards;
// D33 for a committed gap node. ---

// M4, L3, M2 (OD-626), OD-651: a confirm-at-blend input check is read once
// at B's preparation. The result the route already took moves nothing (B
// and its gap are the same: the preparation is kept); a different one
// discards B's preparation and B is prepared on the route that read gives.
TEST(GapRun, AnInputChecksReadAtBsPreparationSelectsTheRoute) {
  for (const bool present : {true, false}) {
    SCOPED_TRACE(present ? "input set" : "input not set");
    GapSetup gap;
    gap.fallback = true;
    gap.leaves.push_back({"present", "io.check_input",
                          {{"signal", Obj(Plc("di1"))}, {"expected_value", CanonicalValue(true)}}, "confirm_at_blend"});
    SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
    rig.PublishScene(1);
    rig.AcceptFirst();
    rig.FirstAssessment();
    const auto prepares = rig.Requests("prepare");
    ASSERT_EQ(prepares.size(), 1U) << rig.Sent();
    EXPECT_EQ(PreparedNode(*prepares.front()), "m2") << rig.Sent();  // assumed: the input is set
    const auto reads = rig.Requests("query_target");
    ASSERT_EQ(reads.size(), 1U) << rig.Sent();
    ASSERT_TRUE(reads.front()->node) << rig.Sent();
    EXPECT_EQ(reads.front()->node->node_instance_id, "present") << rig.Sent();
    const SentRequest read = *reads.front();
    Deliver(rig.engine.loop,
            CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(present))));
    rig.engine.Settle();
    if (present) {
      EXPECT_TRUE(rig.Requests("discard_preparation").empty()) << "same B, same gap" << "; " << rig.Sent();
      continue;
    }
    const auto discards = rig.Requests("discard_preparation");
    ASSERT_EQ(discards.size(), 1U) << rig.Sent();
    rig.Discarded(discards.front()->request_id);
    // The discarded preparation's own result: B is prepared again only after
    // it (a robot has one preparation in flight).
    rig.Ready(prepares.front()->request_id);
    rig.FirstAssessment("executing", 3);
    const auto again = rig.Requests("prepare");
    ASSERT_EQ(again.size(), 2U) << rig.Sent();
    EXPECT_EQ(PreparedNode(*again.back()), "m3") << rig.Sent();
  }
}

// M1 (D24): a value taken ahead for a node the route no longer reaches is
// released (an answer still due is taken by nothing); it is taken again if
// a route reaches it later.
TEST(GapRun, AValueTakenAheadForANodeTheRouteLeftIsReleased) {
  GapSetup gap;
  gap.fallback = true;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.leaves.push_back({"present", "io.check_input",
                        {{"signal", Obj(Plc("di1"))}, {"expected_value", CanonicalValue(true)}}, "decide_ahead"});
  gap.leaves.push_back({"read", "io.get_input", {{"signal", Obj(Plc("di1"))}, {"output_key", Text("seen")}},
                        "decide_ahead"});
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto reads = rig.Requests("query_target");
  ASSERT_EQ(reads.size(), 2U);
  ASSERT_TRUE(reads.front()->node);
  EXPECT_EQ(reads.front()->node->node_instance_id, "present");
  EXPECT_NE(rig.owner->AheadAttempt("read"), nullptr);
  const SentRequest present = *reads.front();
  Deliver(rig.engine.loop, CompleteResultFrame(present.link, present.request_id, present.arm,
                                               ReadObserved(present, CanonicalValue(false))));
  rig.engine.Settle();
  EXPECT_NE(rig.owner->AheadAttempt("present"), nullptr);  // held: the route to m3 passes it
  EXPECT_EQ(rig.owner->AheadAttempt("read"), nullptr);     // the route left it
}

/// Sequence[m1, SetValue lamp_on = wanted (in flow), SetOutput out1 =
/// lamp_on, m2, m3]: `wanted` is a store key no node writes (an operator's).
[[nodiscard]] GapSetup WantedLampGap() {
  GapSetup gap;
  gap.keys.push_back(Key("wanted", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.keys.push_back(Key("lamp_on", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  const auto sourced = [](const char *kind_name, const std::string &reference) {
    const auto kind = params::KindOf(kind_name).value();
    SourcedParameter value;
    value.path = "value";
    value.target = CompileValuePath(kind, deployment::parse_value_path(value.path)).value();
    value.parameter = ParameterIndex(kind, value.path).value();
    value.kind = SourceKind::kBlackboardKey;
    value.reference = reference;
    value.value_type = link::ProgramValueType::bool_;
    return value;
  };
  const auto from = [](const std::string &reference) {
    return Object{{"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")},
                                                        {"reference", Text(reference)}})}})}};
  };
  gap.leaves.push_back({"write", "logic.set_value", {{"key", Text("lamp_on")}}, "in_flow", from("wanted"),
                        {sourced("logic.set_value", "wanted")}});
  gap.leaves.push_back({"lamp", "io.set_output", {{"signal", Obj(Plc("out1"))}}, "in_flow", from("lamp_on"),
                        {sourced("io.set_output", "lamp_on")}});
  return gap;
}

// H2 (D32, OD-631, OD-651): a gap writer computed at the arm from a store
// key an operator can edit: its value at B's preparation is carried in the
// arm (`wanted == false`, the key source inline) and the element confirms
// it still holds at B's send (an edit then means no commit). An edit before
// the arm prepares B again.
TEST(GapRun, AStoreKeyAComputedGapWriterReadsIsConfirmedAtBsSend) {
  const GapSetup gap = WantedLampGap();
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(EffectOf(*arm, "lamp").has_value());
  const CanonicalValue *confirm = link::schema_json::FindMember(arm->members, "confirm");
  ASSERT_NE(confirm, nullptr);
  ASSERT_EQ(confirm->as_array().size(), 1U);
  const auto &item = confirm->as_array().front().as_object();
  const auto &source = Member(item, "source").as_object();
  EXPECT_EQ(Member(source, "source"), Text("key"));
  EXPECT_EQ(Member(source, "key"), Text("wanted"));
  EXPECT_EQ(Member(Member(source, "condition").as_object(), "value"), CanonicalValue(false));
  EXPECT_EQ(Member(Member(item, "expected").as_object(), "result"), CanonicalValue(true));
  EXPECT_EQ(Member(Member(item, "node").as_object(), "node_instance_id"), Text("write"));

  SequenceRig edited(2, true, 0.04, false, nullptr, nullptr, &gap);
  edited.PublishScene(1);
  edited.AcceptFirst();
  edited.FirstAssessment();
  const auto prepares = edited.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      edited.rig.store->WriteInput("wanted", CanonicalValue(true), OperatorOrigin())));
  edited.engine.Settle();
  edited.Ready(prepares.front()->request_id, true);
  EXPECT_TRUE(edited.Requests("arm").empty());
  EXPECT_EQ(edited.Requests("discard_preparation").size(), 1U);
}

/// One `logic.set_value` of the gap writing `key` from `reference` (a key,
/// or with `field` one of its fields), in flow; its capture's value source.
[[nodiscard]] GapSetup::Leaf GapCopy(const std::string &id, const std::string &key, const std::string &reference,
                                     const link::ProgramValueType type, const std::string &field = {}) {
  const auto kind = params::KindOf("logic.set_value").value();
  SourcedParameter value;
  value.path = "value";
  value.target = CompileValuePath(kind, deployment::parse_value_path(value.path)).value();
  value.parameter = ParameterIndex(kind, value.path).value();
  value.kind = field.empty() ? SourceKind::kBlackboardKey : SourceKind::kBlackboardField;
  value.reference = reference;
  value.field = field;
  value.value_type = type;
  Object source{{"kind", Text(field.empty() ? "blackboard_key" : "blackboard_field")}, {"reference", Text(reference)}};
  if (!field.empty())
    source.emplace_back("field", Text(field));
  return {id, "logic.set_value", {{"key", Text(key)}}, "in_flow",
          {{"value_sources", Obj({{"value", Obj(std::move(source))}})}}, {std::move(value)}};
}

[[nodiscard]] CanonicalValue GapPose(const double x) {
  return Obj({{"frame_ref", Obj({{"kind", Text("cell_frame")}})},
              {"position_m", Arr({Num(x), Num(0.0), Num(0.2)})},
              {"orientation", Obj({{"xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
}

// O1 (OD-650 (4a) round 2): a pose copied between two motions. Nothing in
// the gap reads the copy, so it is not computed at the arm and needs no
// guard: B is armed with nothing to confirm, the copy is written after A's
// commit, and the run ends as an ordinary one.
TEST(GapRun, APoseCopyBetweenMotionsRunsAsAnOrdinaryWrite) {
  GapSetup gap;
  gap.keys.push_back(Key("from", "stored_pose", KeyAccess::kReadWrite, GapPose(0.4)));
  gap.keys.push_back(Key("to", "stored_pose", KeyAccess::kReadWrite, GapPose(0.1)));
  gap.leaves.push_back(GapCopy("copy", "to", "from", link::ProgramValueType::stored_pose));
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  EXPECT_EQ(link::schema_json::FindMember(arm->members, "confirm"), nullptr);
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("to")), GapPose(0.1));
  Deliver(rig.engine.loop, CommitResult(rig.Submit("m1"), "target_submit", {}));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("copy"), "succeeded");
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("to")), GapPose(0.4));
  rig.Assessment(arm->request_id);
  rig.EndMotion(arm->request_id, "target_arm");
  ASSERT_NE(rig.Submit("m3"), 0U);
  rig.Succeed("m3");
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// O1: a gap write computed at the arm (a confirm-at-blend check reads it)
// from a key whose type has no host comparison (a record): no guard can be
// confirmed, so the gap stays unarmable (B is not armed, A ends
// exactly) and nothing is written before A's result; then the gap runs in
// tree order and B is submitted.
TEST(GapRun, AWriteNeedingAGuardWithNoHostComparisonIsNotArmedAndWritesNothingAhead) {
  GapSetup gap;
  // `seen` holds its value from the run's start: m1's start selects the
  // route on it (the check passes on the copy, so B is m2).
  KeyDeclaration seen = Key("seen", "scene_selection_result", KeyAccess::kReadWrite,
                            Obj({{"outcome", Text("no_match")}, {"selected_object_id", Text("")}}));
  seen.fields = {KeyField{"outcome", "string"}, KeyField{"selected_object_id", "scene_resource"}};
  gap.keys.push_back(std::move(seen));
  gap.keys.push_back(Key("label", "string", KeyAccess::kReadWrite, Text("none")));  // a Program text is non-empty
  gap.leaves.push_back(GapCopy("write", "label", "seen", link::ProgramValueType::string_, "outcome"));
  gap.leaves.push_back({"check", "logic.check_value",
                        {{"key", Text("label")}, {"operator", Text("==")}, {"value", Text("no_match")}}, std::nullopt});
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.PublishScene(1);
  rig.AcceptFirst();
  rig.FirstAssessment();
  const auto prepares = rig.Requests("prepare");
  ASSERT_EQ(prepares.size(), 1U) << rig.Sent();
  rig.Ready(prepares.front()->request_id, true);
  EXPECT_TRUE(rig.Requests("arm").empty()) << rig.Sent();
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("label")), Text("none"));
  EXPECT_NE(rig.owner->NodeStatuses().at("write"), "succeeded");
  rig.EndMotion(rig.Submit("m1"), "target_submit");
  EXPECT_EQ(std::get<CanonicalValue>(rig.rig.store->Read("label")), Text("no_match"));
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "succeeded");
  ASSERT_NE(rig.Submit("m2"), 0U);
  rig.Succeed("m2");
  rig.Succeed("m3");
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

// D33 (OD-621 (1)) for a committed gap node: the check was armed expecting
// true, but A's commit result reports it false. The route B was sent on
// expected it to pass: B, already sent, is ended for it and the check fails
// in its place (its Sequence fails); m3 never starts.
TEST(GapRun, AGapNodeFailingAfterTheCommitWhereItsRouteExpectedItToPassEndsB) {
  RigHistory recorded;
  const GapSetup gap = DecisionGap(false);
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  const CanonicalValue *confirm = link::schema_json::FindMember(arm->members, "confirm");
  ASSERT_NE(confirm, nullptr);
  const CanonicalValue address = Member(confirm->as_array().front().as_object(), "node");
  Object result{{"outcome", Text("succeeded")}, {"ended_by", Text("commit")},
                {"confirmed", Arr({Obj({{"node", address},
                                        {"result", CanonicalValue(false)},
                                        {"sample_at_ns", Int(3)}})})}};
  Deliver(rig.engine.loop, CompleteResultFrame(LinkId::kExecutionHost, rig.Submit("m1"), "target_submit",
                                               std::move(result)));
  rig.engine.Settle();
  EXPECT_EQ(rig.owner->NodeStatuses().at("m1"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "failed");  // counted in History (OD-455)
  EXPECT_NE(rig.owner->NodeStatuses().at("m2"), "succeeded");
  EXPECT_EQ(rig.Submit("m3"), 0U);
  for (const auto *request : rig.Requests("arm"))
    if (request->node) {
      EXPECT_NE(request->node->node_instance_id, "m3");
    }
}

// OD-638: the check was confirmed expecting false (count is 0.7, so B is
// m3 on the Fallback), but A's commit result reports it true: the host and
// the engine disagree about the same value. A defect: the engine's
// component fault is latched (program_engine_internal_error, its details the
// node and both results), the check is recorded with its real result, the
// other branch (m2) is never taken, B is entered once and ended, and the
// run ends failed with the fault as its reason: one run end, one History
// `program_run_finished` carrying it (fix1: was `stopped`, its reason lost).
// The races: none, a Halt before the commit result, a Program Stop already
// ending the run.
// fix3: two competing faults. kPriorFault: an internal fault (a disagreement
// of m2's attempt 99) is already the run's reason when the mismatch comes:
// the first stays. kLinkLost: the Manager link was lost first (the run's
// reason its connection-lost code): the internal fault replaces it.
enum class GapRace { kNone, kHalt, kStop, kPriorFault, kLinkLost };

// The mismatch of an OD-638 fault (`error`: its stored LinkError), OD-661: the
// cause is lean (code and reason only); the fault's own details name the node
// instance, its result path, `failed` expected (B's route), `succeeded` seen.
void ExpectGapMismatch(const CanonicalValue &error, const std::string &node, const std::string &path_prefix) {
  ASSERT_TRUE(error.is_object());
  EXPECT_EQ(Member(error.as_object(), "code"), Text("program_engine_internal_error"));
  const CanonicalValue *cause = error.find_object_member("cause");
  ASSERT_NE(cause, nullptr);
  ASSERT_TRUE(cause->is_object());
  EXPECT_EQ(Member(cause->as_object(), "code"), Text("program_node_failed"));
  EXPECT_EQ(Member(cause->as_object(), "reason"), Text("value_mismatch"));
  EXPECT_EQ(cause->find_object_member("details"), nullptr);
  const CanonicalValue details = Member(error.as_object(), "details");
  ASSERT_TRUE(details.is_object());
  EXPECT_EQ(Member(details.as_object(), "node_instance_id"), Text(node));
  const CanonicalValue problem = Member(details.as_object(), "problem");
  ASSERT_TRUE(problem.is_object());
  const CanonicalValue path = Member(problem.as_object(), "path");
  ASSERT_TRUE(path.is_string());
  EXPECT_TRUE(path.as_string().starts_with(path_prefix)) << path.as_string();
  EXPECT_TRUE(path.as_string().ends_with("].result")) << path.as_string();
  EXPECT_EQ(Member(problem.as_object(), "problem"), Text("mismatch"));
  const CanonicalValue expected = Member(problem.as_object(), "expected");
  ASSERT_TRUE(expected.is_object());
  EXPECT_EQ(Member(expected.as_object(), "kind"), Text("token"));
  EXPECT_EQ(Member(expected.as_object(), "token"), Text("failed"));
  const CanonicalValue actual = Member(problem.as_object(), "actual");
  ASSERT_TRUE(actual.is_object());
  EXPECT_EQ(Member(actual.as_object(), "kind"), Text("text"));
  EXPECT_EQ(Member(actual.as_object(), "value"), Text("succeeded"));
}

void ExpectGapDisagreementFailsTheRun(const GapRace race) {
  RigHistory recorded;
  GapSetup gap = DecisionGap(false);
  gap.fallback = true;
  // count is 0.7 when m1 starts: its route is selected with it (an edit
  // after the walk is found only at the arm, OD-626).
  gap.keys.front() = Key("count", "float64", KeyAccess::kReadWrite, CanonicalValue(0.7));
  SequenceRig rig(2, true, 0.04, false, &recorded.history, nullptr, &gap);
  rig.sink.owner = rig.owner.get();
  rig.sink.history = &recorded.history;
  const auto arm = ArmAfterM1(rig);
  ASSERT_TRUE(arm.has_value());
  ASSERT_TRUE(arm->node);
  ASSERT_EQ(arm->node->node_instance_id, "m3");
  const CanonicalValue *confirm = link::schema_json::FindMember(arm->members, "confirm");
  ASSERT_NE(confirm, nullptr);
  const CanonicalValue address = Member(confirm->as_array().front().as_object(), "node");
  if (race == GapRace::kHalt) {
    rig.StopScope("halt");
    ASSERT_EQ(rig.owner->state(), RunState::kHalting);
  } else if (race == GapRace::kStop) {
    rig.StopScope("program_end");
    ASSERT_EQ(rig.owner->state(), RunState::kStopping);
  } else if (race == GapRace::kPriorFault) {
    rig.owner->CommittedGapDisagrees(NodeAttempt{7U, "m2", 99U});
    ASSERT_EQ(rig.latch.internal.size(), 1U);
  } else if (race == GapRace::kLinkLost) {
    engine_link::LinkClosed closed;
    closed.code = "manager_connection_lost";
    closed.cause = engine_link::CloseCause::kPeerClosed;
    rig.engine.loop.LinkClosed(LinkId::kManager, closed);
    rig.engine.Settle();
    ASSERT_TRUE(rig.owner->reason().has_value());
    ASSERT_EQ(rig.owner->reason()->code(), "manager_connection_lost");
    ASSERT_FALSE(RunStateTerminal(rig.owner->state()));  // A's result still to come
  }
  const std::size_t latched_before = rig.latch.internal.size();
  Object result{{"outcome", Text("succeeded")}, {"ended_by", Text("commit")},
                {"confirmed", Arr({Obj({{"node", address},
                                        {"result", CanonicalValue(true)},
                                        {"sample_at_ns", Int(3)}})})}};
  Deliver(rig.engine.loop, CompleteResultFrame(LinkId::kExecutionHost, rig.Submit("m1"), "target_submit",
                                               std::move(result)));
  rig.engine.Settle();
  // The mismatch latches the engine's fault (the engine latch keeps the
  // first internal fault itself: test_engine_liveness).
  ASSERT_EQ(rig.latch.internal.size(), latched_before + 1U);
  EXPECT_EQ(rig.latch.internal.back().code(), "program_engine_internal_error");
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "succeeded");  // counted in History (OD-455)
  // B was entered and is being ended; the run waits for its answer.
  EXPECT_FALSE(RunStateTerminal(rig.owner->state()));
  EXPECT_EQ(rig.sink.ended_count, 0U);
  EndBForItsParent(rig, arm->request_id);  // B's result, its settled F4 and its close
  if (race == GapRace::kStop) {
    // fix3: B's result is in, the Stop's outcome is not: no end yet.
    EXPECT_EQ(rig.sink.ended_count, 0U);
    EXPECT_FALSE(RunStateTerminal(rig.owner->state()));
    rig.StopScope("program_end", false, 3);  // the Stop settles: no node stopping
  }
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
  EXPECT_EQ(rig.sink.ended_count, 1U);
  // The run's reason: the fault, its details the node's two results.
  ASSERT_TRUE(rig.owner->reason().has_value());
  EXPECT_EQ(rig.owner->reason()->code(), "program_engine_internal_error");
  // One History end, failed, carrying the code and the nested mismatch.
  std::vector<const CanonicalValue *> finished;
  for (const auto &event : recorded.captured.events)
    if (const CanonicalValue *name = event.find_object_member("event");
        name != nullptr && *name == Text("program_run_finished"))
      finished.push_back(&event);
  ASSERT_EQ(finished.size(), 1U);
  EXPECT_EQ(Member(finished.front()->as_object(), "outcome"), Text("failed"));
  const CanonicalValue *error = finished.front()->find_object_member("error");
  ASSERT_NE(error, nullptr);
  // The first internal fault's cause (kPriorFault: m2's attempt 99; else
  // the check's), which also replaced a lost link's reason (kLinkLost).
  ExpectGapMismatch(*error, race == GapRace::kPriorFault ? "m2" : "check",
                    race == GapRace::kPriorFault ? "node[m2].attempt[99" : "node[check].attempt[");
  // Ended by the defect, not by an operator (fix2): the final status's
  // run_end and the History facts name a failed end, no `stopped_by`.
  const CanonicalValue *facts = finished.front()->find_object_member("facts");
  ASSERT_NE(facts, nullptr);
  ASSERT_TRUE(facts->is_object());
  EXPECT_EQ(Member(facts->as_object(), "end_reason"), Text("failed"));
  const CanonicalValue *by = facts->find_object_member("stopped_by");
  EXPECT_TRUE(by == nullptr || by->is_null());
  const CanonicalValue run_end = Member(rig.owner->StatusObject(), "run_end");
  ASSERT_TRUE(run_end.is_object());
  EXPECT_EQ(Member(run_end.as_object(), "end_reason"), Text("failed"));
  EXPECT_EQ(Member(Member(Member(run_end.as_object(), "details").as_object(), "error").as_object(), "code"),
            Text("program_engine_internal_error"));
  EXPECT_EQ(Member(run_end.as_object(), "details").find_object_member("stopped_by"), nullptr);
  // B entered once, and stopped; the other branch never taken.
  const auto b = recorded.Outcomes("m3");
  ASSERT_EQ(b.size(), 1U);
  EXPECT_NE(b.front(), "succeeded");
  EXPECT_NE(rig.owner->NodeStatuses().at("m3"), "succeeded");
  EXPECT_EQ(rig.Requests("arm").size(), 1U);
  EXPECT_EQ(rig.Submit("m2"), 0U);
  for (const auto *request : rig.Requests("prepare"))
    EXPECT_NE(PreparedNode(*request), "m2");
  EXPECT_EQ(rig.latch.internal.size(), latched_before + 1U);
}

TEST(GapRun, AGapResultThatDisagreesWithBsRouteFailsTheRunWithTheComponentFault) {
  ExpectGapDisagreementFailsTheRun(GapRace::kNone);
}

TEST(GapRun, AGapDisagreementRacingAHaltFailsTheRunWithTheComponentFault) {
  ExpectGapDisagreementFailsTheRun(GapRace::kHalt);
}

TEST(GapRun, AGapDisagreementWhileAStopEndsTheRunFailsItWithTheComponentFault) {
  ExpectGapDisagreementFailsTheRun(GapRace::kStop);
}

TEST(GapRun, AGapDisagreementAfterAnInternalFaultKeepsTheFirstCause) {
  ExpectGapDisagreementFailsTheRun(GapRace::kPriorFault);
}

TEST(GapRun, AGapDisagreementAfterALostLinkReplacesItsReasonWithTheInternalFault) {
  ExpectGapDisagreementFailsTheRun(GapRace::kLinkLost);
}

/// H1 (OD-470 (g)): a decide-ahead read and a confirm-at-blend check fed by
/// it between m1 and m2, and `padding` leaves after m3. The allocations of
/// two reactions: the read's answer (the route selected again), and m1's
/// result (the read, the check and m2 entered, each route selected).
struct RouteReactions {
  std::size_t answer{};
  std::size_t entered{};
};

[[nodiscard]] RouteReactions RouteReactionAllocations(const std::size_t padding) {
  GapSetup gap;
  gap.keys.push_back(Key("seen", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.keys.push_back(Key("pad", "bool", KeyAccess::kReadWrite, CanonicalValue(false)));
  gap.leaves.push_back({"read", "io.get_input", {{"signal", Obj(Plc("di1"))}, {"output_key", Text("seen")}},
                        "decide_ahead"});
  gap.leaves.push_back({"check", "logic.check_value",
                        {{"key", Text("seen")}, {"operator", Text("==")}, {"value", CanonicalValue(true)}},
                        "confirm_at_blend"});
  for (std::size_t i = 0U; i < padding; ++i)
    gap.tail.push_back({"pad" + std::to_string(i), "logic.set_value",
                        {{"key", Text("pad")}, {"value", CanonicalValue(true)}}, "in_flow"});
  SequenceRig rig(2, true, 0.04, false, nullptr, nullptr, &gap);
  rig.engine.host.sent.reserve(64U);
  RouteReactions counted;
  const auto reads = rig.Requests("query_target");
  EXPECT_EQ(reads.size(), 1U);
  if (reads.size() != 1U)
    return counted;
  const SentRequest read = *reads.front();
  const auto answer = CompleteResultFrame(read.link, read.request_id, read.arm, ReadObserved(read, CanonicalValue(true)));
  std::size_t before = g_allocations.load();
  g_counting = true;
  Deliver(rig.engine.loop, answer);
  rig.engine.Settle();
  g_counting = false;
  counted.answer = g_allocations.load() - before;
  const auto done = CompleteResultFrame(LinkId::kExecutionHost, rig.Submit("m1"), "target_submit",
                                        {{"outcome", Text("succeeded")}});
  before = g_allocations.load();
  g_counting = true;
  Deliver(rig.engine.loop, done);
  rig.engine.Settle();
  g_counting = false;
  counted.entered = g_allocations.load() - before;
  EXPECT_EQ(rig.owner->NodeStatuses().at("check"), "succeeded");
  EXPECT_EQ(rig.owner->NodeStatuses().at("m2"), "running");
  return counted;
}

TEST(OwnerReactionAllocations, RouteReactionsAllocateTheSameWithTwoTwoHundredAndTwoThousandLeaves) {
  const RouteReactions two = RouteReactionAllocations(0U);
  const RouteReactions two_hundred = RouteReactionAllocations(200U);
  const RouteReactions two_thousand = RouteReactionAllocations(2000U);
  std::cout << "route reaction allocations (answer, entered): 2 " << two.answer << ", " << two.entered
            << "; 202 " << two_hundred.answer << ", " << two_hundred.entered << "; 2002 " << two_thousand.answer
            << ", " << two_thousand.entered << "\n";
  EXPECT_EQ(two.answer, two_hundred.answer);
  EXPECT_EQ(two.answer, two_thousand.answer);
  EXPECT_EQ(two.entered, two_hundred.entered);
  EXPECT_EQ(two.entered, two_thousand.entered);
}
}  // namespace
}  // namespace manyforge::program_engine::test
