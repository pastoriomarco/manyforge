// S2.8 round H, batch H14: reference tests of
// manyforge_behavior/tests/test_executable_node_runtime.py (pre-triage rows
// 142-153) that no earlier port covered. The runner's expectations are kept;
// its mechanism words (owner reads, ticks, the run sender, the held-node
// tick) drop. A fake link answers by hand; Program time is set by the test;
// no sleep.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <cmath>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] constexpr Nanoseconds ProgramAt(const std::int64_t seconds, const std::int64_t milliseconds = 0) {
  return seconds * kSecond + milliseconds * kMillisecond;
}

/// A `blackboard_key` value source of `node_id`'s parameter `path`, compiled
/// as at capture (CaptureAttemptInputs) with the key's declared `type`.
[[nodiscard]] SourcedParameter FromKey(const std::string &node_id, const std::string &path, std::string key,
                                       const link::ProgramValueType type) {
  const auto kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  const auto segments = deployment::parse_value_path(path);
  SourcedParameter source;
  source.path = path;
  if (auto compiled = CompileValuePath(kind, segments))
    source.target = std::move(*compiled);
  else
    ADD_FAILURE() << "the path " << path << " names no parameter member";
  source.parameter = ParameterIndex(kind, std::get<std::string>(segments.front())).value_or(0U);
  source.kind = SourceKind::kBlackboardKey;
  source.reference = std::move(key);
  source.value_type = type;
  return source;
}

[[nodiscard]] CanonicalValue CellFrame() { return Obj({{"kind", Text("cell_frame")}}); }

[[nodiscard]] CanonicalValue BaseFrame() {
  return Obj({{"kind", Text("target_frame")},
              {"frame", Obj({{"component_id", Text("ur5_robot")}, {"frame_id", Text("base")}})}});
}

[[nodiscard]] CanonicalValue Xyzw(const double x, const double y, const double z, const double w) {
  return Obj({{"xyzw", Arr({Num(x), Num(y), Num(z), Num(w)})}});
}

[[nodiscard]] CanonicalValue PoseIn(const CanonicalValue &frame, const double x, const double y, const double z,
                                    const CanonicalValue &orientation) {
  return Obj({{"frame_ref", frame}, {"position_m", Arr({Num(x), Num(y), Num(z)})}, {"orientation", orientation}});
}

[[nodiscard]] double PositionAt(const CanonicalValue &pose, const std::size_t axis) {
  return Member(pose.as_object(), "position_m").as_array()[axis].as_number();
}

/// A frame transform's answer: the base frame's identity seen in the cell
/// (FrameTransformTargetObservation; the members the engine reads, the rest
/// completed).
[[nodiscard]] Object Transformed(const double x, const double y, const double z, const double qz, const double qw) {
  return {{"target_observation",
           Obj({{"kind", Text("frame_transform")},
                {"source_frame", Obj({{"type", Text("cell_frame")}})},
                {"target_frame", Obj({{"type", Text("cell_frame")}})},
                {"value", Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(y)}, {"z_m", Num(z)}})},
                               {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(qz)},
                                                    {"w", Num(qw)}})}})}})}};
}

/// Held time per hold scope, set by the test (its held time is cumulative).
class HeldPerScope final : public HeldTimeSource {
 public:
  Nanoseconds HeldNanoseconds(const std::string_view scope) const override {
    const auto found = held.find(std::string(scope));
    return found == held.end() ? 0 : found->second;
  }
  std::map<std::string, Nanoseconds> held;
};

/// Registers node `id` of kind `node_id` with its authored parameters, value
/// sources and hold scope (the node rig's Make takes the root scope only),
/// then makes its first attempt.
std::unique_ptr<LeafAction> MakeHeldLeaf(Rig &rig, const std::string &node_id, Object parameters,
                                         const std::string &id, std::vector<SourcedParameter> sources,
                                         const std::string &hold_scope) {
  rig.Register(node_id, std::move(parameters), id, std::move(sources));
  rig.captures.at(id).hold_scope = hold_scope;
  NodeSpec leaf;
  leaf.node_instance_id = id;
  leaf.node_id = node_id;
  leaf.kind = NodeKind::kLeaf;
  rig.Root(std::move(leaf));
  return rig.Again(id);
}

