// S2.7 part B: the look-ahead walk (spec 400 §7.4.3, §7.4.4; model E8, §2.4,
// §2.11; D12, D28, D31, D38; contract §6). Inventory gaps 15 (the engine
// reads `timing`), 16 (the walk's stops, without preparation) and 23 (the
// cursor in the run status, bounded by the window); plan S2.7 "Done when":
// the same requests in the same order with look-ahead 0 and N.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/look_ahead.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <memory>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using Ids = std::vector<std::string>;
using EngineRun = ::manyforge::program_engine::Run;

// --- The catalog and Program fixtures (catalog v4, Program v5). ---

[[nodiscard]] CanonicalValue Timing(std::initializer_list<const char *> accepted, const char *fallback) {
  CanonicalValue::Array values;
  for (const char *value : accepted)
    values.push_back(Text(value));
  return Obj({{"accepted", Arr(std::move(values))}, {"default", Text(fallback)}});
}

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api,
                                   std::optional<CanonicalValue> timing = std::nullopt,
                                   const char *later_motions_depend = nullptr) {
  Object execution{{"awaits_result", Flag(true)}, {"cancellable", Flag(true)}, {"owner_api", Text(owner_api)}};
  if (timing.has_value())
    execution.emplace_back("timing", std::move(*timing));
  if (later_motions_depend != nullptr)
    execution.emplace_back("later_motions_depend", Text(later_motions_depend));
  return Obj({{"id", Text(id)}, {"parameters", Arr({})}, {"execution", Obj(std::move(execution))}});
}

// The kinds' values and defaults are spec 410 §4.11's.
[[nodiscard]] std::shared_ptr<const CatalogParameterRules> Rules() {
  const auto effects = Timing({"blocking", "in_flow"}, "blocking");
  const auto decisions = {"stop_here", "decide_ahead", "confirm_at_blend"};
  const CanonicalValue catalog = Obj(
      {{"api_version", Text("manyforge.node_catalog.v4")},
       {"entries",
        Arr({Entry("sequence", "orchestration.control_flow"), Entry("fallback", "orchestration.control_flow"),
             Entry("parallel", "orchestration.control_flow"), Entry("repeat", "orchestration.control_flow"),
             Entry("retry", "orchestration.control_flow"), Entry("inverter", "orchestration.control_flow"),
             Entry("motion.move_to_pose", "kernel.operation"),
             Entry("motion.move_until_signal", "kernel.operation", std::nullopt, "end_position"),
             Entry("io.set_output", "kernel.command_target", effects),
             Entry("logic.set_value", "orchestration.blackboard", Timing({"blocking", "in_flow"}, "in_flow")),
             Entry("scene.add_object", "kernel.scene", effects, "tool_or_scene"),
             Entry("timer", "orchestration.timer", Timing({"stop_here"}, "stop_here")),
             Entry("logic.check_value", "orchestration.blackboard", Timing(decisions, "confirm_at_blend")),
             Entry("io.check_input", "kernel.command_target", Timing(decisions, "stop_here"))})}});
  auto read = CatalogParameterRules::FromCatalog(catalog);
  EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const CatalogParameterRules>>(read));
  return std::get<std::shared_ptr<const CatalogParameterRules>>(read);
}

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
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.0.0")}})},
              {"look_ahead_motions", Num(static_cast<double>(look_ahead))},
              {"tree", tree}});
}

[[nodiscard]] CapturedProgram Compiled(const CanonicalValue &tree, const std::int64_t look_ahead = 5,
                                       const std::vector<std::string> &deployment_rule_keys = {}) {
  auto compiled = CompileCapturedProgram(MakeProgram(tree, look_ahead), *Rules(), deployment_rule_keys);
  if (const auto *refused = std::get_if<TypedError>(&compiled))
    ADD_FAILURE() << refused->code << " " << refused->message;
  return std::get<CapturedProgram>(std::move(compiled));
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
                    {{"collision_rules", Arr({Obj({{"contact", Obj({{"object_id", Text("fixture")}})}})})}}),
               Move("m3")}));
  const auto at_contact = WalkOne(contact, "m1");
  EXPECT_EQ(at_contact.window, (Ids{"touch"}));
  EXPECT_EQ(at_contact.depends_on, "end_position");
}

// D38: until the writer/reader graph (S3.4) every key-bound motion parameter
// stops the walk at that motion; a Program parameter is constant.
TEST(LookAheadStops, AKeyBoundMotionParameterStopsTheWalkAtThatMotion) {
  const Object bound{{"value_sources", Obj({{"goal", Obj({{"kind", Text("blackboard_key")}, {"key", Text("goal")}})}})}};
  const Object constant{
      {"value_sources", Obj({{"goal", Obj({{"kind", Text("program_parameter")}, {"name", Text("goal")}})}})}};
  const auto entry = WalkOne(
      Compiled(Seq("root", {Move("m1"), Move("p", "arm", "motion.move_to_pose", constant), Move("k", "arm",
                                                                                                "motion.move_to_pose",
                                                                                                bound),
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
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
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
    owner = std::make_unique<RunOwner>(std::move(setup), requests, progress, sink);
    rig.services.held = owner.get();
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
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = Submit(node);
    result.outcome = Object{{"outcome", Text("succeeded")}};
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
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
  EXPECT_EQ(on.engine.host.sent, off.engine.host.sent);
}

}  // namespace
}  // namespace manyforge::program_engine::test
