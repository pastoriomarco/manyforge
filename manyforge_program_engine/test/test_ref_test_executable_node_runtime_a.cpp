// S2.8: reference tests of test_executable_node_runtime.py, part A (the first
// names of its missing list in S2.8-COVERAGE.md, through
// `set_tcp_stop_after_send_settles_before_following_action`), ported to the
// engine's node actions (S2.3), value store (S2.2) and tree (S2.1). Each keeps
// its reference's expected result; the runner's mechanism words (owner task
// ports, py_trees statuses, the run's sender) drop. A fake link answers by
// hand; Program time is set by the test; no sleep.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"

#include <manyforge_deployment/program_value_path.hpp>

#include <set>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] constexpr Nanoseconds ProgramAt(const std::int64_t seconds, const std::int64_t milliseconds = 0) {
  return seconds * kSecond + milliseconds * kMillisecond;
}

[[nodiscard]] KeyDeclaration OutcomeOf(const std::string &id) {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] Object Move() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"preempted_result", Text("failure")}};
}

[[nodiscard]] Object SetTcp() {
  return {{"target", Target()}, {"tcp", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})}};
}

/// A value source of `node_id`'s parameter `path`, compiled as at capture
/// (CaptureAttemptInputs) with its declared `type`.
[[nodiscard]] SourcedParameter Sourced(const std::string &node_id, const std::string &path, const SourceKind kind,
                                       std::string reference, const link::ProgramValueType type) {
  const auto node_kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  const auto segments = deployment::parse_value_path(path);
  SourcedParameter source;
  source.path = path;
  if (auto compiled = CompileValuePath(node_kind, segments))
    source.target = std::move(*compiled);
  else
    ADD_FAILURE() << "the path " << path << " names no parameter member";
  source.parameter = ParameterIndex(node_kind, std::get<std::string>(segments.front())).value_or(0U);
  source.kind = kind;
  source.reference = std::move(reference);
  source.value_type = type;
  return source;
}

/// A `blackboard_key` source (`key` declared of `type`).
[[nodiscard]] SourcedParameter FromKey(const std::string &node_id, const std::string &path, std::string key,
                                       const link::ProgramValueType type) {
  return Sourced(node_id, path, SourceKind::kBlackboardKey, std::move(key), type);
}

/// A `program_parameter` source (`parameter` declared of `type`).
[[nodiscard]] SourcedParameter FromParameter(const std::string &node_id, const std::string &path,
                                             std::string parameter, const link::ProgramValueType type) {
  return Sourced(node_id, path, SourceKind::kProgramParameter, std::move(parameter), type);
}

[[nodiscard]] HeldEvent RefusedWith(const RequestRef ref, std::string code, Object details,
                                    const std::optional<ErrorReason> reason = std::nullopt) {
  return RefusalFrame(ref.link, ref.request_id, std::move(code), std::move(details), reason);
}

/// The settled Stop assessment of request 1 (the real producer's sample, C13).
[[nodiscard]] HeldEvent SettledAssessment() {
  const auto fixture = test_fixtures::LoadFixtureObject("l1", "operation_assessment_settled");
  return FactFrameOf(LinkId::kExecutionHost, "operation_assessment", {{"request_id", Int(1)}},
                     Member(fixture, "value").as_object());
}

/// Held time per hold scope, set by the test (S2.4's RunOwner keeps it per
/// scope: captured_program.cpp gives each leaf its nearest hold scope).
class ScopedHeld final : public HeldTimeSource {
 public:
  Nanoseconds HeldNanoseconds(const std::string_view scope) const override {
    const auto found = held.find(std::string(scope));
    return found == held.end() ? 0 : found->second;
  }
  std::map<std::string, Nanoseconds> held;
};

/// A register stand-in that records each commit with its origin.
class RecordingRegister final : public PersistentValues {
 public:
  struct Change {
    std::string key;
    CanonicalValue value;
    WriteOrigin origin;
  };
  std::optional<TypedError> CheckStorable(const KeyDeclaration &, const CanonicalValue &) const override {
    return std::nullopt;
  }
  std::optional<TypedError> Commit(const KeyDeclaration &declaration, const CanonicalValue &value,
                                   const WriteOrigin &origin) override {
    if (fail)
      return TypedError::Make(codes::kPersistentKeyStorageUnavailable);
    commits.push_back(Change{declaration.key, value, origin});
    return std::nullopt;
  }
  std::optional<TypedError> Forget(const KeyDeclaration &, const WriteOrigin &) override { return std::nullopt; }
  std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit>) const override {
    return TypedError::Make("persistent_key_storage_unavailable");
  }
  std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit>, const WriteOrigin &) override {
    return TypedError::Make("persistent_key_storage_unavailable");
  }
  void Drop(const KeyDeclaration &, std::string_view, const TypedError &) override {}
  std::vector<Change> commits;
  bool fail{false};
};

struct LeafOptions {
  std::vector<SourcedParameter> sources;
  std::string hold_scope{"root"};
};

/// Rig::Make with value sources and a hold scope.
std::unique_ptr<LeafAction> MakeLeaf(Rig &rig, const std::string &node_id, Object parameters,
                                     const std::string &id, LeafOptions options = {}) {
  rig.Register(node_id, std::move(parameters), id, std::move(options.sources));
  rig.captures.at(id).hold_scope = std::move(options.hold_scope);
  NodeSpec leaf;
  leaf.node_instance_id = id;
  leaf.node_id = node_id;
  leaf.kind = NodeKind::kLeaf;
  rig.Root(std::move(leaf));
  return rig.Again(id);
}

/// Replaces the rig's store (other keys, Program parameters, a register).
void Reopen(Rig &rig, std::vector<KeyDeclaration> keys, std::vector<ParameterDeclaration> parameters = {},
            PersistentValues *persistent = nullptr) {
  rig.store = OpenStore(Program(std::move(keys), std::move(parameters)), &rig.events, &rig.frames, persistent);
  rig.services.store = rig.store.get();
}

[[nodiscard]] CanonicalValue ValueOf(const ValueStore &store, const std::string &key) {
  const auto read = store.Read(key);
  EXPECT_TRUE(std::holds_alternative<CanonicalValue>(read)) << key;
  return std::holds_alternative<CanonicalValue>(read) ? std::get<CanonicalValue>(read) : CanonicalValue();
}