/// One node "wait" with a hold scope "wait" whose held time the test sets.
/// Entered at Program time 100 s.
struct HeldNode {
  HeldNode(std::vector<KeyDeclaration> keys, const std::string &node_id, Object parameters, const std::string &scope)
      : rig(std::move(keys)) {
    rig.services.held = &held;
    action = MakeHeldLeaf(rig, node_id, std::move(parameters), "wait", {}, scope);
    context = std::make_unique<FakeContext>(rig.Context("wait"));
    context->now = ProgramAt(100);
    first = action->Enter(*context);
  }
  /// Program time `now`; the deadline wakes the node.
  LeafStep Wake(const Nanoseconds now) {
    context->now = now;
    return JudgeAct(*action, *context, DeadlineReached{now});
  }
  HeldPerScope held;
  Rig rig;
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
  LeafStep first = LeafStep::Succeeded();
};

// =========================================================================
// Owner tasks: a refused cancellation.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_refused_cancellation_reports_failure_never_interrupted
// (node simulation.reset): a stop the owner refuses to cancel is a failure,
// never an interruption; the failure keeps the owner's words; a fresh
// attempt starts clean. (The runner's exception transport is not modelled:
// the engine's refusal reply carries the same failure.)
TEST(ExecutableNodeRuntimeH14, ARefusedOwnerCancellationFailsAndAFreshAttemptStartsClean) {
  Rig rig;
  auto action = rig.Make("simulation.reset", {}, "leaf");
  auto context = rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  ASSERT_EQ(context.sent.size(), 2U);
  const LeafStep failed =
      JudgeAct(*action, context,
               RefusalFrame(context.LastRef().link, context.LastRef().request_id, "late_cancel_owner_unavailable",
                            {}, std::nullopt, "owner"));
  ASSERT_TRUE(failed.failed());
  ASSERT_TRUE(failed.failure().has_value());
  EXPECT_EQ(failed.failure()->code(), codes::kOwnerCancellationFailed);
  // The owner's refusal is the failure's typed cause, whole.
  ASSERT_NE(failed.failure()->cause(), nullptr);
  EXPECT_EQ(failed.failure()->cause()->code()->string_view(), "late_cancel_owner_unavailable");
  auto again = rig.Again("leaf");
  auto fresh = rig.Context("leaf");
  EXPECT_TRUE(again->Enter(fresh).running());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_refused_cancellation_reports_failure_never_interrupted
// (node kernel.cell_stop, the runner's second parameter row), to E4: a Stop is
// never withdrawn (node_actions.cpp ControlAction, E4 class "completes by
// itself"; ActionBase::OnEnd sends no cancel for it). The ended attempt waits
// for the Stop's own result, and a refused Stop is a failure with the owner's
// code and words, never an interruption.
TEST(ExecutableNodeRuntimeH14, AnEndedCellStopIsNeverWithdrawnAndItsRefusalFails) {
  Rig rig;
  auto action = rig.Make("kernel.cell_stop", {}, "leaf");
  auto context = rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  ASSERT_EQ(context.sent.size(), 1U);  // no cancel
  EXPECT_EQ(context.Last().command, "cell_stop");
  const LeafStep failed = JudgeAct(*action, context,
                                   RefusalFrame(context.LastRef().link, context.LastRef().request_id,
                                                "execution_owner_unavailable", {}, ErrorReason::limit_expired,
                                                "owner", "owner unreachable"));
  ASSERT_TRUE(failed.failed());
  ASSERT_TRUE(failed.failure().has_value());
  EXPECT_EQ(failed.failure()->code(), "execution_owner_unavailable");
  EXPECT_TRUE(failed.failure()->has_reason(ErrorReason::limit_expired));
  ASSERT_NE(failed.failure()->external_text(), nullptr);
  EXPECT_EQ(failed.failure()->external_text()->text()->string_view(), "owner unreachable");
}

// =========================================================================
// Comparisons by key type.
// =========================================================================

struct CompareRow {
  std::string type;
  CanonicalValue actual;
  std::string op;
  CanonicalValue value;
  std::optional<double> tolerance;
  bool matched;
};

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_value_compares_by_key_type
// (its twelve parameter rows, over int64, float64, bool and string keys):
// the comparison matches or fails the node by the key's type.
TEST(ExecutableNodeRuntimeH14, CheckValueComparesByKeyType) {
  const std::vector<CompareRow> rows{
      {"int64", Int(3), "==", Int(3), std::nullopt, true},
      {"int64", Int(3), "!=", Int(3), std::nullopt, false},
      {"int64", Int(3), "<", Int(4), std::nullopt, true},
      {"int64", Int(3), "<=", Int(3), std::nullopt, true},
      {"int64", Int(3), ">", Int(3), std::nullopt, false},
      {"int64", Int(3), ">=", Int(4), std::nullopt, false},
      {"float64", Num(0.105), "==", Num(0.1), 0.01, true},
      {"float64", Num(0.105), "==", Num(0.1), std::nullopt, false},
      {"float64", Num(0.2), "!=", Num(0.1), 0.05, true},
      {"bool", Flag(true), "!=", Flag(false), std::nullopt, true},
      {"string", Text("slot a"), "==", Text("slot a"), std::nullopt, true},
      {"string", Text("slot a"), "!=", Text("slot a"), std::nullopt, false},
  };
  for (const CompareRow &row : rows) {
    Rig rig({Key("n", row.type, KeyAccess::kReadWrite, row.actual)});
    Object parameters{{"key", Text("n")}, {"operator", Text(row.op)}, {"value", row.value}};
    if (row.tolerance.has_value())
      parameters.emplace_back("tolerance", Num(*row.tolerance));
    auto action = rig.Make("logic.check_value", std::move(parameters), "check");
    auto context = rig.Context("check");
    const LeafStep step = action->Enter(context);
    if (row.matched) {
      EXPECT_TRUE(step.succeeded()) << row.type << ' ' << row.op;
    } else {
      EXPECT_TRUE(step.failed()) << row.type << ' ' << row.op;
    }
  }
}

// =========================================================================
// Wait for value: a fresh read on every write, and a count of held time.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_reads_the_watched_key_fresh_on_every_tick:
// the watched key is read on each write; its threshold (a value source) is
// a fixed input of the attempt, resolved once, so a later write to it does
// not move the threshold.
TEST(ExecutableNodeRuntimeH14, WaitForValueReadsTheWatchedKeyFreshAndFixesItsThreshold) {
  Rig rig({Key("count", "int64"), Key("target", "int64", KeyAccess::kReadWrite, Int(3))});
  auto action = MakeHeldLeaf(rig, "logic.wait_for_value", {{"key", Text("count")}, {"operator", Text(">=")}}, "wait",
                             {FromKey("logic.wait_for_value", "value", "target", link::ProgramValueType::int64)}, "root");
  auto context = rig.Context("wait");
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running()) << (entered.failure().has_value() ? ErrorJson(*entered.failure()) : "");  // still empty
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(2), OperatorOrigin())));
  EXPECT_TRUE(rig.events.Met().empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("target", Int(10), OperatorOrigin())));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(3), OperatorOrigin())));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_count_mode_counts_held_time:
