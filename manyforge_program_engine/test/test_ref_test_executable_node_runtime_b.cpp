// S2.8: reference tests of manyforge_behavior/tests/test_executable_node_runtime.py
// (PHASE0-TEST-INVENTORY.md, area "Node semantics"), part B: timers, value
// sources and expressions, composite inputs, geometry, the scene pose query,
// the pneumatic dwell and the planning job. Each keeps its reference's
// expected result; the runner's mechanism words (ticks, the run sender, the
// read of a pushed copy, py_trees statuses) drop. Leaves run on a fake link
// answered by hand, trees in a real run on a fake link; Program time is set
// by the test; no sleep.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

/// An authored value source (a Program v5 `value_sources` entry's kind and
/// reference); its path is compiled per node kind at capture.
struct SourceSpec {
  SourceKind kind{SourceKind::kBlackboardKey};
  std::string reference;
};
using Sources = std::vector<std::pair<std::string, SourceSpec>>;

// --- Captures with value sources and hold scopes. ---

[[nodiscard]] SourceSpec FromKey(std::string key) { return SourceSpec{SourceKind::kBlackboardKey, std::move(key)}; }

[[nodiscard]] SourceSpec Expression(std::string text) {
  return SourceSpec{SourceKind::kExpression, std::move(text)};
}

[[nodiscard]] NodeSpec KindLeaf(std::string id, std::string node_id) {
  NodeSpec node;
  node.node_instance_id = std::move(id);
  node.node_id = std::move(node_id);
  node.kind = NodeKind::kLeaf;
  return node;
}

/// A key's declared type as a Program value type (nullopt for a record).
[[nodiscard]] std::optional<link::ProgramValueType> ValueTypeOf(const std::string &type) {
  for (const link::ProgramValueType value : link::EnumValuesProgramValueType()) {
    std::string name = link::EnumNameProgramValueType(value);
    if (!name.empty() && name.back() == '_')
      name.pop_back();
    if (name == type)
      return value;
  }
  return std::nullopt;
}

/// `sources` of a `node_id` node compiled as at capture (CaptureAttemptInputs):
/// each path against the kind's members, a key's declared type kept.
[[nodiscard]] std::vector<SourcedParameter> Compiled(const ValueStore &store, const std::string &node_id,
                                                     const Sources &sources) {
  const auto kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  std::vector<SourcedParameter> compiled;
  for (const auto &[path, spec] : sources) {
    const auto segments = deployment::parse_value_path(path);
    SourcedParameter source;
    source.path = path;
    if (auto target = CompileValuePath(kind, segments))
      source.target = std::move(*target);
    else
      ADD_FAILURE() << "the path " << path << " names no parameter member of " << node_id;
    source.parameter = ParameterIndex(kind, std::get<std::string>(segments.front())).value_or(0U);
    source.kind = spec.kind;
    source.reference = spec.reference;
    if (spec.kind == SourceKind::kBlackboardKey)
      if (const KeyDeclaration *key = store.program().Find(spec.reference))
        source.value_type = ValueTypeOf(key->type);
    compiled.push_back(std::move(source));
  }
  return compiled;
}

/// Registers node `id` of kind `node_id` (its authored parameters, value
/// sources and hold scope).
void Capture(Rig &rig, const std::string &node_id, CanonicalValue::Object parameters, const std::string &id,
             const Sources &sources = {}, std::string hold_scope = "root") {
  rig.Register(node_id, std::move(parameters), id, Compiled(*rig.store, node_id, sources));
  rig.captures.at(id).hold_scope = std::move(hold_scope);
}

/// The first attempt of node `id`, the factory rebuilt with every capture.
[[nodiscard]] std::unique_ptr<LeafAction> MakeLeaf(Rig &rig, const std::string &node_id,
                                                   CanonicalValue::Object parameters, const std::string &id = "n1",
                                                   const Sources &sources = {}, std::string hold_scope = "root") {
  Capture(rig, node_id, std::move(parameters), id, sources, std::move(hold_scope));
  rig.Root(KindLeaf(id, node_id));
  return rig.Again(id);
}

/// The rig's store opened on these Program values (keys, parameters and
/// value-source expressions); before any action is made.
void UseProgram(Rig &rig, std::vector<KeyDeclaration> keys, std::vector<ParameterDeclaration> parameters = {},
                std::vector<ValueSourceExpression> expressions = {}) {
  rig.store = OpenStore(Program(std::move(keys), std::move(parameters), std::move(expressions)), &rig.events,
                        &rig.frames);
  rig.services.store = rig.store.get();
}

/// Held time per hold scope; a scope it does not name is never held (the
/// run owner's answer for a node without a hold scope).
class ScopeHeld final : public HeldTimeSource {
 public:
  Nanoseconds HeldNanoseconds(const std::string_view scope) const override {
    const auto found = held.find(scope);
    return found == held.end() ? 0 : found->second;
  }
  std::map<std::string, Nanoseconds, std::less<>> held;
};

/// The hold of scope "root" measured on a run's Program clock, as the run
/// owner measures it.
class HeldOnClock final : public HeldTimeSource {
 public:
  explicit HeldOnClock(const ProgramClock &clock) : clock_(clock) {}
  void Hold() { since_ = clock_.Now(); }
  void Release() {
    total_ += clock_.Now() - *since_;
    since_.reset();
  }
  Nanoseconds HeldNanoseconds(const std::string_view scope) const override {
    if (scope != "root")
      return 0;
    return total_ + (since_.has_value() ? clock_.Now() - *since_ : 0);
  }

 private:
  const ProgramClock &clock_;
  Nanoseconds total_{0};
  std::optional<Nanoseconds> since_;
};

[[nodiscard]] bool HasMember(const CanonicalValue::Object &object, const std::string_view name) {
  for (const auto &member : object)
    if (member.first == name)
      return true;
  return false;
}

void ExpectInputDetails(const NodeFailure &failure, const link::ErrorDetailsProgramNodeInputProblem problem,
                        const std::string &path, const std::string &kind, const std::string &reference) {
  const auto *details = failure.error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->input_problem(), problem);
  ASSERT_NE(details->path(), nullptr);
  EXPECT_EQ(details->path()->value()->string_view(), path);
  ASSERT_NE(details->source_kind(), nullptr);
  EXPECT_EQ(details->source_kind()->string_view(), kind);
  ASSERT_NE(details->source_reference(), nullptr);
  EXPECT_EQ(details->source_reference()->value()->string_view(), reference);
}

// The timer's catalog entry (manyforge_behavior/resources/node_catalog.yaml
// `timer`, catalog v4): `duration_s` greater than 0 and at most 86400.
[[nodiscard]] std::shared_ptr<const CatalogParameterRules> TimerRules() {
  const CanonicalValue catalog = Obj(
      {{"api_version", Text("manyforge.node_catalog.v4")},
       {"entries",
        Arr({Obj({{"id", Text("timer")},
                  {"parameters",
                   Arr({Obj({{"id", Text("duration_s")},
                             {"required", Flag(true)},
                             {"schema", Obj({{"type", Text("float")},
                                             {"constraints", Obj({{"min_exclusive", Num(0.0)},
                                                                  {"max_inclusive", Num(86400.0)}})}})}}),
                        Obj({{"id", Text("duration_while_held")},
                             {"required", Flag(false)},
                             {"default", Text("pause")},
                             {"schema", Obj({{"type", Text("enum")},
                                             {"values", Arr({Text("count"), Text("pause")})}})}})})}})})}});
  auto read = CatalogParameterRules::FromCatalog(catalog);
  EXPECT_TRUE(std::holds_alternative<CatalogParameterRules>(read));
  return std::make_shared<const CatalogParameterRules>(std::get<CatalogParameterRules>(std::move(read)));
}

// --- A run of real node actions on a fake link. ---

class DetailObserver final : public RunObserver {
 public:
  struct Finished {
    NodeAttempt attempt;
    LeafEnd end;
    std::optional<NodeFailure> failure;
  };
  void OnLeafEntered(const NodeAttempt &attempt) override { entered.push_back(attempt); }
  void OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end, const bool,
                      const NodeFailure *failure) override {
    finished.push_back(Finished{attempt, end,
                                failure != nullptr ? std::optional<NodeFailure>(*failure) : std::nullopt});
  }
  void OnCompositeFailed(const NodeSpec &node, const NodeFailure &failure) override {
    composite_failures.emplace_back(node.node_instance_id, failure);
  }
  void OnTreeFinished(const TreeEnd end) override { tree_end = end; }

  std::vector<NodeAttempt> entered;
  std::vector<Finished> finished;
  std::vector<std::pair<std::string, NodeFailure>> composite_failures;
  std::optional<TreeEnd> tree_end;
};

struct TreeRig {
  explicit TreeRig(std::vector<KeyDeclaration> keys = {}) : rig(std::move(keys)) {}

  /// A composite whose parameter comes from key `key` at each of its attempts.
  void SourcedComposite(const std::string &id, const std::string &node_id, const std::string &parameter,
                        const std::string &key) {
    AttemptInputRequest request;
    request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
    request.node_instance_id = id;
    request.parameters = TypedParameters(node_id, {});
    request.value_sources = Compiled(*rig.store, node_id, {{parameter, FromKey(key)}});
    composites[id] = std::move(request);
  }

  void Open(NodeSpec root, const bool halted = false) {
    rig.Root(root);
    if (!composites.empty())
      resolver = std::make_unique<StoreParameterResolver>(*rig.store, *rig.services.rules, composites);
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = std::move(root);
    setup.leaves = rig.factory.get();
    setup.parameters = resolver.get();
    setup.observer = &observer;
    auto opened = engine.loop.OpenRun(std::move(setup));
    ASSERT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    run = std::get<::manyforge::program_engine::Run *>(opened);
    if (halted)
      run->SetHalted(true);
    Settle();
  }