// --- A run of real node actions (the E4Tree rig of test_node_e4.cpp). ---

class SetHolds final : public HoldGate {
 public:
  bool Held(const NodeSpec &node) const override { return held.count(node.node_instance_id) != 0U; }
  std::set<std::string> held;
};

[[nodiscard]] NodeSpec KindLeaf(const std::string &id, const std::string &node_id) {
  NodeSpec node;
  node.node_instance_id = id;
  node.node_id = node_id;
  node.kind = NodeKind::kLeaf;
  return node;
}

struct TreeRig {
  explicit TreeRig(std::vector<KeyDeclaration> keys = {}) : rig(std::move(keys)) {}
  ::manyforge::program_engine::Run &Open(NodeSpec root) {
    RunSetup setup;
    setup.program_run_id = 7U;
    setup.root = std::move(root);
    setup.leaves = rig.factory.get();
    setup.observer = &observer;
    setup.holds = &holds;
    auto opened = engine.loop.OpenRun(std::move(setup));
    EXPECT_TRUE(std::holds_alternative<::manyforge::program_engine::Run *>(opened));
    return *std::get<::manyforge::program_engine::Run *>(opened);
  }
  /// The result of request `request_id` (its arm's value, the members left
  /// out completed).
  void Answer(const std::uint64_t request_id, Object value) {
    const SentRequest *sent = engine.host.Find(request_id);
    ASSERT_NE(sent, nullptr);
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request_id, sent->arm, std::move(value)));
  }
  void Refuse(const std::uint64_t request_id, std::string code) {
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request_id, std::move(code)));
  }
  [[nodiscard]] std::size_t Count(const std::string &command) const {
    std::size_t count = 0U;
    for (const auto &request : engine.host.sent)
      count += request.command == command ? 1U : 0U;
    return count;
  }
  [[nodiscard]] const RecordingObserver::Finished *FinishedOf(const std::string &id) const {
    const RecordingObserver::Finished *last = nullptr;
    for (const auto &finished : observer.finished)
      if (finished.attempt.node_instance_id == id)
        last = &finished;
    return last;
  }
  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  RecordingObserver observer;
  SetHolds holds;
};