// with `timeout_while_held: count` the held time counts toward the timeout,
// so the wait times out once its Program time (held or not) reaches 2 s.
// (The runner does not tick a held node; that step has no engine counterpart.)
TEST(ExecutableNodeRuntimeH14, WaitForValueCountModeCountsHeldTime) {
  HeldNode wait({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}, "logic.wait_for_value",
                {{"key", Text("count")},
                 {"value", Int(5)},
                 {"timeout_s", Num(2.0)},
                 {"timeout_while_held", Text("count")}},
                "wait");
  ASSERT_TRUE(wait.first.running());
  wait.held.held["wait"] = ProgramAt(4, 500);  // held from 100.5 s to 105 s
  const LeafStep timed_out = wait.Wake(ProgramAt(105));
  ASSERT_TRUE(timed_out.failed());
  ASSERT_TRUE(timed_out.failure().has_value());
  EXPECT_EQ(timed_out.failure()->code(), "program_node_failed");
  EXPECT_TRUE(timed_out.failure()->has_reason(ErrorReason::wait_timed_out));
  const auto *node = timed_out.failure()->error().details_as_program_node();
  ASSERT_NE(node, nullptr);
  ASSERT_NE(node->key(), nullptr);
  EXPECT_EQ(node->key()->string_view(), "count");
  EXPECT_EQ(node->timeout_s(), std::optional<double>(2.0));
}