  /// The store's RunEventSink is the run's DeliverLocal (S2.2).
  void Settle() {
    for (int round = 0; round < 8; ++round) {
      std::vector<RunEvent> events;
      events.swap(rig.events.events);
      for (auto &event : events)
        run->DeliverLocal(std::move(event));
      engine.Settle();
      if (rig.events.events.empty())
        return;
    }
  }

  void Advance(const Nanoseconds step, const int steps = 1) {
    for (int i = 0; i < steps; ++i) {
      engine.clock.Advance(step);
      Settle();
    }
  }

  void Write(const std::string &key, CanonicalValue value) {
    ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput(key, std::move(value), OperatorOrigin())));
    Settle();
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  DetailObserver observer;
  std::map<std::string, AttemptInputRequest> composites;
  std::unique_ptr<StoreParameterResolver> resolver;
  ::manyforge::program_engine::Run *run{nullptr};
};

// --- Poses. ---

[[nodiscard]] CanonicalValue CellFrame() { return Obj({{"kind", Text("cell_frame")}}); }

[[nodiscard]] CanonicalValue BaseFrame() {
  return Obj({{"kind", Text("target_frame")},
              {"frame", Obj({{"component_id", Text("ur5_robot")}, {"frame_id", Text("base")}})}});
}

// The frames as a `frame_transform` query names them: the binding's
// resolved MotionReference (shared.fbs MotionReference, as JSON).
[[nodiscard]] CanonicalValue CellFrameSent() { return Obj({{"type", Text("cell_frame")}}); }
[[nodiscard]] CanonicalValue BaseFrameSent() {
  return Obj({{"type", Text("component_frame")},
              {"frame", Obj({{"component_id", Text("ur5_robot")}, {"frame_id", Text("base")}})}});
}

[[nodiscard]] CanonicalValue Xyzw(const double x, const double y, const double z, const double w) {
  return Obj({{"xyzw", Arr({Num(x), Num(y), Num(z), Num(w)})}});
}

[[nodiscard]] CanonicalValue YawDeg(const double degrees) {
  return Obj({{"rpy_deg", Arr({Num(0.0), Num(0.0), Num(degrees)})}});
}

[[nodiscard]] CanonicalValue PoseIn(const CanonicalValue &frame, const double x, const double y, const double z,
                                    const CanonicalValue &orientation = Xyzw(0.0, 0.0, 0.0, 1.0)) {
  return Obj({{"frame_ref", frame}, {"position_m", Arr({Num(x), Num(y), Num(z)})}, {"orientation", orientation}});
}

/// A frame transform's answer (`query_target`, kind `frame_transform`) to
/// the query `context` sent last: its frames echoed, the members the engine
/// reads set, the rest completed (FrameTransformTargetObservation).
[[nodiscard]] CanonicalValue::Object Transformed(const FakeContext &context, const double x, const double y,
                                                 const double z, const double qz = 0.0, const double qw = 1.0) {
  const auto &query = Member(context.Last().members, "query").as_object();
  return {{"target_observation",
           Obj({{"kind", Text("frame_transform")},
                {"source_frame", Member(query, "source_frame")},
                {"target_frame", Member(query, "target_frame")},
                {"value", Obj({{"position_m", Obj({{"x_m", Num(x)}, {"y_m", Num(y)}, {"z_m", Num(z)}})},
                               {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(qz)},
                                                    {"w", Num(qw)}})}})}})}};
}

[[nodiscard]] const CanonicalValue::Object &Query(const FakeContext &context) {
  return Member(context.Last().members, "query").as_object();
}

[[nodiscard]] double PositionAt(const CanonicalValue &pose, const std::size_t axis) {
  return Member(pose.as_object(), "position_m").as_array()[axis].as_number();
}