// --- Closed node kinds. ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_closed_resolver_exactly_disposes_all_effective_rows:
// every leaf kind of the catalog has an action (none deferred), the Stop of
// the cell, the output, the signal moves, the operator question and the
// group Stop included. The owner-port names are the runner's and drop.
TEST(RefClosedResolver, ExactlyDisposesAllEffectiveRows) {
  // OD-567 added data.exchange; content 5.2.0 the three perception nodes (OD-459);
  // OD-608 scene.check_object.
  EXPECT_EQ(NodeActionFactory::LeafKinds().size(), 52U);
  Rig rig;
  std::size_t index = 0U;
  for (const auto kind : NodeActionFactory::LeafKinds()) {
    EXPECT_TRUE(NodeActionFactory::ClassOf(kind).has_value()) << kind;
    EXPECT_TRUE(rig.Make(std::string(kind), {}, "n" + std::to_string(index++)) != nullptr) << kind;
  }
  for (const std::string_view kind : {"kernel.cell_stop", "io.set_output", "motion.move_until_signal",
                                      "motion.probe_search", "io.check_input", "io.get_input",
                                      "io.wait_for_input", "operator.request_choice", "motion.stop_groups",
                                      "rules.set_active", "io.clear_outside_change"})
    EXPECT_TRUE(NodeActionFactory::ClassOf(kind).has_value()) << kind;
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_closed_resolver_rejects_unknown_and_missing_algorithm_bindings:
// a captured node whose implementation is not part of the engine is refused
// typed. (The monkeypatched missing builder is runner mechanics.)
TEST(RefClosedResolver, RejectsUnknownImplementations) {
  Rig rig;
  rig.Register("motion.move_to_pose", Move(), "m");
  NodeSpec stale;
  stale.node_instance_id = "m";
  stale.node_id = "stale_implementation";
  auto made = rig.factory->NewAttempt(stale, NodeAttempt{7U, "m", 1U});
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(made));
  EXPECT_EQ(std::get<NodeFailure>(made).code(), codes::kProgramCaptureResolutionFailed);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_recovery_row_uses_the_exact_control_port_and_does_not_retry
// (both outcomes): one request to the target's element with the authored
// action; its result decides; nothing is sent again.
TEST(RefRecoveryNode, UsesTheExactControlRequestAndDoesNotRetry) {
  for (const bool accepted : {true, false}) {
    Rig rig;
    auto action = rig.Make("recovery.apply_offered_action",
                           {{"target", Target("ur5_robot", "arm")},
                            {"recovery_action", Text("acknowledge_and_continue")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    EXPECT_EQ(context.Last().command, "apply_operation_recovery");
    EXPECT_EQ(Member(context.Last().element, "component_id"), Text("ur5_robot"));
    EXPECT_EQ(Member(context.Last().members, "action"), Text("acknowledge_and_continue"));
    const LeafStep done = JudgeAct(*action, context, CompleteResultOf(context, context.LastRef(), {{"result", Obj({{"accepted", Flag(accepted)}, {"resulting_assessment", Obj({})}})}}));
    EXPECT_EQ(done.succeeded(), accepted);
    EXPECT_EQ(done.failed(), !accepted);
    EXPECT_EQ(context.sent.size(), 1U);
    EXPECT_TRUE(rig.after.requests.empty());
  }
}

// --- Owner tasks seen as node requests. ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_held_task_observation_distinguishes_unstarted_from_settled_failure
// (unstarted): a Start the element held before admission is not started,
// and a fresh attempt starts only after the release.
// Fails by reading: SimulationAction::OnResult fails a held refusal
// (node_actions.cpp:2575).
TEST(RefOwnerTask, AHeldUnstartedTaskIsNotStartedAndAFreshAttemptFollowsTheRelease) {
  Rig rig;
  auto action = rig.Make("simulation.reset", {}, "action");
  auto context = rig.Context("action");
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  const LeafStep held = JudgeAct(*action, context, RefusalOf(context.LastRef(), "program_node_stop_fence_active"));
  EXPECT_TRUE(held.not_started());
  auto again = rig.Again("action");
  auto fresh = rig.Context("action");
  ASSERT_TRUE(again->Enter(fresh).running());
  ASSERT_EQ(fresh.sent.size(), 1U);
  EXPECT_NE(context.attempt().node_attempt_id, fresh.attempt().node_attempt_id);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_held_task_observation_distinguishes_unstarted_from_settled_failure
// (settled and unsettled failure): a failed task fails the node, and
// nothing is cancelled.
TEST(RefOwnerTask, AFailedTaskFailsTheNodeWithoutACancel) {
  Rig rig;
  auto action = rig.Make("simulation.reset", {}, "action");
  auto context = rig.Context("action");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(), {{"outcome", Text("failed")},
                                            {"terminal_error", Obj({{"code", Text("refused")},
                                                                    {"details", Obj({})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "refused");
  EXPECT_EQ(context.sent.size(), 1U);
}

// --- Inputs from one snapshot. ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_top_level_value_source_is_one_attempt_snapshot:
// the condition is the key's value at the attempt's entry; a new attempt
// reads it again.
TEST(RefAttemptSnapshot, ATopLevelValueSourceIsOneAttemptSnapshot) {
  Rig rig({Key("flag", "bool")});
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("flag", Flag(true), OperatorOrigin())));
  LeafOptions options;
  options.sources.push_back(FromKey("logic.check_condition", "condition", "flag", link::ProgramValueType::bool_));
  auto action = MakeLeaf(rig, "logic.check_condition", {}, "check_flag", options);
  auto context = rig.Context("check_flag");
  EXPECT_TRUE(action->Enter(context).succeeded());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("flag", Flag(false), OperatorOrigin())));
  auto again = rig.Again("check_flag");
  auto second = rig.Context("check_flag");
  EXPECT_TRUE(again->Enter(second).failed());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_logical_gripper_flag_wait_observes_updates_without_physical_owner
// (both values): a logical boolean wait completes on the key's update, and
// sends nothing.
TEST(RefWaitForValue, ALogicalGripperFlagWaitObservesUpdatesWithoutAPhysicalOwner) {
  for (const bool expected : {false, true}) {
    Rig rig({Key("gripper_flag", "bool")});
    auto action = rig.Make("logic.wait_for_value",
                           {{"key", Text("gripper_flag")}, {"value", Flag(expected)}}, "wait_for_gripper_flag");
    auto context = rig.Context("wait_for_gripper_flag");
    const LeafStep entered = action->Enter(context);
    ASSERT_TRUE(entered.running()) << ErrorJson(*entered.failure());
    ASSERT_TRUE(std::holds_alternative<InputWrite>(
        rig.store->WriteInput("gripper_flag", Flag(!expected), OperatorOrigin())));
    EXPECT_TRUE(rig.events.Met().empty());
    ASSERT_TRUE(std::holds_alternative<InputWrite>(
        rig.store->WriteInput("gripper_flag", Flag(expected), OperatorOrigin())));
    const auto met = rig.events.Met();
    ASSERT_EQ(met.size(), 1U);
    EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
    EXPECT_TRUE(context.sent.empty());
  }
}

// --- Keys: initial and persistent values. ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_key_initial_value_is_typed
// (int64 1.5, bool 1, int64 null): an initial value not of its key's type
// is refused when the run's store is opened. (The model_response case is
// Program validation, S2.7.)
TEST(RefKeyValues, AKeysInitialValueIsTyped) {
  const std::vector<std::pair<std::string, CanonicalValue>> cases{
      {"int64", Num(1.5)}, {"bool", Num(1.0)}, {"int64", CanonicalValue()}};
  for (const auto &[type, initial] : cases) {
    auto opened = ValueStore::Open(Program({Key("value", type, KeyAccess::kReadWrite, initial)}), RunId{7},
                                   nullptr, {}, nullptr, nullptr);
    ASSERT_TRUE(std::holds_alternative<TypedError>(opened)) << type;
    EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kProgramCaptureResolutionFailed);
    EXPECT_EQ(std::get<TypedError>(opened).reason(), std::optional<ErrorReason>(ErrorReason::initial_value_invalid));
    const auto *detail = std::get<TypedError>(opened).error().details_as_program_node();
    ASSERT_NE(detail, nullptr) << type;
    ASSERT_NE(detail->key(), nullptr) << type;
    EXPECT_EQ(detail->key()->string_view(), "value");
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_initial_values_load_before_any_node_even_for_read_only_keys:
// initial values are there before any node, a read key's too; a key
// without one has no value; a read key is not writable; each run starts
// again from the initial value.
TEST(RefKeyValues, InitialValuesLoadBeforeAnyNodeEvenForReadOnlyKeys) {
  const auto program = Program({Key("count", "int64", KeyAccess::kReadWrite, Int(3)), Key("empty", "string"),
                                Key("limit", "float64", KeyAccess::kRead, Num(0.25))});
  auto store = OpenStore(program);
  EXPECT_EQ(ValueOf(*store, "count"), Int(3));
  EXPECT_EQ(ValueOf(*store, "limit"), Num(0.25));
  ASSERT_NE(store->Record("limit"), nullptr);
  EXPECT_EQ(store->Record("limit")->origin.value_source, "initial");
  const auto empty = store->Read("empty");
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(empty));
  EXPECT_EQ(std::get<ReadFailure>(empty).problem, ReadProblem::kNoValue);
  const auto refused = store->WriteInput("limit", Num(1.0), OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).reason(), std::optional<ErrorReason>(ErrorReason::key_not_writable));
  const auto *write = std::get<TypedError>(refused).error().details_as_blackboard();
  ASSERT_NE(write, nullptr);
  ASSERT_NE(write->key(), nullptr);
  EXPECT_EQ(write->key()->string_view(), "limit");
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("count", Int(4), OperatorOrigin())));
  EXPECT_EQ(ValueOf(*OpenStore(program), "count"), Int(3));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_persistent_key_restores_then_commits_only_changes_before_visibility:
// the stored value is restored (else the initial one); an unchanged write
// commits nothing; a change is committed before it is visible; a failed
// commit leaves the previous value.
TEST(RefKeyValues, APersistentKeyRestoresThenCommitsOnlyChangesBeforeVisibility) {
  RecordingRegister reg;
  auto store = OpenStore(Program({Persistent("fresh", "int64", Int(7)), Persistent("index", "int64", Int(0))}),
                         nullptr, nullptr, &reg, KeyValues{{"index", Int(5)}});
  EXPECT_EQ(ValueOf(*store, "index"), Int(5));
  EXPECT_EQ(store->Record("index")->origin.value_source, "persistent_register");
  EXPECT_EQ(ValueOf(*store, "fresh"), Int(7));
  const auto write = [&](const std::int64_t value) {
    auto prepared = store->PrepareResultWrite({KeyWrite{"index", Int(value)}}, NodeOrigin("n1"));
    EXPECT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
    return store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared)));
  };
  EXPECT_FALSE(write(5).has_value());
  EXPECT_TRUE(reg.commits.empty());
  EXPECT_FALSE(write(6).has_value());
  ASSERT_EQ(reg.commits.size(), 1U);
  EXPECT_EQ(reg.commits[0].key, "index");
  EXPECT_EQ(reg.commits[0].value, Int(6));
  reg.fail = true;
  const auto failed = write(8);
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_EQ(ValueOf(*store, "index"), Int(6));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_value_and_offset_pose_name_run_node_and_attempt_in_the_persistent_edit:
// each node's persistent change names its run, node and attempt, the
// attempts distinct; the edit names the node's kind (`node_id`) too.
TEST(RefKeyValues, SetValueAndOffsetPoseNameRunNodeAndAttemptInThePersistentEdit) {
  Rig rig;
  RecordingRegister reg;
  Reopen(rig, {Persistent("count", "int64", Int(0)), Persistent("place", "stored_pose")}, {}, &reg);
  auto set = rig.Make("logic.set_value", {{"key", Text("count")}, {"value", Int(3)}}, "set_count");
  auto set_context = rig.Context("set_count");
  ASSERT_TRUE(set->Enter(set_context).succeeded());
  auto lift = rig.Make("geometry.offset_pose",
                       {{"pose", Pose(0.1)},
                        {"offset", Obj({{"position_m", Arr({Num(0.0), Num(0.0), Num(0.1)})},
                                        {"rpy_deg", Arr({Num(0.0), Num(0.0), Num(0.0)})}})},
                        {"output_key", Text("place")}},
                       "lift");
  auto lift_context = rig.Context("lift");
  ASSERT_TRUE(lift->Enter(lift_context).succeeded());
  ASSERT_EQ(reg.commits.size(), 2U);
  EXPECT_EQ(reg.commits[0].key, "count");
  EXPECT_EQ(reg.commits[1].key, "place");
  const std::vector<std::string> nodes{"set_count", "lift"};
  for (std::size_t i = 0U; i < 2U; ++i) {
    const WriteOrigin &origin = reg.commits[i].origin;
    EXPECT_EQ(origin.value_source, "program_node");
    ASSERT_TRUE(origin.program_run_id.has_value());
    EXPECT_EQ(*origin.program_run_id, 7U);
    ASSERT_TRUE(origin.node_instance_id.has_value());
    EXPECT_EQ(*origin.node_instance_id, nodes[i]);
    ASSERT_TRUE(origin.node_attempt_id.has_value());
    EXPECT_GE(*origin.node_attempt_id, 1U);
    EXPECT_EQ(origin.node_id, std::optional<std::string>(i == 0U ? "logic.set_value" : "geometry.offset_pose"));
  }
  EXPECT_NE(reg.commits[0].origin.node_attempt_id.value_or(0U), reg.commits[1].origin.node_attempt_id.value_or(0U));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_persistent_keys_require_the_register.
TEST(RefKeyValues, PersistentKeysRequireTheRegister) {
  auto opened = ValueStore::Open(Program({Persistent("index", "int64")}), RunId{7}, nullptr, {}, nullptr, nullptr);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kPersistentKeyRegisterUnavailable);
}

// --- Runs: Stop, Retry, presentation of ended leaves. ---

// CHANGED-BY D4
// test_executable_node_runtime.py::test_stopped_program_run_cannot_restart_effects:
// a Program Stop cancels the motion once, waits for its settled Stop
// assessment and close answer, and the ended run starts nothing again.
TEST(RefStoppedRun, AStoppedProgramRunCannotRestartEffects) {
  TreeRig tree({OutcomeOf("m")});
  tree.rig.Register("motion.move_to_pose", Move(), "m");
  ::manyforge::program_engine::Run &run = tree.Open(KindLeaf("m", "motion.move_to_pose"));
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 1U);
  run.EndTree();
  run.EndTree();
  tree.engine.Settle();
  EXPECT_EQ(tree.Count("cancel"), 1U);
  tree.Answer(1U, {{"outcome", Text("interrupted")}});
  tree.engine.Settle();
  EXPECT_FALSE(run.tree_end().has_value());
  Deliver(tree.engine.loop, SettledAssessment());
  tree.engine.Settle();
  ASSERT_EQ(tree.Count("apply_operation_recovery"), 1U);
  tree.Answer(tree.engine.host.sent.back().request_id, {{"result", Obj({{"accepted", Flag(true)}})}});
  tree.engine.Settle();
  ASSERT_TRUE(run.tree_end().has_value());
  run.HoldsChanged();
  tree.engine.Settle();
  EXPECT_EQ(tree.engine.host.sent.size(), 3U);
  EXPECT_EQ(tree.Count("submit"), 1U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_retry_issues_a_fresh_attempt_identity_and_stop_cancels_active_work:
// each Retry attempt is a fresh node attempt with its own start; a Stop
// cancels the active one.
TEST(RefStoppedRun, RetryIssuesAFreshAttemptIdentityAndStopCancelsActiveWork) {
  {
    TreeRig tree({OutcomeOf("move")});
    auto parameters = Move();
    parameters.emplace_back("automatic_retries", Num(0.0));
    tree.rig.Register("motion.move_to_pose", parameters, "move");
    ::manyforge::program_engine::Run &run =
        tree.Open(Retry("retry_move", 2, KindLeaf("move", "motion.move_to_pose")));
    tree.engine.Settle();
    ASSERT_EQ(tree.engine.host.sent.size(), 1U);
    tree.Answer(1U, {{"outcome", Text("failed")},
                     {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})}});
    tree.engine.Settle();
    ASSERT_EQ(tree.Count("submit"), 2U);
    tree.Answer(tree.engine.host.sent.back().request_id, {{"outcome", Text("succeeded")}});
    tree.engine.Settle();
    EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
    ASSERT_EQ(tree.observer.entered.size(), 2U);
    EXPECT_NE(tree.observer.entered[0].node_attempt_id, tree.observer.entered[1].node_attempt_id);
  }
  TreeRig active({OutcomeOf("move")});
  active.rig.Register("motion.move_to_pose", Move(), "move");
  ::manyforge::program_engine::Run &run =
      active.Open(Retry("retry_move", 2, KindLeaf("move", "motion.move_to_pose")));
  active.engine.Settle();
  run.EndTree();
  active.engine.Settle();
  EXPECT_EQ(active.Count("cancel"), 1U);
}

// CHANGED-BY D4
// test_executable_node_runtime.py::test_stopped_program_run_presents_running_cancellable_leaves_as_interrupted:
// a Stop ends the running motion (cancelled, settled Stop assessment, closed,
// interrupted), the Timer and the value wait (ended in place: the run status
// shows `stopped`, v6 `interrupted`, run_owner.cpp V6NodeStatus); the condition
// that already succeeded is not ended; the motion is cancelled once.
TEST(RefStoppedRun, AStoppedRunPresentsRunningCancellableLeavesAsInterrupted) {
  TreeRig tree({OutcomeOf("move"), Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  tree.rig.Register("motion.move_to_pose", Move(), "move");
  tree.rig.Register("timer", {{"duration_s", Num(60.0)}}, "pause");
  tree.rig.Register("logic.wait_for_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(1)}},
                    "wait");
  tree.rig.Register("logic.check_condition", {{"condition", Flag(true)}}, "check");
  ::manyforge::program_engine::Run &run = tree.Open(
      Parallel("together", "all",
               {KindLeaf("move", "motion.move_to_pose"), KindLeaf("pause", "timer"),
                KindLeaf("wait", "logic.wait_for_value"), KindLeaf("check", "logic.check_condition")}));
  tree.engine.Settle();
  ASSERT_EQ(tree.Count("submit"), 1U);
  run.EndTree();
  tree.engine.Settle();
  tree.Answer(1U, {{"outcome", Text("interrupted")}});
  tree.engine.Settle();
  Deliver(tree.engine.loop, SettledAssessment());
  tree.engine.Settle();
  ASSERT_EQ(tree.Count("apply_operation_recovery"), 1U);
  tree.Answer(tree.engine.host.sent.back().request_id, {{"result", Obj({{"accepted", Flag(true)}})}});
  tree.engine.Settle();
  ASSERT_TRUE(run.tree_end().has_value());
  EXPECT_EQ(tree.Count("cancel"), 1U);
  const auto *move = tree.FinishedOf("move");
  ASSERT_NE(move, nullptr);
  EXPECT_EQ(move->end, LeafEnd::kInterrupted);
  EXPECT_TRUE(move->ended_by_parent);
  for (const std::string id : {"pause", "wait"}) {
    const auto *ended = tree.FinishedOf(id);
    ASSERT_NE(ended, nullptr) << id;
    EXPECT_EQ(ended->end, LeafEnd::kEnded) << id;
    EXPECT_TRUE(ended->ended_by_parent) << id;
  }
  const auto *check = tree.FinishedOf("check");
  ASSERT_NE(check, nullptr);
  EXPECT_EQ(check->end, LeafEnd::kSucceeded);
  EXPECT_FALSE(check->ended_by_parent);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_stopped_program_run_presents_a_refused_cancellation_as_failure:
// the owner refused to cancel the motion: failure; the Timer's end stays
// an interruption.
TEST(RefStoppedRun, AStoppedRunPresentsARefusedCancellationAsFailure) {
  TreeRig tree({OutcomeOf("move")});
  tree.rig.Register("motion.move_to_pose", Move(), "move");
  tree.rig.Register("timer", {{"duration_s", Num(60.0)}}, "pause");
  ::manyforge::program_engine::Run &run = tree.Open(
      Parallel("together", "all", {KindLeaf("move", "motion.move_to_pose"), KindLeaf("pause", "timer")}));
  tree.engine.Settle();
  run.EndTree();
  tree.engine.Settle();
  ASSERT_EQ(tree.Count("cancel"), 1U);
  tree.Refuse(tree.engine.host.sent.back().request_id, "operation_not_cancellable");
  tree.engine.Settle();
  const auto *move = tree.FinishedOf("move");
  ASSERT_NE(move, nullptr);
  EXPECT_EQ(move->end, LeafEnd::kFailed);
  EXPECT_EQ(move->code, codes::kOwnerCancellationFailed);
  const auto *pause = tree.FinishedOf("pause");
  ASSERT_NE(pause, nullptr);
  EXPECT_EQ(pause->end, LeafEnd::kEnded);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_stopping_a_running_owner_task_reports_interrupted_never_failure:
// ended while running, the task is cancelled once and the node is
// interrupted, never failed; a fresh attempt starts clean. (The runner's
// reason `program_node_interrupted` has no engine counterpart; not asserted.)
TEST(RefOwnerTask, StoppingARunningOwnerTaskReportsInterruptedNeverFailure) {
  Rig rig;
  auto action = rig.Make("simulation.reset", {}, "leaf");
  auto context = rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef start = context.LastRef();
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_EQ(Member(context.Last().members, "target_request_id"), Int(static_cast<std::int64_t>(start.request_id)));
  const LeafStep result = JudgeAct(*action, context, CompleteResultOf(context, start, {{"outcome", Text("interrupted")}}));
  EXPECT_TRUE(result.interrupted());
  EXPECT_FALSE(result.failed());
  auto again = rig.Again("leaf");
  auto fresh = rig.Context("leaf");
  EXPECT_TRUE(again->Enter(fresh).running());
  EXPECT_EQ(fresh.sent.size(), 1U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_non_cancellable_running_leaf_never_reports_interrupted:
// the cell Stop completes by itself: ended while running, nothing is
// cancelled and its real result is recorded, never an interruption.
TEST(RefOwnerTask, ANonCancellableRunningLeafNeverReportsInterrupted) {
  EXPECT_TRUE(NodeActionFactory::ClassOf("kernel.cell_stop") == E4Class::kCompletesByItself);
  Rig rig;
  auto action = rig.Make("kernel.cell_stop", {}, "leaf");
  auto context = rig.Context("leaf");
  ASSERT_TRUE(action->Enter(context).running());
  const EndResult end = action->End(context);
  ASSERT_FALSE(end.ended());
  EXPECT_EQ(context.sent.size(), 1U);
  const LeafStep result = JudgeAct(*action, context, ResultOf(context, context.LastRef(), Member(test_fixtures::LoadFixtureObject("l1", "stop_result_contained"), "value").as_object()));
  EXPECT_TRUE(result.succeeded());
  EXPECT_FALSE(result.interrupted());
}

// --- Typed values (Logic). ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_value_writes_values_typed_by_the_key_from_every_source:
// literal values of each key type, a key and a Program parameter as
// sources; the values are the key's type.
TEST(RefSetValue, WritesValuesTypedByTheKeyFromEverySource) {
  Rig rig;
  Reopen(rig,
         {Key("count", "int64", KeyAccess::kReadWrite, Int(1)), Key("label", "string"),
          Key("limit", "int64", KeyAccess::kReadWrite, Int(7)), Key("place", "stored_pose"), Key("ready", "bool"),
          Key("speed", "float64")},
         {ParameterDeclaration{"pick_velocity_scale", "float64", Num(0.5)}});
  const auto run = [&](const std::string &id, Object parameters, LeafOptions options = {}) {
    auto action = MakeLeaf(rig, "logic.set_value", std::move(parameters), id, std::move(options));
    auto context = rig.Context(id);
    const LeafStep step = action->Enter(context);
    EXPECT_TRUE(step.succeeded()) << id << " " << ErrorJson(*step.failure());
  };
  run("set_ready", {{"key", Text("ready")}, {"value", Flag(true)}});
  run("set_speed", {{"key", Text("speed")}, {"value", Int(2)}});
  run("set_label", {{"key", Text("label")}, {"value", Text("slot a")}});
  run("set_place", {{"key", Text("place")}, {"value", Pose(0.2)}});
  LeafOptions from_key;
  from_key.sources.push_back(FromKey("logic.set_value", "value", "limit", link::ProgramValueType::int64));
  run("count_from_key", {{"key", Text("count")}}, from_key);
  LeafOptions from_parameter;
  from_parameter.sources.push_back(
      FromParameter("logic.set_value", "value", "pick_velocity_scale", link::ProgramValueType::float64));
  run("speed_from_parameter", {{"key", Text("speed")}}, from_parameter);
  EXPECT_EQ(ValueOf(*rig.store, "ready"), Flag(true));
  EXPECT_EQ(ValueOf(*rig.store, "label"), Text("slot a"));
  EXPECT_EQ(ValueOf(*rig.store, "place"), Pose(0.2));
  EXPECT_EQ(ValueOf(*rig.store, "count"), Int(7));
  EXPECT_EQ(ValueOf(*rig.store, "speed"), Num(0.5));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_key_typed_value_is_checked_again_at_node_attempt_time:
// an attempt's value that is not the key's type is an invalid input named
// by its path and source; a sourced key without a value is a missing input.
// (The undeclared-frame part is the Program's KeyValueRules, S2.7.)
TEST(RefSetValue, AKeyTypedValueIsCheckedAgainAtNodeAttemptTime) {
  Rig rig({Key("count", "int64"), Key("copy", "stored_pose"), Key("place", "stored_pose"),
           Key("ratio", "float64", KeyAccess::kReadWrite, Num(2.5))});
  // OD-493: the rules are the build's own catalog (its `logic.set_value`
  // types `value` from `key`), as the engine's start reads them; only a
  // sourced value is checked at the attempt ("no runtime type checks for
  // literals": a literal of another type is the Program's validation). A
  // float64 key's value sourced into an int64 key is an invalid input named
  // by its path and source.
  LeafOptions from_ratio;
  from_ratio.sources.push_back(FromKey("logic.set_value", "value", "ratio", link::ProgramValueType::float64));
  auto set_count = MakeLeaf(rig, "logic.set_value", {{"key", Text("count")}}, "set_count", from_ratio);
  auto set_context = rig.Context("set_count");
  const LeafStep invalid = set_count->Enter(set_context);
  ASSERT_TRUE(invalid.failed());
  EXPECT_EQ(invalid.failure()->code(), codes::kNodeInputUnavailable) << ErrorJson(*invalid.failure());
  const auto *invalid_details = invalid.failure()->error().details_as_program_node();
  ASSERT_NE(invalid_details, nullptr);
  EXPECT_EQ(invalid_details->input_problem(), link::ErrorDetailsProgramNodeInputProblem::invalid);
  ASSERT_NE(invalid_details->path(), nullptr);
  EXPECT_EQ(invalid_details->path()->value()->string_view(), "value");
  ASSERT_NE(invalid_details->source_kind(), nullptr);
  EXPECT_EQ(invalid_details->source_kind()->string_view(), "blackboard_key");
  ASSERT_NE(invalid_details->source_reference(), nullptr);
  EXPECT_EQ(invalid_details->source_reference()->value()->string_view(), "ratio");
  LeafOptions options;
  options.sources.push_back(FromKey("logic.set_value", "value", "place", link::ProgramValueType::stored_pose));
  auto copy = MakeLeaf(rig, "logic.set_value", {{"key", Text("copy")}}, "copy_place", options);
  auto copy_context = rig.Context("copy_place");
  const LeafStep missing = copy->Enter(copy_context);
  ASSERT_TRUE(missing.failed());
  EXPECT_EQ(missing.failure()->code(), codes::kNodeInputUnavailable);
  const auto *missing_details = missing.failure()->error().details_as_program_node();
  ASSERT_NE(missing_details, nullptr);
  EXPECT_EQ(missing_details->input_problem(), link::ErrorDetailsProgramNodeInputProblem::missing);
  ASSERT_NE(missing_details->path(), nullptr);
  EXPECT_EQ(missing_details->path()->value()->string_view(), "value");
  ASSERT_NE(missing_details->source_kind(), nullptr);
  EXPECT_EQ(missing_details->source_kind()->string_view(), "blackboard_key");
  ASSERT_NE(missing_details->source_reference(), nullptr);
  EXPECT_EQ(missing_details->source_reference()->value()->string_view(), "place");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_check_value_fails_on_an_empty_key.
TEST(RefCheckValue, FailsOnAnEmptyKey) {
  Rig rig({Key("n", "int64")});
  auto action = rig.Make("logic.check_value", {{"key", Text("n")}, {"value", Int(1)}}, "check");
  auto context = rig.Context("check");
  const LeafStep failed = action->Enter(context);
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), codes::kNodeInputUnavailable);
}

// --- Wait for value: timeouts on the Program clock and held time. ---
/// A wait's timeout: `program_node_failed` with reason `wait_timed_out`,
/// naming the key and the timeout it waited.
void ExpectWaitTimedOut(const LeafStep &step) {
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), codes::kProgramNodeFailed);
  EXPECT_EQ(step.failure()->reason(), std::optional<ErrorReason>(ErrorReason::wait_timed_out));
  const auto *details = step.failure()->error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->key(), nullptr);
  EXPECT_EQ(details->key()->string_view(), "count");
  ASSERT_TRUE(details->timeout_s().has_value());
  EXPECT_EQ(*details->timeout_s(), 2.0);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_times_out_on_the_program_clock_and_retry_is_fresh:
// the timeout counts Program time; a retry resolves its threshold again and
// restarts its time.
TEST(RefWaitForValue, TimesOutOnTheProgramClockAndARetryIsFresh) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0)), Key("target", "int64", KeyAccess::kReadWrite, Int(5))});
  LeafOptions options;
  options.sources.push_back(FromKey("logic.wait_for_value", "value", "target", link::ProgramValueType::int64));
  auto action = MakeLeaf(rig, "logic.wait_for_value",
                         {{"key", Text("count")}, {"operator", Text("==")}, {"timeout_s", Num(2.0)}}, "wait", options);
  auto context = rig.Context("wait");
  context.now = ProgramAt(100);
  ASSERT_TRUE(action->Enter(context).running());
  context.now = ProgramAt(101, 900);
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  context.now = ProgramAt(102);
  const LeafStep timed_out = JudgeAct(*action, context, DeadlineReached{context.now});
  ASSERT_TRUE(timed_out.failed());
  ExpectWaitTimedOut(timed_out);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("target", Int(0), OperatorOrigin())));
  auto retry = rig.Again("wait");
  auto fresh = rig.Context("wait");
  fresh.now = ProgramAt(102);
  ASSERT_TRUE(retry->Enter(fresh).running());
  const auto met = rig.events.Met();
  ASSERT_FALSE(met.empty());
  EXPECT_TRUE(JudgeAct(*retry, fresh, met.back()).succeeded());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_without_timeout_waits_until_the_value_matches.