// =========================================================================
// Timers: held time paused or counted.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_pause_excludes_held_time_and_resumes_the_remainder
// (no mode and `pause`): 0.5 s ran before the hold; 1.5 s remain after it.
// (The runner's held-node tick at 105 s is the first Wake below.)
TEST(ExecutableNodeRuntimeH14, TimerPauseExcludesHeldTimeAndResumesTheRemainder) {
  for (const std::optional<std::string> &mode : {std::optional<std::string>(), std::optional<std::string>("pause")}) {
    Object parameters{{"duration_s", Num(2.0)}};
    if (mode.has_value())
      parameters.emplace_back("duration_while_held", Text(*mode));
    HeldNode timer({}, "timer", std::move(parameters), "wait");
    ASSERT_TRUE(timer.first.running());
    timer.held.held["wait"] = ProgramAt(4, 500);  // held from 100.5 s to 105 s
    EXPECT_TRUE(timer.Wake(ProgramAt(105)).running()) << mode.value_or("absent");
    EXPECT_TRUE(timer.Wake(ProgramAt(106, 400)).running()) << mode.value_or("absent");
    EXPECT_TRUE(timer.Wake(ProgramAt(106, 500)).succeeded()) << mode.value_or("absent");
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_count_mode_counts_held_time:
// with `duration_while_held: count` the 4.5 s held count toward the 2 s
// duration, so the timer succeeds at its next wake.
// (The runner's held-node tick before the resume has no engine counterpart.)
TEST(ExecutableNodeRuntimeH14, TimerCountModeCountsHeldTime) {
  HeldNode timer({}, "timer", {{"duration_s", Num(2.0)}, {"duration_while_held", Text("count")}}, "wait");
  ASSERT_TRUE(timer.first.running());
  timer.held.held["wait"] = ProgramAt(4, 500);  // held from 100.5 s to 105 s
  EXPECT_TRUE(timer.Wake(ProgramAt(105)).succeeded());
}

// =========================================================================
// Geometry: an offset along the chosen axes; a foreign frame costs one transform.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_offset_pose_measures_the_offset_along_the_chosen_axes_and_keeps_the_frame:
// the pose yawed 90 degrees at (0.1, 0.2, 0.3) in the cell; the offset
// (0.1, 0, 0) with a 90-degree yaw. Along the pose's own axes, and in the
// cell axes (offset frame = cell), it needs no transform; in the base axes
// (yawed 90 in the cell) it takes one frame transform, of the base axes seen
// from the cell. The output keeps the pose's frame.
// (Partial: the runner's rpy_deg output representation and the composed 180
// degree yaw are not asserted; the engine's output is xyzw.)
TEST(ExecutableNodeRuntimeH14, OffsetPoseMeasuresTheOffsetAlongTheChosenAxesAndKeepsTheFrame) {
  const double half = std::sqrt(0.5);
  const CanonicalValue yawed = PoseIn(CellFrame(), 0.1, 0.2, 0.3, Xyzw(0.0, 0.0, half, half));
  const CanonicalValue offset = Obj({{"position_m", Arr({Num(0.1), Num(0.0), Num(0.0)})},
                                     {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(90.0)})}});
  {  // local: along the pose's own axes.
    Rig rig({Key("out", "stored_pose")});
    auto action = rig.Make("geometry.offset_pose", {{"pose", yawed}, {"offset", offset}, {"output_key", Text("out")}},
                           "offset");
    auto context = rig.Context("offset");
    ASSERT_TRUE(action->Enter(context).succeeded());
    EXPECT_TRUE(context.sent.empty());
    ASSERT_TRUE(std::holds_alternative<CanonicalValue>(rig.store->Read("out")));
    const auto out = std::get<CanonicalValue>(rig.store->Read("out"));
    EXPECT_EQ(Member(out.as_object(), "frame_ref"), CellFrame());
    EXPECT_NEAR(PositionAt(out, 0), 0.1, 1e-9);
    EXPECT_NEAR(PositionAt(out, 1), 0.3, 1e-9);
    EXPECT_NEAR(PositionAt(out, 2), 0.3, 1e-9);
  }
  {  // world: the offset along the cell's axes; the pose's yaw is not used.
    Rig rig({Key("out", "stored_pose")});
    auto action = rig.Make("geometry.offset_pose",
                           {{"pose", yawed}, {"offset", offset}, {"offset_frame", CellFrame()},
                            {"output_key", Text("out")}},
                           "offset");
    auto context = rig.Context("offset");
    ASSERT_TRUE(action->Enter(context).succeeded());
    EXPECT_TRUE(context.sent.empty());
    ASSERT_TRUE(std::holds_alternative<CanonicalValue>(rig.store->Read("out")));
    const auto out = std::get<CanonicalValue>(rig.store->Read("out"));
    EXPECT_EQ(Member(out.as_object(), "frame_ref"), CellFrame());
    EXPECT_NEAR(PositionAt(out, 0), 0.2, 1e-9);
    EXPECT_NEAR(PositionAt(out, 1), 0.2, 1e-9);
    EXPECT_NEAR(PositionAt(out, 2), 0.3, 1e-9);
  }
  {  // base: the base axes are the cell's y axis; one transform of the base axes.
    Rig rig({Key("out", "stored_pose")});
    auto action = rig.Make("geometry.offset_pose",
                           {{"pose", yawed}, {"offset", offset}, {"offset_frame", BaseFrame()},
                            {"output_key", Text("out")}},
                           "offset");
    auto context = rig.Context("offset");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const CanonicalValue &query = Member(context.Last().members, "query");
    EXPECT_EQ(Member(query.as_object(), "kind"), Text("frame_transform"));
    // The frames as the query names them (the resolved MotionReference).
    EXPECT_EQ(Member(query.as_object(), "source_frame"),
              Obj({{"type", Text("component_frame")},
                   {"frame", Obj({{"component_id", Text("ur5_robot")}, {"frame_id", Text("base")}})}}));
    EXPECT_EQ(Member(query.as_object(), "target_frame"), Obj({{"type", Text("cell_frame")}}));
    const LeafStep done = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Transformed(1.0, 0.0, 0.0, half, half)));
    ASSERT_TRUE(done.succeeded());
    ASSERT_TRUE(std::holds_alternative<CanonicalValue>(rig.store->Read("out")));
    const auto out = std::get<CanonicalValue>(rig.store->Read("out"));
    EXPECT_EQ(Member(out.as_object(), "frame_ref"), CellFrame());
    EXPECT_NEAR(PositionAt(out, 0), 0.1, 1e-9);
    EXPECT_NEAR(PositionAt(out, 1), 0.3, 1e-9);
    EXPECT_NEAR(PositionAt(out, 2), 0.3, 1e-9);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