// =========================================================================
// Timers.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_delays_for_its_duration_of_program_time_and_succeeds
TEST(RefTimer, TimerDelaysForItsDurationOfProgramTimeAndSucceeds) {
  Rig rig;
  auto action = MakeLeaf(rig, "timer", {{"duration_s", Num(2.0)}});
  auto context = rig.Context();
  const LeafStep waiting = action->Enter(context);
  ASSERT_TRUE(waiting.running());
  EXPECT_EQ(*waiting.wait()->deadline(), 2 * kSecond);
  context.now = 1900 * kMillisecond;
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  context.now = 2 * kSecond;
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).succeeded());
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_kept_running_by_continue_policy_keeps_counting
// (modes absent, pause and count): a timer whose policy is continue has no
// hold scope; a Stop selection covering it holds nothing it counts.
TEST(RefTimer, TimerKeptRunningByContinuePolicyKeepsCounting) {
  for (const std::optional<std::string> &mode :
       {std::optional<std::string>(), std::optional<std::string>("pause"), std::optional<std::string>("count")}) {
    Rig rig;
    ScopeHeld held;
    rig.services.held = &held;
    CanonicalValue::Object parameters{{"duration_s", Num(2.0)}};
    if (mode.has_value())
      parameters.emplace_back("duration_while_held", Text(*mode));
    auto action = MakeLeaf(rig, "timer", std::move(parameters), "wait", {}, /*hold_scope=*/"");
    auto context = rig.Context("wait");
    ASSERT_TRUE(action->Enter(context).running());
    // From 0.5 s the Stop selection covers the root and the timer; only a
    // hold scope is ever held, and the timer has none.
    context.now = 1900 * kMillisecond;
    held.held["root"] = 1400 * kMillisecond;
    EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
    context.now = 2 * kSecond;
    EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).succeeded()) << mode.value_or("absent");
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_frozen_program_time_never_counts_and_the_attempt_continues
// (timer and logic.wait_for_value, held time counted): a Halt freezes the
// run's Program clock; the attempt keeps going and only unfrozen time counts.
TEST(RefTimer, FrozenProgramTimeNeverCountsAndTheAttemptContinues) {
  for (const std::string node_id : {"timer", "logic.wait_for_value"}) {
    FakeClock clock;
    ProgramClock program(clock);
    Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
    ScopeHeld held;
    rig.services.held = &held;
    CanonicalValue::Object parameters =
        node_id == "timer"
            ? CanonicalValue::Object{{"duration_s", Num(2.0)}, {"duration_while_held", Text("count")}}
            : CanonicalValue::Object{{"key", Text("count")},
                                     {"value", Int(5)},
                                     {"timeout_s", Num(2.0)},
                                     {"timeout_while_held", Text("count")}};
    auto action = MakeLeaf(rig, node_id, std::move(parameters), "wait", {}, /*hold_scope=*/"");
    auto context = rig.Context("wait");
    context.now = program.Now();
    ASSERT_TRUE(action->Enter(context).running());
    clock.Advance(kSecond);
    program.Freeze();
    clock.Advance(399 * kSecond);
    program.Resume();
    clock.Advance(900 * kMillisecond);
    context.now = program.Now();
    EXPECT_EQ(context.now, 1900 * kMillisecond);
    EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running()) << node_id;
    EXPECT_EQ(rig.attempts, 1U);  // the same attempt continues
    clock.Advance(100 * kMillisecond);
    context.now = program.Now();
    const LeafStep ended = JudgeAct(*action, context, DeadlineReached{context.now});
    if (node_id == "timer") {
      EXPECT_TRUE(ended.succeeded());
    } else {
      ASSERT_TRUE(ended.failed());
      EXPECT_EQ(ended.failure()->code(), codes::kProgramNodeFailed);
      EXPECT_EQ(ended.failure()->reason(), std::optional<ErrorReason>(ErrorReason::wait_timed_out));
      const auto *timeout = ended.failure()->error().details_as_program_node();
      ASSERT_NE(timeout, nullptr);
      ASSERT_NE(timeout->key(), nullptr);
      EXPECT_EQ(timeout->key()->string_view(), "count");
    }
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_hold_spanning_frozen_program_time_is_not_subtracted_twice
TEST(RefTimer, AHoldSpanningFrozenProgramTimeIsNotSubtractedTwice) {
  FakeClock clock;
  ProgramClock program(clock);
  HeldOnClock held(program);
  Rig rig;
  rig.services.held = &held;
  auto action = MakeLeaf(rig, "timer", {{"duration_s", Num(2.0)}}, "wait");
  auto context = rig.Context("wait");
  context.now = program.Now();
  ASSERT_TRUE(action->Enter(context).running());
  clock.Advance(kSecond / 2);
  held.Hold();  // operator Stop holds the timer
  clock.Advance(kSecond / 2);
  program.Freeze();  // Halt while held
  clock.Advance(9 * kSecond);
  program.Resume();  // Execute
  clock.Advance(kSecond);
  held.Release();  // Resume Motion
  // Program time ran 0.5 s before the hold; 1.5 s remain from the release.
  clock.Advance(1400 * kMillisecond);
  context.now = program.Now();
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  clock.Advance(100 * kMillisecond);
  context.now = program.Now();
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).succeeded());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_duration_comes_from_its_value_source_once_per_attempt
TEST(RefTimer, TimerDurationComesFromItsValueSourceOncePerAttempt) {
  Rig rig({Key("delay", "float64", KeyAccess::kReadWrite, Num(2.0))});
  auto action = MakeLeaf(rig, "timer", {}, "delay", {{"duration_s", FromKey("delay")}});
  auto context = rig.Context("delay");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("delay", Num(100.0), OperatorOrigin())));
  context.now = 1900 * kMillisecond;  // the running attempt keeps 2 s
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  context.now = 2 * kSecond;
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).succeeded());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_with_a_missing_or_invalid_sourced_duration_fails_by_name
// (no value, 0.0, 86401.0): the timer fails before its wait starts, naming
// the input. The run's failure origin is the run status builder's (S2.7).
TEST(RefTimer, TimerWithAMissingOrInvalidSourcedDurationFailsByName) {
  const auto rules = TimerRules();
  for (const std::optional<double> initial :
       {std::optional<double>(), std::optional<double>(0.0), std::optional<double>(86401.0)}) {
    Rig rig({Key("delay", "float64", KeyAccess::kReadWrite,
                 initial.has_value() ? std::optional<CanonicalValue>(Num(*initial)) : std::nullopt)});
    rig.services.rules = rules.get();
    auto action = MakeLeaf(rig, "timer", {}, "delay", {{"duration_s", FromKey("delay")}});
    auto context = rig.Context("delay");
    const LeafStep failed = action->Enter(context);
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), codes::kNodeInputUnavailable);
    const auto problem = initial.has_value() ? link::ErrorDetailsProgramNodeInputProblem::invalid
                                             : link::ErrorDetailsProgramNodeInputProblem::missing;
    ExpectInputDetails(*failed.failure(), problem, "duration_s", "blackboard_key", "delay");
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_input_failure_counts_as_a_failure_for_an_enclosing_retry
// Retry counts an input failure like any child failure; each new child
// attempt resolves its inputs again.
TEST(RefTimer, TimerInputFailureCountsAsAFailureForAnEnclosingRetry) {
  const auto rules = TimerRules();
  TreeRig tree({Key("delay", "float64"), Key("tries", "int64", KeyAccess::kReadWrite, Int(0))});
  tree.rig.services.rules = rules.get();
  Capture(tree.rig, "timer", {}, "delay", {{"duration_s", FromKey("delay")}});
  tree.Open(Retry("again", 3, KindLeaf("delay", "timer")));
  // First attempt: `delay` has no value, so the timer fails before waiting.
  ASSERT_EQ(tree.observer.finished.size(), 1U);
  ASSERT_TRUE(tree.observer.finished[0].failure.has_value());
  EXPECT_EQ(tree.observer.finished[0].failure->code(), codes::kNodeInputUnavailable);
  EXPECT_EQ(tree.observer.finished[0].failure->error().details_as_program_node()->input_problem(),
            link::ErrorDetailsProgramNodeInputProblem::missing);
  // Second attempt: an out-of-schema value is invalid, counted again.
  tree.Write("delay", Num(0.0));
  tree.Advance(kDefaultMinimumBackgroundCycle);
  ASSERT_EQ(tree.observer.finished.size(), 2U);
  ASSERT_TRUE(tree.observer.finished[1].failure.has_value());
  EXPECT_EQ(tree.observer.finished[1].failure->error().details_as_program_node()->input_problem(),
            link::ErrorDetailsProgramNodeInputProblem::invalid);
  // Third attempt resolves the fixed value and waits for it.
  tree.Write("delay", Num(1.0));
  tree.Advance(kDefaultMinimumBackgroundCycle);
  EXPECT_EQ(tree.observer.entered.size(), 3U);
  EXPECT_EQ(tree.observer.finished.size(), 2U);
  EXPECT_FALSE(tree.run->tree_end().has_value());
  tree.Advance(kSecond);
  ASSERT_EQ(tree.observer.finished.size(), 3U);
  EXPECT_EQ(tree.observer.finished[2].end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_timer_input_failure_exhausts_an_enclosing_retry_by_name
TEST(RefTimer, TimerInputFailureExhaustsAnEnclosingRetryByName) {
  const auto rules = TimerRules();
  TreeRig tree({Key("delay", "float64")});
  tree.rig.services.rules = rules.get();
  Capture(tree.rig, "timer", {}, "delay", {{"duration_s", FromKey("delay")}});
  tree.Open(Retry("again", 2, KindLeaf("delay", "timer")));
  EXPECT_FALSE(tree.run->tree_end().has_value());
  tree.Advance(kDefaultMinimumBackgroundCycle);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
  ASSERT_EQ(tree.observer.finished.size(), 2U);
  // The exhausted retry presents the timer's own input failure.
  const auto &last = tree.observer.finished.back();
  EXPECT_EQ(last.attempt.node_instance_id, "delay");
  ASSERT_TRUE(last.failure.has_value());
  EXPECT_EQ(last.failure->code(), codes::kNodeInputUnavailable);
  ExpectInputDetails(*last.failure, link::ErrorDetailsProgramNodeInputProblem::missing, "duration_s",
                     "blackboard_key", "delay");
  EXPECT_TRUE(tree.observer.composite_failures.empty());
}

// =========================================================================
// Input failures name their problem, path and source.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_input_failures_name_the_problem_path_and_source
// (its four parameter rows). The run's attribution of the node's details is
// the run status builder's (S2.7).
TEST(RefInputs, InputFailuresNameTheProblemPathAndSource) {
  struct Row {
    std::vector<KeyDeclaration> keys;
    SourceSpec source;
    std::optional<std::string> expression;
    std::string reason;
    link::ErrorDetailsProgramNodeInputProblem problem;
    std::string kind;
    std::string reference;
  };
  const std::vector<Row> rows{
      {{Key("count", "float64")}, FromKey("count"), std::nullopt, std::string(codes::kNodeInputUnavailable),
       link::ErrorDetailsProgramNodeInputProblem::missing, "blackboard_key", "count"},
      {{Key("count", "float64")}, Expression("key.count + 1.0"), "key.count + 1.0",
       std::string(codes::kExpressionEvaluationFailed), link::ErrorDetailsProgramNodeInputProblem::missing,
       "expression", "key.count + 1.0"},
      {{Key("count", "float64", KeyAccess::kReadWrite, Num(0.0))}, Expression("10.0 / key.count"),
       "10.0 / key.count", std::string(codes::kExpressionEvaluationFailed),
       link::ErrorDetailsProgramNodeInputProblem::invalid, "expression", "10.0 / key.count"},
      {{Key("divisor", "float64", KeyAccess::kReadWrite, Num(0.0)), Computed("ratio", "float64", "10.0 / key.divisor")},
       FromKey("ratio"), std::nullopt, std::string(codes::kExpressionEvaluationFailed),
       link::ErrorDetailsProgramNodeInputProblem::invalid, "blackboard_key", "ratio"},
  };
  for (const Row &row : rows) {
    Rig rig;
    std::vector<KeyDeclaration> keys = row.keys;
    keys.push_back(Key("out", "float64", KeyAccess::kReadWrite, Num(0.0)));
    std::vector<ValueSourceExpression> expressions;
    if (row.expression.has_value())
      expressions.push_back(ValueSourceExpression{"set_out", "value", *row.expression, expr::ValueKind::kFloat64});
    UseProgram(rig, std::move(keys), {}, std::move(expressions));
    auto action = MakeLeaf(rig, "logic.set_value", {{"key", Text("out")}, {"value", Num(0.0)}}, "set_out",
                           {{"value", row.source}});
    auto context = rig.Context("set_out");
    const LeafStep failed = action->Enter(context);
    ASSERT_TRUE(failed.failed()) << row.reference;
    EXPECT_EQ(failed.failure()->code(), row.reason);
    ExpectInputDetails(*failed.failure(), row.problem, "value", row.kind, row.reference);
    // The node's own work never started: nothing was written.
    EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("out")), Num(0.0));
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_missing_authored_or_read_key_names_the_reading_parameter
TEST(RefInputs, AMissingAuthoredOrReadKeyNamesTheReadingParameter) {
  Rig rig({Key("count", "int64")});
  auto action = MakeLeaf(rig, "logic.check_value",
                         {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(1)}}, "check");
  auto context = rig.Context("check");
  const LeafStep failed = action->Enter(context);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), codes::kNodeInputUnavailable);
  ExpectInputDetails(*failed.failure(), link::ErrorDetailsProgramNodeInputProblem::missing, "key", "blackboard_key",
                     "count");
}

