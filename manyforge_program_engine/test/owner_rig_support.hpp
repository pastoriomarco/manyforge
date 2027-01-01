#pragma once

// The run-owner rig (S2.4; the one copy, shared by test_run_owner.cpp and the
// S2.8 reference ports): a real run of two motion nodes in two groups (arm:
// `arm_move`, tools: `tool_move`), S2.3's motion actions, a fake link; the
// host's facts posted by hand. No sleep; fake clock. Options (S2.8): a
// History sink, the Mock lane, the arm's recovery policy, the composite
// tree (a Sequence or Fallback, a nested Parallel, a motion in no named
// group).

#include "engine_test_support.hpp"
#include "history_capture_support.hpp"
#include "node_action_test_support.hpp"
#include "typed_command_support.hpp"

#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;
using EngineRun = ::manyforge::program_engine::Run;

[[nodiscard]] CanonicalValue::Object Move() {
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

class Progress final : public CommandProgress {
 public:
  void OnStep(const std::uint64_t row, const std::string_view step) override {
    steps[row].emplace_back(step);
  }
  void OnEnded(const std::uint64_t row, std::optional<TypedError> refusal) override {
    ended[row] = std::move(refusal);
  }
  std::map<std::uint64_t, std::vector<std::string>> steps;
  std::map<std::uint64_t, std::optional<TypedError>> ended;
};

class StateSink final : public RunStateSink {
 public:
  void OnRunChanged(RunId) override { ++changes; }
  void OnRunEnded(RunId, const RunState state) override { ended = state; }
  void OnFailureHoldReleased(RunId, const std::string &node, std::uint64_t,
                             const std::optional<std::uint64_t> command_row) override {
    ++failure_releases;
    released_by[node] = command_row;
  }
  std::size_t changes{0U};
  /// S2.8: the failure-hold releases (the cycle's revision advances).
  std::size_t failure_releases{0U};
  /// OD-457: the command row that released each node's hold (none: its
  /// branch ended).
  std::map<std::string, std::optional<std::uint64_t>> released_by;
  std::optional<RunState> ended;
};

// --- A fact value from the members a test means (test_stop_outcome.cpp's
// `Complete`): the JSON view is strict (every required member), so a value
// is completed with every member it does not name at its schema default and
// every nullable one null, nested tables the same way. ---

namespace sj = link::schema_json;

/// The one completion rule (link_frame_support.hpp completion::Completed).
[[nodiscard]] inline CanonicalValue CompleteTable(const int table, const CanonicalValue &json) {
  return completion::CompletedValue(table, json);
}

/// The value of L1 fact `fact` (its table found by the fact's union arm),
/// completed; a value that is a union arm itself (`system_value`) as it is.
[[nodiscard]] inline Object CompletedFactValue(const std::string_view fact, Object value) {
  const sj::EnumDesc &facts = sj::EnumAt(sj::EnumIndex("L1Fact"));
  for (std::size_t i = 1; i < facts.count; ++i) {
    if (std::string_view(facts.values[i].json) != fact)
      continue;
    const sj::TableDesc &table = sj::TableAt(facts.values[i].table);
    for (std::size_t f = 0; f < table.count; ++f)
      if (std::string_view(table.fields[f].json) == "value" && table.fields[f].kind == sj::FieldKind::kTable)
        return CompleteTable(table.fields[f].ref, CanonicalValue(std::move(value))).as_object();
  }
  return value;
}

/// A pushed fact on the execution host link, its value completed.
inline void PostFact(Engine &engine, const std::string &fact, Object subject, Object value) {
  engine.PostFact(fact, std::move(subject), CompletedFactValue(fact, std::move(value)));
}

/// An offer's typed assessment as today's JSON (the schema's writer).
[[nodiscard]] inline Object JsonOf(const link::RecoveryAssessment &assessment) {
  return link::json_view::ToJson(reinterpret_cast<const flatbuffers::Table *>(&assessment),
                                 link::json_view::TableIndex("RecoveryAssessment"))
      .as_object();
}

const std::vector<std::string> kNodes{"arm_move", "tool_move"};

/// What History receives (P4's records).
using HistorySink = history_test::HistoryCapture;

/// S2.8 options of the rig.
struct OwnerRigOptions {
  bool builtin_all{false};
  bool motion_group_states{false};
  /// The run's History producer writes into `OwnerRig::records`.
  bool history{false};
  /// The run is on the Mock lane (`set_mock_io_run_paused` with a Halt).
  bool mock_lane{false};
  /// S2.7: on the Mock lane, whether the rig's moves author Mock rows (their
  /// requests are then the run's first Mock START, the pause's gate).
  bool mock_rows{true};
  /// S2.7: the run's Program-cycle claim generation (node evidence).
  std::uint64_t claim_generation{0U};
  RecoveryPolicy arm_policy{RecoveryPolicy::kFail};
  /// The arm motion's `triggers` (null: none).
  CanonicalValue arm_triggers;
  bool arm_automatic_retry{false};
  /// The tool motion's `preempted_result` (`failure` or `success`).
  std::string tool_preempted_result{"failure"};
  /// `tool_move` is an `operator.request_choice` holding the `arm` group
  /// (its answer is written to the key `choice`).
  bool tool_asks{false};
  /// `tool_move` is a pneumatic `gripper.command_position` (Close, its one
  /// `gripper_command` request, contract §5.2 row 3) holding the `tools` group.
  bool tool_pneumatic{false};
  /// Substitute an I/O write kind for the second motion.
  std::string tool_io_write;
  /// The Program declares the `io_anomaly.<device>.*` keys of this I/O device
  /// (empty: none); the Apply declares its F7 `io_anomaly` subject.
  std::string io_anomaly_device;
  /// Bin picking (OD-464 (1)): `tool_move` is a `perception.mark_part_failed`
  /// of the part in the key `part` (the template's failure branch), no
  /// motion; with Tree::kFallback the rig is the template's shape
  /// Fallback[pick, Mark part failed].
  bool tool_marks_part{false};
  bool tool_observes{false};
  /// S2.8, the composite tree: the composite over the two motions (the
  /// default is today's Parallel `all`); kRepeat is a Repeat of 2 over
  /// `arm_move` alone (`tool_move` is never entered).
  /// kRepeatSequence / kRetrySequence: a Repeat / Retry of 2 over the
  /// Sequence `pass` of the two motions (OD-458).
  enum class Tree : std::uint8_t {
    kParallelAll,
    kSequence,
    kFallback,
    kRepeat,
    kRepeatSequence,
    kRetrySequence,
    /// Sequence[arm_move, Parallel `all` pair[tool_move, free_move]].
    kThenParallel,
    /// Parallel `one`[Sequence pair[arm_move, tool_move], free_move].
    kBesideMotion,
  };
  Tree tree{Tree::kParallelAll};
  /// A third motion, `free_move`, in no named group (only `all` selects
  /// it; its hold scope is itself). It is the composite's last child, or,
  /// with `nested`, the root Sequence's second child after the composite
  /// (`pair`) of the two motions.
  bool free_move{false};
  bool nested{false};
  /// With `nested`: the root is a Fallback over the composite and
  /// `free_move` (OD-445: the next motion after a failed Parallel).
  bool nested_fallback{false};
  /// `free_move`'s motion groups (default none: only `all` selects it).
  std::vector<std::string> free_groups;
  RecoveryPolicy free_policy{RecoveryPolicy::kFail};
  /// The motions' `intervention_stop_scope` (nullopt: arm none, tool
  /// both, free none).
  std::optional<std::vector<std::string>> arm_stop_scope;
  std::optional<std::vector<std::string>> tool_stop_scope;
  std::optional<std::vector<std::string>> free_stop_scope;
  /// Nodes whose `operator_stop_policy` is `continue` (the others hold).
  std::set<std::string> continue_nodes;
  /// OD-511: `tool_move`'s interrupt rule reads this many signals (its rows'
  /// own bound, RunOwner::RowBoundOf; none: no rule).
  std::size_t tool_rule_signals{0U};
};

struct OwnerRig {
  explicit OwnerRig(const RecoveryPolicy tool_policy = RecoveryPolicy::kFail,
                    const bool arm_interrupt_motion = false,
                    std::map<std::string, std::string, std::less<>> grasp_lost_keys = {},
                    const bool tool_interrupt_motion = false, const OwnerRigOptions options = {})
      : rig(Keys(options)),
        requests(engine.loop) {
    // The template's Select next part took the part before the pick: an
    // object the perception created at runtime (OD-650 (1)).
    if (options.tool_marks_part)
      WriteNodeResult(*rig.store, "part", Text("bin_camera.part.1.0"), "select_next_part");
    RunOwnerSetup setup;
    setup.program_run_id = 7U;
    setup.node_ids = kNodes;
    OwnedLeaf arm;
    arm.node_id = "motion.move_to_pose";
    arm.owner_api = "kernel.operation";
    arm.groups = {"arm"};
    arm.hold_scope = "arm_move";
    arm.motion = true;
    OwnedLeaf tool = arm;
    arm.interrupt_motion = arm_interrupt_motion;
    tool.groups = {"tools"};
    tool.hold_scope = "tool_move";
    tool.recovery_policy = tool_policy;
    tool.interrupt_motion = tool_interrupt_motion;
    tool.rule_signals = options.tool_rule_signals;
    tool.intervention_stop_scope = {"arm", "tools"};
    if (options.tool_asks) {  // the question is the captured node, no motion
      tool.node_id = "operator.request_choice";
      tool.owner_api = "orchestration.operator";
      tool.motion = false;
    }
    if (options.tool_pneumatic) {  // the gripper command is the captured node, no motion
      tool.node_id = "gripper.command_position";
      tool.owner_api = "kernel.command_target";
      tool.motion = false;
    }
    if (!options.tool_io_write.empty()) {
      tool.node_id = options.tool_io_write;
      tool.owner_api = "kernel.command_target";
      tool.motion = false;
    }
    if (options.tool_marks_part) {  // Mark part failed is the captured node, no motion
      tool.node_id = "perception.mark_part_failed";
      tool.owner_api = "perception.part_list";
      tool.motion = false;
    }
    if (options.tool_observes) {
      tool.node_id = "perception.observe_parts";
      tool.owner_api = "perception.part_list";
      tool.motion = false;
      tool.groups.clear();
      tool.intervention_stop_scope = {"all"};
    }
    setup.leaves = {{"arm_move", arm}, {"tool_move", tool}};
    setup.groups = {{"arm", {"arm_move"}}, {"tools", {"tool_move"}}};
    if (options.tool_observes)
      setup.groups.erase("tools");
    setup.store = rig.store.get();
    setup.clock = &engine.clock;
    // N4: the engine keeps and routes only declared subjects; the Apply
    // declares each grasp-lost target the Program mirrors (before any run).
    std::vector<SubjectDeclaration> subjects;
    for (const auto &[target, key] : grasp_lost_keys) {
      static_cast<void>(key);
      const auto slash = target.find('/');
      subjects.push_back(SubjectDeclaration{link::L1Fact::system_value, link::SystemValueSubject::grasp_lost,
                                            target.substr(0U, slash), target.substr(slash + 1U), std::nullopt});
    }
    if (!options.io_anomaly_device.empty())
      subjects.push_back(SubjectDeclaration{link::L1Fact::system_value, link::SystemValueSubject::io_anomaly,
                                            options.io_anomaly_device, {}, std::nullopt});
    if (!subjects.empty())
      engine.Declare(std::move(subjects));
    setup.grasp_lost_keys = std::move(grasp_lost_keys);
    setup.mock_lane = options.mock_lane;
    // On the Mock lane the rig's moves author Mock rows: their requests are
    // the run's first Mock START (the pause gate).
    for (auto &[id, leaf] : setup.leaves)
      leaf.mock_script = options.mock_lane && options.mock_rows;
    setup.claim_generation = options.claim_generation;
    // The run's captured identities (the FakeBinding's: binding `binding-1`,
    // graph revision and retained bundle empty), as RunStarter::Describe
    // fills them: an offer's wire names them (P2RecoveryOffer requires them).
    setup.capture = {{"program_binding_id", Text("binding-1")}, {"graph_revision", Text("")},
                     {"retained_bundle_id", Text("")}};
    setup.leaves.at("arm_move").recovery_policy = options.arm_policy;
    // S2.8: the composite tree's third motion and the options' scopes.
    nodes = kNodes;
    if (options.free_move) {
      nodes.push_back("free_move");
      setup.node_ids = nodes;
      OwnedLeaf loose = arm;
      loose.groups = options.free_groups;
      for (const auto &group : options.free_groups)
        setup.groups[group].push_back("free_move");
      loose.hold_scope = "free_move";
      loose.interrupt_motion = false;
      loose.recovery_policy = options.free_policy;
      loose.mock_script = options.mock_lane;
      setup.leaves.emplace("free_move", loose);
    }
    if (options.builtin_all)
      setup.groups.emplace("all", setup.node_ids);
    if (options.arm_stop_scope.has_value())
      setup.leaves.at("arm_move").intervention_stop_scope = *options.arm_stop_scope;
    if (options.tool_stop_scope.has_value())
      setup.leaves.at("tool_move").intervention_stop_scope = *options.tool_stop_scope;
    if (options.free_stop_scope.has_value() && options.free_move)
      setup.leaves.at("free_move").intervention_stop_scope = *options.free_stop_scope;
    for (const auto &node : options.continue_nodes)
      if (setup.leaves.contains(node))
        setup.leaves.at(node).stop_policy = StopPolicy::kContinue;
    if (options.history) {
      history = std::make_unique<HistoryRecorder>(
          records, engine.clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, engine.log, "0123456789abcdef");
      setup.history = history.get();
    }
    groups = setup.groups;
    owner = std::make_unique<RunOwner>(std::move(setup), requests, rig.keys, progress, sink);
    owner->ReserveRows(rig.services.capacities);  // as a run start (OD-511)
    rig.services.held = owner.get();
    rig.services.rows = owner.get();  // OD-513 (14)
    rig.services.after_result = owner.get();
    rig.services.questions = owner.get();
    rig.services.waits = owner.get();
    rig.services.evidence = owner.get();
    if (options.arm_policy == RecoveryPolicy::kPauseForOperator)
      rig.holding_failures.insert("arm_move");
    CanonicalValue::Object arm_parameters = Move();
    if (!options.arm_triggers.is_null())
      arm_parameters.emplace_back("triggers", options.arm_triggers);
    if (options.arm_automatic_retry) {
      arm_parameters.emplace_back("automatic_retries", Num(1.0));
      arm_parameters.emplace_back("automatic_retry_delay_s", Num(0.0));
    }
    rig.Register("motion.move_to_pose", std::move(arm_parameters), "arm_move");
    if (options.tool_asks) {
      rig.Register("operator.request_choice",
                   {{"message", Text("Part present?")},
                    {"severity", Text("info")},
                    {"options", Arr({Obj({{"option_id", Text("again")}, {"label", Text("Again")}, {"result", Text("success")}}),
                                     Obj({{"option_id", Text("stop")}, {"label", Text("Stop")}, {"result", Text("failure")}})})},
                    {"output_key", Text("choice")},
                    {"hold_motion", Arr({Text("arm")})}},
                   "tool_move");
    } else if (options.tool_pneumatic) {
      rig.binding.gripper.pneumatic = true;
      rig.binding.gripper.named_positions = LinearAliases(0.0, 1.0);
      rig.binding.gripper.max_position = 1.0;
      rig.Register("gripper.command_position",
                   {{"target", Target("gripper", "jaw")}, {"position", Named("closed")},
                    {"command_duration_s", Num(1.0)}},
                   "tool_move");
    } else if (!options.tool_io_write.empty()) {
      const auto write = [](const char *name) {
        return Object{{"signal", Obj({{"component_id", Text("plc")}, {"signal_name", Text(name)}})},
                      {"value", CanonicalValue(true)}};
      };
      if (options.tool_io_write == "io.set_output")
        rig.Register(options.tool_io_write, write("out1"), "tool_move");
      else
        rig.Register(options.tool_io_write, {{"outputs", Arr({Obj(write("out1")), Obj(write("out2"))})}}, "tool_move");
    } else if (options.tool_observes) {
      rig.Register("perception.observe_parts",
                   {{"target", Target("bin_camera", "perception")}, {"outcome_key", Text("observation")}}, "tool_move");
    } else if (options.tool_marks_part) {
      rig.Register("perception.mark_part_failed",
                   {{"target", Target("bin_camera", "perception")}, {"part_key", Text("part")}}, "tool_move");
    } else {
      rig.Register("motion.move_to_pose", [&options] {
        CanonicalValue::Object tool = Move();
        for (auto &[name, value] : tool)
          if (name == "preempted_result")
            value = Text(options.tool_preempted_result);
        return tool;
      }(), "tool_move");
    }
    if (options.free_move)
      rig.Register("motion.move_to_pose", Move(), "free_move");
    RunSetup run_setup;
    run_setup.program_run_id = 7U;
    run_setup.root = Root(options);
    // C13: the factory reserves its latches per Parallel branch of the run's
    // own tree, as ProgramRunStarter builds it from `parts.root`
    // (run_starter.cpp:3030); Register roots it at its last leaf only, which
    // would give every leaf one branch's latches (OD-499 (60) P9).
    run_setup.leaves = &rig.Root(run_setup.root);
    run_setup.observer = owner.get();
    run_setup.holds = owner.get();
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    EXPECT_TRUE(std::holds_alternative<EngineRun *>(opened));
    run = std::get<EngineRun *>(opened);
    owner->Attach(*run);
    engine.Settle();
  }
  /// As CycleOwner: the loop's Run (with its node actions, which tell the
  /// owner of a question they close) is closed before the owner goes.
  ~OwnerRig() {
    if (owner != nullptr)
      engine.loop.CloseRun(owner->id());  // nothing when it is closed already
  }
  OwnerRig(const OwnerRig &) = delete;
  OwnerRig &operator=(const OwnerRig &) = delete;

  /// The run's keys: each motion's `node_outcome` (S2.8: `free_move`'s too,
  /// or its every attempt fails at its outcome reset), the rig's own.
  [[nodiscard]] static std::vector<KeyDeclaration> Keys(const OwnerRigOptions &options) {
    std::vector<KeyDeclaration> keys{Outcome("arm_move"), Outcome("tool_move"),
                                     Key("part_lost", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
                                     Key("choice", "string")};
    if (options.free_move)
      keys.push_back(Outcome("free_move"));
    if (!options.io_anomaly_device.empty()) {
      for (const auto &name : kIoAnomalyCounters)
        keys.push_back(Key(IoAnomalyKey(options.io_anomaly_device, name), "int64", KeyAccess::kRead));
    }
    if (options.tool_observes)
      keys.push_back(Key("observation", "string"));
    if (options.tool_marks_part)
      keys.push_back(Key("part", "scene_resource"));
    if (options.motion_group_states)
      for (const auto *group : {"arm", "tools", "all"})
        keys.push_back(Key(MotionGroupStateKey(group), "string", KeyAccess::kRead, Text("unavailable")));
    return keys;
  }

  /// S2.8: the tree the options name (OwnerRigOptions::Tree).
  [[nodiscard]] static NodeSpec Root(const OwnerRigOptions &options) {
    std::vector<NodeSpec> motions{MotionLeaf("arm_move"), MotionLeaf("tool_move")};
    if (options.tool_asks)  // the tree's node is the registered question
      motions[1].node_id = "operator.request_choice";
    if (options.tool_pneumatic)
      motions[1].node_id = "gripper.command_position";
    if (!options.tool_io_write.empty())
      motions[1].node_id = options.tool_io_write;
    if (options.tool_observes)
      motions[1].node_id = "perception.observe_parts";
    if (options.tool_marks_part)
      motions[1].node_id = "perception.mark_part_failed";
    if (options.free_move && !options.nested)
      motions.push_back(MotionLeaf("free_move"));
    const std::string id = options.free_move && options.nested ? "pair" : "root";
    NodeSpec composite;
    switch (options.tree) {
      case OwnerRigOptions::Tree::kParallelAll:
        composite = Parallel(id, "all", std::move(motions));
        break;
      case OwnerRigOptions::Tree::kSequence:
        composite = Sequence(id, std::move(motions));
        break;
      case OwnerRigOptions::Tree::kFallback:
        composite = Fallback(id, std::move(motions));
        break;
      case OwnerRigOptions::Tree::kRepeat:
        composite = Repeat(id, 2, MotionLeaf("arm_move"));
        break;
      case OwnerRigOptions::Tree::kRepeatSequence:
        composite = Repeat(id, 2, Sequence("pass", std::move(motions)));
        break;
      case OwnerRigOptions::Tree::kRetrySequence:
        composite = Retry(id, 2, Sequence("pass", std::move(motions)));
        break;
      case OwnerRigOptions::Tree::kThenParallel:
        composite = Sequence(id, {motions.at(0), Parallel("pair", "all", {motions.at(1), motions.at(2)})});
        break;
      case OwnerRigOptions::Tree::kBesideMotion:
        composite = Parallel(id, "one", {Sequence("pair", {motions.at(0), motions.at(1)}), motions.at(2)});
        break;
    }
    if (options.free_move && options.nested && options.nested_fallback)
      return Fallback("root", {std::move(composite), MotionLeaf("free_move")});
    if (options.free_move && options.nested)
      return Sequence("root", {std::move(composite), MotionLeaf("free_move")});
    return composite;
  }

  /// The requests sent with this command, in order.
  [[nodiscard]] std::vector<const SentRequest *> Sent(const std::string &command) const {
    std::vector<const SentRequest *> found;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found.push_back(&request);
    return found;
  }
  /// The submit of a node's latest attempt.
  [[nodiscard]] std::uint64_t Submit(const std::string &node) const {
    std::uint64_t id = 0U;
    for (const auto &request : engine.host.sent)
      if (request.command == "submit" && request.node.has_value() && request.node->node_instance_id == node)
        id = request.request_id;
    return id;
  }
  [[nodiscard]] std::size_t Submits(const std::string &node) const {
    std::size_t count = 0U;
    for (const auto &request : engine.host.sent)
      count += request.command == "submit" && request.node.has_value() && request.node->node_instance_id == node;
    return count;
  }

  void Scope(const std::set<std::string> &held, const std::set<std::string> &stopping,
             const std::uint64_t revision, const std::string &frozen = "none",
             const std::set<std::string> &faulted = {},
             const std::map<std::string, std::string> &program_held = {},
             const std::set<std::string> &ready = {},
             const std::optional<std::int64_t> last_stop_event = std::nullopt,
             const std::set<std::string> &ending = {}) {
    const std::vector<std::string> &order = this->nodes;  // F3's node indices (S2.8: with free_move)
    const auto indices = [&order](const std::set<std::string> &nodes) {
      CanonicalValue::Array out;
      for (std::size_t i = 0U; i < order.size(); ++i)
        if (nodes.contains(order[i]))
          out.push_back(IntegerValue(static_cast<std::int64_t>(i)));
      return CanonicalValue(std::move(out));
    };
    // The Kernel's attribution of Program-node Stop holds: [held, requester].
    const auto index = [&order](const std::string &node) {
      return IntegerValue(static_cast<std::int64_t>(std::find(order.begin(), order.end(), node) - order.begin()));
    };
    CanonicalValue::Array pairs;
    for (const auto &[held_node, by] : program_held)
      pairs.push_back(CanonicalValue(CanonicalValue::Array{index(held_node), index(by)}));
    Object scope{{"hold_revision", IntegerValue(static_cast<std::int64_t>(revision))},
                 {"held_node_indices", indices(held)},
                 {"stopping_node_indices", indices(stopping)},
                 {"faulted_node_indices", indices(faulted)},
                 {"ready_node_indices", indices(ready)},
                 {"program_held_nodes", CanonicalValue(std::move(pairs))}};
    if (!ending.empty())
      scope.emplace_back("ending_node_indices", indices(ending));
    PostFact(engine, "run_scope", {{"program_run_id", IntegerValue(7)}},
                    {{"scope", CanonicalValue(std::move(scope))},
                     {"program_run_hold", Obj({{"frozen", Text(frozen)}})},
                     // The newest Stop event (F3; OD-455's one save per event).
                     {"last_stop_event_id",
                      last_stop_event.has_value() ? IntegerValue(*last_stop_event) : CanonicalValue()}});
    engine.Settle();
  }

  /// F4 as the host sends it: the operation with its participants (their
  /// terminal facts once the Stop's cleanup ended) and the full assessment.
  void Assessment(const std::uint64_t request, const std::string &state, const std::string &recovery_class,
                  const bool pending = false, const std::int64_t stop_event = 3,
                  const std::string &effect = "effect_settled",
                  const std::string &participant_state = "",
                  const std::optional<bool> resident = std::nullopt,
                  const std::string &pending_reason = "terminal_cleanup_pending") {
    Object participant{{"state", Text(participant_state.empty() ? state : participant_state)},
                       {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})}};
    if (!pending)
      participant.emplace_back("terminal_fact", Obj({{"kind", Text("preempted_by_addressed_stop")}, {"effect", Text(effect)}}));
    Object recovery_assessment{
        {"recovery_class", Text(recovery_class)},
        {"status", Text(pending ? "waiting" : "action_required")},
        {"reason_code", Text(pending ? pending_reason : "")},
        {"stop_event_id", IntegerValue(stop_event)},
        {"assessment_revision", IntegerValue(pending ? 1 : 2)},
        {"control_command_epoch", IntegerValue(1)},
        {"execution_id", IntegerValue(9)},
    };
    if (state == "stopped" || state == "interrupted")
      recovery_assessment.emplace_back("execution_state", Text(state == "stopped" ? "Stopped" : "Interrupted"));
    if (!pending && recovery_class == "ordinary_operator_stop")
      recovery_assessment.emplace_back(
          "allowed_actions", CanonicalValue(CanonicalValue::Array{Text("replan_from_stopped_state")}));
    const auto numbered = operation_ids.find(request);
    const auto operation = static_cast<std::int64_t>(numbered != operation_ids.end() ? numbered->second : request);
    Object value{{"operation", Obj({{"state", Text(state)},
                                    {"stop_event_id", IntegerValue(stop_event)},
                                    {"operation_id", IntegerValue(operation)},
                                    {"operation_revision", IntegerValue(2)},
                                    {"participants", CanonicalValue(CanonicalValue::Array{
                                                         CanonicalValue(std::move(participant))})}})},
                 {"operation_id", IntegerValue(operation)},
                 {"recovery_assessment", CanonicalValue(std::move(recovery_assessment))},
                 {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}};
    // The host's `resident` (a required member: true while the Kernel holds
    // the operation, false in its last F4).
    value.emplace_back("resident", CanonicalValue(resident.value_or(true)));
    Accept(request);
    PostFact(engine, "operation_assessment",
                    {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}}, std::move(value));
    engine.Settle();
  }

  /// The result of host request `request` (its arm's `value`), delivered
  /// in this turn (not settled: more may arrive in the same turn).
  void Arrive(const std::uint64_t request, Object value) {
    const SentRequest *sent = engine.host.Find(request);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request " << request;
      return;
    }
    no_accepted_owed.insert(request);  // ended: an accepted after it breaks a link rule
    Deliver(engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request, sent->arm, std::move(value)));
  }
  /// The `accepted` of host request `request`, once and only while it is
  /// outstanding (the Kernel's order: accepted, then the operation's facts
  /// and result; EventLoop::Admit refuses an F4 of an outstanding request
  /// before it, and an accepted after its result). Every F4 this rig pushes
  /// accepts first; a test that pushes its own F4 calls this before it.
  void Accept(const std::uint64_t request) {
    if (!no_accepted_owed.insert(request).second)
      return;
    const SentRequest *sent = engine.host.Find(request);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request " << request;
      return;
    }
    Deliver(engine.loop, CompleteAcceptedFrame(RequestRef{LinkId::kExecutionHost, request}, sent->arm));
  }
  /// The operation of a request whose `accepted` a real host sent; any other
  /// request's has the request's number.
  std::map<std::uint64_t, std::uint64_t> operation_ids;
  /// Requests accepted or ended through this rig.
  std::set<std::uint64_t> no_accepted_owed;
  void Result(const std::uint64_t request, Object value) {
    Arrive(request, std::move(value));
    engine.Settle();
  }
  void Refuse(const std::uint64_t request, const std::string &code) {
    no_accepted_owed.insert(request);
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request, code));
    engine.Settle();
  }

  [[nodiscard]] static RunCommandKind RunCommandKindOf(const std::string_view kind) {
    for (const RunCommandKind each : {RunCommandKind::kResumeMotion, RunCommandKind::kStartMotion, RunCommandKind::kResumeHalt,
                                      RunCommandKind::kApplyRecoveryAction, RunCommandKind::kManualResult,
                                      RunCommandKind::kWriteRuntimeBlackboard, RunCommandKind::kResetRuntimeBlackboard,
                                      RunCommandKind::kPrepareManualHandover})
      if (RunCommandKindName(each) == kind)
        return each;
    ADD_FAILURE() << "not a run command: " << kind;
    return RunCommandKind::kResumeMotion;
  }
  void Command(const std::uint64_t row, const std::string &kind, Object members) {
    owner->Post(RunCommand{row, RunCommandKindOf(kind), TypedRunRequest(kind, members, &groups)});
    engine.Settle();
  }

  /// Answers every O5 attention check sent so far (accepted).
  void AnswerAttention() {
    for (const auto *check : Sent("check_program_node_motion_attention"))
      if (answered.insert(check->request_id).second)
        engine.Answer(check->request_id);
    engine.Settle();
  }
  std::set<std::uint64_t> answered;
  /// The urgent socket acknowledges each pause Stop before the next one is
  /// sent. Take a fresh view after each acknowledgment, which can send it.
  void AcceptPauseStops() {
    for (bool more = true; more;) {
      more = false;
      for (const auto *stop : Sent("stop_program_selection")) {
        if (!accepted_pause_stops.insert(stop->request_id).second)
          continue;
        ASSERT_TRUE(stop->urgent_seq.has_value());
        const auto seq = *stop->urgent_seq;
        ASSERT_TRUE(engine.loop.UrgentAccepted(seq));
        more = true;
        break;
      }
    }
  }

  /// Complete containment on L1 after the independent urgent acknowledgment.
  void AnswerPauseStops() {
    AcceptPauseStops();
    std::vector<std::uint64_t> requests;
    for (const auto *stop : Sent("stop_program_selection"))
      if (answered.insert(stop->request_id).second)
        requests.push_back(stop->request_id);
    for (const auto request : requests)
      engine.Answer(request);
    engine.Settle();
  }

  std::set<std::uint64_t> accepted_pause_stops;

  /// Answers the Mock pause in flight (OD-497 (29c): one at a time; its
  /// answer may send the latest snapshot, answered too).
  void AnswerMockPauses() {
    for (bool more = true; more;) {
      more = false;
      for (const auto *pause : Sent("set_mock_io_run_paused"))
        if (answered.insert(pause->request_id).second) {
          engine.Answer(pause->request_id);
          engine.Settle();
          more = true;
          break;  // its answer may send the next: the list is read again
        }
    }
  }

  /// The node's recorded Stop hold (E12), nullptr while it holds none.
  [[nodiscard]] const RecordedStop *Hold(const std::string &node) const { return owner->HoldOf(node); }

  /// S2.8: a failure hold of `node` (pause-for-operator) whose operation
  /// the owner can recover: F4 of the failed operation (a local failure
  /// with no effect, `planning_failed`, the given owner actions, closable
  /// or not), then the failed result; the pause's Stop is answered.
  void HoldRecoverableFailure(const std::string &node, CanonicalValue::Array allowed,
                              const bool eligible_close = true) {
    const std::uint64_t submit = Submit(node);
    const auto id = IntegerValue(static_cast<std::int64_t>(submit));
    Accept(submit);
    PostFact(engine,
        "operation_assessment", {{"request_id", id}},
        {{"operation", Obj({{"state", Text("failed")},
                            {"stop_event_id", IntegerValue(0)},
                            {"operation_id", id},
                            {"operation_revision", IntegerValue(2)},
                            {"participants", CanonicalValue(CanonicalValue::Array{Obj(
                                                 {{"state", Text("failed")},
                                                  {"resources", CanonicalValue(CanonicalValue::Array{Text("arm")})},
                                                  {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                         {"effect", Text("no_effect")}})}})})}})},
         {"operation_id", id},
         {"recovery_assessment",
          Obj({{"recovery_class", Text("none")},
               {"status", Text("action_required")},
               {"execution_state", Text("Failed")},
               {"eligible_close", CanonicalValue(eligible_close)},
               {"assessment_revision", IntegerValue(4)},
               {"control_command_epoch", IntegerValue(1)},
               {"execution_id", IntegerValue(9)},
               {"allowed_actions", CanonicalValue(std::move(allowed))}})},
         {"recovery_participants", CanonicalValue(CanonicalValue::Array{})},
         {"resident", CanonicalValue(true)}});
    engine.Settle();
    Result(submit, {{"outcome", Text("failed")},
                    {"terminal_error", Obj({{"code", Text("planning_failed")}, {"details", Obj({})}})}});
    for (const auto *stop : Sent("stop_program_selection"))
      if (answered.insert(stop->request_id).second)
        engine.Answer(stop->request_id);
    engine.Settle();
  }

  /// S2.8: the host refuses the submits of `nodes` with `code` in one turn,
  /// so the run takes every failure in the same round: each node under a
  /// pause-for-operator policy is its own failure hold (R4, OD-411 (7); O18,
  /// OD-414 (2)), as the runner held two failures at once. Each pause's Stop
  /// is then answered (its containment confirmed).
  void FailTogether(const std::vector<std::string> &nodes, const std::string &code = "planning_no_feasible_plan",
                    const Object &details = {}) {
    for (const auto &node : nodes) {
      no_accepted_owed.insert(Submit(node));
      Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, Submit(node), code, details));
    }
    engine.Settle();
    AnswerPauseStops();
  }

  /// An operator Stop of `nodes`, settled (F3 held+stopping, F4 stopped, the
  /// submit's result interrupted, F3 settled).
  void OperatorStop(const std::set<std::string> &nodes, const std::uint64_t revision, const bool pending = false) {
    Scope(nodes, nodes, revision);
    for (const auto &node : nodes)
      Assessment(Submit(node), "stopped", "ordinary_operator_stop", pending);
    for (const auto &node : nodes)
      Result(Submit(node), {{"outcome", Text("interrupted")}});
    Scope(nodes, {}, revision);
  }

  /// D4: settles a parent-ended motion's
  /// interruption by delivering its real F4 `operation_assessment`
  /// (`execution_state: "Stopped"`, `status: "action_required"`,
  /// `eligible_close: true`) and answering the resulting `close_operation`.
  void SettleInterrupted(const std::string &node) {
    const std::uint64_t id = Submit(node);
    const CanonicalValue id_val = IntegerValue(static_cast<std::int64_t>(id));
    const std::size_t closes_before = Sent("close_operation").size();
    Accept(id);
    PostFact(engine,
        "operation_assessment", {{"request_id", id_val}},
        {{"operation_id", id_val},
         {"resident", CanonicalValue(true)},
         {"operation",
          Obj({{"operation_id", id_val}, {"operation_revision", IntegerValue(4)},
               {"state", Text("stopped")}, {"stop_event_id", IntegerValue(2)}})},
         {"recovery_assessment",
          Obj({{"execution_state", Text("Stopped")},
               {"status", Text("action_required")},
               {"eligible_close", CanonicalValue(true)},
               {"assessment_revision", IntegerValue(6)},
               {"control_command_epoch", IntegerValue(3)},
               {"execution_id", IntegerValue(19)}})}});
    engine.Settle();
    const auto closes = Sent("close_operation");
    for (std::size_t i = closes_before; i < closes.size(); ++i)
      Result(closes[i]->request_id, {{"result", Obj({{"accepted", CanonicalValue(true)}})}});
  }

  // The rig (and its store) outlives the loop, whose runs' node actions
  // release their store watches when they are destroyed.
  Rig rig;
  Engine engine;
  LoopOwnerRequests requests;
  Progress progress;
  StateSink sink;
  HistorySink records;
  std::unique_ptr<HistoryRecorder> history;
  std::unique_ptr<RunOwner> owner;
  EngineRun *run{nullptr};
  /// The run's node ids in capture order (F3's indices): kNodes, and
  /// `free_move` with that option (S2.8).
  std::vector<std::string> nodes{kNodes};
  /// The run's motion groups (a test's `group_id` `all`, as the run owner's
  /// own Resume names them).
  TestGroups groups;
};

}  // namespace
}  // namespace manyforge::program_engine::test