TEST(RefWaitForValue, WithoutATimeoutItWaitsUntilTheValueMatches) {
  Rig rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))});
  auto action = rig.Make("logic.wait_for_value", {{"key", Text("count")}, {"operator", Text("==")}, {"value", Int(5)}},
                         "wait");
  auto context = rig.Context("wait");
  context.now = ProgramAt(100);
  const LeafStep waiting = action->Enter(context);
  ASSERT_TRUE(waiting.running());
  EXPECT_FALSE(waiting.wait()->deadline().has_value());
  context.now = ProgramAt(1'000'000'000);
  EXPECT_TRUE(JudgeAct(*action, context, DeadlineReached{context.now}).running());
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteInput("count", Int(5), OperatorOrigin())));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

/// One timed wait of `count == 5`, `timeout_s: 2`, entered at Program time
/// 100 s, its hold scope `scope`; `held` is set by the test.
struct HeldWait {
  HeldWait(const std::string &scope, const std::optional<std::string> &mode, const bool timeout = true)
      : rig({Key("count", "int64", KeyAccess::kReadWrite, Int(0))}) {
    rig.services.held = &held;
    Object parameters{{"key", Text("count")}, {"value", Int(5)}};
    if (timeout)
      parameters.emplace_back("timeout_s", Num(2.0));
    if (mode.has_value())
      parameters.emplace_back("timeout_while_held", Text(*mode));
    LeafOptions options;
    options.hold_scope = scope;
    action = MakeLeaf(rig, "logic.wait_for_value", std::move(parameters), "wait", options);
    context = std::make_unique<FakeContext>(rig.Context("wait"));
    context->now = ProgramAt(100);
    first = action->Enter(*context);
  }
  /// Program time `now`; the deadline wakes the wait.
  LeafStep Wake(const Nanoseconds now) {
    context->now = now;
    return JudgeAct(*action, *context, DeadlineReached{now});
  }
  ScopedHeld held;
  Rig rig;
  std::unique_ptr<LeafAction> action;
  std::unique_ptr<FakeContext> context;
  LeafStep first = LeafStep::Succeeded();
};

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_pause_excludes_held_time_and_resumes_the_remainder
// (no mode and `pause`): 0.5 s ran before the hold; 1.5 s remain after it.
TEST(RefWaitForValue, PauseExcludesHeldTimeAndResumesTheRemainder) {
  for (const std::optional<std::string> &mode : {std::optional<std::string>(), std::optional<std::string>("pause")}) {
    HeldWait wait("wait", mode);
    ASSERT_TRUE(wait.first.running());
    wait.held.held["wait"] = ProgramAt(4, 500);  // held from 100.5 s to 105 s
    EXPECT_TRUE(wait.Wake(ProgramAt(105)).running());
    EXPECT_TRUE(wait.Wake(ProgramAt(106, 400)).running());
    const LeafStep timed_out = wait.Wake(ProgramAt(106, 500));
    ASSERT_TRUE(timed_out.failed());
    ExpectWaitTimedOut(timed_out);
  }
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_held_time_policy_without_a_timeout_has_no_effect.
TEST(RefWaitForValue, AHeldTimePolicyWithoutATimeoutHasNoEffect) {
  HeldWait wait("wait", std::string("pause"), false);
  ASSERT_TRUE(wait.first.running());
  EXPECT_FALSE(wait.first.wait()->deadline().has_value());
  wait.held.held["wait"] = ProgramAt(1);
  EXPECT_TRUE(wait.Wake(ProgramAt(1'000'000'000)).running());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_held_by_its_own_policy_pauses_by_default_in_a_run:
// a wait whose own policy holds it is its hold scope (captured_program.cpp):
// held time is left out by default.
TEST(RefWaitForValue, HeldByItsOwnPolicyItPausesByDefaultInARun) {
  HeldWait wait("wait", std::nullopt);
  wait.held.held["wait"] = ProgramAt(4, 500);
  EXPECT_TRUE(wait.Wake(ProgramAt(105)).running());
  EXPECT_TRUE(wait.Wake(ProgramAt(106, 400)).running());
  EXPECT_TRUE(wait.Wake(ProgramAt(106, 500)).failed());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_continue_under_a_held_hold_parent_pauses_by_default:
// a `continue` wait under a holding parent is held with it: its hold scope
// is the parent's, whose held time is left out.
TEST(RefWaitForValue, ContinueUnderAHeldHoldParentPausesByDefault) {
  HeldWait wait("branch", std::nullopt);
  wait.held.held["branch"] = ProgramAt(4, 500);
  EXPECT_TRUE(wait.Wake(ProgramAt(105)).running());
  EXPECT_TRUE(wait.Wake(ProgramAt(106, 400)).running());
  EXPECT_TRUE(wait.Wake(ProgramAt(106, 500)).failed());
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_wait_for_value_kept_running_by_continue_policy_keeps_counting
// (no mode, `pause`, `count`): a wait its policy keeps running has no hold
// scope; the Stop's held time elsewhere never pauses it.
TEST(RefWaitForValue, KeptRunningByContinuePolicyItKeepsCounting) {
  for (const std::optional<std::string> &mode : {std::optional<std::string>(), std::optional<std::string>("pause"),
                                                std::optional<std::string>("count")}) {
    HeldWait wait("", mode);
    wait.held.held["root"] = ProgramAt(1, 400);
    wait.held.held["wait"] = ProgramAt(1, 400);
    EXPECT_TRUE(wait.Wake(ProgramAt(101, 900)).running());
    const LeafStep timed_out = wait.Wake(ProgramAt(102));
    ASSERT_TRUE(timed_out.failed());
    ExpectWaitTimedOut(timed_out);
  }
}

// --- Set TCP: typed refusals and failures, and Stops around its request. ---

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_tcp_pre_admission_refusal_preserves_owner_code_and_reason.
TEST(RefSetTcp, APreAdmissionRefusalPreservesTheOwnerCodeAndReason) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", SetTcp(), "first");
  auto context = rig.Context("first");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(
      *action, context,
      RefusedWith(context.LastRef(), "execution_rejected", {}, ErrorReason::tcp_tool_not_mounted));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "execution_rejected");
  EXPECT_EQ(failed.failure()->reason(), std::optional<ErrorReason>(ErrorReason::tcp_tool_not_mounted));
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_tcp_rule_holds_refusal_preserves_the_kernel_code.
TEST(RefSetTcp, ARuleHoldsRefusalPreservesTheKernelCode) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", SetTcp(), "first");
  auto context = rig.Context("first");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed =
      JudgeAct(*action, context, RefusedWith(context.LastRef(), "rule_holds", {{"rule_id", Text("rule.1")}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "rule_holds");
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_tcp_admitted_failure_preserves_owner_code_and_reason.
TEST(RefSetTcp, AnAdmittedFailurePreservesTheOwnerCodeAndReason) {
  Rig rig;
  auto action = rig.Make("motion.set_tcp", SetTcp(), "first");
  auto context = rig.Context("first");
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed = JudgeAct(*action,
      context, CompleteResultOf(context, context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"terminal_error", Obj({{"code", Text("execution_rejected")},
                                                 {"details", Obj({})},
                                                 {"cause", Obj({{"code", Text("tcp_offset_not_applied")},
                                                                {"producer", Text("owner")}})}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "execution_rejected");
  // The offset the controller did not apply is the owner's typed code, the
  // rejection's one-level cause.
  ASSERT_NE(failed.failure()->cause(), nullptr);
  EXPECT_EQ(failed.failure()->cause()->code()->string_view(), "tcp_offset_not_applied");
}

[[nodiscard]] TreeRig &TwoSetTcp(TreeRig &tree) {
  tree.rig.Register("motion.set_tcp", SetTcp(), "first");
  tree.rig.Register("motion.set_tcp", SetTcp(), "second");
  return tree;
}

[[nodiscard]] NodeSpec TwoSetTcpTree() {
  return Sequence("root", {KindLeaf("first", "motion.set_tcp"), KindLeaf("second", "motion.set_tcp")});
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_tcp_hold_before_send_does_not_start_owner_task:
// held before it was entered, nothing is sent; after the release both
// steps run.
TEST(RefSetTcp, AHoldBeforeTheSendDoesNotStartTheOwnerTask) {
  TreeRig tree;
  static_cast<void>(TwoSetTcp(tree));
  tree.holds.held = {"first", "second"};
  ::manyforge::program_engine::Run &run = tree.Open(TwoSetTcpTree());
  tree.engine.Settle();
  EXPECT_TRUE(tree.engine.host.sent.empty());
  tree.holds.held.clear();
  run.HoldsChanged();
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 1U);
  tree.Answer(1U, {{"outcome", Text("succeeded")}});
  tree.engine.Settle();
  ASSERT_EQ(tree.engine.host.sent.size(), 2U);
  tree.Answer(2U, {{"outcome", Text("succeeded")}});
  tree.engine.Settle();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(tree.Count("submit"), 2U);
}

// KEEP-AS-REFERENCE test_executable_node_runtime.py::test_set_tcp_stop_after_send_settles_before_following_action
// (hold and continue): a sent step completes with its real result, never
// cancelled; held, the next step waits for the release; then both ran.
TEST(RefSetTcp, AStopAfterTheSendSettlesBeforeTheFollowingAction) {
  for (const bool hold : {true, false}) {
    TreeRig tree;
    static_cast<void>(TwoSetTcp(tree));
    ::manyforge::program_engine::Run &run = tree.Open(TwoSetTcpTree());
    tree.engine.Settle();
    ASSERT_EQ(tree.engine.host.sent.size(), 1U);
    if (hold) {
      tree.holds.held = {"root", "first", "second"};
      run.HoldsChanged();
    }
    tree.Answer(1U, {{"outcome", Text("succeeded")}});
    tree.engine.Settle();
    if (hold) {
      EXPECT_EQ(tree.engine.host.sent.size(), 1U);
      tree.holds.held.clear();
      run.HoldsChanged();
      tree.engine.Settle();
    }
    ASSERT_EQ(tree.engine.host.sent.size(), 2U);
    tree.Answer(2U, {{"outcome", Text("succeeded")}});
    tree.engine.Settle();
    EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
    EXPECT_EQ(tree.Count("submit"), 2U);
    EXPECT_EQ(tree.Count("cancel"), 0U);
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