// =========================================================================
// Composite parameters from value sources.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_control_flow_input_failure_names_its_parameter_and_source
TEST(RefCompositeInputs, ControlFlowInputFailureNamesItsParameterAndSource) {
  TreeRig tree({Key("count", "int64", KeyAccess::kReadWrite, Int(0)),
                Key("done", "int64", KeyAccess::kReadWrite, Int(0))});
  Capture(tree.rig, "logic.set_value", {{"key", Text("done")}, {"value", Int(1)}}, "mark");
  tree.SourcedComposite("loop", "repeat", "num_cycles", "count");
  tree.Open(Composite("loop", NodeKind::kRepeat, {KindLeaf("mark", "logic.set_value")}));
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
  ASSERT_EQ(tree.observer.composite_failures.size(), 1U);
  EXPECT_EQ(tree.observer.composite_failures[0].first, "loop");
  const NodeFailure &failure = tree.observer.composite_failures[0].second;
  EXPECT_EQ(failure.code(), codes::kNodeInputUnavailable);
  ExpectInputDetails(failure, link::ErrorDetailsProgramNodeInputProblem::invalid, "num_cycles", "blackboard_key",
                     "count");
  EXPECT_TRUE(tree.observer.entered.empty());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_repeat_count_comes_from_its_value_source_once_per_attempt
TEST(RefCompositeInputs, RepeatCountComesFromItsValueSourceOncePerAttempt) {
  TreeRig tree({Key("cycles", "int64", KeyAccess::kReadWrite, Int(3)),
                Key("done", "int64", KeyAccess::kReadWrite, Int(0))});
  Capture(tree.rig, "logic.set_value", {{"key", Text("done")}}, "mark", {{"value", FromKey("cycles")}});
  tree.SourcedComposite("loop", "repeat", "num_cycles", "cycles");
  tree.Open(Composite("loop", NodeKind::kRepeat, {KindLeaf("mark", "logic.set_value")}));
  tree.Write("cycles", Int(1'000'000));  // the running attempt keeps 3
  tree.Advance(kDefaultMinimumBackgroundCycle, 5);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.observer.entered.size(), 3U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_retry_count_comes_from_its_value_source
TEST(RefCompositeInputs, RetryCountComesFromItsValueSource) {
  TreeRig tree({Key("attempts", "int64", KeyAccess::kReadWrite, Int(3))});
  Capture(tree.rig, "logic.check_condition", {{"condition", Flag(false)}}, "check");
  tree.SourcedComposite("loop", "retry", "num_attempts", "attempts");
  tree.Open(Composite("loop", NodeKind::kRetry, {KindLeaf("check", "logic.check_condition")}));
  tree.Advance(kDefaultMinimumBackgroundCycle, 5);
  EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(tree.observer.entered.size(), 3U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_missing_or_invalid_sourced_count_fails_by_name_never_unlimited
// (repeat and retry; no value, 0, -2, 1,000,001).
TEST(RefCompositeInputs, MissingOrInvalidSourcedCountFailsByNameNeverUnlimited) {
  for (const NodeKind kind : {NodeKind::kRepeat, NodeKind::kRetry}) {
    for (const std::optional<std::int64_t> initial :
         {std::optional<std::int64_t>(), std::optional<std::int64_t>(0), std::optional<std::int64_t>(-2),
          std::optional<std::int64_t>(1'000'001)}) {
      TreeRig tree({Key("count", "int64", KeyAccess::kReadWrite,
                        initial.has_value() ? std::optional<CanonicalValue>(Int(*initial)) : std::nullopt),
                    Key("done", "int64", KeyAccess::kReadWrite, Int(0))});
      Capture(tree.rig, "logic.set_value", {{"key", Text("done")}, {"value", Int(1)}}, "mark");
      const bool repeat = kind == NodeKind::kRepeat;
      tree.SourcedComposite("loop", repeat ? "repeat" : "retry", repeat ? "num_cycles" : "num_attempts", "count");
      tree.Open(Composite("loop", kind, {KindLeaf("mark", "logic.set_value")}));
      EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
      ASSERT_EQ(tree.observer.composite_failures.size(), 1U);
      const NodeFailure &failure = tree.observer.composite_failures[0].second;
      EXPECT_EQ(failure.code(), codes::kNodeInputUnavailable);
      const auto *count = failure.error().details_as_program_node();
      ASSERT_NE(count, nullptr);
      ASSERT_NE(count->path(), nullptr);
      EXPECT_EQ(count->path()->value()->string_view(), repeat ? "num_cycles" : "num_attempts");
      ASSERT_NE(count->source_kind(), nullptr);
      EXPECT_EQ(count->source_kind()->string_view(), "blackboard_key");
      // The child never ran: the failed attempt had no count at all.
      EXPECT_TRUE(tree.observer.entered.empty());
      EXPECT_EQ(std::get<CanonicalValue>(tree.rig.store->Read("done")), Int(0));
    }
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_parallel_success_policy_comes_from_its_value_source
// (one: success; all: still running behind the unmatched wait).
TEST(RefCompositeInputs, ParallelSuccessPolicyComesFromItsValueSource) {
  for (const std::string policy : {"one", "all"}) {
    TreeRig tree({Key("policy", "string", KeyAccess::kReadWrite, Text(policy)),
                  Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
    Capture(tree.rig, "logic.check_condition", {{"condition", Flag(true)}}, "check");
    Capture(tree.rig, "logic.wait_for_value", {{"key", Text("count")}, {"value", Int(1)}}, "wait");
    tree.SourcedComposite("together", "parallel", "success_policy", "policy");
    tree.Open(Composite("together", NodeKind::kParallel,
                        {KindLeaf("check", "logic.check_condition"), KindLeaf("wait", "logic.wait_for_value")}));
    if (policy == "one") {
      EXPECT_EQ(tree.run->tree_end(), TreeEnd::kSucceeded);
    }
    else
      EXPECT_FALSE(tree.run->tree_end().has_value());
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_parallel_missing_or_invalid_sourced_policy_fails_by_name
TEST(RefCompositeInputs, ParallelMissingOrInvalidSourcedPolicyFailsByName) {
  for (const std::optional<std::string> &initial :
       {std::optional<std::string>(), std::optional<std::string>("some")}) {
    TreeRig tree({Key("policy", "string", KeyAccess::kReadWrite,
                      initial.has_value() ? std::optional<CanonicalValue>(Text(*initial)) : std::nullopt),
                  Key("done", "int64", KeyAccess::kReadWrite, Int(0))});
    Capture(tree.rig, "logic.set_value", {{"key", Text("done")}, {"value", Int(1)}}, "mark");
    tree.SourcedComposite("together", "parallel", "success_policy", "policy");
    tree.Open(Composite("together", NodeKind::kParallel, {KindLeaf("mark", "logic.set_value")}));
    EXPECT_EQ(tree.run->tree_end(), TreeEnd::kFailed);
    ASSERT_EQ(tree.observer.composite_failures.size(), 1U);
    EXPECT_EQ(tree.observer.composite_failures[0].second.code(), codes::kNodeInputUnavailable);
    EXPECT_EQ(std::get<CanonicalValue>(tree.rig.store->Read("done")), Int(0));
  }
}

// =========================================================================
// Geometry.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_offset_pose_across_frames_fails_by_name_without_a_transform_owner
// The transform is the frames element's one request; its typed refusal is
// the node's failure, and nothing is written. The pose's own axes need no
// transform, whatever its frame.
TEST(RefGeometry, OffsetPoseAcrossFramesFailsByNameWithoutATransformOwner) {
  const CanonicalValue offset =
      Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})}, {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})}});
  for (const std::string code : {"frame_transform_unavailable", "program_reference_robot_not_local"}) {
    Rig rig({Key("out", "stored_pose")});
    auto action = MakeLeaf(rig, "geometry.offset_pose",
                           {{"pose", PoseIn(BaseFrame(), 0.4, 0.0, 0.2)},
                            {"offset", offset},
                            {"offset_frame", CellFrame()},
                            {"output_key", Text("out")}},
                           "offset");
    auto context = rig.Context("offset");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(Member(Query(context), "kind"), Text("frame_transform"));
    const LeafStep failed = JudgeAct(*action, context, RefusalOf(context.LastRef(), code));
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), code);
    EXPECT_TRUE(std::holds_alternative<ReadFailure>(rig.store->Read("out")));
  }
  Rig rig({Key("out", "stored_pose")});
  auto action = MakeLeaf(rig, "geometry.offset_pose",
                         {{"pose", PoseIn(BaseFrame(), 0.4, 0.0, 0.2)}, {"offset", offset}, {"output_key", Text("out")}},
                         "offset");
  auto context = rig.Context("offset");
  ASSERT_TRUE(action->Enter(context).succeeded());
  EXPECT_TRUE(context.sent.empty());
  const auto out = std::get<CanonicalValue>(rig.store->Read("out"));
  EXPECT_EQ(Member(out.as_object(), "frame_ref"), BaseFrame());
  EXPECT_NEAR(PositionAt(out, 0), 0.4, 1e-12);
  EXPECT_NEAR(PositionAt(out, 1), 0.0, 1e-12);
  EXPECT_NEAR(PositionAt(out, 2), 0.3, 1e-12);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_pose_bounds_is_an_axis_aligned_box_in_one_frame
// (its four parameter rows).
TEST(RefGeometry, CheckPoseBoundsIsAnAxisAlignedBoxInOneFrame) {
  struct Row {
    double x, y, z;
    bool inclusive;
    bool inside;
  };
  for (const Row &row : {Row{0.5, 0.5, 0.5, true, true}, Row{1.0, 0.0, 0.5, true, true},
                         Row{1.0, 0.0, 0.5, false, false}, Row{1.01, 0.5, 0.5, true, false}}) {
    Rig rig({Key("part", "stored_pose", KeyAccess::kReadWrite, PoseIn(CellFrame(), row.x, row.y, row.z))});
    auto action = MakeLeaf(rig, "geometry.check_pose_bounds",
                           {{"frame_ref", CellFrame()},
                            {"min_position_m", Arr({Num(0.0), Num(0.0), Num(0.0)})},
                            {"max_position_m", Arr({Num(1.0), Num(1.0), Num(1.0)})},
                            {"inclusive", Flag(row.inclusive)}},
                           "bounds", {{"pose", FromKey("part")}});
    auto context = rig.Context("bounds");
    const LeafStep decided = action->Enter(context);
    EXPECT_EQ(decided.succeeded(), row.inside) << row.x;
    EXPECT_EQ(decided.failed(), !row.inside) << row.x;
    EXPECT_TRUE(context.sent.empty());
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_pose_bounds_expresses_the_pose_in_the_box_frame
// A base-framed point (x, 0, 0.2) is (1, x, 0.2) in the cell: one transform
// of the pose into the box's frame, then the comparison.
TEST(RefGeometry, CheckPoseBoundsExpressesThePoseInTheBoxFrame) {
  for (const auto &[base_x, inside] : {std::pair{0.25, true}, std::pair{0.75, false}}) {
    Rig rig({Key("part", "stored_pose", KeyAccess::kReadWrite, PoseIn(BaseFrame(), base_x, 0.0, 0.2))});
    auto action = MakeLeaf(rig, "geometry.check_pose_bounds",
                           {{"frame_ref", CellFrame()},
                            {"min_position_m", Arr({Num(0.9), Num(0.0), Num(0.0)})},
                            {"max_position_m", Arr({Num(1.1), Num(0.5), Num(1.0)})}},
                           "bounds", {{"pose", FromKey("part")}});
    auto context = rig.Context("bounds");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(Member(Query(context), "source_frame"), BaseFrameSent());
    EXPECT_EQ(Member(Query(context), "target_frame"), CellFrameSent());
    const LeafStep decided = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Transformed(context, 1.0, base_x, 0.2)));
    EXPECT_EQ(decided.succeeded(), inside) << base_x;
    EXPECT_EQ(decided.failed(), !inside) << base_x;
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_pose_distance_expresses_pose_b_in_pose_a_frame
TEST(RefGeometry, CheckPoseDistanceExpressesPoseBInPoseAFrame) {
  const double half = std::sqrt(0.5);
  const auto distance = [](const CanonicalValue &a, const CanonicalValue &b, Rig &rig) {
    UseProgram(rig, {Key("a", "stored_pose", KeyAccess::kReadWrite, a), Key("b", "stored_pose", KeyAccess::kReadWrite, b)});
    return MakeLeaf(rig, "geometry.check_pose_distance",
                    {{"pose_key_a", Text("a")},
                     {"pose_key_b", Text("b")},
                     {"translation_threshold_m", Num(0.001)},
                     {"rotation_threshold_rad", Num(0.001)}},
                    "near");
  };
  const CanonicalValue yawed = PoseIn(CellFrame(), 0.4, 0.0, 0.2, YawDeg(90.0));
  {
    Rig rig;
    auto action = distance(yawed, PoseIn(CellFrame(), 0.4, 0.0, 0.2, Xyzw(0.0, 0.0, half, half)), rig);
    auto context = rig.Context("near");
    EXPECT_TRUE(action->Enter(context).succeeded());
    EXPECT_TRUE(context.sent.empty());
  }
  {
    Rig rig;
    auto action = distance(yawed, PoseIn(CellFrame(), 0.4, 0.0, 0.2), rig);
    auto context = rig.Context("near");
    EXPECT_TRUE(action->Enter(context).failed());
  }
  {
    // The base origin, unrotated in the base, is (1, 0, 0) yawed 90 deg in the cell.
    Rig rig;
    const CanonicalValue origin = PoseIn(BaseFrame(), 0.0, 0.0, 0.0);
    auto action = distance(PoseIn(CellFrame(), 1.0, 0.0, 0.0, YawDeg(90.0)), origin, rig);
    auto context = rig.Context("near");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(Member(Query(context), "source_frame"), BaseFrameSent());
    EXPECT_EQ(Member(Query(context), "target_frame"), CellFrameSent());
    const auto &pose = Member(Query(context), "pose").as_object();
    EXPECT_EQ(Member(Member(pose, "position_m").as_object(), "x_m"), Num(0.0));
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Transformed(context, 1.0, 0.0, 0.0, half, half))).succeeded());
  }
  {
    // Equal coordinates in different frames are different places.
    Rig rig;
    auto action = distance(PoseIn(CellFrame(), 0.4, 0.0, 0.2), PoseIn(BaseFrame(), 0.4, 0.0, 0.2), rig);
    auto context = rig.Context("near");
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Transformed(context, 1.0, 0.4, 0.2, half, half))).failed());
  }
}

// =========================================================================
// Scene object pose.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_get_object_pose_in_another_frame_is_one_owner_transform
// One owner request (the `frames` element's `frame_transform` of the object's
// own frame, executable_node_resolver.py:399-440), no scene transaction; the
// owner's pose in that frame is written to the key.
TEST(RefSceneQuery, GetObjectPoseInAnotherFrameIsOneOwnerTransform) {
  Rig rig({Key("part_pose", "stored_pose")});
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("table")}, {"frame", BaseFrame()}, {"output_key", Text("part_pose")}},
                         "read_table");
  auto context = rig.Context("read_table");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.LastRef().link, LinkId::kExecutionHost);
  EXPECT_EQ(Member(context.Last().element, "kind"), Text("frames"));
  EXPECT_EQ(context.Last().command, "query_target");
  const auto &query = Member(context.Last().members, "query").as_object();
  EXPECT_EQ(Member(query, "kind"), Text("frame_transform"));
  EXPECT_EQ(Member(query, "source_frame"),
            Obj({{"type", Text("scene_resource")}, {"scene_resource_id", Text("table")}}));
  EXPECT_EQ(Member(query, "target_frame"), BaseFrameSent());
  const CanonicalValue in_base = PoseIn(BaseFrame(), 0.0, 1.0, 0.5);
  ASSERT_TRUE(
      JudgeAct(
          *action,
              context,
              CompleteResultOf(context, context.LastRef(), Transformed(context, 0.0, 1.0, 0.5)))
          .succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_pose")), in_base);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_get_object_pose_writes_the_scene_port_pose_to_a_pose_key
TEST(RefSceneQuery, GetObjectPoseWritesTheScenePortPoseToAPoseKey) {
  Rig rig({Key("part_pose", "stored_pose")});
  auto action = rig.Make("scene.get_object_pose",
                         {{"scene_resource_id", Text("table")}, {"output_key", Text("part_pose")}}, "read_table");
  auto context = rig.Context("read_table");
  const CanonicalValue projection =
      Obj({{"retained_bundle_id", Text("bundle-1")},
           {"graph_revision", Text("graph-1")},
           {"scene_revision",
            Obj({{"content_hash", Text("sha256:scene")}, {"revision_id", Int(1)}, {"scene_id", Text("scene-1")}})}});
  context.Keep(SceneRevisionFactKey(), "scene_revision", {},
               CompletedFactValue(LinkId::kManager, "scene_revision", {{"projection_revision", projection}}),
               LinkId::kManager);
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "scene_pose_query");
  EXPECT_EQ(Member(context.Last().members, "expected_projection_revision"), projection);
  EXPECT_EQ(Member(context.Last().members, "scene_resource_ids"), Arr({Text("table")}));
  EXPECT_FALSE(HasMember(context.Last().members, "frame"));
  const CanonicalValue in_cell = PoseIn(CellFrame(), 0.4, 0.0, 0.2);
  ASSERT_TRUE(
      JudgeAct(
          *action,
              context,
              // The answer's arm is the request's own (l2.fbs L2Result
              // scene_scene_pose_query; the support's AnswerArm strips
              // `_query`, an L1 rule).
              CompleteResultFrame(context.LastRef().link, context.LastRef().request_id, context.Last().arm,
                       {{"poses",
                         Arr({Obj({{"pose_in_cell",
                                    Obj({{"orientation_xyzw", Arr({Num(0.0), Num(0.0), Num(0.0), Num(1.0)})},
                                         {"position_m", Obj({{"x", Num(0.4)}, {"y", Num(0.0)}, {"z", Num(0.2)}})}})},
                                   {"scene_resource_id", Text("table")}})})},
                        {"projection_revision", projection}}))
          .succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part_pose")), in_cell);
}

// =========================================================================
// Expressions and computed keys.
// =========================================================================

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_field_expressions_and_computed_keys_resolve_from_one_snapshot
TEST(RefExpressions, FieldExpressionsAndComputedKeysResolveFromOneSnapshot) {
  const CanonicalValue offset =
      Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})}, {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})}});
  Rig rig;
  UseProgram(rig,
             {Key("index", "int64", KeyAccess::kReadWrite, Int(2)), Key("out", "stored_pose"),
              Computed("lift", "float64", "key.index * param.pitch"), Computed("lift_mm", "float64", "key.lift * 1000")},
             {ParameterDeclaration{"pitch", "float64", Num(0.05)}},
             {ValueSourceExpression{"offset", "offset.position_m[2]", "key.lift + 0.01", expr::ValueKind::kFloat64}});
  EXPECT_NEAR(std::get<CanonicalValue>(rig.store->Read("lift")).as_number(), 0.1, 1e-12);
  EXPECT_NEAR(std::get<CanonicalValue>(rig.store->Read("lift_mm")).as_number(), 100.0, 1e-9);
  EXPECT_EQ(rig.store->Record("lift"), nullptr);  // computed keys are never stored
  auto action = MakeLeaf(rig, "geometry.offset_pose",
                         {{"pose", PoseIn(CellFrame(), 0.4, 0.2, 0.3)}, {"offset", offset}, {"output_key", Text("out")}},
                         "offset",
                         {{"offset.position_m[2]", Expression("key.lift + 0.01")}, {"pose.position_m[0]", FromKey("lift")}});
  auto context = rig.Context("offset");
  ASSERT_TRUE(action->Enter(context).succeeded());
  const auto out = std::get<CanonicalValue>(rig.store->Read("out"));
  EXPECT_NEAR(PositionAt(out, 0), 0.1, 1e-12);
  EXPECT_NEAR(PositionAt(out, 1), 0.2, 1e-12);
  EXPECT_NEAR(PositionAt(out, 2), 0.3 + 0.11, 1e-12);
  // The literal is untouched in the capture.
  EXPECT_EQ(Member(params::ToCanonicalValue(rig.captures.at("offset").inputs.parameters).as_object(), "offset"), offset);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_condition_succeeds_only_while_its_condition_is_true
// (its four parameter rows).
TEST(RefExpressions, CheckConditionSucceedsOnlyWhileItsConditionIsTrue) {
  struct Row {
    std::optional<bool> literal;
    std::optional<std::string> expression;
    bool succeeds;
  };
  for (const Row &row : {Row{true, std::nullopt, true}, Row{false, std::nullopt, false},
                         Row{std::nullopt, "key.index > 1", true}, Row{std::nullopt, "!(key.index > 1)", false}}) {
    Rig rig;
    std::vector<ValueSourceExpression> expressions;
    Sources sources;
    CanonicalValue::Object parameters;
    if (row.expression.has_value()) {
      expressions.push_back(ValueSourceExpression{"check", "condition", *row.expression, expr::ValueKind::kBool});
      sources.emplace_back("condition", Expression(*row.expression));
    } else {
      parameters.emplace_back("condition", Flag(*row.literal));
    }
    UseProgram(rig, {Key("index", "int64", KeyAccess::kReadWrite, Int(2))}, {}, std::move(expressions));
    auto action = MakeLeaf(rig, "logic.check_condition", std::move(parameters), "check", std::move(sources));
    auto context = rig.Context("check");
    const LeafStep decided = action->Enter(context);
    EXPECT_EQ(decided.succeeded(), row.succeeds) << row.expression.value_or("literal");
    EXPECT_EQ(decided.failed(), !row.succeeds) << row.expression.value_or("literal");
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_program_parameter_defaults_feed_expressions
// The Program default is the only source of a parameter: the store is
// opened with no parameter values of its own (ValueStore::Open takes none).
TEST(RefExpressions, ProgramParameterDefaultsFeedExpressions) {
  auto program = Program({Computed("lift", "float64", "param.pitch * 2")},
                         {ParameterDeclaration{"pitch", "float64", Num(0.05)}});
  auto store = OpenStore(program);
  EXPECT_DOUBLE_EQ(std::get<CanonicalValue>(store->Read("lift")).as_number(), 0.1);
  ASSERT_EQ(store->program().parameters().size(), 1U);
  EXPECT_EQ(store->program().parameters().at("pitch"), Num(0.05));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_expression_failure_fails_the_node_naming_the_expression_and_cause
TEST(RefExpressions, ExpressionFailureFailsTheNodeNamingTheExpressionAndCause) {
  const auto attempt = [](std::optional<std::int64_t> count, Rig &rig) {
    UseProgram(rig,
               {Key("count", "int64", KeyAccess::kReadWrite,
                    count.has_value() ? std::optional<CanonicalValue>(Int(*count)) : std::nullopt),
                Key("out", "int64")},
               {}, {ValueSourceExpression{"set_out", "value", "key.count + 1", expr::ValueKind::kInt64}});
    return MakeLeaf(rig, "logic.set_value", {{"key", Text("out")}, {"value", Int(0)}}, "set_out",
                    {{"value", Expression("key.count + 1")}});
  };
  {
    Rig rig;
    auto action = attempt(std::nullopt, rig);
    auto context = rig.Context("set_out");
    const LeafStep failed = action->Enter(context);
    ASSERT_TRUE(failed.failed());
    EXPECT_EQ(failed.failure()->code(), codes::kExpressionEvaluationFailed);
    const auto *diagnostic = failed.failure()->error().details_as_program_node();
    ASSERT_NE(diagnostic, nullptr);
    ASSERT_NE(diagnostic->diagnostic(), nullptr);
    EXPECT_EQ(diagnostic->diagnostic()->code()->string_view(), "missing_value");
    ASSERT_NE(diagnostic->diagnostic()->name(), nullptr);
    EXPECT_EQ(diagnostic->diagnostic()->name()->string_view(), "key.count");
  }
  {
    // After the input is fixed, a fresh attempt evaluates again.
    Rig rig;
    auto action = attempt(4, rig);
    auto context = rig.Context("set_out");
    ASSERT_TRUE(action->Enter(context).succeeded());
    EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("out")).as_number(), 5.0);
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_computed_key_that_cannot_be_evaluated_fails_its_reader
TEST(RefExpressions, AComputedKeyThatCannotBeEvaluatedFailsItsReader) {
  Rig rig({Key("divisor", "float64", KeyAccess::kReadWrite, Num(0.0)), Computed("ratio", "float64", "1 / key.divisor")});
  auto action = MakeLeaf(rig, "logic.check_value",
                         {{"key", Text("ratio")}, {"operator", Text(">")}, {"value", Num(0.0)}}, "check");
  auto context = rig.Context("check");
  const LeafStep failed = action->Enter(context);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), codes::kExpressionEvaluationFailed);
  const auto *diagnostic = failed.failure()->error().details_as_program_node();
  ASSERT_NE(diagnostic, nullptr);
  ASSERT_NE(diagnostic->diagnostic(), nullptr);
  EXPECT_EQ(diagnostic->diagnostic()->code()->string_view(), "division_by_zero");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_failing_computed_dependency_matters_only_when_it_is_read
TEST(RefExpressions, AFailingComputedDependencyMattersOnlyWhenItIsRead) {
  auto store = OpenStore(Program({Key("divisor", "float64", KeyAccess::kReadWrite, Num(0.0)),
                                  Computed("bad", "float64", "1.0 / key.divisor"),
                                  Computed("guarded", "float64", "key.divisor == 0.0 ? 0.0 : key.bad"),
                                  Computed("eager", "float64", "key.bad + 1.0"),
                                  Computed("twice", "float64", "key.eager * 2.0")}));
  // The untaken branch never reads `bad`, so its failure does not matter.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("guarded")), Num(0.0));
  // A reader of `bad`, directly or through another computed key, fails with
  // `bad`'s own cause, not merely "has no value".
  for (const std::string key : {"eager", "twice"}) {
    auto read = store->Read(key);
    ASSERT_TRUE(std::holds_alternative<ReadFailure>(read)) << key;
    const ReadFailure &failure = std::get<ReadFailure>(read);
    EXPECT_EQ(failure.problem, ReadProblem::kExpression) << key;
    // CHANGED-BY: ReadFailure.message removed; the dependency's diagnostic is typed.
    ASSERT_TRUE(failure.expression.has_value()) << key;
    ASSERT_TRUE(failure.expression->diagnostic.has_value()) << key;
    EXPECT_EQ(failure.expression->diagnostic->code, "division_by_zero") << key;
  }
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("divisor", Num(4.0), OperatorOrigin())));
  EXPECT_DOUBLE_EQ(std::get<CanonicalValue>(store->Read("guarded")).as_number(), 0.25);
  EXPECT_DOUBLE_EQ(std::get<CanonicalValue>(store->Read("twice")).as_number(), 2.5);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_node_value_formula_fails_on_a_computed_key_only_when_it_reads_it
// (the guarded formula succeeds, the eager one fails with `bad`'s cause).
TEST(RefExpressions, ANodeValueFormulaFailsOnAComputedKeyOnlyWhenItReadsIt) {
  for (const auto &[formula, succeeds] :
       {std::pair<std::string, bool>{"key.divisor == 0.0 ? 0.0 : key.bad", true},
        std::pair<std::string, bool>{"key.bad + 1.0", false}}) {
    Rig rig;
    UseProgram(rig,
               {Key("divisor", "float64", KeyAccess::kReadWrite, Num(0.0)),
                Computed("bad", "float64", "1.0 / key.divisor"), Key("out", "float64")},
               {}, {ValueSourceExpression{"set_out", "value", formula, expr::ValueKind::kFloat64}});
    auto action = MakeLeaf(rig, "logic.set_value", {{"key", Text("out")}, {"value", Num(1.0)}}, "set_out",
                           {{"value", Expression(formula)}});
    auto context = rig.Context("set_out");
    const LeafStep step = action->Enter(context);
    if (succeeds) {
      ASSERT_TRUE(step.succeeded()) << formula;
      EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("out")).as_number(), 0.0);
      continue;
    }
    ASSERT_TRUE(step.failed()) << formula;
    EXPECT_EQ(step.failure()->code(), codes::kExpressionEvaluationFailed);
    // The reader reports `bad`'s own cause, not merely "has no value".
    const auto *diagnostic = step.failure()->error().details_as_program_node();
    ASSERT_NE(diagnostic, nullptr);
    ASSERT_NE(diagnostic->diagnostic(), nullptr);
    EXPECT_EQ(diagnostic->diagnostic()->code()->string_view(), "division_by_zero");
    ASSERT_NE(diagnostic->diagnostic()->name(), nullptr);
    EXPECT_EQ(diagnostic->diagnostic()->name()->string_view(), "key.bad");
  }
}

// CHANGED-BY D8/E6 test_executable_node_runtime.py::test_wait_for_value_recomputes_a_watched_computed_key_every_tick
// New expectation: the wait is evaluated where the value is written (the
// computed key's stored input), kept when met and pushed; no per-tick read.
TEST(RefWaitForValue, AWatchedComputedKeyIsEvaluatedAtEachWriteOfItsInputAndTheMatchIsPushed) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0)), Computed("double", "int64", "key.count * 2")});
  auto action = MakeLeaf(rig, "logic.wait_for_value",
                         {{"key", Text("double")}, {"operator", Text(">=")}, {"value", Int(6)}, {"timeout_s", Num(60.0)}},
                         "wait");
  auto context = rig.Context("wait");
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(context.sent.empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(2), OperatorOrigin())));
  EXPECT_TRUE(rig.events.Met().empty());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(3), OperatorOrigin())));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_computed_keys_are_never_written
TEST(RefExpressions, ComputedKeysAreNeverWritten) {
  auto store = OpenStore(Program({Computed("lift", "float64", "1.5")}));
  auto written = store->WriteInput("lift", Num(2.0), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(written));
  EXPECT_EQ(std::get<TypedError>(written).reason(), std::optional<ErrorReason>(ErrorReason::key_computed));
  const auto *write = std::get<TypedError>(written).error().details_as_blackboard();
  ASSERT_NE(write, nullptr);
  ASSERT_NE(write->key(), nullptr);
  EXPECT_EQ(write->key()->string_view(), "lift");
}

// =========================================================================
// The pneumatic dwell (D22, O17: the gripper element writes its valves and
// runs the dwell; the node sends the dwell still owed and takes the
// element's one answer). The Python owner task's acknowledgement is the
// element's single answer here.
// =========================================================================

void Pneumatic(Rig &rig, const double dwell_s) {
  rig.binding.gripper.pneumatic = true;
  rig.binding.gripper.named_positions = LinearAliases(0.0, 0.01);
  rig.binding.gripper.max_position = 0.01;
  rig.binding.gripper.default_dwell_s = dwell_s;
}

[[nodiscard]] CanonicalValue::Object CommandParameters(const std::optional<std::string> &mode = std::nullopt) {
  CanonicalValue::Object parameters{{"target", Target("lite_gripper", "gripper")}, {"position", Linear(0.008)}};
  if (mode.has_value())
    parameters.emplace_back("dwell_while_held", Text(*mode));
  return parameters;
}

[[nodiscard]] double RemainingDwell(const FakeContext &context) {
  return Member(context.Last().members, "remaining_dwell_s").as_number();
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_pneumatic_program_dwell_starts_at_first_observed_success_and_ack_once
TEST(RefPneumaticDwell, PneumaticProgramDwellStartsAtFirstObservedSuccessAndAckOnce) {
  Rig rig;
  Pneumatic(rig, 2.0);
  auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(), "command");
  auto context = rig.Context("command");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "gripper_command");
  EXPECT_EQ(Member(context.Last().members, "position"), Text("close"));
  EXPECT_NEAR(RemainingDwell(context), 2.0, 1e-9);
  context.now = 50 * kSecond;  // enqueue and active time is never backdated into the dwell
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  context.now = 52 * kSecond;
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
  EXPECT_EQ(context.sent.size(), 1U);  // one command, one answer, nothing cancelled
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_pneumatic_program_dwell_uses_timer_hold_and_continue_rules
// (modes absent, pause, count; policies hold and continue). Delivery at 0,
// a Stop at 0.5 s, its release at 5 s: held, the dwell resumes with 1.5 s
// (pause) or ends at once (count); kept running by continue, it completes.
// The Python single start became the remaining dwell's request (O17).
TEST(RefPneumaticDwell, PneumaticProgramDwellUsesTimerHoldAndContinueRules) {
  for (const std::string policy : {"hold", "continue"}) {
    for (const std::optional<std::string> &mode :
         {std::optional<std::string>(), std::optional<std::string>("pause"), std::optional<std::string>("count")}) {
      Rig rig;
      Pneumatic(rig, 2.0);
      auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(mode), "command", {},
                             policy == "hold" ? "command" : "");
      auto context = rig.Context("command");
      ASSERT_TRUE(action->Enter(context).running());
      ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
      if (policy == "continue") {
        context.now = 5 * kSecond;
        EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
        EXPECT_EQ(context.sent.size(), 1U);
        continue;
      }
      context.now = kSecond / 2;  // the Stop cancels the command at the element
      // The valves were written before the cancel (OD-434: `valves_written`
      // 0 means the Stop prevented the command and no dwell ran).
      ASSERT_TRUE(JudgeAct(*action, context,
                           CompleteResultOf(context, context.LastRef(),
                                            {{"outcome", Text("interrupted")}, {"valves_written", Int(1)}}))
                      .interrupted());
      auto again = rig.Again("command");
      auto later = rig.Context("command");
      later.now = 5 * kSecond;  // the release
      ASSERT_TRUE(again->Enter(later).running());
      EXPECT_NEAR(RemainingDwell(later), mode == std::optional<std::string>("count") ? 0.0 : 1.5, 1e-9)
          << mode.value_or("absent");
      EXPECT_TRUE(JudgeAct(*again, later, CompleteResultOf(later, later.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
    }
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_pneumatic_program_dwell_zero_and_final_delivery_failure
TEST(RefPneumaticDwell, PneumaticProgramDwellZeroAndFinalDeliveryFailure) {
  for (const double dwell : {0.0, 2.0}) {
    Rig rig;
    Pneumatic(rig, dwell);
    auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(), "command");
    auto context = rig.Context("command");
    ASSERT_TRUE(action->Enter(context).running());
    EXPECT_NEAR(RemainingDwell(context), dwell, 1e-9);
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")}})).succeeded());
  }
  Rig rig;
  Pneumatic(rig, 2.0);
  auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(), "command");
  auto context = rig.Context("command");
  ASSERT_TRUE(action->Enter(context).running());
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")}})).failed());
  EXPECT_TRUE(rig.after.requests.empty());  // nothing is acknowledged
  EXPECT_EQ(context.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_position_command_keeps_owner_success_without_program_dwell
// The owner's success needs no Program dwell. CHANGED-BY OD-450: the node
// succeeds on the command's result; the Kernel retires the completed
// operation itself (no acknowledgement is sent).
TEST(RefPneumaticDwell, PositionCommandKeepsOwnerSuccessWithoutProgramDwell) {
  Rig rig;
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = LinearAliases(0.01, 0.0);
  rig.binding.gripper.max_position = 0.01;
  auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(), "command");
  auto context = rig.Context("command");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "submit");
  EXPECT_FALSE(HasMember(context.Last().members, "remaining_dwell_s"));
  EXPECT_TRUE(JudgeAct(*action,
                  context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("succeeded")},
                                                        {"operation", Obj({{"operation_id", Int(4)}, {"operation_revision", Int(7)}})}}))
                  .succeeded());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(rig.after.requests.empty());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_program_stop_invalidates_dwell_and_retry_has_fresh_attempt
// A command ended by its parent (Program Stop) leaves no dwell owed: the
// node's next attempt is fresh and its dwell is the full one.
TEST(RefPneumaticDwell, ProgramStopInvalidatesDwellAndRetryHasFreshAttempt) {
  Rig rig;
  Pneumatic(rig, 2.0);
  auto action = MakeLeaf(rig, "gripper.command_position", CommandParameters(), "command");
  auto context = rig.Context("command");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef command = context.LastRef();
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, command)).running());
  context.now = kSecond;
  static_cast<void>(action->End(context));
  static_cast<void>(JudgeAct(*action, context, CompleteResultOf(context, command, {{"outcome", Text("interrupted")}})));
  auto again = rig.Again("command");
  auto later = rig.Context("command");
  later.now = 100 * kSecond;
  ASSERT_TRUE(again->Enter(later).running());
  EXPECT_NE(later.attempt().node_attempt_id, context.attempt().node_attempt_id);
  EXPECT_NEAR(RemainingDwell(later), 2.0, 1e-9);
}

// =========================================================================
// Pick and place planning jobs (OD-213 (1); re-expressed on the pushed
// result: no stream copy, no read, no run sender).
// =========================================================================

[[nodiscard]] CanonicalValue Envelope() {
  const CanonicalValue zero = Arr({Num(0.0), Num(0.0), Num(0.0)});
  return Obj({{"position_min_m", zero}, {"position_max_m", zero},
              {"orientation_rpy_min_deg", zero}, {"orientation_rpy_max_deg", zero}});
}

[[nodiscard]] CanonicalValue::Object PickParameters() {
  return {{"target", Target()},
          {"tool_target", Target("gripper", "jaw")},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"carrier_frame_ref", Obj({{"component_id", Text("gripper")}, {"frame_id", Text("tool0")}})},
          {"selected_object_id", Text("box")},
          {"synthesis", Obj({{"pick_offset_envelope", Envelope()}, {"approach_offset_envelope", Envelope()}})},
          {"tool_position", Named("closed")},
          {"output_key", Text("plan")}};
}

void PlanningGripper(Rig &rig) {
  rig.binding.gripper.command_schema_id = "gripper.v1";
  rig.binding.gripper.command_schema_revision = "1";
  rig.binding.gripper.named_positions = LinearAliases(0.08, 0.0);
}

struct PlanningRig {
  PlanningRig() : rig({Key("plan", "pick_planning_result")}) { PlanningGripper(rig); }
  Rig rig;
};

[[nodiscard]] std::string SequenceId(const FakeContext &context) {
  return Member(Member(context.Last().members, "intent").as_object(), "sequence_id").as_string();
}

[[nodiscard]] CanonicalValue::Object Job(const std::string &sequence_id, const std::string &state,
                                         CanonicalValue::Object extra = {}) {
  CanonicalValue::Object job{{"job_id", Text(sequence_id)}, {"kind", Text("pick")}, {"state", Text(state)}};
  for (auto &member : extra)
    job.push_back(std::move(member));
  return {{"planning_job", Obj(std::move(job))}};
}

[[nodiscard]] CanonicalValue::Object Failed(const std::string &sequence_id, const std::string &code) {
  return Job(sequence_id, "failed",
             {{"error", Obj({{"code", Text(code)}, {"details", Obj({})}})}});
}

[[nodiscard]] std::size_t Releases(const Rig &rig, const std::string &sequence_id) {
  std::size_t count = 0U;
  for (const auto &request : rig.after.requests)
    if (request.command == "release_planning_job" && Member(request.members, "job_id") == Text(sequence_id))
      ++count;
  return count;
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_planning_node_stays_running_while_the_stream_copy_cannot_show_its_job
// (both rows: not pushed yet; the stream lost — on the kept connection a
// lost link is a component fault, so the row is "nothing arrives"): the node
// keeps running and asks nothing until its result.
TEST(RefPlanning, PlanningNodeStaysRunningWhileNothingShowsItsJob) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef job = context.LastRef();
  const std::string sequence_id = SequenceId(context);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, job)).running());
  for (int i = 0; i < 3; ++i) {
    context.now += kSecond;
    EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  }
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_TRUE(planning.rig.after.requests.empty());
  const LeafStep ended = JudgeAct(*action, context, CompleteResultOf(context, job, Failed(sequence_id, "no_feasible_candidate")));
  ASSERT_TRUE(ended.failed());
  EXPECT_EQ(ended.failure()->code(), "no_feasible_candidate");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_halting_a_sent_plan_cancels_its_job_once_the_host_accepted_it
// Ended while its plan is with the host (not yet accepted): the cancel names
// this job's request only; the cancelled job ends the node interrupted.
TEST(RefPlanning, HaltingASentPlanCancelsItsJobOnly) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef job = context.LastRef();
  const std::string sequence_id = SequenceId(context);
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_EQ(Member(context.Last().members, "target_request_id"),
            IntegerValue(static_cast<std::int64_t>(job.request_id)));
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, job, Job(sequence_id, "cancelled"))).interrupted());
  EXPECT_EQ(context.sent.size(), 2U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_halting_a_planning_node_cancels_its_job_only
// After acceptance: one cancel of this job, the node interrupted (no
// failure); re-entered, it plans again once its cancelled job is released.
TEST(RefPlanning, HaltingAPlanningNodeCancelsItsJobOnly) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef job = context.LastRef();
  const std::string sequence_id = SequenceId(context);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, job)).running());
  ASSERT_FALSE(action->End(context).ended());
  EXPECT_EQ(context.Last().command, "cancel");
  const LeafStep cancelled = JudgeAct(*action, context, CompleteResultOf(context, job, Job(sequence_id, "cancelled")));
  EXPECT_TRUE(cancelled.interrupted());
  EXPECT_FALSE(cancelled.failed());
  EXPECT_EQ(Releases(planning.rig, sequence_id), 1U);
  auto again = planning.rig.Again("leaf");
  auto later = planning.rig.Context("leaf");
  ASSERT_TRUE(again->Enter(later).running());
  ASSERT_EQ(later.sent.size(), 1U);
  EXPECT_EQ(later.Last().command, "plan_pick");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_refused_planning_cancel_reports_failure_never_interrupted
TEST(RefPlanning, ARefusedPlanningCancelReportsFailureNeverInterrupted) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, context.LastRef())).running());
  ASSERT_FALSE(action->End(context).ended());
  const LeafStep refused = JudgeAct(*action, context, RefusalOf(context.LastRef(), "host_unreachable"));
  ASSERT_TRUE(refused.failed());
  EXPECT_FALSE(refused.interrupted());
  EXPECT_EQ(refused.failure()->code(), codes::kOwnerCancellationFailed);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_run_halt_or_a_stop_hold_cancels_the_job_and_plans_again_after
// The node's half: a job the host cancelled (its Halt or Stop) while the
// node was not ended is released and planned again from the start; the next
// job's result is the node's. Whether the host cancels the job at a Halt or
// a Stop is the planner element's; that the new plan waits for Execute is
// the run's (events are kept while halted, Run::SetHalted).
TEST(RefPlanning, AJobTheHostCancelledIsReleasedAndPlannedAgain) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef first = context.LastRef();
  const std::string sequence_id = SequenceId(context);
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, first)).running());
  ASSERT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, first, Job(sequence_id, "cancelled"))).running());
  EXPECT_EQ(Releases(planning.rig, sequence_id), 1U);
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "plan_pick");
  const RequestRef second = context.LastRef();
  const LeafStep ended = JudgeAct(*action, context, CompleteResultOf(context, second, Failed(sequence_id, "no_feasible_candidate")));
  ASSERT_TRUE(ended.failed());
  EXPECT_EQ(ended.failure()->code(), "no_feasible_candidate");
  EXPECT_EQ(Releases(planning.rig, sequence_id), 2U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_a_branch_halted_while_its_plan_is_with_the_host_leaves_no_job
TEST(RefPlanning, ABranchHaltedWhileItsPlanIsWithTheHostLeavesNoJob) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef job = context.LastRef();
  const std::string sequence_id = SequenceId(context);
  ASSERT_FALSE(action->End(context).ended());  // sent; the branch is halted
  ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, job)).running());  // then the host accepts it
  EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, job, Job(sequence_id, "cancelled"))).interrupted());
  std::size_t cancels = 0U;
  for (const auto &[ref, request] : context.sent)
    if (request.command == "cancel")
      ++cancels;
  EXPECT_EQ(cancels, 1U);
  EXPECT_EQ(Releases(planning.rig, sequence_id), 1U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_twenty_branch_halts_in_one_run_never_grow_the_hosts_job_table
TEST(RefPlanning, TwentyBranchHaltsInOneRunNeverGrowTheHostsJobTable) {
  PlanningRig planning;
  std::size_t plans = 0U;
  std::string sequence_id;
  for (int round = 0; round < 20; ++round) {
    auto action = round == 0 ? planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf")
                             : planning.rig.Again("leaf");
    auto context = planning.rig.Context("leaf");
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);  // one job per node attempt
    ++plans;
    const RequestRef job = context.LastRef();
    sequence_id = SequenceId(context);
    ASSERT_FALSE(action->End(context).ended());
    EXPECT_TRUE(JudgeAct(*action, context, CompleteResultOf(context, job, Job(sequence_id, "cancelled"))).interrupted());
    EXPECT_EQ(planning.rig.after.requests.size(), static_cast<std::size_t>(round + 1));
  }
  EXPECT_EQ(plans, 20U);
  EXPECT_EQ(planning.rig.after.requests.size(), 20U);
  for (const auto &request : planning.rig.after.requests)
    EXPECT_EQ(request.command, "release_planning_job");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_twenty_stops_during_the_read_leave_no_job_and_no_port_task
// Re-expressed (D17: no read): the node is ended while its done result is on
// its way. Each job is released once and nothing stays behind. Its recorded
// result is the real result that completed first (E4), where the reference
// recorded `interrupted` (see the notes).
TEST(RefPlanning, TwentyStopsWhileTheResultIsOnItsWayLeaveNoJob) {
  PlanningRig planning;
  for (int round = 0; round < 20; ++round) {
    auto action = round == 0 ? planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf")
                             : planning.rig.Again("leaf");
    auto context = planning.rig.Context("leaf");
    ASSERT_TRUE(action->Enter(context).running());
    const RequestRef job = context.LastRef();
    const std::string sequence_id = SequenceId(context);
    ASSERT_TRUE(JudgeAct(*action, context, CompleteAcceptedOf(context, job)).running());
    ASSERT_FALSE(action->End(context).ended());
    const LeafStep ended =
        JudgeAct(*action, context, CompleteResultOf(context, job, Job(sequence_id, "failed",
                                                  {{"error", Obj({{"code", Text("no_feasible_candidate")},
                                                                                                                                    {"details", Obj({})}})}})));
    EXPECT_FALSE(ended.running());
    EXPECT_EQ(planning.rig.after.requests.size(), static_cast<std::size_t>(round + 1));
  }
  for (const auto &request : planning.rig.after.requests)
    EXPECT_EQ(request.command, "release_planning_job");
}

// CHANGED-BY D9/E4 test_executable_node_runtime.py::test_halting_a_queued_plan_withdraws_it_and_reports_interrupted
// New expectation: no client queue; a plan the element held before
// admission (the Stop's fence) is not started, nothing is cancelled, and
// the node's next attempt plans afresh.
TEST(RefPlanning, APlanHeldBeforeAdmissionIsNotStartedAndPlannedAfresh) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep held =
      JudgeAct(*action, context, RefusalOf(context.LastRef(), std::string(codes::kProgramRunStopFenceActive)));
  EXPECT_TRUE(held.not_started());
  EXPECT_EQ(context.sent.size(), 1U);  // nothing cancelled
  auto again = planning.rig.Again("leaf");
  auto later = planning.rig.Context("leaf");
  ASSERT_TRUE(again->Enter(later).running());
  EXPECT_EQ(later.Last().command, "plan_pick");
}

// CHANGED-BY D9/E4 test_executable_node_runtime.py::test_halting_a_finished_plan_whose_read_is_queued_cancels_nothing
// New expectation: the finished job's result is pushed and recorded in the
// step it arrives; nothing is cancelled and the job is released once.
TEST(RefPlanning, AFinishedPlanCancelsNothingAndIsReleasedOnce) {
  PlanningRig planning;
  auto action = planning.rig.Make("planning.plan_pick_sequence", PickParameters(), "leaf");
  auto context = planning.rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const std::string sequence_id = SequenceId(context);
  const LeafStep ended = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), Failed(sequence_id, "no_feasible_candidate")));
  EXPECT_FALSE(ended.running());
  EXPECT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(Releases(planning.rig, sequence_id), 1U);
}

// CHANGED-BY D9/E4 test_executable_node_runtime.py::test_a_halt_while_the_plan_is_queued_sends_it_after_execute
// New expectation: a node a Halt keeps from being entered sends nothing; it
// is entered at Execute and its plan is sent then.
TEST(RefPlanning, ANodeNotEnteredDuringAHaltSendsItsPlanAfterExecute) {
  TreeRig tree({Key("plan", "pick_planning_result")});
  PlanningGripper(tree.rig);
  Capture(tree.rig, "planning.plan_pick_sequence", PickParameters(), "leaf");
  tree.Open(KindLeaf("leaf", "planning.plan_pick_sequence"), /*halted=*/true);
  EXPECT_TRUE(tree.engine.host.sent.empty());
  EXPECT_TRUE(tree.observer.entered.empty());
  tree.run->SetHalted(false);
  tree.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 1U);
  EXPECT_EQ(tree.engine.host.sent[0].command, "plan_pick");
}

}  // namespace
}  // namespace manyforge::program_engine::test
